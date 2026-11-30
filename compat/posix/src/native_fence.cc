// Copyright 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#include "native_fence_internal.h"
#include "binder_wire.h"
#include "event_internal.h"
#include "internal.h"
#include "record_lock_descriptors.h"
#include "socket_user_copy.h"

#include <gesher/clocks.h>
#include <linux/sync_file.h>

#include <bcrypt.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <winternl.h>
#include <io.h>
#include <unistd.h>

#include <array>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <new>
#include <utility>

namespace gesher {
using Microsoft::WRL::ComPtr;
static_assert(kTransferredCompletedFence == binder_wire::kCompletedNativeFenceMetadata,
              "Binder and SCM_RIGHTS validate the completed-fence transport type");

class NativeFence {
 public:
  ~NativeFence() {
    if (event != nullptr) CloseHandle(event);
  }
  ComPtr<ID3D11Device> device;
  HANDLE event = nullptr;
  uint64_t metadata = 0;
  std::atomic<FenceStatus> terminal{FenceStatus::kPending};
  // CLOCK_MONOTONIC when this process first saw the event signaled (0: not
  // yet), never before the completion itself: sync_file_info's timestamp.
  std::atomic<int64_t> signaled_ns{0};
};

namespace {
void NoteSignaled(NativeFence& fence) {
  int64_t unset = 0;
  fence.signaled_ns.compare_exchange_strong(unset, MonotonicNanos(), std::memory_order_acq_rel);
}

constexpr wchar_t kEventPrefix[] = L"Gesher.NativeFence.v1.";
constexpr DWORD kReadOnlyEvent = SYNCHRONIZE | 0x0001;  // EVENT_QUERY_STATE
constexpr uint64_t kForever = UINT64_MAX;

// UCRT's hard low-I/O ceiling (also used by record_lock_duplicate.cc). Fixed
// slots make dup/dup2 metadata publication infallible after CRT duplication;
// a map insertion there could fail and publish an ordinary NUL fd instead.
constexpr size_t kDescriptorCapacity = 8192;
struct Registry {
  std::mutex mutex;
  std::array<std::shared_ptr<NativeFence>, kDescriptorCapacity> slots{};
};
std::array<std::atomic<uint64_t>, kDescriptorCapacity / 64> members{};
Registry& Fences() {
  // No heap allocation, and no static destructor racing completion callbacks
  // during process exit. Handles are normally retired by close().
  alignas(Registry) static unsigned char storage[sizeof(Registry)];
  static Registry* registry = new (storage) Registry;
  return *registry;
}

std::shared_ptr<NativeFence> MakeFence() noexcept {
  try { return std::make_shared<NativeFence>(); }
  catch (const std::bad_alloc&) { errno = ENOMEM; return nullptr; }
}

bool MaybeFence(int fd) {
  if (fd < 0 || static_cast<size_t>(fd) >= kDescriptorCapacity) return false;
  size_t word = static_cast<size_t>(fd) / 64;
  return (members[word].load(std::memory_order_acquire) & (uint64_t{1} << (fd % 64))) != 0;
}
void Mark(int fd, bool present) {
  size_t word = static_cast<size_t>(fd) / 64;
  if (present) members[word].fetch_or(uint64_t{1} << (fd % 64), std::memory_order_release);
  else members[word].fetch_and(~(uint64_t{1} << (fd % 64)), std::memory_order_release);
}

// A wait registration owns a completion until it is signaled. Closing the EGL
// sync or its last fd must not close an event still registered with DXGI/D3D.
// One thread-pool wait per pending fence; no polling thread and no GL context.
using DeferredResource = std::unique_ptr<void, void (*)(void*)>;

struct CompletionWatch {
  std::mutex mutex;
  HANDLE wait = nullptr;
  std::shared_ptr<NativeFence> fence;
  DeferredResource resource{nullptr, nullptr};
};

void CALLBACK Completed(void* argument, BOOLEAN) {
  auto* watch = static_cast<CompletionWatch*>(argument);
  HANDLE wait;
  {
    // RegisterWait can run us before it returns its handle to the creator.
    std::lock_guard<std::mutex> lock(watch->mutex);
    wait = watch->wait;
  }
  // The thread pool runs this as the event is signaled: its completion time.
  NoteSignaled(*watch->fence);
  // Never wait for this callback itself. WT_EXECUTEONLYONCE prevents another.
  UnregisterWaitEx(wait, nullptr);
  // Exported native descriptors are already complete. Do not wake unrelated
  // socket/pipe pollers for every private EGL fence completion.
  delete watch;
}

void RetainUntilComplete(const std::shared_ptr<NativeFence>& fence,
                         DeferredResource resource = {nullptr, nullptr}) {
  if (WaitForSingleObject(fence->event, 0) == WAIT_OBJECT_0) { NoteSignaled(*fence); return; }
  auto* watch = new (std::nothrow) CompletionWatch;
  if (!watch) { WaitForSingleObject(fence->event, INFINITE); NoteSignaled(*fence); return; }
  watch->fence = fence;
  watch->resource = std::move(resource);
  bool registered;
  {
    std::lock_guard<std::mutex> lock(watch->mutex);
    registered = RegisterWaitForSingleObject(&watch->wait, fence->event, Completed, watch,
                                             INFINITE, WT_EXECUTEONLYONCE) != FALSE;
  }
  if (!registered) {
    // Resource pressure must not strand a handle in a pending GPU operation.
    // Factories call this AFTER releasing ANGLE's mutex. The rare allocation
    // fallback sleeps here rather than leaking the event or signaling early.
    WaitForSingleObject(fence->event, INFINITE);
    NoteSignaled(*fence);
    delete watch;
  }
}

int Register(const std::shared_ptr<NativeFence>& fence) {
  record_locks::DescriptorGuard guard;
  int fd = ReserveFd();
  if (fd < 0) return -1;
  if (static_cast<size_t>(fd) >= kDescriptorCapacity) { _close(fd); return errno = EMFILE, -1; }
  std::lock_guard<std::mutex> lock(Fences().mutex);
  Fences().slots[fd] = fence;
  Mark(fd, true);
  return fd;
}

// Only our immutable completed-event descriptor type can use this fallback.
// An arbitrary pipe, file, mutex, unnamed event, or mutable event is rejected.
bool CompletedEvent(HANDLE handle) {
  struct BasicObject { ULONG attributes, access, handles, pointers; ULONG reserved[10]; };
  struct BasicEvent { ULONG type; LONG state; };
  using QueryObject = LONG(NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
  using QueryEvent = LONG(NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
  static auto query_object = reinterpret_cast<QueryObject>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject"));
  static auto query_event = reinterpret_cast<QueryEvent>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryEvent"));
  if (!query_object || !query_event) return false;
  BasicObject object{};
  BasicEvent event{};
  alignas(UNICODE_STRING) std::array<unsigned char, 2048> buffer{};
  if (query_object(handle, 0, &object, sizeof(object), nullptr) < 0 || object.access != kReadOnlyEvent ||
      query_event(handle, 0, &event, sizeof(event), nullptr) < 0 || event.type != 0 || event.state == 0 ||
      query_object(handle, 1, buffer.data(), static_cast<ULONG>(buffer.size()), nullptr) < 0) return false;
  const auto* name = reinterpret_cast<const UNICODE_STRING*>(buffer.data());
  if (name->Buffer == nullptr || name->Length % sizeof(wchar_t) != 0) return false;
  const size_t length = name->Length / sizeof(wchar_t);
  size_t start = length;
  while (start && name->Buffer[start - 1] != L'\\') --start;
  constexpr size_t prefix = std::size(kEventPrefix) - 1;
  return length - start == prefix + 32 && std::wmemcmp(name->Buffer + start, kEventPrefix, prefix) == 0;
}

}  // namespace

HANDLE CreateNativeFenceEvent() {
  std::array<unsigned char, 16> random{};
  if (BCryptGenRandom(nullptr, random.data(), static_cast<ULONG>(random.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return nullptr;
  wchar_t name[96] = L"Local\\";
  std::wcscat(name, kEventPrefix);
  size_t offset = std::wcslen(name);
  constexpr wchar_t hex[] = L"0123456789abcdef";
  for (unsigned char byte : random) { name[offset++] = hex[byte >> 4]; name[offset++] = hex[byte & 15]; }
  HANDLE event = CreateEventW(nullptr, TRUE, FALSE, name);
  if (event && GetLastError() == ERROR_ALREADY_EXISTS) { CloseHandle(event); return nullptr; }
  return event;
}

std::shared_ptr<NativeFence> NativeFenceFromEvent(ID3D11Device* device, HANDLE owned_event) {
  auto result = MakeFence();
  if (!result) {
    if (owned_event) { WaitForSingleObject(owned_event, INFINITE); CloseHandle(owned_event); }
    return nullptr;
  }
  result->device = device;
  result->event = owned_event;
  if (!owned_event) return nullptr;
  RetainUntilComplete(result);
  return result;
}

FenceStatus NativeFenceStatus(const std::shared_ptr<NativeFence>& fence) {
  if (!fence) return FenceStatus::kFailed;
  FenceStatus status = fence->terminal.load(std::memory_order_acquire);
  if (status != FenceStatus::kPending) return status;
  DWORD result = WaitForSingleObject(fence->event, 0);
  status = result == WAIT_OBJECT_0 ? FenceStatus::kSignaled
         : result == WAIT_TIMEOUT ? FenceStatus::kPending : FenceStatus::kFailed;
  // DXGI also signals on removal; that is not successful GPU completion.
  if (fence->device && FAILED(fence->device->GetDeviceRemovedReason())) status = FenceStatus::kFailed;
  if (status == FenceStatus::kSignaled) NoteSignaled(*fence);  // before the watch's callback ran
  if (status != FenceStatus::kPending) {
    FenceStatus pending = FenceStatus::kPending;
    fence->terminal.compare_exchange_strong(pending, status, std::memory_order_acq_rel);
  }
  return fence->terminal.load(std::memory_order_acquire);
}

FenceStatus WaitNativeFence(const std::shared_ptr<NativeFence>& fence, uint64_t timeout_ns) {
  FenceStatus status = NativeFenceStatus(fence);
  if (status != FenceStatus::kPending || timeout_ns == 0) return status;
  const auto start = std::chrono::steady_clock::now();
  for (;;) {
    uint64_t remaining = timeout_ns;
    if (timeout_ns != kForever) {
      auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
      if (static_cast<uint64_t>(elapsed) >= timeout_ns) return NativeFenceStatus(fence);
      remaining -= static_cast<uint64_t>(elapsed);
    }
    DWORD millis = remaining == kForever ? INFINITE
        : static_cast<DWORD>(std::min<uint64_t>(remaining / 1'000'000 + (remaining % 1'000'000 != 0), INFINITE - 1));
    DWORD result = WaitForSingleObject(fence->event, millis);
    if (result == WAIT_FAILED) return FenceStatus::kFailed;
    status = NativeFenceStatus(fence);
    if (status != FenceStatus::kPending) return status;
  }
}

void ReleaseAfterNativeFence(const std::shared_ptr<NativeFence>& fence, void* resource,
                             void (*release)(void*)) {
  DeferredResource owned(resource, release);
  if (fence) RetainUntilComplete(fence, std::move(owned));
}

HRESULT ServerWaitNativeFence(const std::shared_ptr<NativeFence>& fence, ID3D11Device* device) {
  if (!fence) return E_INVALIDARG;
  FenceStatus status = NativeFenceStatus(fence);
  if (status == FenceStatus::kFailed) return DXGI_ERROR_DEVICE_REMOVED;
  if (status == FenceStatus::kSignaled) return S_OK;
  // All local fences were inserted into this one ANGLE immediate queue.
  // Its later commands already follow them, including from other EGL contexts.
  // Never enqueue an external pending dependency on this shared queue: doing
  // so would block contexts other than the one that requested eglWaitSync.
  // Export/import expose only immutable COMPLETED native events, so a pending
  // foreign-device fence cannot arise through an application EGL/native fd.
  return fence->device.Get() == device ? S_OK : E_INVALIDARG;
}

int ExportNativeFence(const std::shared_ptr<NativeFence>& fence) {
  if (!fence) return errno = EINVAL, -1;
  // Native export remains synchronous until ANGLE has independent per-context
  // queues. This sleep is outside ANGLE's mutex and happens only when an app
  // actually requests an fd; creating/retiring an EGL fence stays asynchronous.
  if (WaitNativeFence(fence, kForever) != FenceStatus::kSignaled) return errno = EIO, -1;
  auto completed = MakeFence();
  if (!completed) return -1;
  if (!DuplicateHandle(GetCurrentProcess(), fence->event, GetCurrentProcess(), &completed->event,
                       kReadOnlyEvent, FALSE, 0)) return FailWithLastError();
  completed->metadata = kTransferredCompletedFence;
  completed->terminal.store(FenceStatus::kSignaled, std::memory_order_relaxed);
  completed->signaled_ns.store(fence->signaled_ns.load(std::memory_order_acquire), std::memory_order_relaxed);
  return Register(completed);
}

std::shared_ptr<NativeFence> LookupNativeFence(int fd) {
  if (!MaybeFence(fd)) return nullptr;
  std::lock_guard<std::mutex> lock(Fences().mutex);
  return Fences().slots[fd];
}

void ForgetNativeFence(int fd) {
  if (!MaybeFence(fd)) return;
  std::shared_ptr<NativeFence> retired;
  {
    std::lock_guard<std::mutex> lock(Fences().mutex);
    retired = std::move(Fences().slots[fd]);
    Mark(fd, false);
  }
  WakePollers();  // a blocked poll revalidates this exact descriptor identity
}

void DupNativeFence(int from, int to) {
  auto fence = LookupNativeFence(from);
  if (!fence) return;
  std::lock_guard<std::mutex> lock(Fences().mutex);
  Fences().slots[to] = std::move(fence);  // to is a successful UCRT duplicate, hence below its hard limit
  Mark(to, true);
}

bool TransferNativeFence(int fd, uintptr_t* handle, uint64_t* metadata,
                         std::shared_ptr<NativeFence>* retained) {
  auto fence = LookupNativeFence(fd);
  if (!fence) return false;
  *handle = reinterpret_cast<uintptr_t>(fence->event);
  *metadata = fence->metadata;
  if (retained) *retained = std::move(fence);
  return true;
}

int AdoptNativeFence(HANDLE owned, uint64_t metadata) {
  auto result = MakeFence();
  if (!result) { CloseHandle(owned); return -1; }
  if (metadata == kTransferredCompletedFence) {
    result->event = owned;
    if (!CompletedEvent(owned)) return errno = EINVAL, -1;
    result->terminal.store(FenceStatus::kSignaled, std::memory_order_relaxed);
    // The sender's completion time does not travel with the handle: this
    // process saw it complete no later than now.
    NoteSignaled(*result);
  } else {
    CloseHandle(owned);
    return errno = EINVAL, -1;
  }
  result->metadata = metadata;
  return Register(result);
}

bool SyncFileIoctl(int fd, unsigned long request, void* argument, int* result) {
  auto fence = LookupNativeFence(fd);
  if (!fence) return false;
  if (request != SYNC_IOC_FILE_INFO) { *result = (errno = ENOTTY, -1); return true; }
  sync_file_info info;
  if (!ws::usercopy::From(&info, argument, sizeof(info))) { *result = (errno = EFAULT, -1); return true; }
  if (info.flags != 0 || info.pad != 0) { *result = (errno = EINVAL, -1); return true; }
  // One fence per file: the GPU completion eglDupNativeFenceFDANDROID exported.
  // A descriptor exists only for a completed fence (export waits for it,
  // adoption takes a signaled event), so this is 1; 0 and -EIO keep the
  // kernel's mapping for the other states.
  const FenceStatus state = NativeFenceStatus(fence);
  const int32_t status = state == FenceStatus::kSignaled ? 1 : state == FenceStatus::kPending ? 0 : -EIO;
  if (info.num_fences != 0) {
    // Linux copies the requested array before publishing the file information.
    auto* fences = reinterpret_cast<void*>(static_cast<uintptr_t>(info.sync_fence_info));
    sync_fence_info one{};
    std::strcpy(one.obj_name, "d3d11");
    std::strcpy(one.driver_name, "gesher");
    one.status = status;
    one.timestamp_ns = status == 1 ? static_cast<uint64_t>(fence->signaled_ns.load(std::memory_order_acquire)) : 0;
    if (!ws::usercopy::To(fences, &one, sizeof(one))) { *result = (errno = EFAULT, -1); return true; }
  }
  std::memset(info.name, 0, sizeof(info.name));
  std::strcpy(info.name, "gesher-d3d11");
  info.status = status;
  info.num_fences = 1;
  if (!ws::usercopy::To(argument, &info, sizeof(info))) { *result = (errno = EFAULT, -1); return true; }
  *result = 0;
  return true;
}

short PollNativeFence(const std::shared_ptr<NativeFence>& fence, short events, HANDLE* wake) {
  if (wake) *wake = nullptr;
  switch (NativeFenceStatus(fence)) {
    case FenceStatus::kSignaled: return events & (POLLIN | POLLRDNORM);
    case FenceStatus::kFailed: return POLLERR;
    case FenceStatus::kPending:
      if (wake && (events & (POLLIN | POLLRDNORM))) *wake = fence->event;
      return 0;
  }
  return POLLERR;
}

}  // namespace gesher

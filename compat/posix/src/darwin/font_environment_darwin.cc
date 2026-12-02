// Two font keys only. Fallible buffers preserve the global -fno-exceptions
// policy. The ownership model matches font_environment.cc; the host
// environment is POSIX, so OS reads are getenv bytes and the tracked write
// goes through the host setenv (misc_darwin.cc routes font keys here).
#include <gesher/font_environment.h>

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <utility>

#include "../internal.h"
#include "host_libc.h"

namespace gesher {
struct FontEnvironmentBytes {
  explicit FontEnvironmentBytes(size_t length) noexcept : size(length) {}
  std::atomic<size_t> refs{1};
  size_t size;
  char* data = nullptr;
};
namespace {
FontEnvironmentBytes* Allocate(size_t size) {
  void* memory = std::malloc(sizeof(FontEnvironmentBytes));
  if (!memory) return nullptr;
  auto* bytes = new (memory) FontEnvironmentBytes(size);
  bytes->data = static_cast<char*>(std::malloc(size + 1));
  if (!bytes->data) {
    bytes->~FontEnvironmentBytes();
    std::free(bytes);
    return nullptr;
  }
  bytes->data[size] = '\0';
  return bytes;
}
void Retain(FontEnvironmentBytes* bytes) {
  if (bytes) bytes->refs.fetch_add(1, std::memory_order_relaxed);
}
void Release(FontEnvironmentBytes* bytes) {
  if (bytes && bytes->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    std::free(bytes->data);
    bytes->~FontEnvironmentBytes();
    std::free(bytes);
  }
}
struct Slot {
  bool owned = false;
  FontEnvironmentBytes* value = nullptr;  // null + owned is an absent tombstone.
  bool pending = false;
  FontEnvironmentValue::State pending_state = FontEnvironmentValue::State::kError;
  FontEnvironmentBytes* pending_value = nullptr;
};
struct View {
  FontEnvironmentValue::State state = FontEnvironmentValue::State::kError;
  FontEnvironmentBytes* value = nullptr;
  bool authoritative = false;
};
std::shared_mutex g_font_environment_writer;
std::shared_mutex g_font_environment_snapshot;
Slot g_font_environment[2];
constexpr const char* kNames[] = {"ANDROID_ROOT", "GESHER_WINDOWS_FONTS"};

bool ValidUtf8(const char* data, size_t size) {
  size_t i = 0;
  while (i < size) {
    unsigned char c = static_cast<unsigned char>(data[i]);
    if (c < 0x80) {
      ++i;
      continue;
    }
    size_t extra = 0;
    uint32_t cp = 0;
    if ((c & 0xE0) == 0xC0) {
      extra = 1;
      cp = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
      extra = 2;
      cp = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
      extra = 3;
      cp = c & 0x07;
    } else {
      return false;
    }
    if (i + extra >= size) return false;
    for (size_t j = 1; j <= extra; ++j) {
      unsigned char cc = static_cast<unsigned char>(data[i + j]);
      if ((cc & 0xC0) != 0x80) return false;
      cp = (cp << 6) | (cc & 0x3F);
    }
    if ((extra == 1 && cp < 0x80) || (extra == 2 && cp < 0x800) ||
        (extra == 3 && (cp < 0x10000 || cp > 0x10FFFF)) || (cp >= 0xD800 && cp <= 0xDFFF)) {
      return false;
    }
    i += extra + 1;
  }
  return true;
}

int KeyIndex(const char* name) {
  if (!name) return -1;
  for (int key = 0; key < 2; ++key) {
    size_t i = 0;
    for (; name[i] && kNames[key][i]; ++i) {
      unsigned char c = static_cast<unsigned char>(name[i]);
      if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
      if (c != static_cast<unsigned char>(kNames[key][i])) break;
    }
    if (name[i] == '\0' && kNames[key][i] == '\0') return key;
  }
  return -1;
}
View Snapshot(int key) {
  std::shared_lock<std::shared_mutex> lock(g_font_environment_snapshot);
  const Slot& slot = g_font_environment[key];
  View copy;
  if (slot.owned)
    copy = {slot.value ? FontEnvironmentValue::State::kValue
                       : FontEnvironmentValue::State::kAbsent,
            slot.value, true};
  else if (slot.pending)
    copy = {slot.pending_state, slot.pending_value, true};
  Retain(copy.value);
  return copy;
}
FontEnvironmentValue Adopt(View view) {
  if (view.state == FontEnvironmentValue::State::kValue && view.value && view.value->size &&
      !ValidUtf8(view.value->data, view.value->size)) {
    Release(view.value);
    return {};
  }
  return {view.state, view.value};
}
View ReadOs(int key) {
  using GetenvFn = char* (*)(const char*);
  static GetenvFn getenv_fn = host::Resolve<GetenvFn>("getenv");
  const char* value = getenv_fn(kNames[key]);
  if (value == nullptr) return {FontEnvironmentValue::State::kAbsent, nullptr};
  size_t length = std::strlen(value);
  if (length == 0) return {FontEnvironmentValue::State::kValue, nullptr};
  if (length > 32767) return {};
  auto* bytes = Allocate(length);
  if (!bytes) return {};
  std::memcpy(bytes->data, value, length);
  return {FontEnvironmentValue::State::kValue, bytes};
}
bool Skip(const char* name, int overwrite) {
  using GetenvFn = char* (*)(const char*);
  static GetenvFn getenv_fn = host::Resolve<GetenvFn>("getenv");
  return !overwrite && getenv_fn(name) != nullptr;
}
}  // namespace

FontEnvironmentValue::FontEnvironmentValue(State s, FontEnvironmentBytes* bytes) noexcept
    : state(s), bytes_(bytes) {}
FontEnvironmentValue::FontEnvironmentValue(const FontEnvironmentValue& other) noexcept
    : state(other.state), bytes_(other.bytes_) {
  Retain(bytes_);
}
FontEnvironmentValue::FontEnvironmentValue(FontEnvironmentValue&& other) noexcept
    : state(other.state), bytes_(std::exchange(other.bytes_, nullptr)) {}
FontEnvironmentValue& FontEnvironmentValue::operator=(const FontEnvironmentValue& other) noexcept {
  Retain(other.bytes_);
  Release(std::exchange(bytes_, other.bytes_));
  state = other.state;
  return *this;
}
FontEnvironmentValue& FontEnvironmentValue::operator=(FontEnvironmentValue&& other) noexcept {
  if (this != &other) {
    Release(std::exchange(bytes_, std::exchange(other.bytes_, nullptr)));
    state = other.state;
  }
  return *this;
}
FontEnvironmentValue::~FontEnvironmentValue() { Release(bytes_); }
std::string_view FontEnvironmentValue::value() const noexcept {
  return bytes_ ? std::string_view(bytes_->data, bytes_->size) : std::string_view{};
}
FontEnvironmentValue ReadFontEnvironment(FontEnvironmentKey key) noexcept {
  int index = static_cast<int>(key);
  if (index < 0 || index >= 2) return {};
  View before = Snapshot(index);
  if (before.authoritative) return Adopt(before);
  auto os = ReadOs(index);
  View after = Snapshot(index);
  if (after.authoritative) {
    Release(os.value);
    return Adopt(after);
  }
  return Adopt(os);
}
static std::optional<int> WriteFontValue(const char* name, const char* value, int overwrite,
                                         size_t length,
                                         int (*write)(const char*, const char*, void*),
                                         void* context) noexcept {
  int key = KeyIndex(name);
  if (key < 0 || !value) return std::nullopt;
  {
    std::unique_lock<std::shared_mutex> lock(g_font_environment_writer);
    if (Skip(name, overwrite)) return 0;
  }
  FontEnvironmentBytes* prepared = length ? Allocate(length) : nullptr;
  if (length && !prepared) {
    std::unique_lock<std::shared_mutex> lock(g_font_environment_writer);
    if (Skip(name, overwrite)) return 0;
    errno = ENOMEM;
    return ENOMEM;
  }
  if (prepared) std::memcpy(prepared->data, value, length);
  int result = 0;
  FontEnvironmentBytes* retired_prior = nullptr;
  {
    std::unique_lock<std::shared_mutex> writer(g_font_environment_writer);
    if (!Skip(name, overwrite)) {
      bool unrecorded;
      {
        std::shared_lock<std::shared_mutex> snapshot(g_font_environment_snapshot);
        unrecorded = !g_font_environment[key].owned;
      }
      if (unrecorded) {
        View prior = ReadOs(key);
        std::unique_lock<std::shared_mutex> snapshot(g_font_environment_snapshot);
        g_font_environment[key].pending = true;
        g_font_environment[key].pending_state = prior.state;
        g_font_environment[key].pending_value = prior.value;
      }
      result = write(name, prepared ? prepared->data : "", context);
      {
        std::unique_lock<std::shared_mutex> snapshot(g_font_environment_snapshot);
        if (result == 0) {
          std::swap(g_font_environment[key].value, prepared);
          g_font_environment[key].owned = true;
        }
        retired_prior = std::exchange(g_font_environment[key].pending_value, nullptr);
        g_font_environment[key].pending = false;
      }
    }
  }
  Release(prepared);
  Release(retired_prior);
  return result;
}
std::optional<int> WriteFontEnvironment(const char* name, const char* value,
                                        int overwrite) noexcept {
  if (KeyIndex(name) < 0 || !value) return std::nullopt;
  size_t length = 0;
  while (length < 32767 && value[length]) ++length;
  if (length == 32767) return std::nullopt;
  return WriteFontValue(name, value, overwrite, length,
                        [](const char* n, const char* v, void*) {
                          using SetenvFn = int (*)(const char*, const char*, int);
                          static SetenvFn setenv_fn = host::Resolve<SetenvFn>("setenv");
                          return setenv_fn(n, v, 1);
                        },
                        nullptr);
}
std::optional<int> WriteWideFontEnvironment(const char* name, const char* value,
                                            const wchar_t*, const wchar_t*) noexcept {
  // No wide environment on Darwin; the UTF8 view is the write.
  return WriteFontEnvironment(name, value, 1);
}

void FontEnvironmentForkLock() {
  g_font_environment_writer.lock();
  g_font_environment_snapshot.lock();
}
void FontEnvironmentForkUnlock() {
  g_font_environment_snapshot.unlock();
  g_font_environment_writer.unlock();
}
}  // namespace gesher

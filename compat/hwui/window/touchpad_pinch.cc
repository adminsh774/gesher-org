// Gesher: Windows DirectManipulation touchpad pinch-to-zoom capture.
// See touchpad_pinch.h and docs/input.md.

#undef NOGDI
#undef WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <directmanipulation.h>
#include <objbase.h>

#include <atomic>
#include <cmath>

#include "touchpad_pinch.h"

namespace gesher {
namespace {

// Spelled out so llvm-mingw builds do not depend on libuuid exporting every
// DirectManipulation GUID.
const CLSID kClsidDirectManipulationManager = {
    0x54e211b6, 0x3650, 0x4f75, {0x83, 0x34, 0xfa, 0x35, 0x95, 0x98, 0xe1, 0xc5}};
const IID kIidDirectManipulationManager = {
    0xfbf5d3b4, 0x70c7, 0x4163, {0x93, 0x22, 0x5a, 0x6f, 0x66, 0x0d, 0x6f, 0xbc}};
const IID kIidDirectManipulationContent = {
    0xb89962cb, 0x3d89, 0x442b, {0xbb, 0x58, 0x50, 0x98, 0xfa, 0x0f, 0x9f, 0x16}};
const IID kIidDirectManipulationUpdateManager = {
    0xb0ae62fd, 0xbe34, 0x46e7, {0x9c, 0xaa, 0xd3, 0x61, 0xfa, 0xcb, 0xb9, 0xcc}};
const IID kIidDirectManipulationViewport = {
    0x28b85a3d, 0x60a0, 0x48bd, {0x9b, 0xa1, 0x5c, 0xe8, 0xd9, 0xea, 0x3a, 0x6d}};
const IID kIidDirectManipulationViewportEventHandler = {
    0x952121da, 0xd69f, 0x45f9, {0xb0, 0xf9, 0xf2, 0x39, 0x44, 0x32, 0x1a, 0x6d}};

constexpr UINT kPinchUpdateIntervalMs = 16;  // ~60 Hz while a pinch is active
constexpr int kMaxIdleTimerTicks = 20;     // ~320 ms grace before stopping an idle timer
constexpr float kScaleEpsilon = 1e-4f;

}  // namespace

class TouchpadPinch::Handler final : public IDirectManipulationViewportEventHandler {
 public:
  explicit Handler(TouchpadPinch* owner) : owner_(owner) {}

  void Detach() { owner_ = nullptr; }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
    if (out == nullptr) return E_POINTER;
    if (IsEqualIID(riid, IID_IUnknown) ||
        IsEqualIID(riid, kIidDirectManipulationViewportEventHandler)) {
      *out = static_cast<IDirectManipulationViewportEventHandler*>(this);
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override {
    return ref_count_.fetch_add(1, std::memory_order_relaxed) + 1;
  }

  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (n == 0) delete this;
    return n;
  }

  HRESULT STDMETHODCALLTYPE OnViewportStatusChanged(
      IDirectManipulationViewport* /*viewport*/,
      DIRECTMANIPULATION_STATUS current,
      DIRECTMANIPULATION_STATUS previous) override {
    if (owner_ == nullptr) return S_OK;
    if (current == DIRECTMANIPULATION_RUNNING) {
      owner_->running_ = true;
      owner_->idle_timer_ticks_ = 0;
      owner_->StartTimer();
      return S_OK;
    }
    owner_->running_ = false;
    if (previous == DIRECTMANIPULATION_RUNNING) {
      owner_->StopTimer();
      if (owner_->pinching_) {
        owner_->pinching_ = false;
        owner_->last_scale_ = 1.0f;
        owner_->Emit(Phase::kEnd, 1.0f);
      }
    }
    if (current == DIRECTMANIPULATION_READY) {
      owner_->StopTimer();
      owner_->ResetViewportTransform();
    }
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE OnViewportUpdated(
      IDirectManipulationViewport* /*viewport*/) override {
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE OnContentUpdated(
      IDirectManipulationViewport* /*viewport*/,
      IDirectManipulationContent* content) override {
    if (owner_ == nullptr || content == nullptr || !owner_->running_) return S_OK;
    float matrix[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    if (FAILED(content->GetContentTransform(matrix, 6))) return S_OK;
    const float scale = matrix[0];
    if (!std::isfinite(scale) || scale <= 0.0f) return S_OK;

    if (!owner_->pinching_) {
      // Wait for an actual scale change before starting a pinch so 2-finger
      // scrolling that briefly activates the viewport does not emit a no-op
      // pinch gesture.
      if (std::fabs(scale - 1.0f) < kScaleEpsilon) return S_OK;
      owner_->QueryCursorClient(&owner_->anchor_x_, &owner_->anchor_y_);
      owner_->pinching_ = true;
      owner_->last_scale_ = 1.0f;
      owner_->Emit(Phase::kBegin, 1.0f);
    }

    const float factor = scale / owner_->last_scale_;
    if (std::isfinite(factor) && factor > 0.0f && std::fabs(factor - 1.0f) >= kScaleEpsilon) {
      owner_->last_scale_ = scale;
      owner_->Emit(Phase::kUpdate, factor);
    }
    return S_OK;
  }

 private:
  ~Handler() = default;

  std::atomic<ULONG> ref_count_{1};
  TouchpadPinch* owner_ = nullptr;
};

TouchpadPinch::TouchpadPinch(HWND hwnd, Callback callback)
    : hwnd_(hwnd), callback_(std::move(callback)) {}

std::unique_ptr<TouchpadPinch> TouchpadPinch::Attach(HWND hwnd, Callback callback) {
  if (hwnd == nullptr || !callback) return nullptr;
  std::unique_ptr<TouchpadPinch> pinch(new TouchpadPinch(hwnd, std::move(callback)));

  if (FAILED(CoCreateInstance(kClsidDirectManipulationManager, nullptr, CLSCTX_INPROC_SERVER,
                              kIidDirectManipulationManager,
                              reinterpret_cast<void**>(&pinch->manager_))) ||
      pinch->manager_ == nullptr) {
    return nullptr;
  }
  if (FAILED(pinch->manager_->GetUpdateManager(
          kIidDirectManipulationUpdateManager,
          reinterpret_cast<void**>(&pinch->update_manager_))) ||
      pinch->update_manager_ == nullptr) {
    return nullptr;
  }
  if (FAILED(pinch->manager_->CreateViewport(
          nullptr, hwnd, kIidDirectManipulationViewport,
          reinterpret_cast<void**>(&pinch->viewport_))) ||
      pinch->viewport_ == nullptr) {
    return nullptr;
  }

  // Enable scaling only: 2-finger scrolling continues through WM_MOUSEWHEEL /
  // WM_MOUSEHWHEEL as before.
  const DIRECTMANIPULATION_CONFIGURATION config = static_cast<DIRECTMANIPULATION_CONFIGURATION>(
      DIRECTMANIPULATION_CONFIGURATION_INTERACTION | DIRECTMANIPULATION_CONFIGURATION_SCALING);
  if (FAILED(pinch->viewport_->ActivateConfiguration(config))) return nullptr;
  if (FAILED(pinch->viewport_->SetViewportOptions(
          DIRECTMANIPULATION_VIEWPORT_OPTIONS_MANUALUPDATE))) {
    return nullptr;
  }

  pinch->handler_ = new Handler(pinch.get());
  if (FAILED(pinch->viewport_->AddEventHandler(hwnd, pinch->handler_, &pinch->handler_cookie_))) {
    return nullptr;
  }

  RECT rc = {};
  if (GetClientRect(hwnd, &rc) && rc.right > rc.left && rc.bottom > rc.top) {
    pinch->viewport_->SetViewportRect(&rc);
  }
  if (FAILED(pinch->viewport_->Enable())) return nullptr;
  if (FAILED(pinch->manager_->Activate(hwnd))) return nullptr;
  pinch->activated_ = true;
  return pinch;
}

TouchpadPinch::~TouchpadPinch() {
  StopTimer();
  if (handler_ != nullptr) handler_->Detach();
  if (viewport_ != nullptr) {
    if (handler_cookie_ != 0) {
      viewport_->RemoveEventHandler(handler_cookie_);
      handler_cookie_ = 0;
    }
    viewport_->Abandon();
    viewport_->Release();
    viewport_ = nullptr;
  }
  if (handler_ != nullptr) {
    handler_->Release();
    handler_ = nullptr;
  }
  if (update_manager_ != nullptr) {
    update_manager_->Release();
    update_manager_ = nullptr;
  }
  if (manager_ != nullptr) {
    if (activated_ && hwnd_ != nullptr) {
      manager_->Deactivate(hwnd_);
      activated_ = false;
    }
    manager_->Release();
    manager_ = nullptr;
  }
}

bool TouchpadPinch::OnPointerHitTest(WPARAM wparam) {
  if (viewport_ == nullptr) return false;
  const UINT32 pointer_id = GET_POINTERID_WPARAM(wparam);
  POINTER_INPUT_TYPE type = PT_POINTER;
  // Only Precision Touchpad contacts belong to DirectManipulation; touchscreen
  // (PT_TOUCH) and stylus (PT_PEN) continue through WM_POINTER*.
  if (!GetPointerType(pointer_id, &type) || type != PT_TOUCHPAD) return false;
  if (FAILED(viewport_->SetContact(pointer_id))) return false;
  idle_timer_ticks_ = 0;
  StartTimer();
  return true;
}

void TouchpadPinch::OnTimer() {
  if (update_manager_ != nullptr) {
    update_manager_->Update(nullptr);
  }
  if (!timer_active_ || viewport_ == nullptr) return;
  DIRECTMANIPULATION_STATUS status = DIRECTMANIPULATION_READY;
  if (SUCCEEDED(viewport_->GetStatus(&status)) && status == DIRECTMANIPULATION_RUNNING) {
    idle_timer_ticks_ = 0;
    return;
  }
  // A 2-finger scroll triggers DM_POINTERHITTEST/SetContact but never enters
  // RUNNING on a scaling-only viewport. Stop the timer once the grace window
  // expires so the window thread does not wake at 60 Hz while idle.
  if (++idle_timer_ticks_ >= kMaxIdleTimerTicks) {
    StopTimer();
  }
}

void TouchpadPinch::OnResize(int width, int height) {
  if (viewport_ == nullptr || width < 1 || height < 1) return;
  RECT rc = {0, 0, width, height};
  viewport_->SetViewportRect(&rc);
}

void TouchpadPinch::Cancel(bool emit_end) {
  running_ = false;
  StopTimer();
  if (pinching_) {
    pinching_ = false;
    last_scale_ = 1.0f;
    if (emit_end) Emit(Phase::kEnd, 1.0f);
  }
  if (viewport_ != nullptr) {
    viewport_->Stop();
    ResetViewportTransform();
  }
}

void TouchpadPinch::Emit(Phase phase, float scale_factor) {
  if (callback_) {
    callback_(phase, anchor_x_, anchor_y_, scale_factor);
  }
}

void TouchpadPinch::StartTimer() {
  if (timer_active_ || hwnd_ == nullptr) return;
  if (SetTimer(hwnd_, kTimerId, kPinchUpdateIntervalMs, nullptr) != 0) {
    timer_active_ = true;
  }
}

void TouchpadPinch::StopTimer() {
  if (!timer_active_ || hwnd_ == nullptr) return;
  KillTimer(hwnd_, kTimerId);
  timer_active_ = false;
}

void TouchpadPinch::ResetViewportTransform() {
  if (viewport_ == nullptr) return;
  IDirectManipulationContent* content = nullptr;
  if (FAILED(viewport_->GetPrimaryContent(kIidDirectManipulationContent,
                                          reinterpret_cast<void**>(&content))) ||
      content == nullptr) {
    return;
  }
  const float identity[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
  content->SyncContentTransform(identity, 6);
  content->Release();
}

void TouchpadPinch::QueryCursorClient(float* out_x, float* out_y) const {
  POINT pt = {0, 0};
  if (hwnd_ != nullptr && GetCursorPos(&pt) && ScreenToClient(hwnd_, &pt)) {
    *out_x = static_cast<float>(pt.x);
    *out_y = static_cast<float>(pt.y);
    return;
  }
  RECT rc = {};
  if (hwnd_ != nullptr && GetClientRect(hwnd_, &rc)) {
    *out_x = static_cast<float>(rc.right - rc.left) * 0.5f;
    *out_y = static_cast<float>(rc.bottom - rc.top) * 0.5f;
    return;
  }
  *out_x = 0.0f;
  *out_y = 0.0f;
}

}  // namespace gesher

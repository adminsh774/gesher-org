// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Shared Win32 window helpers for GPU window surfaces (window_surface_helper.h).

#include "window_surface_helper.h"

#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace gesher::bionic {
namespace {

// --- paint takeover ------------------------------------------------------------------------------

// While a GPU window surface is on a Gesher window, the window does not paint
// its CPU back buffer (WM_PAINT would draw over the swap chain's frames): the
// HWND is subclassed, from this thread (allowed within the process), and
// restored when the last such surface goes.
struct Takeover {
  WNDPROC previous = nullptr;
  int surfaces = 0;
};
std::mutex g_paint_mutex;
std::unordered_map<HWND, Takeover>& Takeovers() {
  static auto* map = new std::unordered_map<HWND, Takeover>();
  return *map;
}

LRESULT CALLBACK PaintTakeoverProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  WNDPROC previous = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_paint_mutex);
    auto it = Takeovers().find(hwnd);
    if (it != Takeovers().end()) previous = it->second.previous;
  }
  switch (msg) {
    case WM_PAINT:
      ValidateRect(hwnd, nullptr);  // the swap chain presents
      return 0;
    case WM_ERASEBKGND:
      return 1;
    default:
      break;
  }
  return previous != nullptr ? CallWindowProcW(previous, hwnd, msg, wparam, lparam)
                             : DefWindowProcW(hwnd, msg, wparam, lparam);
}

// --- child helper windows ------------------------------------------------------------------------

constexpr wchar_t kHelperClass[] = L"GesherChildSurfaceHelper";

struct Helper {
  std::mutex mutex;
  std::condition_variable cv;
  bool done = false;
  HWND hwnd = nullptr;
  int width = 1;
  int height = 1;
};

struct HelperWindow {
  std::thread* thread = nullptr;
  int width = 1;
  int height = 1;
};

std::mutex g_helper_mutex;
std::unordered_map<HWND, HelperWindow>& Helpers() {
  static auto* map = new std::unordered_map<HWND, HelperWindow>();
  return *map;
}

void WindowSize(ANativeWindow* window, int* w, int* h) {
  *w = ANativeWindow_getWidth(window);
  *h = ANativeWindow_getHeight(window);
  if (*w < 1) *w = 1;
  if (*h < 1) *h = 1;
}

LRESULT CALLBACK HelperProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  switch (msg) {
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
    case WM_PAINT:
      ValidateRect(hwnd, nullptr);  // never shown; the swap chain owns it
      return 0;
    case WM_ERASEBKGND:
      return 1;
    case WM_GETMINMAXINFO: {
      // Never shown: the helper takes the swap chain's size even when that is
      // larger than the desktop (or smaller than a framed window's minimum).
      auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
      info->ptMinTrackSize = {1, 1};
      info->ptMaxTrackSize = {kMaxChildHelperExtent, kMaxChildHelperExtent};
      info->ptMaxSize = {kMaxChildHelperExtent, kMaxChildHelperExtent};
      return 0;
    }
    default:
      return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
}

// The helper's thread: creates the window and pumps its messages (DXGI and
// cross-thread SetWindowPos send it messages) until it is destroyed.
void HelperThread(Helper* h) {
  static const bool registered = [] {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = HelperProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kHelperClass;
    return RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
  }();
  HWND hwnd = nullptr;
  if (registered) {
    // A popup has no frame: its client area is its size. Placed off the
    // desktop in case anything ever shows it; never shown here.
    hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kHelperClass,
                           L"Gesher child surface", WS_POPUP, -32000, -32000, h->width, h->height,
                           nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  }
  {
    std::lock_guard<std::mutex> lock(h->mutex);
    h->hwnd = hwnd;
    h->done = true;
    // Under the lock: the creator deletes `h` once it sees `done`.
    h->cv.notify_all();
  }
  if (hwnd == nullptr) return;
  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
}

void DestroyHelperWindow(HWND hwnd, std::thread* thread) {
  if (hwnd != nullptr) PostMessageW(hwnd, WM_CLOSE, 0, 0);  // DefWindowProc destroys it
  if (thread != nullptr) {
    if (thread->joinable()) thread->join();
    delete thread;
  }
}

}  // namespace

void TakeOverPainting(HWND hwnd) {
  std::lock_guard<std::mutex> lock(g_paint_mutex);
  Takeover& t = Takeovers()[hwnd];
  if (t.surfaces++ == 0) {
    t.previous = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&PaintTakeoverProc)));
  }
}

void GiveBackPainting(HWND hwnd) {
  std::lock_guard<std::mutex> lock(g_paint_mutex);
  auto it = Takeovers().find(hwnd);
  if (it == Takeovers().end() || --it->second.surfaces > 0) return;
  if (IsWindow(hwnd) && GetWindowLongPtrW(hwnd, GWLP_WNDPROC) ==
                            reinterpret_cast<LONG_PTR>(&PaintTakeoverProc)) {
    SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(it->second.previous));
    InvalidateRect(hwnd, nullptr, FALSE);  // the back buffer shows again
  }
  Takeovers().erase(it);
}

HWND CreateChildHelperWindow(ANativeWindow* window) {
  if (window == nullptr) return nullptr;
  auto* h = new Helper();
  WindowSize(window, &h->width, &h->height);
  const int width = h->width;
  const int height = h->height;
  auto* thread = new std::thread(HelperThread, h);
  HWND hwnd;
  {
    std::unique_lock<std::mutex> lock(h->mutex);
    h->cv.wait(lock, [h] { return h->done; });
    hwnd = h->hwnd;
  }
  if (hwnd == nullptr) {
    thread->join();
    delete thread;
    delete h;
    return nullptr;
  }
  delete h;  // the thread no longer touches it once the window exists
  std::lock_guard<std::mutex> lock(g_helper_mutex);
  Helpers()[hwnd] = HelperWindow{thread, width, height};
  return hwnd;
}

void DestroyChildHelperWindow(HWND helper) {
  if (helper == nullptr) return;
  std::thread* thread = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_helper_mutex);
    auto it = Helpers().find(helper);
    if (it == Helpers().end()) return;
    thread = it->second.thread;
    Helpers().erase(it);
  }
  DestroyHelperWindow(helper, thread);
}

bool SyncChildHelperWindowSize(HWND helper, ANativeWindow* window) {
  if (helper == nullptr || window == nullptr) return false;
  int ww = 1;
  int wh = 1;
  WindowSize(window, &ww, &wh);
  return SetChildHelperWindowSize(helper, ww, wh);
}

bool SetChildHelperWindowSize(HWND helper, int width, int height) {
  if (helper == nullptr) return false;
  const int ww = width < 1 ? 1 : width;
  const int wh = height < 1 ? 1 : height;
  {
    std::lock_guard<std::mutex> lock(g_helper_mutex);
    auto it = Helpers().find(helper);
    if (it == Helpers().end()) return false;
    if (ww == it->second.width && wh == it->second.height) return false;
    it->second.width = ww;
    it->second.height = wh;
  }
  SetWindowPos(helper, nullptr, 0, 0, ww, wh,
               SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
  return true;
}

}  // namespace gesher::bionic

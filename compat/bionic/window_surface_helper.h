// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// gesher: shared Win32 window helpers for GPU window surfaces (EGL/ANGLE and
// Vulkan WSI):
//  - TakeOverPainting / GiveBackPainting: suppress a Gesher window's CPU back
//    buffer WM_PAINT/WM_ERASEBKGND while a GPU swap chain presents to its HWND;
//  - CreateChildHelperWindow / DestroyChildHelperWindow /
//    SyncChildHelperWindowSize: hidden Win32 helper window + message pump
//    thread for ANativeWindows without an HWND (SurfaceView, SurfaceTexture,
//    ImageReader).
#pragma once

#include <android/native_window.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN 1
#endif
#include <windows.h>

namespace gesher::bionic {

// Subclasses `hwnd` on the first active surface so WM_PAINT and WM_ERASEBKGND
// do not draw the CPU back buffer over the swap chain's frames. Ref-counted
// per HWND.
void TakeOverPainting(HWND hwnd);

// Decrements the active-surface count for `hwnd` and restores its previous
// WNDPROC (plus InvalidateRect) when the last surface is destroyed.
void GiveBackPainting(HWND hwnd);

// Creates a hidden popup helper window sized to `window` on its own message
// pump thread; returns null if `window` is null or window creation fails.
HWND CreateChildHelperWindow(ANativeWindow* window);

// Closes `helper` and joins its message pump thread. No-op if `helper` is null
// or unknown.
void DestroyChildHelperWindow(HWND helper);

// Resizes `helper` to match `window`'s current dimensions (clamped to >= 1).
// Returns true if the size changed and SetWindowPos was called.
bool SyncChildHelperWindowSize(HWND helper, ANativeWindow* window);

}  // namespace gesher::bionic

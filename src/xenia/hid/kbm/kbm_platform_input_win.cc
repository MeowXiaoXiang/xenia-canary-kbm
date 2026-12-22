/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia authors. All rights reserved.                         *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/hid/kbm/kbm_platform_input.h"

#include <utility>

#include "xenia/base/logging.h"
#include "xenia/base/platform_win.h"
#include "xenia/ui/window_win.h"

namespace xe::hid::kbm {

KbmPlatformInput::KbmPlatformInput(ui::Window& window, Callbacks callbacks)
    : window_(window),
      callbacks_(std::move(callbacks)),
      window_listener_(*this),
      last_center_time_(std::chrono::steady_clock::now()) {}

KbmPlatformInput::~KbmPlatformInput() {
  // KbmInputDriver performs its explicit shutdown while its callback targets
  // still exist. Do not invoke callbacks again during member destruction.
  callbacks_ = {};
  DetachWindowListener();
  capture_requested_ = false;
  ReleaseCapture();
  UnregisterRawMouse();
}

void KbmPlatformInput::AttachWindowListener() {
  if (!window_listener_attached_) {
    window_.AddListener(&window_listener_);
    window_listener_attached_ = true;
  }
}

void KbmPlatformInput::DetachWindowListener() {
  if (window_listener_attached_) {
    window_.RemoveListener(&window_listener_);
    window_listener_attached_ = false;
  }
}

bool KbmPlatformInput::RegisterRawMouse(bool exclusive_capture,
                                        bool reset_gameplay) {
  const DWORD registration_flags =
      exclusive_capture ? RIDEV_NOLEGACY | RIDEV_CAPTUREMOUSE : 0;
  if (raw_mouse_registered_ &&
      raw_mouse_registration_flags_ == registration_flags) {
    return true;
  }

  auto* win32_window = static_cast<ui::Win32Window*>(&window_);
  RAWINPUTDEVICE raw_mouse_device = {};
  raw_mouse_device.usUsagePage = 0x01;
  raw_mouse_device.usUsage = 0x02;
  raw_mouse_device.dwFlags = registration_flags;
  raw_mouse_device.hwndTarget = win32_window->hwnd();
  if (!raw_mouse_device.hwndTarget ||
      !RegisterRawInputDevices(&raw_mouse_device, 1,
                               sizeof(raw_mouse_device))) {
    XELOGE("kbm: failed to register Raw Input mouse, error {}.",
           GetLastError());
    return false;
  }

  const bool was_registered = raw_mouse_registered_.exchange(true);
  raw_mouse_registration_flags_ = registration_flags;
  if (!was_registered && reset_gameplay) {
    ResetRawMouseMotion();
  }
  XELOGI("kbm: Raw Input mouse registered for right thumbstick ({}).",
         exclusive_capture ? "exclusive capture" : "foreground");
  return true;
}

bool KbmPlatformInput::UnregisterRawMouse(bool preserve_gameplay) {
  if (!preserve_gameplay) {
    capture_requested_ = false;
    if (capture_active_ || preview_capture_active_) {
      ReleaseCapture();
    }
  }
  if (!raw_mouse_registered_) {
    return true;
  }

  RAWINPUTDEVICE raw_mouse_device = {};
  raw_mouse_device.usUsagePage = 0x01;
  raw_mouse_device.usUsage = 0x02;
  raw_mouse_device.dwFlags = RIDEV_REMOVE;
  raw_mouse_device.hwndTarget = nullptr;
  if (!RegisterRawInputDevices(&raw_mouse_device, 1,
                               sizeof(raw_mouse_device))) {
    XELOGW("kbm: failed to unregister Raw Input mouse, error {}.",
           GetLastError());
    return false;
  }
  raw_mouse_registered_ = false;
  raw_mouse_registration_flags_ = 0;
  if (!preserve_gameplay) {
    ResetRawMouseMotion();
  }
  XELOGI("kbm: Raw Input mouse unregistered.");
  return true;
}

bool KbmPlatformInput::BeginPreviewCapture() {
  if (preview_capture_active_) {
    return true;
  }
  if (!input_suspended_ || capture_active_ || !window_.HasFocus()) {
    return false;
  }
  preview_capture_failed_ = false;
  preview_restore_registration_ = raw_mouse_registered_;
  if (!RegisterRawMouse(true, false)) {
    preview_capture_failed_ = true;
    return false;
  }
  previous_cursor_visibility_ = window_.GetCursorVisibility();
  window_.CaptureMouse();
  window_.SetCursorVisibility(ui::Window::CursorVisibility::kHidden);
  if (GetCapture() != static_cast<ui::Win32Window*>(&window_)->hwnd() ||
      !UpdateClipRectangle()) {
    if (!ClipCursor(nullptr)) {
      XELOGW("kbm: failed to release cursor clipping, error {}.",
             GetLastError());
    }
    window_.SetCursorVisibility(previous_cursor_visibility_);
    window_.ReleaseMouse();
    RestorePreviewRegistration();
    preview_capture_failed_ = true;
    XELOGE("kbm: could not activate preview capture.");
    return false;
  }
  preview_capture_active_ = true;
  last_center_time_ = std::chrono::steady_clock::now();
  return true;
}

void KbmPlatformInput::EndPreviewCapture() {
  if (!preview_capture_active_.exchange(false)) {
    return;
  }
  if (!ClipCursor(nullptr)) {
    XELOGW("kbm: failed to release cursor clipping, error {}.", GetLastError());
  }
  window_.SetCursorVisibility(previous_cursor_visibility_);
  window_.ReleaseMouse();
  if (!RestorePreviewRegistration()) {
    preview_capture_failed_ = true;
  }
}

bool KbmPlatformInput::RestorePreviewRegistration() {
  return preview_restore_registration_ ? RestoreForegroundRegistration(false)
                                       : UnregisterRawMouse(true);
}

bool KbmPlatformInput::RestoreForegroundRegistration(bool reset_gameplay) {
  if (RegisterRawMouse(false, reset_gameplay)) {
    return true;
  }
  // If normal registration cannot be restored, at least stop suppressing
  // legacy mouse input. A later capture request can register again.
  UnregisterRawMouse(true);
  XELOGE("kbm: could not restore foreground Raw Input.");
  return false;
}

void KbmPlatformInput::SetInputSuspended(bool suspended) {
  if (!suspended) {
    EndPreviewCapture();
  }
  input_suspended_ = suspended;
  if (suspended) {
    ReleaseCapture();
  } else {
    ApplyCapture();
  }
}

void KbmPlatformInput::ApplyCapture() {
  if (!capture_requested_ || capture_active_ || preview_capture_active_ ||
      input_suspended_ || !window_.HasFocus()) {
    return;
  }

  auto* win32_window = static_cast<ui::Win32Window*>(&window_);
  if (!win32_window->hwnd()) {
    return;
  }

  // Suppress legacy mouse messages and prevent mouse buttons from activating
  // another window while captured. This is restored on release so host UI
  // controls continue to receive normal mouse messages.
  if (!RegisterRawMouse(true)) {
    XELOGW(
        "kbm: exclusive Raw Input registration failed; mouse capture was "
        "not activated.");
    return;
  }

  previous_cursor_visibility_ = window_.GetCursorVisibility();
  ResetRawMouseMotion();
  window_.CaptureMouse();
  window_.SetCursorVisibility(ui::Window::CursorVisibility::kHidden);
  if (GetCapture() != static_cast<ui::Win32Window*>(&window_)->hwnd() ||
      !UpdateClipRectangle()) {
    if (!ClipCursor(nullptr)) {
      XELOGW("kbm: failed to release cursor clipping, error {}.",
             GetLastError());
    }
    window_.SetCursorVisibility(previous_cursor_visibility_);
    window_.ReleaseMouse();
    RestoreForegroundRegistration(true);
    XELOGW("kbm: Raw Input mouse capture was not activated.");
    return;
  }

  last_center_time_ = std::chrono::steady_clock::now();
  capture_active_ = true;
  XELOGI("kbm: Raw Input mouse captured.");
  NotifyCaptureState(true);
}

void KbmPlatformInput::ReleaseCapture() {
  if (preview_capture_active_) {
    EndPreviewCapture();
    return;
  }
  const bool was_active = capture_active_.exchange(false);
  // Invalidate pending motion after marking gameplay capture inactive.
  ResetRawMouseMotion();
  if (!was_active) {
    if (raw_mouse_registered_ && raw_mouse_registration_flags_) {
      RestoreForegroundRegistration(true);
    }
    return;
  }

  if (!ClipCursor(nullptr)) {
    XELOGW("kbm: failed to release cursor clipping, error {}.", GetLastError());
  }
  window_.SetCursorVisibility(previous_cursor_visibility_);
  window_.ReleaseMouse();
  RestoreForegroundRegistration(true);
  if (callbacks_.reset_mouse_buttons) {
    callbacks_.reset_mouse_buttons();
  }
  XELOGI("kbm: Raw Input mouse released.");
  NotifyCaptureState(false);
}

void KbmPlatformInput::RefreshCapture() {
  if (preview_capture_active_) {
    const auto hwnd = static_cast<ui::Win32Window*>(&window_)->hwnd();
    if (!input_suspended_ || !window_.HasFocus() || GetCapture() != hwnd ||
        !RegisterRawMouse(true, false) || !UpdateClipRectangle()) {
      EndPreviewCapture();
      preview_capture_failed_ = true;
      XELOGE("kbm: preview capture interrupted; cursor released.");
    }
    return;
  }
  if (!capture_active_) {
    ApplyCapture();
    return;
  }
  const auto hwnd = static_cast<ui::Win32Window*>(&window_)->hwnd();
  if (!capture_requested_ || input_suspended_ || !window_.HasFocus() ||
      GetCapture() != hwnd || !RegisterRawMouse(true) ||
      !UpdateClipRectangle()) {
    ReleaseCapture();
    XELOGW("kbm: Raw Input capture interrupted; cursor released.");
  }
}

void KbmPlatformInput::RefreshCaptureIfDue(
    std::chrono::steady_clock::time_point now) {
  if ((capture_active_ || preview_capture_active_) &&
      now - last_center_time_ >= std::chrono::milliseconds(50)) {
    RefreshCapture();
    last_center_time_ = now;
  }
}

void KbmPlatformInput::WindowListener::OnClosing(ui::UIEvent&) {
  platform_.SetCaptureRequested(false);
  platform_.ReleaseCapture();
}

void KbmPlatformInput::WindowListener::OnResize(ui::UISetupEvent&) {
  platform_.RefreshCapture();
}

void KbmPlatformInput::WindowListener::OnGotFocus(ui::UISetupEvent&) {
  platform_.ApplyCapture();
}

void KbmPlatformInput::WindowListener::OnLostFocus(ui::UISetupEvent&) {
  platform_.ReleaseCapture();
  if (platform_.callbacks_.reset_input_state) {
    platform_.callbacks_.reset_input_state();
  }
}

void KbmPlatformInput::WindowListener::OnMouseCaptureLost(ui::UIEvent&) {
  if (platform_.preview_capture_active_) {
    platform_.EndPreviewCapture();
    platform_.preview_capture_failed_ = true;
  } else if (platform_.capture_active_) {
    platform_.ReleaseCapture();
  }
}

bool KbmPlatformInput::UpdateClipRectangle() {
  auto* win32_window = static_cast<ui::Win32Window*>(&window_);
  HWND hwnd = win32_window->hwnd();
  RECT client_rect;
  if (!hwnd || !GetClientRect(hwnd, &client_rect)) {
    XELOGW(
        "kbm: failed to get the window rectangle for mouse capture, error "
        "{}.",
        GetLastError());
    return false;
  }

  POINT corners[] = {{client_rect.left, client_rect.top},
                     {client_rect.right, client_rect.bottom}};
  SetLastError(ERROR_SUCCESS);
  if (!MapWindowPoints(hwnd, nullptr, corners, 2)) {
    const DWORD error = GetLastError();
    if (error) {
      XELOGW("kbm: failed to map the mouse capture rectangle, error {}.",
             error);
      return false;
    }
  }

  RECT clip_rect = {corners[0].x, corners[0].y, corners[1].x, corners[1].y};
  if (!ClipCursor(&clip_rect)) {
    XELOGW("kbm: failed to clip the mouse cursor, error {}.", GetLastError());
    return false;
  }
  if (!CenterCursor()) {
    return false;
  }
  // Focus restoration may hide the cursor before it reaches our client area.
  // Reapply the native cursor after centering; the Window setter caches state.
  if (window_.HasFocus() && GetForegroundWindow() == hwnd &&
      GetCapture() == hwnd &&
      window_.GetCursorVisibility() == ui::Window::CursorVisibility::kHidden) {
    SetCursor(nullptr);
  }
  return true;
}

bool KbmPlatformInput::CenterCursor() {
  auto* win32_window = static_cast<ui::Win32Window*>(&window_);
  HWND hwnd = win32_window->hwnd();
  RECT client_rect;
  if (!hwnd || !GetClientRect(hwnd, &client_rect)) {
    return false;
  }

  POINT center = {(client_rect.left + client_rect.right) / 2,
                  (client_rect.top + client_rect.bottom) / 2};
  if (!ClientToScreen(hwnd, &center) || !SetCursorPos(center.x, center.y)) {
    XELOGW("kbm: failed to center the captured mouse cursor, error {}.",
           GetLastError());
    return false;
  }
  return true;
}

void KbmPlatformInput::NotifyCaptureState(bool active) {
  if (callbacks_.capture_state_changed) {
    callbacks_.capture_state_changed(active);
  }
}

void KbmPlatformInput::ResetRawMouseMotion() {
  if (callbacks_.reset_raw_mouse_motion) {
    callbacks_.reset_raw_mouse_motion();
  }
}

}  // namespace xe::hid::kbm

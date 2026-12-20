/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_HID_KBM_KBM_INPUT_DRIVER_H_
#define XENIA_HID_KBM_KBM_INPUT_DRIVER_H_

#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "xenia/base/mutex.h"
#include "xenia/hid/kbm/kbm_config.h"
#include "xenia/hid/kbm/kbm_controller_state.h"
#include "xenia/hid/kbm/kbm_input_sampling.h"
#include "xenia/hid/kbm/kbm_input_state.h"
#include "xenia/hid/kbm/kbm_mouse_preview.h"
#include "xenia/hid/kbm/kbm_mouse_processor.h"
#include "xenia/hid/kbm/kbm_platform_input.h"
#include "xenia/hid/kbm/kbm_poll_history.h"
#include "xenia/hid/keyboard/keyboard_input_driver.h"
#include "xenia/ui/virtual_key.h"

namespace xe {
namespace hid {
namespace kbm {

class KbmInputDriver final : public keyboard::KeyboardInputDriver,
                             public keyboard::KeyboardInputExtension {
 public:
  enum class BindingCaptureStatus {
    kNone,
    kCaptured,
    kCleared,
    kCancelled,
    kConflict
  };

  struct BindingCaptureResult {
    BindingCaptureStatus status = BindingCaptureStatus::kNone;
    std::string value;
  };

  struct Diagnostics {
    bool raw_mouse_requested = false;
    bool raw_mouse_registered = false;
    bool capture_requested = false;
    bool capture_active = false;
    double raw_counts_per_second_x = 0.0;
    double raw_counts_per_second_y = 0.0;
    int16_t thumb_x = 0;
    int16_t thumb_y = 0;
  };

  using InputSamplingStatus = KbmInputSamplingStatus;

  using CaptureStateCallback =
      std::function<void(bool active, const std::string& toggle_binding)>;

  explicit KbmInputDriver(xe::ui::Window* window, size_t window_z_order);
  ~KbmInputDriver() override;

  X_STATUS Setup() override;
  X_RESULT GetStateForHostHotkeys(uint32_t user_index,
                                  X_INPUT_STATE* out_state) override;
  X_RESULT GetKeystroke(uint32_t user_index, uint32_t flags,
                        X_INPUT_KEYSTROKE* out_keystroke) override;

  void OnHostUIVisibilityChanged(bool visible) override {
    SetHostInputSuspended(visible);
  }

  KbmSettings GetSettings() const;
  void ApplySettings(const KbmSettings& settings);
  Diagnostics GetDiagnostics() const;
  void CopyRecentGamePollIntervals(std::vector<double>& intervals);
  struct EmaHudSample {
    std::chrono::steady_clock::time_point time;
    float raw_speed_cm_s;
    float smoothed_speed_cm_s;
    float alpha;
  };
  using EmaHudHistory = KbmRecentHistory<EmaHudSample, 4096>;
  void SetEmaHudSamplingEnabled(bool enabled);
  void CopyEmaHudSamples(EmaHudHistory::Clock::time_point now,
                         std::vector<EmaHudSample>& samples);
  void SetHostInputSuspended(bool suspended);
  // UI thread only. Keep native capture released until the launch completes.
  void BeginTitleTransition();
  void EndTitleTransition(bool launched);
  bool TryHandlePriorityKey(ui::KeyEvent& e, bool is_down, bool title_active);
  void HandlePriorityCharacter(ui::KeyEvent& e);
  void BeginBindingCapture(bool allow_mouse = true);
  BindingCaptureResult ConsumeBindingCaptureResult();
  void CancelBindingCapture();
  void SetCaptureStateCallback(CaptureStateCallback callback);
  void RefreshRawMouseCapture();
  bool StartInputSampling(std::string title_name = {}, uint32_t title_id = 0);
  // Stop hands off a snapshot; completion is reported by
  // GetInputSamplingStatus.
  bool StopInputSampling();
  void CancelInputSampling();
  void ShutdownInputSampling();
  bool StartMousePreview(const KbmSettings& draft = {});
  void StopMousePreview();
  void ResetMousePreview(const KbmSettings& draft);
  bool MousePreviewActive() const {
    return platform_input_.preview_capture_active();
  }
  bool MousePreviewFailed() const {
    return platform_input_.preview_capture_failed();
  }
  const KbmMousePreview& SampleMousePreview(const KbmSettings& draft);

  InputSamplingStatus GetInputSamplingStatus() const;

 protected:
  struct KeyBinding {
    KbmInputCode input_code = KbmInputCode::kNone;
    KbmControl output_control = KbmControl::kA;
    bool uppercase = false;
    bool lowercase = false;
    bool shift = false;
    bool ctrl = false;
    bool alt = false;
    bool super = false;
    bool pressed = false;
  };

  void ParseKeyBinding(std::vector<KeyBinding>& bindings,
                       KbmControl output_control,
                       const std::string_view description,
                       const std::string_view binding);
  void RebuildKeyBindings(const KbmSettings& settings);
  void UpdateControllerKeystrokes(
      KbmInputCode changed_code = KbmInputCode::kNone, bool is_down = false,
      bool repeated = false);

  void OnKey(ui::KeyEvent& e, bool is_down) override;
  void OnMouseDown(ui::MouseEvent& e) override;
  void OnRawMouseMove(ui::RawMouseMoveEvent& e) override;
  bool IsControllerForUserEnabled(uint32_t user_index) const override;
  // Requires the settings critical region.
  KbmControllerState GetBoundControllerState() const;
  void ApplyGamepadState(uint32_t user_index,
                         X_INPUT_STATE* out_state) override;
  bool UsesGenericKeyboardMode() const override { return false; }
  bool CompleteBindingCapture(BindingCaptureStatus status,
                              std::string value = {});
  void ToggleRawMouseCapture();
  void NotifyCaptureState(bool active);
  void ResetRawMouseMotion(std::optional<KbmMouseProcessing> processing = {});
  void ResetMouseInputState();
  void ResetInputState();
  KbmInputState GetInputStateSnapshot() const;
  void SetInputPressed(KbmInputCode code, bool pressed);
  void SetInputCapsLock(bool enabled);

  using InputSample = KbmInputSample;
  using RawInputSample = KbmRawInputSample;

  xe::global_critical_region global_critical_region_;
  mutable xe::global_critical_region settings_critical_region_;
  mutable xe::global_critical_region input_state_critical_region_;
  bool binding_capture_active_ = false;
  bool binding_capture_allow_mouse_ = true;
  BindingCaptureResult binding_capture_result_;
  std::vector<KeyBinding> key_bindings_;
  KbmInputState input_state_;
  enum class KeyRoute { kNone, kExclusive, kController };
  std::array<KeyRoute, KbmInputState::kCodeCount> key_routes_{};
  std::bitset<512> priority_character_scans_;
  bool suppress_alt_release_ = false;
  std::deque<X_INPUT_KEYSTROKE> controller_keystrokes_;
  KbmSettings settings_;
  KbmPollHistory poll_history_;
  std::optional<KbmPollHistory::Clock::time_point> last_game_poll_;
  KbmPlatformInput platform_input_;
  // Couples motion arrival, bucket consumption and reset. Never acquire the
  // settings lock while holding this lock.
  xe::global_critical_region raw_mouse_motion_critical_region_;
  KbmMouseProcessor raw_mouse_processor_;
  std::unique_ptr<EmaHudHistory> ema_hud_history_;
  KbmChord raw_mouse_capture_toggle_;
  CaptureStateCallback capture_state_callback_;
  std::atomic<bool> host_input_suspended_{false};
  std::atomic<bool> title_transition_{false};
  bool resume_title_capture_ = false;
  std::atomic<double> raw_mouse_counts_per_second_x_{0.0};
  std::atomic<double> raw_mouse_counts_per_second_y_{0.0};
  std::atomic<int16_t> raw_mouse_thumb_x_{0};
  std::atomic<int16_t> raw_mouse_thumb_y_{0};

  KbmMousePreview mouse_preview_;
  KbmInputSampling input_sampling_;
};

}  // namespace kbm
}  // namespace hid
}  // namespace xe

#endif  // XENIA_HID_KBM_KBM_INPUT_DRIVER_H_

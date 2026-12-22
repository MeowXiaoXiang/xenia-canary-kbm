/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/hid/kbm/kbm_input_driver.h"

#include <algorithm>
#include <bitset>
#include <cmath>

#include "xenia/base/logging.h"
#include "xenia/base/platform_win.h"
#include "xenia/hid/input_system.h"
#include "xenia/hid/kbm/kbm_input_adapter.h"
#include "xenia/hid/kbm/kbm_input_report_writer_win.h"
#include "xenia/ui/virtual_key.h"
#include "xenia/ui/window.h"
#include "xenia/ui/windowed_app_context.h"

namespace xe {
namespace hid {
namespace kbm {

bool static IsKbmForUserEnabled(const KbmSettings& settings,
                                uint32_t user_index) {
  return settings.enabled && settings.user_index == user_index;
}

KbmMouseSettings GetMouseSettings(const KbmSettings& settings) {
  return {settings.raw_mouse_dpi,
          settings.raw_mouse_full_stick_speed_cm_s,
          settings.raw_mouse_deadzone_compensation,
          settings.raw_mouse_minimum_response,
          settings.raw_mouse_invert_y,
          settings.mouse_processing,
          settings.raw_mouse_anti_deadzone_shape,
          settings.raw_mouse_minimum_response_x,
          settings.raw_mouse_minimum_response_y};
}

static bool ModifiersMatch(bool required_shift, bool required_ctrl,
                           bool required_alt, bool required_super, bool shift,
                           bool ctrl, bool alt, bool super) {
  return (!required_shift || shift) && (!required_ctrl || ctrl) &&
         (!required_alt || alt) && (!required_super || super);
}

static bool AreInputSettingsEqual(const KbmSettings& lhs,
                                  const KbmSettings& rhs) {
  if (lhs.enabled != rhs.enabled || lhs.user_index != rhs.user_index ||
      lhs.raw_mouse != rhs.raw_mouse ||
      lhs.mouse_processing != rhs.mouse_processing ||
      lhs.raw_mouse_dpi != rhs.raw_mouse_dpi ||
      lhs.raw_mouse_full_stick_speed_cm_s !=
          rhs.raw_mouse_full_stick_speed_cm_s ||
      lhs.raw_mouse_deadzone_compensation !=
          rhs.raw_mouse_deadzone_compensation ||
      lhs.raw_mouse_minimum_response != rhs.raw_mouse_minimum_response ||
      lhs.raw_mouse_anti_deadzone_shape != rhs.raw_mouse_anti_deadzone_shape ||
      lhs.raw_mouse_minimum_response_x != rhs.raw_mouse_minimum_response_x ||
      lhs.raw_mouse_minimum_response_y != rhs.raw_mouse_minimum_response_y ||
      lhs.raw_mouse_invert_y != rhs.raw_mouse_invert_y ||
      lhs.raw_mouse_capture_toggle_key != rhs.raw_mouse_capture_toggle_key ||
      lhs.raw_mouse_capture_on_start != rhs.raw_mouse_capture_on_start) {
    return false;
  }
#define XE_HID_KBM_BINDING(button, description, cvar_name, cvar_default_value) \
  if (lhs.cvar_name != rhs.cvar_name) {                                        \
    return false;                                                              \
  }
#include "xenia/hid/kbm/kbm_binding_table.inc"
#undef XE_HID_KBM_BINDING
  return true;
}

void KbmInputDriver::ParseKeyBinding(std::vector<KeyBinding>& bindings,
                                     KbmControl output_control,
                                     const std::string_view description,
                                     const std::string_view source_tokens) {
  for (const std::string_view source_token :
       utf8::split(source_tokens, " ", true)) {
    KeyBinding key_binding;
    key_binding.output_control = output_control;

    std::string_view token = source_token;

    if (utf8::starts_with(token, "_")) {
      key_binding.lowercase = true;
      token = token.substr(1);
    } else if (utf8::starts_with(token, "^")) {
      key_binding.uppercase = true;
      token = token.substr(1);
    }

    KbmChord chord;
    if (!ParseKbmChord(token, chord)) {
      XELOGW("kbm: failed to parse key \"{}\" for {}.", source_token,
             description);
      continue;
    }
    key_binding.input_code = chord.input;
    key_binding.shift = chord.shift;
    key_binding.ctrl = chord.ctrl;
    key_binding.alt = chord.alt;
    key_binding.super = chord.super;

    bindings.push_back(key_binding);
    XELOGI("kbm: \"{}\" binds {} to controller input {}.", source_token,
           FormatKbmInputCode(key_binding.input_code), description);
  }
}

void KbmInputDriver::RebuildKeyBindings(const KbmSettings& settings) {
  std::vector<KeyBinding> bindings;
#define XE_HID_KBM_BINDING(button, description, cvar_name, cvar_default_value) \
  ParseKeyBinding(bindings, KbmControl::k##button, description,                \
                  settings.cvar_name);
#include "kbm_binding_table.inc"
#undef XE_HID_KBM_BINDING
  key_bindings_ = std::move(bindings);
}

KbmInputDriver::KbmInputDriver(xe::ui::Window* window, size_t window_z_order)
    : KeyboardInputDriver(window, window_z_order, this),
      platform_input_(
          *window,
          {.reset_raw_mouse_motion = [this]() { ResetRawMouseMotion(); },
           .reset_mouse_buttons = [this]() { ResetMouseInputState(); },
           .reset_input_state = [this]() { ResetInputState(); },
           .capture_state_changed =
               [this](bool active) { NotifyCaptureState(active); }}),
      input_sampling_(WriteKbmInputSamplingReport) {
  settings_ = GetSettingsFromCvars();
  raw_mouse_processor_.Configure(settings_.mouse_processing,
                                 std::chrono::steady_clock::now());
  RebuildKeyBindings(settings_);
  ParseKbmChord(settings_.raw_mouse_capture_toggle_key,
                raw_mouse_capture_toggle_);
}

KbmInputDriver::~KbmInputDriver() {
  DetachInputListener();
  platform_input_.DetachWindowListener();
  StopMousePreview();
  platform_input_.SetCaptureRequested(false);
  platform_input_.ReleaseCapture();
  platform_input_.UnregisterRawMouse();
}

X_STATUS KbmInputDriver::Setup() {
  const X_STATUS result = KeyboardInputDriver::Setup();
  if (XFAILED(result)) {
    return result;
  }
  platform_input_.AttachWindowListener();
  KbmSettings settings = GetSettings();
  if (settings.raw_mouse && settings.enabled) {
    platform_input_.RegisterRawMouse();
  }
  if (settings.enabled && settings.raw_mouse &&
      settings.raw_mouse_capture_on_start) {
    platform_input_.SetCaptureRequested(true);
    window()->app_context().CallInUIThreadSynchronous(
        [this]() { platform_input_.ApplyCapture(); });
  }
  return X_STATUS_SUCCESS;
}

KbmSettings KbmInputDriver::GetSettings() const {
  auto lock = settings_critical_region_.Acquire();
  return settings_;
}

void KbmInputDriver::ApplySettings(const KbmSettings& source_settings) {
  KbmSettings settings = NormalizeSettings(source_settings);
  {
    auto lock = settings_critical_region_.Acquire();
    const bool settings_changed = !AreInputSettingsEqual(settings_, settings);
    if (settings_changed) {
      StopInputSampling();
    }
    settings_ = settings;
    if (settings_changed) {
      ResetRawMouseMotion(settings_.mouse_processing);
    }
    RebuildKeyBindings(settings_);
    if (!ParseKbmChord(settings_.raw_mouse_capture_toggle_key,
                       raw_mouse_capture_toggle_)) {
      raw_mouse_capture_toggle_ = {};
      if (!settings_.raw_mouse_capture_toggle_key.empty()) {
        XELOGW("kbm: failed to parse Raw Input capture toggle \"{}\".",
               settings_.raw_mouse_capture_toggle_key);
      }
    }
  }
  ApplySettingsToCvars(settings);

  StopMousePreview();
  const bool should_register = settings.raw_mouse && settings.enabled;
  if (should_register) {
    platform_input_.RegisterRawMouse(platform_input_.capture_active());
    platform_input_.ApplyCapture();
  } else {
    platform_input_.UnregisterRawMouse();
  }
}

KbmInputDriver::Diagnostics KbmInputDriver::GetDiagnostics() const {
  Diagnostics diagnostics;
  const KbmSettings settings = GetSettings();
  diagnostics.raw_mouse_requested = settings.enabled && settings.raw_mouse;
  diagnostics.raw_mouse_registered = platform_input_.raw_mouse_registered();
  diagnostics.capture_requested = platform_input_.capture_requested();
  diagnostics.capture_active = platform_input_.capture_active();
  diagnostics.raw_counts_per_second_x = raw_mouse_counts_per_second_x_;
  diagnostics.raw_counts_per_second_y = raw_mouse_counts_per_second_y_;
  diagnostics.thumb_x = raw_mouse_thumb_x_;
  diagnostics.thumb_y = raw_mouse_thumb_y_;
  return diagnostics;
}

void KbmInputDriver::CopyRecentGamePollIntervals(
    std::vector<double>& intervals) {
  intervals.clear();
  intervals.reserve(KbmPollHistory::kCapacity);
  auto settings_lock = settings_critical_region_.Acquire();
  poll_history_.CopyRecent(KbmPollHistory::Clock::now(), intervals);
}

void KbmInputDriver::SetEmaHudSamplingEnabled(bool enabled) {
  auto motion_lock = raw_mouse_motion_critical_region_.Acquire();
  if (!enabled) {
    ema_hud_history_.reset();
  } else if (!ema_hud_history_) {
    ema_hud_history_ = std::make_unique<EmaHudHistory>();
  }
}

void KbmInputDriver::CopyEmaHudSamples(EmaHudHistory::Clock::time_point now,
                                       std::vector<EmaHudSample>& samples) {
  samples.clear();
  samples.reserve(EmaHudHistory::kCapacity);
  auto motion_lock = raw_mouse_motion_critical_region_.Acquire();
  if (ema_hud_history_) {
    ema_hud_history_->CopyRecent(now, samples);
  }
}

bool KbmInputDriver::StartInputSampling(std::string title_name,
                                        uint32_t title_id) {
  // Starting from the settings dialog gives replay a clean estimator history.
  if (!host_input_suspended_ || title_transition_) {
    return false;
  }
  auto report = input_sampling_.Prepare();
  if (!report) {
    return false;
  }
  report->title_name = std::move(title_name);
  report->title_id = title_id;
  bool started;
  {
    auto settings_lock = settings_critical_region_.Acquire();
    auto motion_lock = raw_mouse_motion_critical_region_.Acquire();
    const auto now = std::chrono::steady_clock::now();
    raw_mouse_processor_.Reset(now);
    if (ema_hud_history_) {
      ema_hud_history_->Clear();
    }
    report->started = now;
    report->settings = {settings_.raw_mouse_dpi,
                        settings_.raw_mouse_full_stick_speed_cm_s,
                        settings_.raw_mouse_deadzone_compensation,
                        settings_.raw_mouse_minimum_response,
                        settings_.raw_mouse_invert_y,
                        settings_.mouse_processing,
                        settings_.raw_mouse_anti_deadzone_shape,
                        settings_.raw_mouse_minimum_response_x,
                        settings_.raw_mouse_minimum_response_y};
    if (!ConfigPath().empty()) {
      report->directory = ConfigPath().parent_path();
    }
    // Reset leaves an empty processor at the report start time.
    RawInputSample initial{};
    initial.time = now;
    initial.kind = 2;
    initial.sequence = raw_mouse_processor_.event_sequence();
    initial.reset_pending = true;
    initial.capture_active = platform_input_.capture_active();
    initial.suspended = host_input_suspended_;
    report->events.push_back(initial);
    started = input_sampling_.Start(report);
  }
  if (started) {
    XELOGI("kbm: started a 60 second input sampling session.");
  }
  return started;
}

bool KbmInputDriver::StopInputSampling() {
  // Keep the manual cutoff ordered with in-flight controller/raw samples.
  // The worker does not acquire this region and performs all report I/O.
  auto lock = global_critical_region_.Acquire();
  return input_sampling_.Finish();
}

void KbmInputDriver::CancelInputSampling() {
  if (input_sampling_.Cancel()) {
    XELOGI("kbm: cancelled the input sampling session.");
  }
}

KbmInputDriver::InputSamplingStatus KbmInputDriver::GetInputSamplingStatus()
    const {
  return input_sampling_.GetStatus();
}

void KbmInputDriver::ShutdownInputSampling() {
  StopMousePreview();
  input_sampling_.Shutdown();
  XELOGI("kbm: input sampling shut down.");
}

bool KbmInputDriver::StartMousePreview(const KbmSettings& draft) {
  CancelBindingCapture();
  if (!host_input_suspended_ || title_transition_ ||
      !platform_input_.BeginPreviewCapture()) {
    return false;
  }
  mouse_preview_.Start(std::chrono::steady_clock::now(),
                       draft.mouse_processing);
  return true;
}

void KbmInputDriver::StopMousePreview() {
  platform_input_.EndPreviewCapture();
  mouse_preview_.Stop();
}

void KbmInputDriver::ResetMousePreview(const KbmSettings& draft) {
  mouse_preview_.Reset(std::chrono::steady_clock::now(),
                       draft.mouse_processing);
}

const KbmMousePreview& KbmInputDriver::SampleMousePreview(
    const KbmSettings& draft) {
  if (MousePreviewActive()) {
    mouse_preview_.Sample(GetMouseSettings(draft),
                          std::chrono::steady_clock::now());
  } else {
    mouse_preview_.Stop();
  }
  return mouse_preview_;
}

void KbmInputDriver::SetHostInputSuspended(bool suspended) {
  if (!suspended) {
    StopMousePreview();
  }
  bool was_suspended;
  {
    auto lock = global_critical_region_.Acquire();
    was_suspended = host_input_suspended_.exchange(suspended);
    if (suspended || was_suspended) {
      // Host UI key events still reach the driver for binding capture. Clear
      // those keys before a controller poll can observe resumed input.
      ResetInputState();
    }
  }
  if (was_suspended != suspended) {
    XELOGI("kbm: host UI input suspended = {}.", suspended);
  }
  platform_input_.SetInputSuspended(suspended);
}

void KbmInputDriver::BeginTitleTransition() {
  auto lock = global_critical_region_.Acquire();
  if (!title_transition_.exchange(true)) {
    resume_title_capture_ = platform_input_.capture_requested();
  }
  StopInputSampling();
  CompleteBindingCapture(BindingCaptureStatus::kCancelled);
  StopMousePreview();
  platform_input_.SetCaptureRequested(false);
  platform_input_.ReleaseCapture();
  ResetInputState();
  poll_history_.Clear();
  last_game_poll_.reset();
  raw_mouse_counts_per_second_x_ = 0.0;
  raw_mouse_counts_per_second_y_ = 0.0;
  raw_mouse_thumb_x_ = 0;
  raw_mouse_thumb_y_ = 0;
}

void KbmInputDriver::EndTitleTransition(bool launched) {
  auto lock = global_critical_region_.Acquire();
  if (!title_transition_.exchange(false)) {
    return;
  }
  ResetInputState();
  ResetRawMouseMotion();
  platform_input_.SetCaptureRequested(launched && resume_title_capture_ &&
                                      settings_.enabled && settings_.raw_mouse);
  resume_title_capture_ = false;
  platform_input_.ApplyCapture();
}

void KbmInputDriver::SetCaptureStateCallback(CaptureStateCallback callback) {
  capture_state_callback_ = std::move(callback);
  if (capture_state_callback_ && platform_input_.capture_active()) {
    NotifyCaptureState(true);
  }
}

void KbmInputDriver::RefreshRawMouseCapture() {
  platform_input_.RefreshCapture();
}

void KbmInputDriver::BeginBindingCapture(bool allow_mouse) {
  StopMousePreview();
  auto lock = global_critical_region_.Acquire();
  if (title_transition_) {
    return;
  }
  binding_capture_active_ = true;
  binding_capture_allow_mouse_ = allow_mouse;
  binding_capture_result_ = {};
}

KbmInputDriver::BindingCaptureResult
KbmInputDriver::ConsumeBindingCaptureResult() {
  auto lock = global_critical_region_.Acquire();
  BindingCaptureResult result = std::move(binding_capture_result_);
  binding_capture_result_ = {};
  return result;
}

void KbmInputDriver::CancelBindingCapture() {
  auto lock = global_critical_region_.Acquire();
  binding_capture_active_ = false;
  binding_capture_result_ = {};
}

bool KbmInputDriver::CompleteBindingCapture(BindingCaptureStatus status,
                                            std::string value) {
  auto lock = global_critical_region_.Acquire();
  if (!binding_capture_active_) {
    return false;
  }
  if (status == BindingCaptureStatus::kCaptured) {
    KbmChord chord;
    if (!ParseKbmChord(value, chord) ||
        (!binding_capture_allow_mouse_ && IsMouseInputCode(chord.input))) {
      return false;
    }
    const bool default_capture =
        !binding_capture_allow_mouse_ && value == "Key.F8";
    if ((!default_capture && IsHostShortcut(chord)) ||
        IsSystemShortcut(chord)) {
      binding_capture_result_ = {BindingCaptureStatus::kConflict, {}};
      return false;
    }
  }
  binding_capture_active_ = false;
  binding_capture_result_.status = status;
  binding_capture_result_.value = std::move(value);
  return true;
}

bool KbmInputDriver::IsControllerForUserEnabled(uint32_t user_index) const {
  return IsKbmForUserEnabled(GetSettings(), user_index);
}

X_RESULT KbmInputDriver::GetKeystroke(uint32_t user_index, uint32_t,
                                      X_INPUT_KEYSTROKE* out_keystroke) {
  UpdateControllerKeystrokes();
  auto settings_lock = settings_critical_region_.Acquire();
  if (!IsKbmForUserEnabled(settings_, user_index)) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  auto lock = global_critical_region_.Acquire();
  if (host_input_suspended_ || !window()->HasFocus()) {
    controller_keystrokes_.clear();
  }
  if (controller_keystrokes_.empty()) {
    return X_ERROR_EMPTY;
  }
  *out_keystroke = controller_keystrokes_.front();
  controller_keystrokes_.pop_front();
  return X_ERROR_SUCCESS;
}

X_RESULT KbmInputDriver::GetStateForHostHotkeys(uint32_t user_index,
                                                X_INPUT_STATE* out_state) {
  auto settings_lock = settings_critical_region_.Acquire();
  if (!IsKbmForUserEnabled(settings_, user_index)) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  UpdateControllerKeystrokes();
  *out_state = {};
  out_state->gamepad.buttons = GetBoundControllerState().buttons;
  return X_ERROR_SUCCESS;
}

KbmControllerState KbmInputDriver::GetBoundControllerState() const {
  KbmControllerState controller_state;

  if (window()->HasFocus() && !host_input_suspended_ && !title_transition_) {
    const bool mouse_buttons_enabled =
        platform_input_.capture_active() && !host_input_suspended_;
    std::bitset<256> applied_outputs;
    for (const KeyBinding& b : key_bindings_) {
      if (IsMouseInputCode(b.input_code) && !mouse_buttons_enabled) {
        continue;
      }
      if (b.pressed &&
          !applied_outputs.test(static_cast<uint8_t>(b.output_control))) {
        applied_outputs.set(static_cast<uint8_t>(b.output_control));
        ApplyKbmControl(controller_state, b.output_control);
      }
    }
  }
  return controller_state;
}

void KbmInputDriver::ApplyGamepadState(uint32_t, X_INPUT_STATE* out_state) {
  UpdateControllerKeystrokes();
  auto settings_lock = settings_critical_region_.Acquire();
  if (title_transition_) {
    out_state->gamepad = {};
    return;
  }
  const KbmSettings& settings = settings_;
  KbmControllerState controller_state = GetBoundControllerState();

  InputSample input_sample;
  input_sample.time = std::chrono::steady_clock::now();
  if (last_game_poll_) {
    const auto interval = input_sample.time - *last_game_poll_;
    if (interval > std::chrono::milliseconds::zero() &&
        interval <= std::chrono::milliseconds(100)) {
      poll_history_.Record(
          input_sample.time,
          std::chrono::duration<double, std::milli>(interval).count());
    }
  }
  last_game_poll_ = input_sample.time;
  input_sample.capture_active = platform_input_.capture_active();
  input_sample.input_suspended = host_input_suspended_;
  if (settings.raw_mouse && platform_input_.raw_mouse_registered() &&
      !platform_input_.preview_capture_active()) {
    auto motion_lock = raw_mouse_motion_critical_region_.Acquire();
    const bool raw_mouse_input_active = window()->HasFocus() &&
                                        platform_input_.capture_active() &&
                                        !host_input_suspended_;
    const KbmMouseSample mouse_sample = raw_mouse_processor_.Consume(
        GetMouseSettings(settings), raw_mouse_input_active,
        std::chrono::steady_clock::now());
    if (ema_hud_history_ && mouse_sample.ema_alpha) {
      const auto scale = kCentimetersPerInch / settings.raw_mouse_dpi;
      const double raw_speed = std::hypot(double(mouse_sample.raw_delta_x),
                                          double(mouse_sample.raw_delta_y)) *
                               scale / mouse_sample.elapsed_seconds;
      const double smoothed_speed =
          std::hypot(mouse_sample.velocity_x, mouse_sample.velocity_y) * scale;
      ema_hud_history_->Record(
          mouse_sample.time,
          {mouse_sample.time, float(raw_speed), float(smoothed_speed),
           float(*mouse_sample.ema_alpha)});
    }
    input_sample.time = mouse_sample.time;
    input_sample.event_sequence = mouse_sample.event_sequence;
    input_sample.elapsed_seconds = mouse_sample.elapsed_seconds;
    input_sample.raw_delta_x = mouse_sample.raw_delta_x;
    input_sample.raw_delta_y = mouse_sample.raw_delta_y;
    input_sample.velocity_x = mouse_sample.velocity_x;
    input_sample.velocity_y = mouse_sample.velocity_y;
    input_sample.thumb_x = mouse_sample.thumb_x;
    input_sample.thumb_y = mouse_sample.thumb_y;
    input_sample.input_active = mouse_sample.input_active;
    input_sample.reset_sample = mouse_sample.reset_sample;
    input_sample.stale_sample = mouse_sample.stale_sample;
    if (raw_mouse_input_active) {
      // Keep the last active sample available while a host dialog suspends
      // guest input, so the settings page can be used for calibration.
      if (mouse_sample.elapsed_seconds > 0.0) {
        raw_mouse_counts_per_second_x_ =
            double(mouse_sample.raw_delta_x) / mouse_sample.elapsed_seconds;
        raw_mouse_counts_per_second_y_ =
            double(mouse_sample.raw_delta_y) / mouse_sample.elapsed_seconds;
      }
      raw_mouse_thumb_x_ = mouse_sample.thumb_x;
      raw_mouse_thumb_y_ = mouse_sample.thumb_y;
    }
    AddKbmThumb(controller_state.thumb_rx, mouse_sample.thumb_x);
    AddKbmThumb(controller_state.thumb_ry, mouse_sample.thumb_y);
  }
  input_sampling_.Record(input_sample);

  out_state->gamepad.buttons = controller_state.buttons;
  out_state->gamepad.left_trigger = controller_state.left_trigger;
  out_state->gamepad.right_trigger = controller_state.right_trigger;
  out_state->gamepad.thumb_lx = controller_state.thumb_lx;
  out_state->gamepad.thumb_ly = controller_state.thumb_ly;
  out_state->gamepad.thumb_rx = controller_state.thumb_rx;
  out_state->gamepad.thumb_ry = controller_state.thumb_ry;
}

bool KbmInputDriver::TryHandlePriorityKey(ui::KeyEvent& e, bool is_down,
                                          bool title_active) {
  const KbmInputCode code = ToKbmInputCode(e);
  auto& route = key_routes_[static_cast<size_t>(code)];
  const size_t scan = e.scan_code() + (e.extended() ? 256 : 0);
  const bool modifier = IsModifierInputCode(code);
  const bool alt_key = e.virtual_key() == ui::VirtualKey::kMenu;
  if (is_down && !e.prev_state()) {
    // A fresh press supersedes any ownership whose release wasn't delivered
    // while focus was elsewhere.
    route = KeyRoute::kNone;
    if (alt_key) {
      suppress_alt_release_ = false;
    }
  }
  auto consume = [&] {
    if (is_down && e.scan_code()) {
      priority_character_scans_.set(scan);
    }
    if (is_down && e.is_alt_pressed() && !alt_key) {
      suppress_alt_release_ = true;
    }
    e.set_handled(true);
    return true;
  };

  if (route != KeyRoute::kNone) {
    if (route == KeyRoute::kController ||
        (route == KeyRoute::kExclusive && modifier && !is_down)) {
      SetInputPressed(code, is_down);
      UpdateControllerKeystrokes(code, is_down, e.prev_state());
    }
    if (!is_down) {
      route = KeyRoute::kNone;
      if (alt_key) {
        suppress_alt_release_ = false;
      }
    }
    return consume();
  }
  if (!is_down && alt_key && suppress_alt_release_) {
    suppress_alt_release_ = false;
    SetInputPressed(code, false);
    UpdateControllerKeystrokes();
    return consume();
  }
  if (is_down && e.scan_code()) {
    priority_character_scans_.reset(scan);
  }
  if (title_transition_ || !window()->HasFocus()) {
    return false;
  }

  const auto modifiers = GetInputStateSnapshot().modifiers();
  KbmChord chord{code, e.is_shift_pressed() || modifiers.shift,
                 e.is_ctrl_pressed() || modifiers.ctrl,
                 e.is_alt_pressed() || modifiers.alt, modifiers.super};
  if (modifier) {
    // A modifier used as the primary key isn't an additional modifier.
    chord.shift &= code != KbmInputCode::kShift &&
                   code != KbmInputCode::kLeftShift &&
                   code != KbmInputCode::kRightShift;
    chord.ctrl &= code != KbmInputCode::kCtrl &&
                  code != KbmInputCode::kLeftCtrl &&
                  code != KbmInputCode::kRightCtrl;
    chord.alt &= code != KbmInputCode::kAlt && code != KbmInputCode::kLeftAlt &&
                 code != KbmInputCode::kRightAlt;
    chord.super &= code != KbmInputCode::kSuper &&
                   code != KbmInputCode::kLeftSuper &&
                   code != KbmInputCode::kRightSuper;
  }
  if (IsSystemShortcut(chord)) {
    return false;
  }

  if (platform_input_.preview_capture_active() && is_down &&
      (code == KbmInputCode::kEscape || code == KbmInputCode::kEnter ||
       code == KbmInputCode::kSpace)) {
    route = KeyRoute::kExclusive;
    StopMousePreview();
    return consume();
  }

  bool capturing;
  {
    auto lock = global_critical_region_.Acquire();
    capturing = binding_capture_active_;
  }
  if (capturing) {
    if (modifier) {
      SetInputPressed(code, is_down);
    }
    if (is_down) {
      // Modifier release can finish a single-modifier binding.
      if (!modifier && !e.prev_state()) {
        CompleteBindingCapture(code == KbmInputCode::kEscape
                                   ? BindingCaptureStatus::kCancelled
                                   : BindingCaptureStatus::kCaptured,
                               FormatKbmChord(chord));
      }
      if (!modifier) {
        route = KeyRoute::kExclusive;
      }
    } else if (modifier) {
      CompleteBindingCapture(BindingCaptureStatus::kCaptured,
                             FormatKbmChord(chord));
    }
    return consume();
  }

  if (!is_down || e.prev_state() || host_input_suspended_) {
    return false;
  }
  bool capture_match = false;
  bool controller_match = false;
  {
    auto lock = settings_critical_region_.Acquire();
    if (!settings_.enabled) {
      return false;
    }
    auto matches = [&](KbmInputCode input, bool shift, bool ctrl, bool alt,
                       bool super) {
      KbmInputState pressed;
      pressed.SetPressed(code, true);
      return pressed.IsPressed(input) && shift == chord.shift &&
             ctrl == chord.ctrl && alt == chord.alt && super == chord.super;
    };
    capture_match =
        settings_.raw_mouse &&
        matches(raw_mouse_capture_toggle_.input,
                raw_mouse_capture_toggle_.shift, raw_mouse_capture_toggle_.ctrl,
                raw_mouse_capture_toggle_.alt, raw_mouse_capture_toggle_.super);
    // Xenia owns its documented combinations. An explicitly different
    // chord may use a key that the host otherwise handles regardless of
    // modifiers.
    if (title_active && !IsHostShortcut(chord)) {
      const bool host_key =
          IsHostShortcutKey(code) ||
          (e.virtual_key() == ui::VirtualKey::kO && chord.ctrl) ||
          e.is_system_key();
      if (host_key) {
        for (const auto& binding : key_bindings_) {
          if (matches(binding.input_code, binding.shift, binding.ctrl,
                      binding.alt, binding.super)) {
            controller_match = true;
            break;
          }
        }
      }
    }
  }
  if (capture_match) {
    route = KeyRoute::kExclusive;
    SetInputPressed(code, false);
    UpdateControllerKeystrokes();
    ToggleRawMouseCapture();
    return consume();
  }
  if (controller_match) {
    route = KeyRoute::kController;
    SetInputPressed(code, true);
    SetInputCapsLock(e.is_capital_pressed());
    UpdateControllerKeystrokes(code, true, false);
    return consume();
  }
  return false;
}

void KbmInputDriver::HandlePriorityCharacter(ui::KeyEvent& e) {
  const size_t scan = e.scan_code() + (e.extended() ? 256 : 0);
  if (e.scan_code() && priority_character_scans_.test(scan)) {
    e.set_handled(true);
  }
}

void KbmInputDriver::OnKey(ui::KeyEvent& e, bool is_down) {
  if (TryHandlePriorityKey(e, is_down, false) || title_transition_) {
    return;
  }
  const KbmInputCode code = ToKbmInputCode(e);
  // Leave unclaimed system combinations to Windows, while tracking Alt.
  if ((e.is_system_key() && !IsModifierInputCode(code)) ||
      (e.is_ctrl_pressed() && code == KbmInputCode::kEscape)) {
    return;
  }
  if (is_down && e.prev_state() && !GetInputStateSnapshot().IsPressed(code)) {
    return;
  }
  SetInputPressed(code, is_down);
  SetInputCapsLock(e.is_capital_pressed());
  if (!host_input_suspended_) {
    UpdateControllerKeystrokes(code, is_down, e.prev_state());
  }
}

void KbmInputDriver::UpdateControllerKeystrokes(KbmInputCode changed_code,
                                                bool is_down, bool repeated) {
  auto settings_lock = settings_critical_region_.Acquire();
  auto lock = global_critical_region_.Acquire();
  // Keep the snapshot and binding update together across lifecycle resets.
  const KbmInputState input_state = GetInputStateSnapshot();
  const KbmModifiers modifiers = input_state.modifiers();
  const bool active =
      settings_.enabled && !host_input_suspended_ && window()->HasFocus();
  const bool capital = modifiers.caps_lock || modifiers.shift;
  std::bitset<256> before, after, repeats;
  for (const auto& binding : key_bindings_) {
    if (binding.pressed) {
      before.set(static_cast<uint8_t>(binding.output_control));
    }
  }
  for (KeyBinding& binding : key_bindings_) {
    const bool modifiers_match = ModifiersMatch(
        binding.shift, binding.ctrl, binding.alt, binding.super,
        modifiers.shift, modifiers.ctrl, modifiers.alt, modifiers.super);
    const bool key_down = input_state.IsPressed(binding.input_code);
    binding.pressed =
        active && key_down && modifiers_match &&
        (!IsMouseInputCode(binding.input_code) ||
         platform_input_.capture_active()) &&
        ((binding.lowercase == binding.uppercase) ||
         (binding.lowercase && !capital) || (binding.uppercase && capital));
    const auto output = static_cast<uint8_t>(binding.output_control);
    if (binding.pressed) {
      after.set(output);
    }
    if (binding.pressed && changed_code == binding.input_code && is_down &&
        repeated) {
      repeats.set(output);
    }
  }
  for (size_t output = 0; output < before.size(); ++output) {
    if (before[output] == after[output] &&
        !(after[output] && repeats[output])) {
      continue;
    }
    X_INPUT_KEYSTROKE stroke = {};
    stroke.virtual_key = uint16_t(0x5800 + output);
    stroke.user_index = uint8_t(settings_.user_index);
    stroke.flags = !after[output] ? X_INPUT_KEYSTROKE_KEYUP
                   : before[output]
                       ? X_INPUT_KEYSTROKE_KEYDOWN | X_INPUT_KEYSTROKE_REPEAT
                       : X_INPUT_KEYSTROKE_KEYDOWN;
    if (controller_keystrokes_.size() >= 256) {
      controller_keystrokes_.pop_front();
    }
    controller_keystrokes_.push_back(stroke);
  }
}

void KbmInputDriver::OnMouseDown(ui::MouseEvent& e) {
  if (title_transition_) {
    return;
  }
  KbmInputCode input_code = KbmInputCode::kNone;
  switch (e.button()) {
    case ui::MouseEvent::Button::kLeft:
      input_code = KbmInputCode::kMouseLeft;
      break;
    case ui::MouseEvent::Button::kRight:
      input_code = KbmInputCode::kMouseRight;
      break;
    case ui::MouseEvent::Button::kMiddle:
      input_code = KbmInputCode::kMouseMiddle;
      break;
    case ui::MouseEvent::Button::kX1:
      input_code = KbmInputCode::kMouseX1;
      break;
    case ui::MouseEvent::Button::kX2:
      input_code = KbmInputCode::kMouseX2;
      break;
    default:
      return;
  }

  KbmChord chord;
  chord.input = input_code;
  const KbmModifiers modifiers = GetInputStateSnapshot().modifiers();
  chord.shift = modifiers.shift;
  chord.ctrl = modifiers.ctrl;
  chord.alt = modifiers.alt;
  chord.super = modifiers.super;
  if (CompleteBindingCapture(BindingCaptureStatus::kCaptured,
                             FormatKbmChord(chord))) {
    e.set_handled(true);
  }
}

void KbmInputDriver::OnRawMouseMove(ui::RawMouseMoveEvent& e) {
  if (title_transition_) {
    return;
  }
  if (platform_input_.preview_capture_active()) {
    mouse_preview_.AddDelta(e.delta_x(), e.delta_y(),
                            std::chrono::steady_clock::now());
    platform_input_.RefreshCaptureIfDue(std::chrono::steady_clock::now());
    return;
  }
  if (platform_input_.capture_active() && !host_input_suspended_) {
    const KbmInputCode buttons[] = {
        KbmInputCode::kMouseLeft, KbmInputCode::kMouseRight,
        KbmInputCode::kMouseMiddle, KbmInputCode::kMouseX1,
        KbmInputCode::kMouseX2};
    for (size_t i = 0; i < 5; ++i) {
      for (size_t up = 0; up < 2; ++up) {
        if (e.button_transitions() & (1u << (i * 2 + up))) {
          SetInputPressed(buttons[i], up == 0);
          UpdateControllerKeystrokes(buttons[i], up == 0, false);
        }
      }
    }
  }
  KbmSettings settings = GetSettings();
  if (!settings.raw_mouse || !settings.enabled ||
      !platform_input_.raw_mouse_registered() ||
      !platform_input_.capture_active() || host_input_suspended_ ||
      !window()->HasFocus()) {
    return;
  }

  {
    auto motion_lock = raw_mouse_motion_critical_region_.Acquire();
    // Release/reset can occur after the earlier eligibility check.
    if (!platform_input_.capture_active() || host_input_suspended_) {
      return;
    }
    RawInputSample sample;
    sample.time = std::chrono::steady_clock::now();
    raw_mouse_processor_.AddDelta(e.delta_x(), e.delta_y(), sample.time);
    sample.sequence = raw_mouse_processor_.event_sequence();
    sample.delta_x = e.delta_x();
    sample.delta_y = e.delta_y();
    sample.capture_active = platform_input_.capture_active();
    sample.suspended = host_input_suspended_;
    input_sampling_.Record(sample);
  }

  platform_input_.RefreshCaptureIfDue(std::chrono::steady_clock::now());
}

void KbmInputDriver::ToggleRawMouseCapture() {
  const bool requested = !platform_input_.capture_requested();
  platform_input_.SetCaptureRequested(requested);
  if (requested) {
    platform_input_.ApplyCapture();
  } else {
    platform_input_.ReleaseCapture();
  }
}

void KbmInputDriver::ResetRawMouseMotion(
    std::optional<KbmMouseProcessing> processing) {
  auto motion_lock = raw_mouse_motion_critical_region_.Acquire();
  RawInputSample sample;
  sample.time = std::chrono::steady_clock::now();
  if (!processing ||
      !raw_mouse_processor_.Configure(*processing, sample.time)) {
    raw_mouse_processor_.Reset(sample.time);
  }
  if (ema_hud_history_) {
    ema_hud_history_->Clear();
  }
  sample.kind = 1;
  sample.sequence = raw_mouse_processor_.event_sequence();
  sample.reset_pending = true;
  sample.capture_active = platform_input_.capture_active();
  sample.suspended = host_input_suspended_;
  input_sampling_.Record(sample);
}

void KbmInputDriver::ResetMouseInputState() {
  {
    auto input_lock = input_state_critical_region_.Acquire();
    input_state_.ResetMouseButtons();
  }
  UpdateControllerKeystrokes();
}

void KbmInputDriver::ResetInputState() {
  {
    auto settings_lock = settings_critical_region_.Acquire();
    auto lock = global_critical_region_.Acquire();
    controller_keystrokes_.clear();
    for (auto& binding : key_bindings_) {
      binding.pressed = false;
    }
  }
  auto input_lock = input_state_critical_region_.Acquire();
  input_state_.Reset();
  // Neutralize gameplay input, but keep swallowing repeats and the release
  // of keys already owned by KBM. A new press replaces a stale route.
  for (auto& route : key_routes_) {
    if (route == KeyRoute::kController) {
      route = KeyRoute::kExclusive;
    }
  }
  priority_character_scans_.reset();
}

KbmInputState KbmInputDriver::GetInputStateSnapshot() const {
  auto lock = input_state_critical_region_.Acquire();
  return input_state_;
}

void KbmInputDriver::SetInputPressed(KbmInputCode code, bool pressed) {
  auto lock = input_state_critical_region_.Acquire();
  input_state_.SetPressed(code, pressed);
}

void KbmInputDriver::SetInputCapsLock(bool enabled) {
  auto lock = input_state_critical_region_.Acquire();
  input_state_.SetCapsLock(enabled);
}

void KbmInputDriver::NotifyCaptureState(bool active) {
  if (capture_state_callback_) {
    capture_state_callback_(active, GetSettings().raw_mouse_capture_toggle_key);
  }
}

}  // namespace kbm
}  // namespace hid
}  // namespace xe

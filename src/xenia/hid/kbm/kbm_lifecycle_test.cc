/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia authors. All rights reserved.                         *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/hid/kbm/kbm_input_driver.h"

#include <filesystem>
#include <fstream>
#include <future>
#include <thread>
#include <utility>

#include "third_party/catch/single_include/catch2/catch.hpp"
#include "xenia/config.h"
#include "xenia/hid/input_system.h"
#include "xenia/kernel/title_session.h"
#include "xenia/kernel/xam/ui_input_filter.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/imgui_drawer.h"
#include "xenia/ui/window.h"
#include "xenia/ui/windowed_app_context.h"

namespace xe::hid::kbm {
namespace {

// Exercise the real driver and window listeners without an HWND, Raw Input
// registration, cursor changes, or a desktop message loop. Native capture still
// requires the manual Windows checks documented in docs/kbm_input.md.
class TestAppContext final : public ui::WindowedAppContext {
  void NotifyUILoopOfPendingFunctions() override {}
  void PlatformQuitFromUIThread() override {}
};

class TestWindow final : public ui::Window {
 public:
  explicit TestWindow(TestAppContext& context)
      : Window(context, "KBM lifecycle test", 640, 480) {}
  ~TestWindow() override { EnterDestructor(); }

  void SetFocused(bool focused) {
    WindowDestructionReceiver receiver(this);
    OnFocusUpdate(focused, receiver);
  }

  void Key(ui::VirtualKey key, bool down, bool repeat = false) {
    ui::KeyEvent event(this, key, 1, repeat, false, false, false, false);
    WindowDestructionReceiver receiver(this);
    if (down) {
      OnKeyDown(event, receiver);
    } else {
      OnKeyUp(event, receiver);
    }
  }

  void MouseDown(ui::MouseEvent::Button button) {
    ui::MouseEvent event(this, button, 0, 0);
    WindowDestructionReceiver receiver(this);
    OnMouseDown(event, receiver);
  }

  void MouseWheel() {
    ui::MouseEvent event(this, ui::MouseEvent::Button::kNone, 0, 0, 0,
                         ui::MouseEvent::kScrollPerDetent);
    WindowDestructionReceiver receiver(this);
    OnMouseWheel(event, receiver);
  }

  bool Character() {
    ui::KeyEvent event(this, ui::VirtualKey::kA, 1, false, false, false, false,
                       false);
    event.set_unicode('a');
    WindowDestructionReceiver receiver(this);
    OnKeyChar(event, receiver);
    return event.is_handled();
  }

 private:
  bool OpenImpl() override { return true; }
  void RequestCloseImpl() override {}
  std::unique_ptr<ui::Surface> CreateSurfaceImpl(
      ui::Surface::TypeFlags) override {
    return nullptr;
  }
  void RequestPaintImpl() override {}
};

class DriverFixture {
 public:
  DriverFixture() : window(context), driver(&window, 0) {
    KbmSettings settings;
    settings.enabled = true;
    settings.raw_mouse = false;
    settings.user_index = 0;
    driver.ApplySettings(settings);
    REQUIRE(window.Open());
    window.SetFocused(true);
    REQUIRE(driver.Setup() == X_STATUS_SUCCESS);
  }
  ~DriverFixture() { ApplySettingsToCvars(original_settings); }

  X_INPUT_STATE State() {
    X_INPUT_STATE state = {};
    REQUIRE(driver.GetState(0, &state) == X_ERROR_SUCCESS);
    return state;
  }

  KbmSettings original_settings = GetSettingsFromCvars();
  TestAppContext context;
  TestWindow window;
  KbmInputDriver driver;
};

class TestDialog final : public ui::ImGuiDialog {
 public:
  explicit TestDialog(ui::ImGuiDrawer& drawer, int* destroyed = nullptr,
                      int* completed = nullptr)
      : ImGuiDialog(&drawer), destroyed_(destroyed), completed_(completed) {}
  ~TestDialog() override {
    if (destroyed_) {
      ++*destroyed_;
    }
  }
  void OnDraw(ImGuiIO&) override {}
  void OnClose() override {
    if (completed_) {
      ++*completed_;
    }
  }

 private:
  int* destroyed_;
  int* completed_;
};

class ScopedReportDirectory {
 public:
  ScopedReportDirectory()
      : path(std::filesystem::temp_directory_path() /
             ("xenia-kbm-title-test-" +
              std::to_string(std::chrono::steady_clock::now()
                                 .time_since_epoch()
                                 .count()))) {
    REQUIRE(std::filesystem::create_directory(path));
    SetupConfig(path, false);
  }
  ~ScopedReportDirectory() {
    SetupConfig(original_path.parent_path(), false);
    ApplySettingsToCvars(original_settings);
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
  std::filesystem::path original_path = ConfigPath();
  KbmSettings original_settings = GetSettingsFromCvars();
  std::filesystem::path path;
};

}  // namespace

TEST_CASE("KBM listeners are attached only after setup", "[kbm][lifecycle]") {
  TestAppContext context;
  TestWindow window(context);
  const auto original = GetSettingsFromCvars();
  KbmInputDriver driver(&window, 0);
  auto settings = driver.GetSettings();
  settings.enabled = true;
  settings.user_index = 0;
  settings.raw_mouse = false;
  settings.keybind_a = "Key.Space";
  driver.ApplySettings(settings);
  REQUIRE(window.Open());
  window.SetFocused(true);
  window.Key(ui::VirtualKey::kSpace, true);
  X_INPUT_STATE state{};
  REQUIRE(driver.GetState(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(state.gamepad.buttons == 0);
  window.SetFocused(false);
  window.SetFocused(true);
  REQUIRE(driver.Setup() == X_STATUS_SUCCESS);
  REQUIRE(driver.Setup() == X_STATUS_SUCCESS);
  window.Key(ui::VirtualKey::kSpace, true);
  REQUIRE(driver.GetState(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(state.gamepad.buttons & X_INPUT_GAMEPAD_A);
  window.SetFocused(false);
  REQUIRE(driver.GetState(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(state.gamepad.buttons == 0);
  ApplySettingsToCvars(original);
}

TEST_CASE("Clearing host dialogs removes every dialog and resumes input",
          "[kbm][lifecycle][dialog]") {
  DriverFixture fixture;
  InputSystem input(&fixture.window);
  auto driver = std::make_unique<KbmInputDriver>(&fixture.window, 1);
  driver->ApplySettings(fixture.driver.GetSettings());
  REQUIRE(driver->Setup() == X_STATUS_SUCCESS);
  auto* kbm = driver.get();
  input.AddDriver(std::move(driver));
  ui::ImGuiDrawer drawer(&fixture.window, 100);
  drawer.LoadInputSystem(&input);
  new TestDialog(drawer);
  auto* second = new TestDialog(drawer);
  new TestDialog(drawer);
  SECTION("all dialogs") { drawer.ClearDialogs(); }
  SECTION("keep the middle dialog") {
    drawer.ClearDialogs(second);
    REQUIRE(drawer.IsAnyDialogOpen());
    REQUIRE(fixture.window.Character());
    delete second;
  }
  REQUIRE_FALSE(drawer.IsAnyDialogOpen());
  REQUIRE_FALSE(fixture.window.Character());
  fixture.window.Key(ui::VirtualKey::kSpace, true);
  X_INPUT_STATE state{};
  REQUIRE(kbm->GetState(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(state.gamepad.buttons & X_INPUT_GAMEPAD_A);
}

TEST_CASE("Cancelling title dialogs releases waiters and preserves host UI",
          "[lifecycle][dialog][title]") {
  DriverFixture fixture;
  ui::ImGuiDrawer drawer(&fixture.window, 100);
  const auto session = std::make_shared<kernel::TitleSession>();
  const auto host_owner = std::make_shared<int>(0);
  auto* host = new TestDialog(drawer);
  host->SetOwner(host_owner);
  auto closed = session->MakeFence();
  int destroyed = 0, completed = 0;
  auto* guest = new TestDialog(drawer, &destroyed, &completed);
  guest->SetOwner(session);
  guest->Then(closed);
  auto waiter = std::async(std::launch::async, [closed]() { closed->Wait(); });
  drawer.CancelDialogs(session);
  const auto status = waiter.wait_for(std::chrono::seconds(2));
  session->Cancel();
  REQUIRE(status == std::future_status::ready);
  REQUIRE(destroyed == 1);
  REQUIRE(completed == 0);
  REQUIRE(drawer.IsAnyDialogOpen());
  drawer.ClearDialogs();
  REQUIRE_FALSE(drawer.IsAnyDialogOpen());
}

TEST_CASE("Cancelled modal popups do not block the next host dialog",
          "[lifecycle][dialog][title]") {
  DriverFixture fixture;
  ui::ImGuiDrawer drawer(&fixture.window, 100);
  auto& io = drawer.GetIO();
  io.IniFilename = nullptr;
  io.DisplaySize = ImVec2(640, 480);
  io.DeltaTime = 1.0f / 60.0f;
  const auto session = std::make_shared<kernel::TitleSession>();
  auto* guest = ui::ImGuiDialog::ShowMessageBox(&drawer, "Guest", "Old title");
  guest->SetOwner(session);
  ImGui::NewFrame();
  guest->Draw();
  ImGui::EndFrame();
  REQUIRE(ImGui::IsPopupOpen(
      nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel));
  session->Cancel();
  drawer.CancelDialogs(session);
  REQUIRE_FALSE(ImGui::IsPopupOpen(
      nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel));
  auto* host = ui::ImGuiDialog::ShowMessageBox(&drawer, "Host", "Ready");
  ImGui::NewFrame();
  host->Draw();
  ImGui::EndFrame();
  REQUIRE(drawer.IsAnyDialogOpen());
  REQUIRE(ImGui::IsPopupOpen(
      nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel));
  drawer.ClearDialogs();
}

TEST_CASE("Cancelled title work cannot publish into a new execution",
          "[lifecycle][title]") {
  const auto old_session = std::make_shared<kernel::TitleSession>();
  const auto closed = old_session->MakeFence();
  std::atomic<bool> worker_waiting = false;
  uint32_t guest_result = 0;
  auto worker = std::async(std::launch::async, [&]() {
    worker_waiting = true;
    closed->Wait();
    return old_session->Run([&]() { guest_result = 1; });
  });
  while (!worker_waiting) {
    std::this_thread::yield();
  }
  old_session->Cancel();
  const auto next_session = std::make_shared<kernel::TitleSession>();
  REQUIRE(worker.wait_for(std::chrono::seconds(2)) ==
          std::future_status::ready);
  REQUIRE_FALSE(worker.get());
  REQUIRE(guest_result == 0);
  REQUIRE_FALSE(old_session->Run([&]() { guest_result = 2; }));
  REQUIRE(next_session->Run([&]() { guest_result = 3; }));
  REQUIRE(guest_result == 3);
  REQUIRE(threading::Wait(old_session->cancelled_event(), false,
                          std::chrono::milliseconds(0)) ==
          threading::WaitResult::kSuccess);
  auto late_fence = old_session->MakeFence();
  late_fence->Wait();
}

TEST_CASE("Title cancellation serializes with guest completion",
          "[lifecycle][title]") {
  const auto session = std::make_shared<kernel::TitleSession>();
  std::promise<void> entered, finish;
  auto allowed_to_finish = finish.get_future();
  uint32_t guest_result = 0;
  auto work = std::async(std::launch::async, [&]() {
    return session->Run([&]() {
      entered.set_value();
      // Model an in-flight guest write while the teardown guard is held.
      allowed_to_finish.wait();
      guest_result = 42;
    });
  });
  entered.get_future().wait();
  auto cancel = std::async(std::launch::async, [&]() { session->Cancel(); });
  const auto before_release = cancel.wait_for(std::chrono::milliseconds(10));
  finish.set_value();
  work.wait();
  cancel.wait();
  REQUIRE(before_release == std::future_status::timeout);
  REQUIRE(work.get());
  REQUIRE(guest_result == 42);
  REQUIRE_FALSE(session->Run([&]() { guest_result = 43; }));
  REQUIRE(guest_result == 42);
}

TEST_CASE("Title changes clear held input and polling history",
          "[kbm][lifecycle][title]") {
  DriverFixture fixture;
  fixture.window.Key(ui::VirtualKey::kSpace, true);
  REQUIRE(fixture.State().gamepad.buttons & X_INPUT_GAMEPAD_A);
  std::this_thread::sleep_for(std::chrono::milliseconds(1));
  fixture.State();
  std::vector<double> intervals;
  fixture.driver.CopyRecentGamePollIntervals(intervals);
  REQUIRE_FALSE(intervals.empty());
  fixture.driver.BeginBindingCapture();
  fixture.driver.BeginTitleTransition();
  REQUIRE(fixture.driver.ConsumeBindingCaptureResult().status ==
          KbmInputDriver::BindingCaptureStatus::kCancelled);
  fixture.driver.CopyRecentGamePollIntervals(intervals);
  REQUIRE(intervals.empty());
  fixture.window.Key(ui::VirtualKey::kSpace, true);
  REQUIRE(fixture.State().gamepad.buttons == 0);
  fixture.driver.CopyRecentGamePollIntervals(intervals);
  REQUIRE(intervals.empty());
  fixture.driver.SetHostInputSuspended(true);
  REQUIRE_FALSE(fixture.driver.StartInputSampling());
  fixture.driver.EndTitleTransition(true);
  REQUIRE(fixture.State().gamepad.buttons == 0);
  fixture.window.Key(ui::VirtualKey::kSpace, false);
  fixture.window.Key(ui::VirtualKey::kSpace, true);
  REQUIRE(fixture.State().gamepad.buttons == 0);
  fixture.driver.SetHostInputSuspended(false);
  REQUIRE(fixture.State().gamepad.buttons == 0);
  fixture.window.Key(ui::VirtualKey::kSpace, false);
  fixture.window.Key(ui::VirtualKey::kSpace, true);
  REQUIRE(fixture.State().gamepad.buttons & X_INPUT_GAMEPAD_A);
}

TEST_CASE("Title changes do not create an unsolicited capture request",
          "[kbm][lifecycle][title]") {
  DriverFixture fixture;
  auto settings = fixture.driver.GetSettings();
  settings.raw_mouse = true;
  ApplySettingsToCvars(settings);
  // No native registration. Positive F8 restoration is checked in-game.
  KbmInputDriver driver(&fixture.window, 1);
  driver.ApplySettings(fixture.driver.GetSettings());
  REQUIRE(driver.Setup() == X_STATUS_SUCCESS);
  driver.BeginTitleTransition();
  REQUIRE_FALSE(driver.GetDiagnostics().capture_requested);
  driver.BeginTitleTransition();
  fixture.window.SetFocused(false);
  driver.EndTitleTransition(true);
  REQUIRE_FALSE(driver.GetDiagnostics().capture_requested);
  REQUIRE_FALSE(driver.GetDiagnostics().capture_active);
  fixture.window.SetFocused(true);
  driver.BeginTitleTransition();
  driver.EndTitleTransition(false);
  REQUIRE_FALSE(driver.GetDiagnostics().capture_requested);
  driver.EndTitleTransition(true);
  REQUIRE_FALSE(driver.GetDiagnostics().capture_requested);
}

TEST_CASE("Key repeats cannot rearm controls after an input reset",
          "[kbm][lifecycle][repeat]") {
  DriverFixture fixture;
  fixture.window.Key(ui::VirtualKey::kSpace, true);
  REQUIRE(fixture.State().gamepad.buttons & X_INPUT_GAMEPAD_A);
  SECTION("host UI reset") {
    fixture.driver.SetHostInputSuspended(true);
    fixture.driver.SetHostInputSuspended(false);
  }
  SECTION("focus reset") {
    fixture.window.SetFocused(false);
    fixture.window.SetFocused(true);
  }
  fixture.window.Key(ui::VirtualKey::kSpace, true, true);
  REQUIRE(fixture.State().gamepad.buttons == 0);
  fixture.window.Key(ui::VirtualKey::kSpace, false);
  fixture.window.Key(ui::VirtualKey::kSpace, true);
  REQUIRE(fixture.State().gamepad.buttons & X_INPUT_GAMEPAD_A);
  fixture.window.Key(ui::VirtualKey::kSpace, true, true);
  REQUIRE(fixture.State().gamepad.buttons & X_INPUT_GAMEPAD_A);
}

TEST_CASE("Title changes seal reports and allow another sampling session",
          "[kbm][lifecycle][title][sampling]") {
  ScopedReportDirectory directory;
  DriverFixture fixture;
  fixture.driver.SetHostInputSuspended(true);
  REQUIRE(fixture.driver.StartInputSampling("First title", 0x12345678));
  fixture.driver.SetHostInputSuspended(false);
  fixture.State();
  fixture.driver.BeginTitleTransition();
  REQUIRE_FALSE(fixture.driver.GetInputSamplingStatus().active);
  fixture.driver.EndTitleTransition(true);
  // A new title's polls must not enter the completed report.
  fixture.State();
  fixture.State();
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (fixture.driver.GetInputSamplingStatus().writing &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  const auto status = fixture.driver.GetInputSamplingStatus();
  REQUIRE_FALSE(status.writing);
  REQUIRE_FALSE(status.report_write_failed);
  REQUIRE(status.sample_count == 1);
  const auto report_path = std::filesystem::u8path(status.report_path);
  REQUIRE(report_path.parent_path() == directory.path);
  REQUIRE(report_path.filename().string().find("first-title-12345678") !=
          std::string::npos);
  REQUIRE(std::filesystem::exists(report_path));
  REQUIRE(
      std::filesystem::exists(report_path.parent_path() /
                              (report_path.stem().wstring() + L".events.csv")));
  fixture.driver.SetHostInputSuspended(true);
  REQUIRE(fixture.driver.StartInputSampling("Second title", 0x87654321));
  fixture.driver.CancelInputSampling();
}

TEST_CASE("KBM overlay remains passive after the last host dialog closes",
          "[kbm][lifecycle][overlay]") {
  DriverFixture fixture;
  InputSystem input_system(&fixture.window);
  auto driver = std::make_unique<KbmInputDriver>(&fixture.window, 1);
  driver->ApplySettings(fixture.driver.GetSettings());
  REQUIRE(driver->Setup() == X_STATUS_SUCCESS);
  auto* kbm = driver.get();
  input_system.AddDriver(std::move(driver));
  ui::ImGuiDrawer drawer(&fixture.window, 100);
  drawer.LoadInputSystem(&input_system);
  drawer.SetPassiveOverlay([] {});

  fixture.window.Key(ui::VirtualKey::kSpace, true);
  X_INPUT_STATE state = {};
  REQUIRE(kbm->GetState(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(state.gamepad.buttons & X_INPUT_GAMEPAD_A);
  REQUIRE_FALSE(fixture.window.Character());

  for (int i = 0; i < 2; ++i) {
    auto first = std::make_unique<TestDialog>(drawer);
    auto second = std::make_unique<TestDialog>(drawer);
    REQUIRE(kbm->GetState(0, &state) == X_ERROR_SUCCESS);
    REQUIRE(state.gamepad.buttons == 0);
    REQUIRE(fixture.window.Character());
    first.reset();
    REQUIRE(drawer.IsAnyDialogOpen());
    REQUIRE(fixture.window.Character());
    fixture.window.MouseDown(ui::MouseEvent::Button::kLeft);
    fixture.window.MouseWheel();
    REQUIRE(drawer.GetIO().MouseDown[0]);
    REQUIRE(drawer.GetIO().MouseWheel == 1.0f);
    second.reset();
    REQUIRE_FALSE(drawer.IsAnyDialogOpen());
    REQUIRE(drawer.HasPassiveOverlay());
    REQUIRE_FALSE(fixture.window.Character());
    REQUIRE_FALSE(drawer.GetIO().MouseDown[0]);
    REQUIRE(drawer.GetIO().MouseWheel == 0.0f);

    fixture.window.Key(ui::VirtualKey::kSpace, false);
    fixture.window.Key(ui::VirtualKey::kSpace, true);
    REQUIRE(kbm->GetState(0, &state) == X_ERROR_SUCCESS);
    REQUIRE(state.gamepad.buttons & X_INPUT_GAMEPAD_A);
  }

  drawer.SetPassiveOverlay(nullptr);
  REQUIRE_FALSE(drawer.HasPassiveOverlay());
  REQUIRE_FALSE(fixture.window.Character());
  drawer.SetPassiveOverlay([] {});
  REQUIRE(drawer.HasPassiveOverlay());
  REQUIRE_FALSE(fixture.window.Character());
}

TEST_CASE("Host hotkey queries read buttons without recording a poll",
          "[kbm][lifecycle]") {
  DriverFixture fixture;
  auto settings = fixture.driver.GetSettings();
  settings.keybind_a = "Key.G";
  fixture.driver.ApplySettings(settings);
  const auto baseline_packet = fixture.State().packet_number;
  fixture.driver.SetHostInputSuspended(true);
  REQUIRE(fixture.driver.StartInputSampling());
  fixture.driver.SetHostInputSuspended(false);
  fixture.window.Key(ui::VirtualKey::kG, true);

  X_INPUT_STATE host_state = {};
  REQUIRE(fixture.driver.GetStateForHostHotkeys(1, &host_state) ==
          X_ERROR_DEVICE_NOT_CONNECTED);
  REQUIRE(fixture.driver.GetStateForHostHotkeys(0, &host_state) ==
          X_ERROR_SUCCESS);
  REQUIRE(host_state.gamepad.buttons & X_INPUT_GAMEPAD_A);
  REQUIRE(fixture.driver.GetInputSamplingStatus().sample_count == 0);

  const auto guest_state = fixture.State();
  REQUIRE(guest_state.gamepad.buttons & X_INPUT_GAMEPAD_A);
  REQUIRE(guest_state.packet_number == baseline_packet + 1);
  REQUIRE(fixture.driver.GetInputSamplingStatus().sample_count == 1);
  fixture.driver.CancelInputSampling();
}

TEST_CASE("XAM closing-input filtering does not advance KBM polling",
          "[kbm][lifecycle][xam]") {
  DriverFixture fixture;
  InputSystem input_system(&fixture.window);
  auto driver = std::make_unique<KbmInputDriver>(&fixture.window, 1);
  driver->ApplySettings(fixture.driver.GetSettings());
  REQUIRE(driver->Setup() == X_STATUS_SUCCESS);
  auto* kbm = driver.get();
  input_system.AddDriver(std::move(driver));
  kbm->SetHostInputSuspended(true);
  REQUIRE(kbm->StartInputSampling());
  kbm->SetHostInputSuspended(false);
  fixture.window.Key(ui::VirtualKey::kSpace, true);

  kernel::xam::UIInputFilter filter;
  filter.OnUIClosed(&input_system);
  REQUIRE(kbm->GetInputSamplingStatus().sample_count == 0);
  X_INPUT_KEYSTROKE repeat = {};
  repeat.user_index = 0;
  repeat.flags = X_INPUT_KEYSTROKE_REPEAT;
  REQUIRE(filter.ShouldDropKeystroke(&input_system, repeat));
  REQUIRE(kbm->GetInputSamplingStatus().sample_count == 0);

  X_INPUT_STATE state = {};
  REQUIRE(kbm->GetStateForHostHotkeys(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(state.gamepad.buttons & X_INPUT_GAMEPAD_A);
  filter.FilterState(0, &state);
  REQUIRE_FALSE(state.gamepad.buttons & X_INPUT_GAMEPAD_A);

  fixture.window.Key(ui::VirtualKey::kSpace, false);
  REQUIRE_FALSE(filter.ShouldDropKeystroke(&input_system, repeat));
  fixture.window.Key(ui::VirtualKey::kSpace, true);
  REQUIRE(kbm->GetStateForHostHotkeys(0, &state) == X_ERROR_SUCCESS);
  filter.FilterState(0, &state);
  REQUIRE(state.gamepad.buttons & X_INPUT_GAMEPAD_A);
  REQUIRE(kbm->GetInputSamplingStatus().sample_count == 0);
  REQUIRE(kbm->GetState(0, &state) == X_ERROR_SUCCESS);
  REQUIRE(kbm->GetInputSamplingStatus().sample_count == 1);
  kbm->CancelInputSampling();
}

TEST_CASE("Capture hotkey binding ignores mouse buttons and keeps waiting",
          "[kbm][lifecycle]") {
  DriverFixture fixture;
  fixture.driver.SetHostInputSuspended(true);
  fixture.driver.BeginBindingCapture(false);
  fixture.window.MouseDown(ui::MouseEvent::Button::kLeft);
  REQUIRE(fixture.driver.ConsumeBindingCaptureResult().status ==
          KbmInputDriver::BindingCaptureStatus::kNone);
  fixture.window.Key(ui::VirtualKey::kF8, true);
  const auto result = fixture.driver.ConsumeBindingCaptureResult();
  REQUIRE(result.status == KbmInputDriver::BindingCaptureStatus::kCaptured);
  REQUIRE(result.value == "Key.F8");

  fixture.driver.BeginBindingCapture();
  fixture.window.MouseDown(ui::MouseEvent::Button::kLeft);
  REQUIRE(fixture.driver.ConsumeBindingCaptureResult().value == "Mouse.Left");
  REQUIRE(fixture.State().gamepad.buttons == 0);
}

TEST_CASE("KBM respects host shortcut ownership and allows explicit chords",
          "[kbm][lifecycle]") {
  DriverFixture fixture;
  using Key = ui::VirtualKey;
  auto settings = fixture.driver.GetSettings();
  settings.keybind_a = "Shift+Key.F6";
  fixture.driver.ApplySettings(settings);

  ui::KeyEvent bare(&fixture.window, Key::kF6, 1, false, false, false, false,
                    false);
  REQUIRE_FALSE(fixture.driver.TryHandlePriorityKey(bare, true, true));

  fixture.window.Key(Key::kShift, true);
  ui::KeyEvent chord(&fixture.window, Key::kF6, 1, false, true, false, false,
                     false);
  REQUIRE(fixture.driver.TryHandlePriorityKey(chord, true, true));
  REQUIRE(fixture.State().gamepad.buttons & X_INPUT_GAMEPAD_A);
  fixture.driver.SetHostInputSuspended(true);
  fixture.driver.SetHostInputSuspended(false);
  REQUIRE_FALSE(fixture.State().gamepad.buttons & X_INPUT_GAMEPAD_A);
  fixture.window.Key(Key::kShift, false);
  REQUIRE_FALSE(fixture.State().gamepad.buttons & X_INPUT_GAMEPAD_A);
  ui::KeyEvent repeat(&fixture.window, Key::kF6, 1, true, false, false, false,
                      false);
  REQUIRE(fixture.driver.TryHandlePriorityKey(repeat, true, true));
  REQUIRE(fixture.driver.TryHandlePriorityKey(repeat, false, true));
  REQUIRE_FALSE(fixture.State().gamepad.buttons & X_INPUT_GAMEPAD_A);
  REQUIRE_FALSE(fixture.driver.TryHandlePriorityKey(bare, true, true));
}

TEST_CASE("KBM binding capture owns shortcuts and generated characters",
          "[kbm][lifecycle]") {
  DriverFixture fixture;
  using Key = ui::VirtualKey;
  using Status = KbmInputDriver::BindingCaptureStatus;
  fixture.driver.SetHostInputSuspended(true);
  fixture.driver.BeginBindingCapture();
  ui::KeyEvent reserved(&fixture.window, Key::kF6, 1, false, false, false,
                        false, false);
  REQUIRE(fixture.driver.TryHandlePriorityKey(reserved, true, true));
  REQUIRE(fixture.driver.ConsumeBindingCaptureResult().status ==
          Status::kConflict);
  REQUIRE(fixture.driver.TryHandlePriorityKey(reserved, false, true));

  ui::KeyEvent system_close(&fixture.window, Key::kF4, 1, false, false, false,
                            true, false, 0x3E, false, true);
  REQUIRE_FALSE(fixture.driver.TryHandlePriorityKey(system_close, true, true));

  ui::KeyEvent letter(&fixture.window, Key::kG, 1, false, false, false, true,
                      false, 0x22, false, true);
  REQUIRE(fixture.driver.TryHandlePriorityKey(letter, true, true));
  auto result = fixture.driver.ConsumeBindingCaptureResult();
  REQUIRE(result.status == Status::kCaptured);
  REQUIRE(result.value == "Alt+Key.G");
  ui::KeyEvent character(&fixture.window, Key::kG, 1, false, false, false, true,
                         false, 0x22, false, true);
  character.set_unicode('g');
  fixture.driver.HandlePriorityCharacter(character);
  REQUIRE(character.is_handled());
  REQUIRE(fixture.driver.TryHandlePriorityKey(letter, false, true));
  fixture.driver.SetHostInputSuspended(false);
  REQUIRE(fixture.State().gamepad.buttons == 0);
}

TEST_CASE("Xenia global and per-title configs leave KBM settings alone",
          "[kbm][lifecycle]") {
  ScopedReportDirectory directory;
  const auto global = directory.path / "xenia-canary.config.toml";
  const auto per_title = directory.path / "config";
  REQUIRE(std::filesystem::create_directory(per_title));
  const auto title = per_title / "12345678.config.toml";
  for (const auto& path : {global, title}) {
    std::ofstream file(path);
    file << "[HID.KBM]\n"
            "kbm_enabled = false\n"
            "raw_mouse_dpi = 5000.0\n"
            "raw_mouse_capture_toggle_key = \"Key.F7\"\n";
    REQUIRE(file.good());
  }
  KbmSettings settings;
  settings.enabled = true;
  settings.raw_mouse_dpi = 3200;
  settings.raw_mouse_capture_toggle_key = "Key.F8";
  ApplySettingsToCvars(settings);
  config::SetupConfig(directory.path);
  REQUIRE(GetSettingsFromCvars().enabled);
  REQUIRE(GetSettingsFromCvars().raw_mouse_dpi == 3200);
  config::LoadGameConfig("12345678");
  const auto actual = GetSettingsFromCvars();
  REQUIRE(actual.enabled);
  REQUIRE(actual.raw_mouse_dpi == 3200);
  REQUIRE(actual.raw_mouse_capture_toggle_key == "Key.F8");
  config::SetupConfig({});
}

TEST_CASE("Unsupported keyboard keys do not clear a pending binding",
          "[kbm][lifecycle]") {
  DriverFixture fixture;
  fixture.driver.SetHostInputSuspended(true);
  fixture.driver.BeginBindingCapture();
  fixture.window.Key(ui::VirtualKey::kOem1, true);
  REQUIRE(fixture.driver.ConsumeBindingCaptureResult().status ==
          KbmInputDriver::BindingCaptureStatus::kNone);
  fixture.window.Key(ui::VirtualKey::kG, true);
  const auto result = fixture.driver.ConsumeBindingCaptureResult();
  REQUIRE(result.status == KbmInputDriver::BindingCaptureStatus::kCaptured);
  REQUIRE(result.value == "Key.G");
}

TEST_CASE("Named navigation and numpad keys reach their controller bindings",
          "[kbm][lifecycle]") {
  const std::pair<ui::VirtualKey, const char*> cases[] = {
      {ui::VirtualKey::kInsert, "Key.Insert"},
      {ui::VirtualKey::kDelete, "Key.Delete"},
      {ui::VirtualKey::kLWin, "Key.LeftSuper"},
      {ui::VirtualKey::kRWin, "Key.RightSuper"},
      {ui::VirtualKey::kApps, "Key.Menu"},
      {ui::VirtualKey::kNumLock, "Key.NumLock"},
      {ui::VirtualKey::kMultiply, "Key.NumpadMultiply"},
      {ui::VirtualKey::kAdd, "Key.NumpadAdd"},
      {ui::VirtualKey::kSubtract, "Key.NumpadSubtract"},
      {ui::VirtualKey::kDecimal, "Key.NumpadDecimal"},
      {ui::VirtualKey::kDivide, "Key.NumpadDivide"},
  };
  for (const auto& [key, token] : cases) {
    CAPTURE(token);
    DriverFixture fixture;
    auto settings = fixture.driver.GetSettings();
    settings.keybind_a = token;
    fixture.driver.ApplySettings(settings);
    fixture.window.Key(key, true);
    REQUIRE(fixture.State().gamepad.buttons & X_INPUT_GAMEPAD_A);
    fixture.window.Key(key, false);
    REQUIRE_FALSE(fixture.State().gamepad.buttons & X_INPUT_GAMEPAD_A);
  }
}

TEST_CASE("KBM focus loss clears held controls without a key-up event",
          "[kbm][lifecycle]") {
  DriverFixture fixture;
  fixture.window.Key(ui::VirtualKey::kW, true);
  fixture.window.Key(ui::VirtualKey::kSpace, true);
  REQUIRE(fixture.State().gamepad.thumb_ly > 0);
  REQUIRE(fixture.State().gamepad.buttons & X_INPUT_GAMEPAD_A);

  fixture.window.SetFocused(false);
  REQUIRE(fixture.State().gamepad.thumb_ly == 0);
  REQUIRE(fixture.State().gamepad.buttons == 0);
  fixture.window.SetFocused(true);
  REQUIRE(fixture.State().gamepad.thumb_ly == 0);
  REQUIRE(fixture.State().gamepad.buttons == 0);

  fixture.window.Key(ui::VirtualKey::kW, true);
  REQUIRE(fixture.State().gamepad.thumb_ly > 0);
  fixture.window.Key(ui::VirtualKey::kW, false);
  REQUIRE(fixture.State().gamepad.thumb_ly == 0);
}

TEST_CASE("KBM host suspension clears controls before resuming",
          "[kbm][lifecycle]") {
  DriverFixture fixture;
  fixture.window.Key(ui::VirtualKey::kW, true);
  REQUIRE(fixture.State().gamepad.thumb_ly > 0);
  fixture.driver.SetHostInputSuspended(true);
  REQUIRE(fixture.State().gamepad.thumb_ly == 0);
  fixture.driver.SetHostInputSuspended(true);
  fixture.driver.SetHostInputSuspended(false);
  REQUIRE(fixture.State().gamepad.thumb_ly == 0);
  fixture.window.Key(ui::VirtualKey::kW, true);
  REQUIRE(fixture.State().gamepad.thumb_ly > 0);
  fixture.driver.SetHostInputSuspended(false);
  REQUIRE(fixture.State().gamepad.thumb_ly > 0);
}

TEST_CASE("KBM focus reset clears modifiers used by chords",
          "[kbm][lifecycle]") {
  DriverFixture fixture;
  auto settings = fixture.driver.GetSettings();
  settings.keybind_a = "Ctrl+Key.K";
  fixture.driver.ApplySettings(settings);
  fixture.window.Key(ui::VirtualKey::kControl, true);
  fixture.window.Key(ui::VirtualKey::kK, true);
  REQUIRE(fixture.State().gamepad.buttons & X_INPUT_GAMEPAD_A);
  fixture.window.SetFocused(false);
  fixture.window.SetFocused(true);
  fixture.window.Key(ui::VirtualKey::kK, true);
  REQUIRE_FALSE(fixture.State().gamepad.buttons & X_INPUT_GAMEPAD_A);
}

TEST_CASE("KBM host UI keys do not become gameplay input on resume",
          "[kbm][lifecycle]") {
  DriverFixture fixture;
  fixture.driver.SetHostInputSuspended(true);
  fixture.window.Key(ui::VirtualKey::kSpace, true);
  fixture.window.Key(ui::VirtualKey::kW, true);
  REQUIRE(fixture.State().gamepad.buttons == 0);
  REQUIRE(fixture.State().gamepad.thumb_ly == 0);
  SECTION("resume while focused") {}
  SECTION("resume before regaining focus") { fixture.window.SetFocused(false); }
  fixture.driver.SetHostInputSuspended(false);
  fixture.window.SetFocused(true);
  REQUIRE(fixture.State().gamepad.buttons == 0);
  REQUIRE(fixture.State().gamepad.thumb_ly == 0);
  X_INPUT_KEYSTROKE stroke = {};
  REQUIRE(fixture.driver.GetKeystroke(0, 0, &stroke) == X_ERROR_EMPTY);
  fixture.window.Key(ui::VirtualKey::kSpace, false);
  fixture.window.Key(ui::VirtualKey::kSpace, true);
  REQUIRE(fixture.State().gamepad.buttons & X_INPUT_GAMEPAD_A);
}

TEST_CASE("KBM keystrokes report ordinary press and release transitions",
          "[kbm][lifecycle]") {
  DriverFixture fixture;
  X_INPUT_KEYSTROKE stroke = {};
  fixture.window.Key(ui::VirtualKey::kSpace, true);
  REQUIRE(fixture.driver.GetKeystroke(0, 0, &stroke) == X_ERROR_SUCCESS);
  REQUIRE(stroke.flags == X_INPUT_KEYSTROKE_KEYDOWN);
  const auto key = stroke.virtual_key;
  fixture.window.Key(ui::VirtualKey::kSpace, false);
  REQUIRE(fixture.driver.GetKeystroke(0, 0, &stroke) == X_ERROR_SUCCESS);
  REQUIRE(stroke.virtual_key == key);
  REQUIRE(stroke.flags == X_INPUT_KEYSTROKE_KEYUP);
  REQUIRE(fixture.driver.GetKeystroke(0, 0, &stroke) == X_ERROR_EMPTY);
}

TEST_CASE("KBM binding capture works while host input is suspended",
          "[kbm][lifecycle]") {
  DriverFixture fixture;
  fixture.driver.SetHostInputSuspended(true);
  fixture.driver.BeginBindingCapture();
  fixture.window.Key(ui::VirtualKey::kSpace, true);
  const auto captured = fixture.driver.ConsumeBindingCaptureResult();
  REQUIRE(captured.status == KbmInputDriver::BindingCaptureStatus::kCaptured);
  REQUIRE(captured.value == "Key.Space");
  REQUIRE(fixture.State().gamepad.buttons == 0);
  fixture.driver.BeginBindingCapture();
  fixture.window.Key(ui::VirtualKey::kEscape, true);
  REQUIRE(fixture.driver.ConsumeBindingCaptureResult().status ==
          KbmInputDriver::BindingCaptureStatus::kCancelled);
  fixture.driver.CancelBindingCapture();
  fixture.driver.SetHostInputSuspended(false);
  REQUIRE(fixture.State().gamepad.buttons == 0);
}

TEST_CASE("Cancelling binding capture discards an unconsumed result",
          "[kbm][lifecycle]") {
  DriverFixture fixture;
  fixture.driver.SetHostInputSuspended(true);
  fixture.driver.BeginBindingCapture();
  fixture.window.Key(ui::VirtualKey::kSpace, true);
  // A UI action can cancel after the native event queued a result, before
  // the dialog has accepted it into its draft.
  fixture.driver.CancelBindingCapture();
  auto result = fixture.driver.ConsumeBindingCaptureResult();
  REQUIRE(result.status == KbmInputDriver::BindingCaptureStatus::kNone);
  REQUIRE(result.value.empty());
  REQUIRE(fixture.State().gamepad.buttons == 0);
  fixture.window.Key(ui::VirtualKey::kSpace, false);
  fixture.driver.BeginBindingCapture();
  fixture.window.Key(ui::VirtualKey::kG, true);
  result = fixture.driver.ConsumeBindingCaptureResult();
  REQUIRE(result.status == KbmInputDriver::BindingCaptureStatus::kCaptured);
  REQUIRE(result.value == "Key.G");
  REQUIRE(fixture.driver.ConsumeBindingCaptureResult().status ==
          KbmInputDriver::BindingCaptureStatus::kNone);
  fixture.driver.SetHostInputSuspended(false);
  REQUIRE(fixture.State().gamepad.buttons == 0);
}

TEST_CASE("Draft bindings and failed publication leave driver output unchanged",
          "[kbm][lifecycle]") {
  DriverFixture fixture;
  auto draft = fixture.driver.GetSettings();
  draft.keybind_a = "Key.G";
  draft.raw_mouse_dpi = 1600;
  draft.mouse_processing = {KbmMouseMode::kFixedWindow, 6.5, 3.0};
  REQUIRE_FALSE(fixture.driver.StartMousePreview());
  REQUIRE_FALSE(CommitKbmSettings(
      draft, [](const auto&) { return false; },
      [&](const auto& value) { fixture.driver.ApplySettings(value); }));
  REQUIRE(fixture.driver.GetSettings().raw_mouse_dpi == 800);
  REQUIRE(fixture.driver.GetSettings().mouse_processing ==
          KbmMouseProcessing{});
  fixture.window.Key(ui::VirtualKey::kSpace, true);
  REQUIRE(fixture.State().gamepad.buttons & X_INPUT_GAMEPAD_A);
  fixture.window.Key(ui::VirtualKey::kSpace, false);
  bool persisted = false;
  REQUIRE(CommitKbmSettings(
      draft,
      [&](const auto&) {
        persisted = true;
        return true;
      },
      [&](const auto& value) {
        REQUIRE(persisted);
        fixture.driver.ApplySettings(value);
      }));
  REQUIRE(fixture.driver.GetSettings().mouse_processing ==
          draft.mouse_processing);
  fixture.window.Key(ui::VirtualKey::kSpace, true);
  REQUIRE_FALSE(fixture.State().gamepad.buttons & X_INPUT_GAMEPAD_A);
  fixture.window.Key(ui::VirtualKey::kG, true);
  REQUIRE(fixture.State().gamepad.buttons & X_INPUT_GAMEPAD_A);
}

}  // namespace xe::hid::kbm

/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_UI_CREATE_PROFILE_UI_H_
#define XENIA_KERNEL_XAM_UI_CREATE_PROFILE_UI_H_

#include "xenia/kernel/xam/xam_ui.h"

namespace xe {
namespace kernel {
namespace xam {
namespace ui {

struct CreateProfileLabels {
  const char* title = "Create Profile";
  const char* gamertag = "Gamertag";
  const char* gamertag_hint = "Enter a gamertag";
  const char* gamertag_rules =
      "Up to 15 letters, numbers and single spaces, starting with a letter.";
  const char* create = "Create";
  const char* cancel = "Cancel";
};

struct CreateProfileUIArgs {
  CreateProfileLabels labels;
  bool dialog_open = false;
  bool migration = false;
  char gamertag[16] = {};
  bool valid_gamertag = false;
};

class CreateProfileUI final : public XamDialog {
 public:
  CreateProfileUI(xe::ui::ImGuiDrawer* imgui_drawer, Emulator* emulator,
                  bool with_migration = false, CreateProfileLabels labels = {})
      : XamDialog(imgui_drawer), emulator_(emulator) {
    create_profile_args_.migration = with_migration;
    create_profile_args_.labels = labels;
  }

  ~CreateProfileUI() = default;

 private:
  void OnDraw(ImGuiIO& io) override;

  Emulator* emulator_;
  CreateProfileUIArgs create_profile_args_ = {};
};

void CreateProfileFromArgs(Emulator* emulator, CreateProfileUIArgs& args);

bool xeDrawCreateProfile(xe::ui::ImGuiDrawer* imgui_drawer, Emulator* emulator,
                         CreateProfileUIArgs& args);

}  // namespace ui
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif

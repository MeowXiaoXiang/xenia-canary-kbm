/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/ui/imgui_dialog.h"

#include <algorithm>

#include "third_party/imgui/imgui.h"
#include "third_party/imgui/imgui_internal.h"
#include "xenia/base/assert.h"
#include "xenia/ui/imgui_drawer.h"

namespace xe {
namespace ui {

std::atomic<uint64_t> ImGuiDialog::next_window_id_ = 0;

ImGuiDialog::ImGuiDialog(ImGuiDrawer* imgui_drawer)
    : imgui_drawer_(imgui_drawer) {
  imgui_drawer_->AddDialog(this);
  next_window_id_++;
}

ImGuiDialog::~ImGuiDialog() {
  if (!popup_ids_.empty()) {
    GetIO();
    const auto& popups = GImGui->OpenPopupStack;
    for (int index = 0; index < popups.Size; ++index) {
      if (std::find(popup_ids_.begin(), popup_ids_.end(),
                    popups[index].PopupId) != popup_ids_.end()) {
        // Closing this popup also removes its descendants, preserving popups
        // beneath it that belong to another host dialog.
        ImGui::ClosePopupToLevel(index, false);
        break;
      }
    }
  }
  imgui_drawer_->RemoveDialog(this);
  for (auto fence : waiting_fences_) {
    fence->Signal();
  }
}

void ImGuiDialog::Then(std::shared_ptr<xe::threading::Fence> fence) {
  waiting_fences_.push_back(std::move(fence));
}

void ImGuiDialog::Cancel() { delete this; }

void ImGuiDialog::Close() { has_close_pending_ = true; }

ImGuiIO& ImGuiDialog::GetIO() { return imgui_drawer()->GetIO(); }

void ImGuiDialog::Draw() {
  // Draw UI.
  if (!has_close_pending_) {
    auto& io = GetIO();
    const int popup_depth = GImGui->BeginPopupStack.Size;
    const ImGuiID previous_popup =
        popup_depth < GImGui->OpenPopupStack.Size
            ? GImGui->OpenPopupStack[popup_depth].PopupId
            : 0;
    OnDraw(io);
    if (popup_depth < GImGui->OpenPopupStack.Size) {
      const ImGuiID opened = GImGui->OpenPopupStack[popup_depth].PopupId;
      if (opened != previous_popup &&
          std::find(popup_ids_.begin(), popup_ids_.end(), opened) ==
              popup_ids_.end()) {
        popup_ids_.push_back(opened);
      }
    }
  }

  // Check to see if the UI closed itself and needs to be deleted.
  if (has_close_pending_) {
    OnClose();
    delete this;
  }
}

class MessageBoxDialog final : public ImGuiDialog {
 public:
  MessageBoxDialog(ImGuiDrawer* imgui_drawer, std::string title,
                   std::string body)
      : ImGuiDialog(imgui_drawer),
        title_(std::move(title)),
        body_(std::move(body)) {}

  void OnDraw(ImGuiIO& io) override {
    if (!has_opened_) {
      ImGui::OpenPopup(title_.c_str());
      has_opened_ = true;
    }
    if (ImGui::BeginPopupModal(title_.c_str(), nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
      char* text = const_cast<char*>(body_.c_str());
      ImGui::InputTextMultiline(
          "##body", text, body_.size() + 1, ImVec2(600, 0),
          ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_ReadOnly);
      if (ImGui::Button("OK")) {
        ImGui::CloseCurrentPopup();
        Close();
      }
      ImGui::EndPopup();
    } else {
      Close();
    }
  }

 private:
  bool has_opened_ = false;
  std::string title_;
  std::string body_;
};

ImGuiDialog* ImGuiDialog::ShowMessageBox(ImGuiDrawer* imgui_drawer,
                                         std::string title, std::string body) {
  return new MessageBoxDialog(imgui_drawer, std::move(title), std::move(body));
}

}  // namespace ui
}  // namespace xe

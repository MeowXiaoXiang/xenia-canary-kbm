/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia authors. All rights reserved.                         *
 * Released under the BSD license - see LICENSE for more details.             *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_TITLE_SESSION_H_
#define XENIA_KERNEL_TITLE_SESSION_H_

#include <algorithm>
#include <memory>
#include <vector>

#include "xenia/base/mutex.h"
#include "xenia/base/threading.h"

namespace xe::kernel {

// Shared by work belonging to one execution of a title, including repeated
// launches of the same title ID. Never wait for UI or a fence inside Run().
class TitleSession {
 public:
  template <typename F>
  bool Run(F&& callback) {
    auto lock = global_critical_region::AcquireDirect();
    if (!active_) {
      return false;
    }
    callback();
    return true;
  }

  bool active() const {
    auto lock = global_critical_region::AcquireDirect();
    return active_;
  }

  std::shared_ptr<threading::Fence> MakeFence() {
    auto lock = global_critical_region::AcquireDirect();
    auto fence = std::make_shared<threading::Fence>();
    if (active_) {
      std::erase_if(fences_, [](const auto& value) { return value.expired(); });
      fences_.push_back(fence);
    } else {
      fence->Signal();
    }
    return fence;
  }

  threading::Event* cancelled_event() const { return cancelled_.get(); }

  void Cancel() {
    auto lock = global_critical_region::AcquireDirect();
    active_ = false;
    cancelled_->Set();
    for (const auto& value : fences_) {
      if (auto fence = value.lock()) {
        fence->Signal();
      }
    }
    fences_.clear();
  }

 private:
  bool active_ = true;
  std::unique_ptr<threading::Event> cancelled_ =
      threading::Event::CreateManualResetEvent(false);
  std::vector<std::weak_ptr<threading::Fence>> fences_;
};

}  // namespace xe::kernel

#endif  // XENIA_KERNEL_TITLE_SESSION_H_

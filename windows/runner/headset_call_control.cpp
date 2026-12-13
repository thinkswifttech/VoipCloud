#include "headset_call_control.h"

#include <chrono>
#include <utility>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Devices.h>
#include <winrt/base.h>

namespace {
using winrt::Windows::Media::Devices::CallControl;

winrt::hstring ToHstring(const std::string& utf8) {
  return winrt::to_hstring(utf8.empty() ? std::string("VoipCloud") : utf8);
}
}  // namespace

HeadsetCallControl::HeadsetCallControl(
    std::function<void(HeadsetAction)> on_action)
    : on_action_(std::move(on_action)), worker_([this] { Run(); }) {}

HeadsetCallControl::~HeadsetCallControl() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stop_ = true;
  }
  wake_.notify_all();
  if (worker_.joinable()) worker_.join();
}

void HeadsetCallControl::Update(const HeadsetCallState& state) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    desired_ = state;
    changed_ = true;
  }
  wake_.notify_all();
}

void HeadsetCallControl::Run() {
  try {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
  } catch (...) {
    return;  // No headset support; calls work exactly as before.
  }
  CallControl control{nullptr};
  CallControl::AnswerRequested_revoker answer_revoker;
  CallControl::HangUpRequested_revoker hangup_revoker;
  uint64_t token = 0;
  HeadsetCallState applied;

  auto drop_device = [&] {
    answer_revoker = {};
    hangup_revoker = {};
    control = nullptr;
    token = 0;
    applied = HeadsetCallState();
  };

  std::unique_lock<std::mutex> lock(mutex_);
  while (!stop_) {
    // Wake on a call change, and every few seconds to notice a headset that was
    // plugged in (or unplugged) while the app was running.
    wake_.wait_for(lock, std::chrono::seconds(3),
                   [this] { return stop_ || changed_; });
    if (stop_) break;
    changed_ = false;
    const HeadsetCallState desired = desired_;
    lock.unlock();
    try {
      if (!control) {
        control = CallControl::GetDefault();
        if (control) {
          answer_revoker = control.AnswerRequested(
              winrt::auto_revoke, [this](auto const&) {
                if (on_action_) on_action_(HeadsetAction::Answer);
              });
          hangup_revoker = control.HangUpRequested(
              winrt::auto_revoke, [this](auto const&) {
                if (on_action_) on_action_(HeadsetAction::HangUp);
              });
        }
      }
      if (control) {
        for (const auto step : PlanHeadsetSteps(applied, desired, token != 0)) {
          switch (step) {
            case HeadsetStep::EndCall:
              control.EndCall(token);
              token = 0;
              break;
            case HeadsetStep::NewIncoming:
              // The app plays its own ringtone; the headset only lights up.
              token = control.IndicateNewIncomingCall(
                  false, ToHstring(desired.caller));
              break;
            case HeadsetStep::NewOutgoing:
              token = control.IndicateNewOutgoingCall();
              break;
            case HeadsetStep::MarkActive:
              control.IndicateActiveCall(token);
              break;
          }
        }
        applied = desired;
      }
    } catch (const winrt::hresult_error&) {
      // Headset unplugged mid-call or driver hiccup: forget it, retry later.
      try {
        drop_device();
      } catch (...) {
      }
    }
    lock.lock();
  }
  lock.unlock();
  try {
    if (control && token != 0) control.EndCall(token);
  } catch (...) {
  }
  drop_device();
}

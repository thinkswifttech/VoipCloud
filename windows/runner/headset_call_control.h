#ifndef RUNNER_HEADSET_CALL_CONTROL_H_
#define RUNNER_HEADSET_CALL_CONTROL_H_

#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

#include "headset_call_plan.h"

enum class HeadsetAction { Answer, HangUp };

// Lets any headset that follows the standard USB telephony buttons (Jabra,
// Poly, EPOS, Logitech, Yealink, ...) answer and end calls, and lights its call
// indicator, through Windows' own call-control API. No vendor software needed.
class HeadsetCallControl {
 public:
  explicit HeadsetCallControl(std::function<void(HeadsetAction)> on_action);
  ~HeadsetCallControl();
  HeadsetCallControl(const HeadsetCallControl&) = delete;
  HeadsetCallControl& operator=(const HeadsetCallControl&) = delete;

  // Cheap and never blocks on Windows; a worker thread talks to the headset.
  void Update(const HeadsetCallState& state);

 private:
  void Run();

  std::function<void(HeadsetAction)> on_action_;
  std::mutex mutex_;
  std::condition_variable wake_;
  HeadsetCallState desired_;
  bool changed_ = false;
  bool stop_ = false;
  std::thread worker_;
};

#endif  // RUNNER_HEADSET_CALL_CONTROL_H_

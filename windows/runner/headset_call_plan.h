#ifndef RUNNER_HEADSET_CALL_PLAN_H_
#define RUNNER_HEADSET_CALL_PLAN_H_

#include <string>
#include <vector>

// What the phone is doing, as far as a headset's call light and buttons care.
struct HeadsetCallState {
  bool incoming = false;  // an unanswered call is ringing
  bool outgoing = false;  // we are dialing / the far end is ringing
  bool active = false;    // a call is connected (or on hold)
  std::string caller;

  bool Idle() const { return !incoming && !outgoing && !active; }
  bool SameKind(const HeadsetCallState& o) const {
    return incoming == o.incoming && outgoing == o.outgoing && active == o.active;
  }
};

enum class HeadsetStep { EndCall, NewIncoming, NewOutgoing, MarkActive };

// Steps that move the headset from what it was last told (applied) to what is
// true now (desired). has_token: the headset currently holds a call handle.
inline std::vector<HeadsetStep> PlanHeadsetSteps(const HeadsetCallState& applied,
                                                 const HeadsetCallState& desired,
                                                 bool has_token) {
  std::vector<HeadsetStep> steps;
  if (applied.SameKind(desired) && has_token == !desired.Idle()) return steps;
  if (desired.Idle()) {
    if (has_token) steps.push_back(HeadsetStep::EndCall);
    return steps;
  }
  if (desired.incoming) {
    if (!applied.incoming || !has_token) {
      if (has_token) steps.push_back(HeadsetStep::EndCall);
      steps.push_back(HeadsetStep::NewIncoming);
    }
    return steps;
  }
  // Outgoing or connected: reuse the handle from the ring, otherwise get one.
  if (!has_token) steps.push_back(HeadsetStep::NewOutgoing);
  if (desired.active) steps.push_back(HeadsetStep::MarkActive);
  return steps;
}

#endif  // RUNNER_HEADSET_CALL_PLAN_H_

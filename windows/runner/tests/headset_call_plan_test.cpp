#include "../headset_call_plan.h"

#include <iostream>

namespace {
int failures = 0;
void Check(bool ok, const char* what) {
  if (!ok) {
    std::cerr << "FAILED: " << what << "\n";
    ++failures;
  }
}
HeadsetCallState S(bool in, bool out, bool act) {
  HeadsetCallState s;
  s.incoming = in;
  s.outgoing = out;
  s.active = act;
  return s;
}
}  // namespace

int main() {
  const auto idle = S(false, false, false);
  auto steps = PlanHeadsetSteps(idle, S(true, false, false), false);
  Check(steps == std::vector<HeadsetStep>{HeadsetStep::NewIncoming}, "ring starts");

  // Answered: reuse the handle from the ring, just mark it active.
  steps = PlanHeadsetSteps(S(true, false, false), S(false, false, true), true);
  Check(steps == std::vector<HeadsetStep>{HeadsetStep::MarkActive}, "answer");

  steps = PlanHeadsetSteps(S(false, false, true), idle, true);
  Check(steps == std::vector<HeadsetStep>{HeadsetStep::EndCall}, "hang up");

  steps = PlanHeadsetSteps(idle, S(false, true, false), false);
  Check(steps == std::vector<HeadsetStep>{HeadsetStep::NewOutgoing}, "dial");

  steps = PlanHeadsetSteps(S(false, true, false), S(false, false, true), true);
  Check(steps == std::vector<HeadsetStep>{HeadsetStep::MarkActive}, "far end answers");

  // Nothing changed: nothing sent (the 3 s poll must be silent).
  Check(PlanHeadsetSteps(S(false, false, true), S(false, false, true), true).empty(),
        "steady call is quiet");
  Check(PlanHeadsetSteps(idle, idle, false).empty(), "idle is quiet");

  // Headset plugged in mid-call: it has no handle yet, so it gets one.
  steps = PlanHeadsetSteps(idle, S(false, false, true), false);
  Check(steps == std::vector<HeadsetStep>{HeadsetStep::NewOutgoing, HeadsetStep::MarkActive},
        "late plug-in mid-call");

  // Second ring while a handle is held replaces it.
  steps = PlanHeadsetSteps(S(false, false, true), S(true, false, true), true);
  Check(steps == std::vector<HeadsetStep>{HeadsetStep::EndCall, HeadsetStep::NewIncoming},
        "call waiting");

  if (failures == 0) std::cout << "Headset plan tests passed.\n";
  return failures == 0 ? 0 : 1;
}

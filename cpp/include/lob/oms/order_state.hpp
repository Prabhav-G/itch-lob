#pragma once
// Strategy-side order state machine (M4c).
//
//   PendingNew --Ack--> Acked --Fill(partial)--> PartiallyFilled --Fill(last)--> Filled
//        |                |  \                          |
//        |                |   \--Fill(last)--> Filled   |
//        |--Reject--> Rejected                          |
//        |                                              |
//   any open state --CancelSent--> PendingCancel --Cancelled--> Cancelled
//   any open state --Cancelled (IOC remainder / self-cross)--> Cancelled
//   PendingCancel --Fill--> PendingCancel (fills can race a cancel) or Filled
//   PendingCancel --CancelReject--> back to Acked / PartiallyFilled
//   Filled / Cancelled / Rejected --CancelReject--> unchanged ("too late": the
//     cancel crossed the last fill, an IOC-remainder cancel, or the reject)
//
// Every other (state, event) pair is ILLEGAL: the transition function reports
// it and leaves the state unchanged; the OMS counts and logs it.
// Note: the simulator has no native replace, so "replace" is cancel + new
// order at the OMS level and there is no PendingReplace state.
#include <cstdint>

namespace lob::oms {

enum class State : uint8_t { kPendingNew, kAcked, kPartiallyFilled, kPendingCancel, kFilled, kCancelled, kRejected };
enum class Event : uint8_t { kAck, kFillPartial, kFillLast, kCancelSent, kCancelled, kReject, kCancelReject };

inline constexpr int kNumStates = 7;
inline constexpr int kNumEvents = 7;

inline bool terminal(State s) { return s == State::kFilled || s == State::kCancelled || s == State::kRejected; }

struct Transition {
  bool legal;
  State next;
};

// `filled_before_cancel` tells a CancelReject in PendingCancel which open
// state to return to (PartiallyFilled if any shares were filled, else Acked).
inline Transition next_state(State s, Event e, bool any_filled) {
  using S = State;
  using E = Event;
  switch (s) {
    case S::kPendingNew:
      switch (e) {
        case E::kAck: return {true, S::kAcked};
        case E::kReject: return {true, S::kRejected};
        case E::kCancelSent: return {true, S::kPendingCancel};  // cancel before the ack arrives
        default: return {false, s};
      }
    case S::kAcked:
    case S::kPartiallyFilled:
      switch (e) {
        case E::kFillPartial: return {true, S::kPartiallyFilled};
        case E::kFillLast: return {true, S::kFilled};
        case E::kCancelSent: return {true, S::kPendingCancel};
        case E::kCancelled: return {true, S::kCancelled};  // IOC remainder, self-cross, kill
        default: return {false, s};
      }
    case S::kPendingCancel:
      switch (e) {
        case E::kAck: return {true, S::kPendingCancel};  // the new-order ack overtaken by our cancel
        case E::kFillPartial: return {true, S::kPendingCancel};
        case E::kFillLast: return {true, S::kFilled};
        case E::kCancelled: return {true, S::kCancelled};
        case E::kCancelReject: return {true, any_filled ? S::kPartiallyFilled : S::kAcked};
        case E::kReject: return {true, S::kRejected};  // the new order itself was rejected
        default: return {false, s};
      }
    case S::kFilled:
      if (e == E::kCancelReject) return {true, S::kFilled};  // cancel arrived after the last fill
      return {false, s};
    case S::kCancelled:
    case S::kRejected:
      // A cancel that crossed the IOC-remainder cancel / the reject: too late.
      if (e == E::kCancelReject) return {true, s};
      return {false, s};
  }
  return {false, s};
}

inline const char* name(State s) {
  static const char* n[] = {"PendingNew", "Acked", "PartiallyFilled", "PendingCancel", "Filled", "Cancelled", "Rejected"};
  return n[static_cast<int>(s)];
}

}  // namespace lob::oms

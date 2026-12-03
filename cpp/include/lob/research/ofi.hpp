#pragma once
// Order-flow imbalance (Cont, Kukanov and Stoikov, 2014) at the best level,
// and a per-second grid of quotes and OFI for one symbol (M5).
//
// For a message that changes the best bid or ask (price or size), with the
// quote before (p) and after (c) it:
//   e = 1{Pb_c >= Pb_p} qb_c - 1{Pb_c <= Pb_p} qb_p
//     - 1{Pa_c <= Pa_p} qa_c + 1{Pa_c >= Pa_p} qa_p
// e is only defined when both quotes are valid (both sides present, ask > bid);
// otherwise the event is counted as invalid and contributes 0
// (research/prereg/EVAL_PLAN.md section 2).
#include <algorithm>
#include <cstdint>
#include <vector>

namespace lob::research {

struct Quote {
  uint32_t bid_px = 0, ask_px = 0;
  uint64_t bid_sh = 0, ask_sh = 0;
  bool valid() const { return bid_px != 0 && ask_px != 0 && ask_px > bid_px; }
  bool operator==(const Quote& o) const {
    return bid_px == o.bid_px && ask_px == o.ask_px && bid_sh == o.bid_sh && ask_sh == o.ask_sh;
  }
};

inline int64_t ofi_event(const Quote& p, const Quote& c) {
  int64_t e = 0;
  if (c.bid_px >= p.bid_px) e += static_cast<int64_t>(c.bid_sh);
  if (c.bid_px <= p.bid_px) e -= static_cast<int64_t>(p.bid_sh);
  if (c.ask_px <= p.ask_px) e -= static_cast<int64_t>(c.ask_sh);
  if (c.ask_px >= p.ask_px) e += static_cast<int64_t>(p.ask_sh);
  return e;
}

// One row per whole second t in [first_s, last_s]:
//   q         the quote after every message with timestamp <= t
//   ofi       sum of e over messages with timestamp in (t-1 s, t]
//   events    messages in (t-1 s, t] that changed the best quote
//   invalid   of those, with an invalid quote before or after (e = 0)
//   depth_ns  integral of (qb + qa) / 2 over the valid time in (t-1 s, t]
//   valid_ns  ns of valid quote in (t-1 s, t]
//   spread_ns integral of (ask - bid) (ITCH price units) over the valid time in (t-1 s, t]
//             (time-weighted spread for the strategy's cost c, EVAL_PLAN section 5; not in the CSV)
struct GridRow {
  Quote q;
  int64_t ofi = 0;
  uint32_t events = 0, invalid = 0;
  double depth_ns = 0;
  uint64_t valid_ns = 0;
  double spread_ns = 0;
};

class Grid {
 public:
  static constexpr uint64_t kSec = 1'000'000'000ull;
  Grid(uint64_t first_s, uint64_t last_s) : first_(first_s), last_(last_s), next_close_(first_s),
                                            rows_(last_s - first_s + 1) {}

  // Call after every message for the symbol (timestamps non-decreasing), with
  // the quote after it.
  void on_quote(uint64_t ts, const Quote& now) {
    advance(ts);
    if (now == cur_) return;
    const uint64_t b = (ts + kSec - 1) / kSec;  // (b-1 s, b]; a message exactly at b s belongs to b
    if (b >= first_ && b <= last_) {
      GridRow& r = rows_[b - first_];
      ++r.events;
      if (cur_.valid() && now.valid()) r.ofi += ofi_event(cur_, now);
      else ++r.invalid;
    }
    cur_ = now;
  }
  // End of data: the last quote holds to the end of the grid.
  void finish() {
    advance(last_ * kSec);
    while (next_close_ <= last_) rows_[next_close_++ - first_].q = cur_;
  }

  uint64_t first_s() const { return first_; }
  const std::vector<GridRow>& rows() const { return rows_; }

 private:
  void advance(uint64_t ts) {
    // depth: credit the current quote over (last_ts_, ts], split at whole seconds
    while (last_ts_ < ts) {
      const uint64_t b = last_ts_ / kSec + 1;
      const uint64_t end = std::min(ts, b * kSec);
      if (b >= first_ && b <= last_ && cur_.valid()) {
        GridRow& r = rows_[b - first_];
        const uint64_t dt = end - last_ts_;
        r.valid_ns += dt;
        r.depth_ns += (static_cast<double>(cur_.bid_sh) + static_cast<double>(cur_.ask_sh)) / 2.0 *
                      static_cast<double>(dt);
        r.spread_ns += static_cast<double>(cur_.ask_px - cur_.bid_px) * static_cast<double>(dt);
      }
      last_ts_ = end;
    }
    // close every second strictly before ts: no later message can change its state
    while (next_close_ <= last_ && next_close_ * kSec < ts) rows_[next_close_++ - first_].q = cur_;
  }

  uint64_t first_, last_, next_close_;
  std::vector<GridRow> rows_;
  Quote cur_{};
  uint64_t last_ts_ = 0;
};

}  // namespace lob::research

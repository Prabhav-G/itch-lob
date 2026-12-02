#pragma once
// M5 step 5.4: trade the frozen OFI forecast through the OMS and the simulator
// (research/prereg/EVAL_PLAN.md section 5).
//
// Input: candidate signals (symbol, decision time, forecast yhat in ticks, cost
// c in ticks), computed offline from the per-second grid with the frozen
// h = 10 s model. A candidate is an entry signal when |yhat| > theta * c.
//
// Per symbol, at most one trade at a time:
//   entry   at a signal's decision time, only when flat with nothing open: an
//           IOC for `qty` shares (buy if yhat > 0), limited to take_bps through
//           the far touch (the M4d rule: whole cent, toward the touch).
//           Nothing filled -> no trade; a partial fill is the position.
//   exit    aggressive: at decision time + hold, an IOC for the position on the
//           other side (same limit rule). Any part not filled is retried every
//           retry_gap, up to `retries` times; what is still open after that is
//           "stranded" and marked at the mid (reported separately).
//           passive: as soon as the entry is done, a Day order for the position
//           rests at the near touch of the exit side (best ask to sell a long);
//           at decision time + hold it is cancelled and the remainder exits
//           aggressively as above. If it fills completely first, the trade ends early.
// A signal that arrives while the symbol is busy, not in continuous trading,
// or with no contra liquidity is skipped and counted.
// Timing: a decision for second t runs on a simulator timer at t s, i.e. after
// every message stamped before t and the first one stamped exactly t (the
// simulator runs events at T after the message at T). The grid's state at t
// includes all messages stamped <= t, so the two differ only if several
// messages share the exact nanosecond t; the analysis compares each trade's
// quote at the decision (sig_bid/sig_ask) with the grid to check this.
// The OMS tag of every order is trade index + 1, so the audit log attributes
// each order and fill to its trade.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "lob/oms/oms.hpp"

namespace lob::research {

using oms::Oms;
using oms::OrderView;
using sim::Side;
using sim::Tif;

struct Candidate {
  std::string symbol;
  uint64_t t_ns;   // decision time (ns since midnight)
  double yhat;     // forecast mid change over the next h, ticks
  double c;        // cost threshold unit, ticks
};

struct StratParams {
  double theta = 1.0;
  bool passive_exit = false;
  uint32_t qty = 100;
  double take_bps = 5.0;
  uint64_t hold_ns = 10'000'000'000ull;
  uint32_t retries = 10;
  uint64_t retry_gap_ns = 100'000'000ull;
};

enum class TStatus : uint8_t { kEntering, kHolding, kExitCancel, kExiting, kDone, kNoFill, kRejected };

struct Trade {
  std::string symbol;
  uint16_t locate = 0;
  Side side = Side::kBid;  // entry side
  uint64_t t_ns = 0;
  double yhat = 0, c = 0;
  uint32_t sig_bid = 0, sig_ask = 0;  // real quote at the decision
  TStatus status = TStatus::kEntering;
  uint32_t entry_filled = 0;
  uint64_t entry_notional = 0;        // ITCH price units x shares
  uint32_t exit_filled = 0;
  uint64_t exit_notional = 0;
  uint32_t exit_passive = 0, exit_aggressive = 0;  // exit shares by fill kind
  uint32_t exit_attempts = 0;         // aggressive exit IOCs tried (first + retries)
  uint32_t stranded = 0;              // shares never exited
  uint32_t mark_bid = 0, mark_ask = 0;  // quote used to mark stranded shares
  uint64_t end_ns = 0;                // when the trade ended
  uint32_t position() const { return entry_filled - exit_filled; }
};

struct StratStats {
  uint64_t candidates = 0, below_threshold = 0, signals = 0, skipped_busy = 0, skipped_no_market = 0,
           risk_rejects = 0;
};

class OfiStrategy : public oms::Algo {
 public:
  OfiStrategy(StratParams p, std::vector<Candidate> c) : prm_(p), cand_(std::move(c)) {
    std::stable_sort(cand_.begin(), cand_.end(), [](const Candidate& a, const Candidate& b) { return a.t_ns < b.t_ns; });
  }
  const std::vector<Trade>& trades() const { return trades_; }
  const StratStats& stats() const { return st_; }
  const StratParams& params() const { return prm_; }

  void on_start(Oms& o) override {
    for (size_t i = 0; i < cand_.size(); ++i) {
      ++st_.candidates;
      if (std::fabs(cand_[i].yhat) > prm_.theta * cand_[i].c) o.timer(cand_[i].t_ns, tag(i, kEvSignal));
      else ++st_.below_threshold;
    }
  }

  void on_timer(Oms& o, uint64_t t) override {
    const size_t i = t >> 4;
    switch (static_cast<int>(t & 15)) {
      case kEvSignal: signal(o, i); break;
      case kEvExit: exit_due(o, i); break;
      case kEvRetry: cross(o, i); break;
    }
  }

  void on_update(Oms& o, const OrderView& v, const sim::SimReport& r) override {
    if (v.tag == 0 || v.tag > trades_.size()) return;
    const size_t i = v.tag - 1;
    Trade& tr = trades_[i];
    const bool entry_order = v.side == tr.side;
    if (r.type == sim::RType::kFill) {
      if (entry_order) {
        tr.entry_filled += r.qty;
        tr.entry_notional += uint64_t{r.price} * r.qty;
      } else {
        tr.exit_filled += r.qty;
        tr.exit_notional += uint64_t{r.price} * r.qty;
        (r.kind == sim::FillKind::kAggressive ? tr.exit_aggressive : tr.exit_passive) += r.qty;
      }
    }
    if (!oms::terminal(v.state)) return;
    if (live_[i] == v.id) live_[i] = 0;
    switch (tr.status) {
      case TStatus::kEntering:
        if (tr.entry_filled == 0) { tr.status = TStatus::kNoFill; end(o, i); return; }
        tr.status = TStatus::kHolding;
        o.timer(tr.t_ns + prm_.hold_ns, tag(i, kEvExit));
        if (prm_.passive_exit) post_passive(o, i);
        break;
      case TStatus::kHolding:  // the passive exit order ended before the hold did
        if (tr.position() == 0) { tr.status = TStatus::kDone; end(o, i); }
        break;
      case TStatus::kExitCancel:  // passive order gone: cross the rest
        tr.status = TStatus::kExiting;
        if (tr.position() == 0) { tr.status = TStatus::kDone; end(o, i); }
        else cross(o, i);
        break;
      case TStatus::kExiting:
        after_exit_ioc(o, i);
        break;
      default: break;
    }
  }

  void on_end(Oms& o) override {
    for (size_t i = 0; i < trades_.size(); ++i) {
      Trade& tr = trades_[i];
      if (tr.status == TStatus::kHolding || tr.status == TStatus::kExiting || tr.status == TStatus::kExitCancel) {
        strand(o, i);
      }
    }
  }

 private:
  enum : int { kEvSignal = 0, kEvExit = 1, kEvRetry = 2 };
  static uint64_t tag(size_t i, int ev) { return (static_cast<uint64_t>(i) << 4) | static_cast<uint64_t>(ev); }

  void signal(Oms& o, size_t ci) {
    const Candidate& c = cand_[ci];
    ++st_.signals;
    const uint16_t loc = o.sim().locate_of(c.symbol);
    if (loc == 0) { ++st_.skipped_no_market; return; }
    if (busy_.count(loc) && busy_[loc]) { ++st_.skipped_busy; return; }
    const Side side = c.yhat > 0 ? Side::kBid : Side::kAsk;
    const uint32_t far = o.sim().available(loc, side == Side::kBid ? Side::kAsk : Side::kBid).price;
    if (!o.sim().trading(loc) || far == 0) { ++st_.skipped_no_market; return; }
    Trade tr;
    tr.symbol = c.symbol;
    tr.locate = loc;
    tr.side = side;
    tr.t_ns = c.t_ns;
    tr.yhat = c.yhat;
    tr.c = c.c;
    const auto& stock = o.sim().book().stock(loc);
    tr.sig_bid = stock.bids.empty() ? 0 : stock.bids.best().price;
    tr.sig_ask = stock.asks.empty() ? 0 : stock.asks.best().price;
    trades_.push_back(tr);
    live_.push_back(0);
    const size_t i = trades_.size() - 1;
    busy_[loc] = true;
    if (!send(o, i, side, through(side, far), prm_.qty, Tif::kIOC)) {
      trades_[i].status = TStatus::kRejected;
      end(o, i);
    }
  }

  bool send(Oms& o, size_t i, Side side, uint32_t px, uint32_t qty, Tif tif) {
    auto r = o.send(trades_[i].locate, side, px, qty, tif, i + 1);
    if (!r.ok) { ++st_.risk_rejects; return false; }
    live_[i] = r.id;
    return true;
  }

  // take_bps through the far touch, on a whole cent, never inside the touch (as in M4d).
  uint32_t through(Side side, uint32_t far) const {
    const double b = prm_.take_bps / 1e4;
    if (side == Side::kBid) {
      const uint32_t lim = static_cast<uint32_t>(std::floor(far * (1.0 + b) / 100.0) * 100.0);
      return lim < far ? far : lim;
    }
    const uint32_t lim = static_cast<uint32_t>(std::ceil(far * (1.0 - b) / 100.0) * 100.0);
    return lim > far ? far : lim;
  }

  static Side other(Side s) { return s == Side::kBid ? Side::kAsk : Side::kBid; }

  void post_passive(Oms& o, size_t i) {
    Trade& tr = trades_[i];
    const Side xs = other(tr.side);
    const auto& stock = o.sim().book().stock(tr.locate);
    const uint32_t near = xs == Side::kAsk ? (stock.asks.empty() ? 0 : stock.asks.best().price)
                                           : (stock.bids.empty() ? 0 : stock.bids.best().price);
    if (near == 0 || !o.sim().trading(tr.locate)) return;  // nothing to join: wait for the aggressive exit
    send(o, i, xs, near, tr.position(), Tif::kDay);
  }

  void exit_due(Oms& o, size_t i) {
    Trade& tr = trades_[i];
    if (tr.status != TStatus::kHolding) return;
    if (live_[i] != 0) {  // passive exit still resting: cancel it, cross when it's gone
      tr.status = TStatus::kExitCancel;
      if (!o.cancel(live_[i])) { tr.status = TStatus::kExiting; cross(o, i); }
      return;
    }
    tr.status = TStatus::kExiting;
    cross(o, i);
  }

  void cross(Oms& o, size_t i) {
    Trade& tr = trades_[i];
    if (tr.status != TStatus::kExiting) return;
    if (tr.position() == 0) { tr.status = TStatus::kDone; end(o, i); return; }
    ++tr.exit_attempts;
    const Side xs = other(tr.side);
    const uint32_t far = o.sim().available(tr.locate, tr.side).price;  // contra of the exit = entry side
    if (far != 0 && o.sim().trading(tr.locate) && send(o, i, xs, through(xs, far), tr.position(), Tif::kIOC)) return;
    after_exit_ioc(o, i);  // couldn't send: counts as a failed attempt
  }

  void after_exit_ioc(Oms& o, size_t i) {
    Trade& tr = trades_[i];
    if (tr.position() == 0) { tr.status = TStatus::kDone; end(o, i); return; }
    if (tr.exit_attempts <= prm_.retries) { o.timer(o.now() + prm_.retry_gap_ns, tag(i, kEvRetry)); return; }
    strand(o, i);
  }

  void strand(Oms& o, size_t i) {
    Trade& tr = trades_[i];
    if (live_[i] != 0) o.cancel(live_[i]);
    const auto& stock = o.sim().book().stock(tr.locate);
    tr.mark_bid = stock.bids.empty() ? 0 : stock.bids.best().price;
    tr.mark_ask = stock.asks.empty() ? 0 : stock.asks.best().price;
    tr.stranded = tr.position();
    tr.status = TStatus::kDone;
    end(o, i);
  }

  void end(Oms& o, size_t i) {
    trades_[i].end_ns = o.now();
    busy_[trades_[i].locate] = false;
  }

  StratParams prm_;
  std::vector<Candidate> cand_;
  std::vector<Trade> trades_;
  std::vector<uint64_t> live_;  // the trade's open order id, 0 = none
  std::unordered_map<uint16_t, bool> busy_;
  StratStats st_;
};

}  // namespace lob::research

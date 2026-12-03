#pragma once
// Execution algorithms (M4d). Each works PARENT orders ("buy 3,000 AAPL between
// 10:15 and 10:45") by sending child orders through the OMS (risk checks,
// state machine, audit log) into the execution simulator.
//
//   TWAP  equal slices on a fixed schedule: at the start of slice k (of N), the
//         target is qty*(k+1)/N; any shortfall is sent as an aggressive IOC
//         (see below). What it can't fill carries to the next slice.
//   POV   participation of `pov_rate` in market volume: every check interval,
//         target = rate/(1-rate) * market shares traded since the start (so
//         our share of all volume, ours included, is `rate`), capped at qty;
//         the shortfall goes out as an aggressive IOC. Market volume is
//         the simulator's E + C + P executions (not crosses), which never
//         includes our own shadow fills.
//   PA    passive-then-aggressive (implementation-shortfall style): rests one
//         Day order at the near touch (best bid for a buy) and re-pegs it when
//         the touch moves. Every check it compares fills plus aggressive
//         children still in flight with a linear schedule
//         s(t) = qty*(t-start)/(end-start). It crosses the spread (aggressive
//         IOC) only for the deficit beyond a tolerance of (1-urgency)*qty, or
//         for the whole deficit once the mid has drifted against us by more
//         than drift_bps since arrival. The passive child is cancelled first;
//         the crossing amount is recomputed when that cancel is confirmed.
//         urgency 1 tracks the schedule; urgency 0 never crosses before the end.
//   VWAP  follows a historical intraday volume curve F (cumulative share of a
//         day's volume by time of day, estimated from OTHER days, never the
//         day being traded): at each check the target is the curve's share of
//         the window's volume up to the NEXT check (as TWAP sends each slice at
//         its start), qty * (F(min(now + check, end)) - F(start)) / (F(end) - F(start)),
//         capped at qty; the shortfall goes out as an aggressive IOC. So the
//         last check targets the whole parent before the deadline. F is linear
//         within a bin.
//         A parent without a curve for its symbol, or whose window has no
//         historical volume, is skipped (reported, never silently traded as TWAP).
//
// Common rules:
//   - An aggressive IOC is limited to take_bps through the far touch (best
//     contra price with shares we haven't already taken), rounded to a whole
//     cent toward the touch, so it can take several levels when the top is thin.
//     take_bps = 0 takes the top level only.
//   - Never over-commit: a child is sized at most qty - filled - outstanding,
//     where outstanding counts every child not yet terminal (including
//     pending cancels, which can still fill). So a parent is never overfilled.
//   - Nothing is sent while the symbol is not in continuous trading, or when
//     the needed side of the book is empty.
//   - At the deadline every open child is cancelled. With cleanup on, up to
//     `cleanup_tries` IOCs follow, `cleanup_gap_ns` apart, each limited to
//     sweep_bps through the far touch (same rounding), for whatever is left. Shares still
//     unfilled after that are reported as unfilled (TCA charges them as
//     opportunity cost).
//   - Child orders carry the parent id as their OMS tag, so the audit log
//     attributes every child and fill to its parent.
// Parents in the same symbol must not overlap in time (checked by the runner):
// their children would interact through self-match prevention and shared
// liquidity.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "lob/oms/oms.hpp"

namespace lob::algo {

using oms::Oms;
using oms::OrderView;
using sim::Side;
using sim::Tif;

enum class Kind : uint8_t { kTwap, kPov, kPassiveAggressive, kVwap };

inline const char* name(Kind k) {
  return k == Kind::kTwap ? "twap" : k == Kind::kPov ? "pov" : k == Kind::kVwap ? "vwap" : "pa";
}

// Cumulative intraday volume curve for one symbol: cum[k] = share of the day's
// volume traded before t0_ns + k * bin_ns (cum[0] = 0, cum.back() = 1,
// non-decreasing). F(t) is linear within a bin and flat outside the curve.
struct VolumeCurve {
  uint64_t t0_ns = 0, bin_ns = 0;
  std::vector<double> cum;

  double at(uint64_t t) const {
    if (cum.size() < 2 || bin_ns == 0) throw std::logic_error("empty volume curve");
    if (t <= t0_ns) return cum.front();
    const uint64_t k = (t - t0_ns) / bin_ns;
    if (k + 1 >= cum.size()) return cum.back();
    const double f = static_cast<double>((t - t0_ns) - k * bin_ns) / static_cast<double>(bin_ns);
    return cum[k] + f * (cum[k + 1] - cum[k]);
  }
};
using VolumeCurves = std::map<std::string, VolumeCurve>;

struct Parent {
  uint32_t id;  // > 0; used as the OMS tag of every child
  std::string symbol;
  Side side;
  uint32_t qty;
  uint64_t start_ns, end_ns;  // ns since midnight (ITCH clock)
};

struct Params {
  Kind kind = Kind::kTwap;
  uint32_t twap_slices = 20;
  double pov_rate = 0.10;
  uint64_t check_ns = 1'000'000'000;  // POV and PA check interval
  double urgency = 0.5;               // PA
  double drift_bps = 10.0;            // PA
  double take_bps = 5.0;              // aggressive children: how far through the far touch
  bool cleanup = true;
  uint32_t cleanup_tries = 10;
  uint64_t cleanup_gap_ns = 100'000'000;
  double sweep_bps = 20.0;
  std::shared_ptr<const VolumeCurves> curves;  // VWAP: by symbol
};

enum class Status : uint8_t { kPending, kActive, kCleanup, kDone, kSkipped };

// Everything recorded about one parent. Market snapshots are taken from the
// simulator at the window start and end; fills are what the OMS reported.
struct ParentResult {
  Parent p;
  uint16_t locate = 0;
  Status status = Status::kPending;
  std::string skip_reason;
  uint32_t arrival_bid = 0, arrival_ask = 0;  // 0 = side empty
  uint64_t vol_start = 0, notional_start = 0, vol_end = 0, notional_end = 0;
  uint64_t filled = 0, fill_notional = 0;     // notional in ITCH price units x shares
  uint64_t passive_shares = 0, aggressive_shares = 0;
  uint64_t filled_at_deadline = 0;
  uint32_t children = 0, risk_rejects = 0, cancels = 0;
  // TCA benchmarks. end_bid/end_ask: the quote at the deadline (prices any
  // unfilled shares). quote_sum_*: sum over fills of qty x (bid + ask) of the
  // real book when the fill happened, i.e. 2 x the mid-weighted notional, kept
  // in integers; fills with a one-sided book go to unquoted_shares instead.
  uint32_t end_bid = 0, end_ask = 0;
  uint64_t quote_sum_passive = 0, quote_sum_aggressive = 0, unquoted_shares = 0;
};

class Runner : public oms::Algo {
 public:
  // Parent ids must be unique and non-zero: fills are attributed to parents by id.
  Runner(Params prm, std::vector<Parent> parents) : prm_(prm) {
    res_.reserve(parents.size());
    for (auto& p : parents) {
      if (p.id == 0) throw std::invalid_argument("parent id 0 is reserved");
      if (!by_id_.emplace(p.id, res_.size()).second)
        throw std::invalid_argument("duplicate parent id " + std::to_string(p.id));
      ParentResult r;
      r.p = std::move(p);
      res_.push_back(std::move(r));
      st_.emplace_back();
    }
  }
  const std::vector<ParentResult>& results() const { return res_; }
  const Params& params() const { return prm_; }

  // ---------------- oms::Algo ----------------
  void on_start(Oms& o) override {
    for (size_t i = 0; i < res_.size(); ++i) o.timer(res_[i].p.start_ns, tag(i, kEvStart));
  }

  void on_timer(Oms& o, uint64_t t) override {
    const size_t i = t >> 4;
    switch (static_cast<int>(t & 15)) {
      case kEvStart: start(o, i); break;
      case kEvTick: tick(o, i); break;
      case kEvEnd: deadline(o, i); break;
      case kEvCleanup: cleanup(o, i); break;
    }
  }

  void on_update(Oms& o, const OrderView& v, const sim::SimReport& r) override {
    auto it = by_id_.find(static_cast<uint32_t>(v.tag));
    if (it == by_id_.end()) return;
    const size_t i = it->second;
    ParentResult& pr = res_[i];
    St& s = st_[i];
    if (r.type == sim::RType::kFill) {
      pr.filled += r.qty;
      pr.fill_notional += uint64_t{r.price} * r.qty;
      const bool aggr = r.kind == sim::FillKind::kAggressive;
      (aggr ? pr.aggressive_shares : pr.passive_shares) += r.qty;
      if (r.quote_bid != 0 && r.quote_ask != 0)
        (aggr ? pr.quote_sum_aggressive : pr.quote_sum_passive) +=
            uint64_t{r.qty} * (uint64_t{r.quote_bid} + r.quote_ask);
      else
        pr.unquoted_shares += r.qty;
      if (pr.status == Status::kActive) pr.filled_at_deadline = pr.filled;
    }
    // Outstanding = open quantity of non-terminal children.
    auto c = s.open.find(v.id);
    if (c != s.open.end()) {
      if (oms::terminal(v.state)) {
        s.open.erase(c);
        if (v.id == s.passive) s.passive = 0;
      } else {
        c->second = v.open();
      }
    }
    if (pr.filled >= pr.p.qty && pr.status != Status::kDone) { finish(o, i); return; }
    if (pr.status == Status::kActive && prm_.kind == Kind::kPassiveAggressive && s.passive == 0 &&
        oms::terminal(v.state)) {
      // The passive child is gone (filled, re-pegged or cancelled to cross):
      // do any crossing that waited for it, then re-post at the touch.
      if (s.cross_pending) {
        s.cross_pending = false;
        const uint64_t q = cross_need(o, i);  // recomputed now, not when the cancel was sent
        if (q > 0) take(o, i, q);
      }
      post_passive(o, i);
    }
  }

  void on_end(Oms& o) override {
    // Close the books on anything still open when the replay ends.
    for (size_t i = 0; i < res_.size(); ++i) {
      if (res_[i].status == Status::kActive || res_[i].status == Status::kCleanup) {
        snapshot_end(o, i);
        res_[i].status = Status::kDone;
      }
    }
  }

 private:
  enum : int { kEvStart = 0, kEvTick = 1, kEvEnd = 2, kEvCleanup = 3 };
  struct St {
    std::unordered_map<uint64_t, uint32_t> open;  // child id -> open qty
    uint64_t passive = 0;                         // live passive child (PA)
    bool cross_pending = false;                   // PA: cross once the passive child is gone
    uint32_t tick_no = 0, cleanup_no = 0;
    bool end_snapped = false;
  };

  static uint64_t tag(size_t i, int ev) { return (static_cast<uint64_t>(i) << 4) | static_cast<uint64_t>(ev); }

  const VolumeCurve* curve(size_t i) const {
    if (!prm_.curves) return nullptr;
    auto it = prm_.curves->find(res_[i].p.symbol);
    return it == prm_.curves->end() ? nullptr : &it->second;
  }

  uint64_t outstanding(size_t i) const {
    uint64_t q = 0;
    for (const auto& [id, open] : st_[i].open) q += open;
    return q;
  }
  uint64_t free_qty(size_t i) const {
    const ParentResult& pr = res_[i];
    const uint64_t used = pr.filled + outstanding(i);
    return used >= pr.p.qty ? 0 : pr.p.qty - used;
  }

  // near = best price on our side of the real book (where a passive child
  // joins); far = best contra price that still has shares we haven't already
  // taken (where an aggressive child trades). 0 = none.
  void touches(Oms& o, size_t i, uint32_t& near, uint32_t& far) const {
    const auto& stock = o.sim().book().stock(res_[i].locate);
    const bool buy = res_[i].p.side == Side::kBid;
    if (buy) near = stock.bids.empty() ? 0 : stock.bids.best().price;
    else near = stock.asks.empty() ? 0 : stock.asks.best().price;
    far = o.sim().available(res_[i].locate, buy ? Side::kAsk : Side::kBid).price;
  }

  void send(Oms& o, size_t i, uint32_t px, uint64_t qty, Tif tif, bool passive) {
    ParentResult& pr = res_[i];
    if (qty == 0 || px == 0) return;
    const uint32_t q = static_cast<uint32_t>(std::min<uint64_t>(qty, free_qty(i)));
    if (q == 0) return;
    auto r = o.send(pr.locate, pr.p.side, px, q, tif, pr.p.id);
    if (!r.ok) { ++pr.risk_rejects; return; }
    ++pr.children;
    st_[i].open[r.id] = q;
    if (passive) st_[i].passive = r.id;
  }

  void cancel_all(Oms& o, size_t i) {
    std::vector<uint64_t> ids;
    for (const auto& [id, q] : st_[i].open) ids.push_back(id);
    std::sort(ids.begin(), ids.end());  // deterministic order
    for (uint64_t id : ids) if (o.cancel(id)) ++res_[i].cancels;
  }

  // A limit `bps` through the far touch, on a whole cent, never inside the touch.
  uint32_t through(size_t i, uint32_t far, double bps) const {
    const double b = bps / 1e4;
    if (res_[i].p.side == Side::kBid) {
      const uint32_t lim = static_cast<uint32_t>(std::floor(far * (1.0 + b) / 100.0) * 100.0);
      return lim < far ? far : lim;
    }
    const uint32_t lim = static_cast<uint32_t>(std::ceil(far * (1.0 - b) / 100.0) * 100.0);
    return lim > far ? far : lim;
  }

  void take(Oms& o, size_t i, uint64_t qty) {  // aggressive IOC, up to take_bps through the far touch
    uint32_t near, far;
    touches(o, i, near, far);
    if (far == 0 || !o.sim().trading(res_[i].locate)) return;
    send(o, i, through(i, far, prm_.take_bps), qty, Tif::kIOC, false);
  }

  void start(Oms& o, size_t i) {
    ParentResult& pr = res_[i];
    pr.locate = o.sim().locate_of(pr.p.symbol);
    if (pr.locate == 0) { skip(i, "unknown symbol"); return; }
    if (pr.p.qty == 0 || pr.p.end_ns <= pr.p.start_ns) { skip(i, "bad parent"); return; }
    const auto& stock = o.sim().book().stock(pr.locate);
    pr.arrival_bid = stock.bids.empty() ? 0 : stock.bids.best().price;
    pr.arrival_ask = stock.asks.empty() ? 0 : stock.asks.best().price;
    if (pr.arrival_bid == 0 || pr.arrival_ask == 0) { skip(i, "no two-sided quote at arrival"); return; }
    if (prm_.kind == Kind::kVwap) {
      const VolumeCurve* c = curve(i);
      if (c == nullptr) { skip(i, "no volume curve"); return; }
      if (!(c->at(pr.p.end_ns) > c->at(pr.p.start_ns))) { skip(i, "volume curve flat over the window"); return; }
    }
    pr.vol_start = o.sim().traded_volume(pr.locate);
    pr.notional_start = o.sim().traded_notional(pr.locate);
    pr.status = Status::kActive;
    o.timer(pr.p.end_ns, tag(i, kEvEnd));
    tick(o, i);
  }

  void skip(size_t i, const char* why) {
    res_[i].status = Status::kSkipped;
    res_[i].skip_reason = why;
  }

  void tick(Oms& o, size_t i) {
    ParentResult& pr = res_[i];
    St& s = st_[i];
    if (pr.status != Status::kActive) return;
    const uint64_t now = o.now();
    const uint64_t dur = pr.p.end_ns - pr.p.start_ns;
    switch (prm_.kind) {
      case Kind::kTwap: {
        const uint32_t n = prm_.twap_slices ? prm_.twap_slices : 1;
        const uint32_t k = s.tick_no;  // slice index
        const uint64_t target = uint64_t{pr.p.qty} * (k + 1) / n;
        const uint64_t have = pr.filled + outstanding(i);
        if (target > have) take(o, i, target - have);
        if (k + 1 < n) o.timer(pr.p.start_ns + dur * (k + 1) / n, tag(i, kEvTick));
        break;
      }
      case Kind::kPov: {
        const double r = prm_.pov_rate;
        const uint64_t mkt = o.sim().traded_volume(pr.locate) - pr.vol_start;
        // (+1e-9 so that exact products like 0.1/0.9 * 900 don't floor to 99)
        uint64_t target = static_cast<uint64_t>(std::floor(r / (1.0 - r) * static_cast<double>(mkt) + 1e-9));
        if (target > pr.p.qty) target = pr.p.qty;
        const uint64_t have = pr.filled + outstanding(i);
        if (target > have) take(o, i, target - have);
        if (now + prm_.check_ns < pr.p.end_ns) o.timer(now + prm_.check_ns, tag(i, kEvTick));
        break;
      }
      case Kind::kVwap: {
        const VolumeCurve& c = *curve(i);
        const double f0 = c.at(pr.p.start_ns);
        const uint64_t upto = std::min(now + prm_.check_ns, pr.p.end_ns);  // through the next check
        const double frac = (c.at(upto) - f0) / (c.at(pr.p.end_ns) - f0);
        // (+1e-9 as in POV, so exact products don't floor one share short)
        uint64_t target = static_cast<uint64_t>(std::floor(static_cast<double>(pr.p.qty) * frac + 1e-9));
        if (target > pr.p.qty) target = pr.p.qty;
        const uint64_t have = pr.filled + outstanding(i);
        if (target > have) take(o, i, target - have);
        if (now + prm_.check_ns < pr.p.end_ns) o.timer(now + prm_.check_ns, tag(i, kEvTick));
        break;
      }
      case Kind::kPassiveAggressive: {
        uint32_t near, far;
        touches(o, i, near, far);
        const uint64_t cross = cross_need(o, i);
        // Re-peg: cancel the passive child if it is no longer at the near touch.
        if (s.passive) {
          const OrderView* v = o.order(s.passive);
          if (v && !oms::terminal(v->state) && v->state != oms::State::kPendingCancel && near != 0 &&
              v->price != near) {
            if (o.cancel(s.passive)) ++pr.cancels;
          }
        }
        if (cross > 0) {
          // The passive child holds the free quantity: cancel it first and
          // cross once it is gone (on_update), so the parent is never over-committed.
          if (s.passive) {
            s.cross_pending = true;
            const OrderView* v = o.order(s.passive);
            if (v && v->state != oms::State::kPendingCancel && o.cancel(s.passive)) ++pr.cancels;
          } else {
            take(o, i, cross);
          }
        }
        if (s.passive == 0) post_passive(o, i);
        if (now + prm_.check_ns < pr.p.end_ns) o.timer(now + prm_.check_ns, tag(i, kEvTick));
        break;
      }
    }
    ++s.tick_no;
  }

  // PA: shares to cross now. Deficit = schedule - filled - aggressive children
  // still in flight (so a cross isn't repeated while it is travelling); beyond
  // the tolerance, or all of it once the price has drifted against us.
  uint64_t cross_need(Oms& o, size_t i) const {
    const ParentResult& pr = res_[i];
    const St& s = st_[i];
    const double dur = static_cast<double>(pr.p.end_ns - pr.p.start_ns);
    const double elapsed = static_cast<double>(o.now() - pr.p.start_ns) / dur;
    const double sched = static_cast<double>(pr.p.qty) * std::min(1.0, elapsed);
    uint64_t aggr_open = 0;
    for (const auto& [id, open] : s.open) if (id != s.passive) aggr_open += open;
    const double deficit = sched - static_cast<double>(pr.filled + aggr_open);
    const double tol = (1.0 - prm_.urgency) * static_cast<double>(pr.p.qty);
    const double cross = drifted(o, i) ? deficit : deficit - tol;
    return cross >= 1.0 ? static_cast<uint64_t>(cross) : 0;
  }

  // PA: adverse mid move since arrival beyond drift_bps?
  bool drifted(Oms& o, size_t i) const {
    const ParentResult& pr = res_[i];
    const auto& stock = o.sim().book().stock(pr.locate);
    if (stock.bids.empty() || stock.asks.empty()) return false;
    const double mid = (static_cast<double>(stock.bids.best().price) + stock.asks.best().price) / 2.0;
    const double arr = (static_cast<double>(pr.arrival_bid) + pr.arrival_ask) / 2.0;
    const double move_bps = (mid - arr) / arr * 1e4;
    return (pr.p.side == Side::kBid ? move_bps : -move_bps) > prm_.drift_bps;
  }

  void post_passive(Oms& o, size_t i) {
    if (res_[i].status != Status::kActive || !o.sim().trading(res_[i].locate)) return;
    uint32_t near, far;
    touches(o, i, near, far);
    if (near == 0) return;
    send(o, i, near, free_qty(i), Tif::kDay, true);
  }

  void deadline(Oms& o, size_t i) {
    ParentResult& pr = res_[i];
    if (pr.status == Status::kSkipped || pr.status == Status::kPending) return;
    snapshot_end(o, i);  // also for parents that completed early
    if (pr.status != Status::kActive) return;
    pr.filled_at_deadline = pr.filled;
    st_[i].cross_pending = false;
    pr.status = Status::kCleanup;
    cancel_all(o, i);
    if (prm_.cleanup && prm_.cleanup_tries > 0) o.timer(o.now() + prm_.cleanup_gap_ns, tag(i, kEvCleanup));
    else maybe_done(i);
  }

  void cleanup(Oms& o, size_t i) {
    ParentResult& pr = res_[i];
    St& s = st_[i];
    if (pr.status != Status::kCleanup) return;
    uint32_t near, far;
    touches(o, i, near, far);
    const uint64_t want = free_qty(i);
    if (want > 0 && far != 0 && o.sim().trading(pr.locate))
      send(o, i, through(i, far, prm_.sweep_bps), want, Tif::kIOC, false);
    ++s.cleanup_no;
    if (pr.filled < pr.p.qty && s.cleanup_no < prm_.cleanup_tries)
      o.timer(o.now() + prm_.cleanup_gap_ns, tag(i, kEvCleanup));
    else
      maybe_done(i);
  }

  void maybe_done(size_t i) {
    if (st_[i].open.empty()) res_[i].status = Status::kDone;
    // otherwise on_update marks it done when complete, or on_end does
  }

  void finish(Oms& o, size_t i) {
    ParentResult& pr = res_[i];
    if (pr.status == Status::kActive) pr.filled_at_deadline = pr.filled;
    cancel_all(o, i);  // nothing should be open; harmless if so
    pr.status = Status::kDone;  // the window's market snapshot is still taken at end_ns
  }

  // Market volume/notional over the parent's window [start, end_ns]; taken by
  // the deadline timer even when the parent completed early.
  void snapshot_end(Oms& o, size_t i) {
    St& s = st_[i];
    if (s.end_snapped) return;
    s.end_snapped = true;
    res_[i].vol_end = o.sim().traded_volume(res_[i].locate);
    res_[i].notional_end = o.sim().traded_notional(res_[i].locate);
    const auto& stock = o.sim().book().stock(res_[i].locate);
    res_[i].end_bid = stock.bids.empty() ? 0 : stock.bids.best().price;
    res_[i].end_ask = stock.asks.empty() ? 0 : stock.asks.best().price;
  }

  Params prm_;
  std::vector<ParentResult> res_;
  std::vector<St> st_;
  std::unordered_map<uint32_t, size_t> by_id_;
};

}  // namespace lob::algo

#pragma once
// Order management system with pre-trade risk checks (M4c).
//
// Sits between a strategy ("Algo") and the execution simulator:
//   Algo --send/cancel--> Oms --risk checks--> Simulator (exchange)
//   Simulator --reports--> Oms --state machine, positions, audit log--> Algo
//
// Pre-trade risk checks, in order, on every new order (a failing order never
// reaches the exchange; it is logged as kRiskReject with the reason):
//   kKillSwitch  kill switch engaged
//   kBadOrder    zero quantity or price
//   kOrderSize   quantity > max_order_qty
//   kMaxOpen     open orders >= max_open_orders
//   kThrottle    new orders + cancels in the last msg_window_ns >= max_msgs
//                (cancels are counted but never blocked: they reduce risk)
//   kPosition    worst case if this and every open order on the same side
//                in the same symbol filled: |position| in that symbol would
//                exceed max_position (a per-symbol limit)
//   kNoReference no quote in the symbol to check the price against
//   kPriceBand   price further than price_band_bps from the reference (mid of
//                best bid/ask; the one side present if only one is)
// Kill switch: kill() blocks all new orders and cancels every open order.
#include <cmath>
#include <cstdint>
#include <deque>
#include <unordered_map>
#include <vector>

#include "lob/oms/audit_log.hpp"
#include "lob/oms/order_state.hpp"
#include "lob/sim/sim.hpp"

namespace lob::oms {

using sim::Side;
using sim::SimReport;
using sim::Simulator;
using sim::Tif;

struct RiskLimits {
  uint32_t max_order_qty = 10'000;
  int64_t max_position = 50'000;
  double price_band_bps = 500.0;
  uint32_t max_open_orders = 100;
  uint32_t max_msgs = 1'000;
  uint64_t msg_window_ns = 1'000'000'000;  // 1 s
};

struct OrderView {
  uint64_t id;
  uint64_t tag;
  uint16_t locate;
  Side side;
  uint32_t price, qty, filled;
  State state;
  bool acked;
  uint32_t open() const { return terminal(state) ? 0 : qty - filled; }
};

class Oms;

class Algo {
 public:
  virtual ~Algo() = default;
  virtual void on_start(Oms&) {}
  virtual void on_timer(Oms&, uint64_t /*tag*/) {}
  // Called after the OMS has applied a report to the order.
  virtual void on_update(Oms&, const OrderView&, const SimReport&) {}
  virtual void on_end(Oms&) {}
};

struct OmsStats {
  uint64_t sent = 0, cancels_sent = 0, fills = 0, filled_shares = 0, illegal = 0;
  uint64_t risk_rejects[9] = {};  // by RiskReason
};

class Oms : public sim::Strategy {
 public:
  struct SendResult { bool ok; uint64_t id; RiskReason reason; };

  Oms(RiskLimits lim, Algo* algo) : lim_(lim), algo_(algo) {}

  // ---------------- algo API ----------------
  Simulator& sim() { return *sim_; }
  uint64_t now() const { return sim_->now(); }
  const RiskLimits& limits() const { return lim_; }
  const OmsStats& stats() const { return stats_; }
  const AuditLog& log() const { return log_; }
  bool killed() const { return killed_; }
  int64_t position(uint16_t loc) const { auto it = pos_.find(loc); return it == pos_.end() ? 0 : it->second; }
  uint32_t open_orders() const { return open_count_; }
  const OrderView* order(uint64_t id) const { auto it = orders_.find(id); return it == orders_.end() ? nullptr : &it->second; }
  void timer(uint64_t at, uint64_t tag) { sim_->timer(at, tag); }

  SendResult send(uint16_t loc, Side side, uint32_t px, uint32_t qty, Tif tif, uint64_t tag = 0) {
    const RiskReason why = check(loc, side, px, qty);
    if (why != RiskReason::kNone) {
      ++stats_.risk_rejects[static_cast<int>(why)];
      audit(AuditEvent::kRiskReject, 0, tag, loc, side, px, qty, 0, State::kRejected, static_cast<uint8_t>(why));
      return {false, 0, why};
    }
    const uint64_t id = sim_->send(loc, side, px, qty, tif);
    orders_[id] = OrderView{id, tag, loc, side, px, qty, 0, State::kPendingNew, false};
    ++open_count_;
    open_qty(loc, side) += qty;
    note_msg();
    ++stats_.sent;
    audit(AuditEvent::kNewSent, id, tag, loc, side, px, qty, qty, State::kPendingNew, 0);
    return {true, id, RiskReason::kNone};
  }

  // Returns false (and sends nothing) if the order isn't open or a cancel is
  // already pending.
  bool cancel(uint64_t id) {
    auto it = orders_.find(id);
    if (it == orders_.end()) return false;
    OrderView& o = it->second;
    if (terminal(o.state) || o.state == State::kPendingCancel) return false;
    apply(o, Event::kCancelSent);
    sim_->cancel(id);
    note_msg();
    ++stats_.cancels_sent;
    audit(AuditEvent::kCancelSent, id, o.tag, o.locate, o.side, o.price, o.qty - o.filled, o.open(), o.state, 0);
    return true;
  }

  void kill() {
    if (killed_) return;
    killed_ = true;
    audit(AuditEvent::kKill, 0, 0, 0, Side::kBid, 0, 0, 0, State::kCancelled, 0);
    std::vector<uint64_t> ids;
    for (auto& [id, o] : orders_) if (!terminal(o.state)) ids.push_back(id);
    for (uint64_t id : ids) cancel(id);
  }

  // ---------------- sim::Strategy ----------------
  void on_start(Simulator& s) override { sim_ = &s; if (algo_) algo_->on_start(*this); }
  void on_timer(Simulator& s, uint64_t tag) override { sim_ = &s; if (algo_) algo_->on_timer(*this, tag); }
  void on_end(Simulator& s) override { sim_ = &s; if (algo_) algo_->on_end(*this); }

  void on_report(Simulator& s, const SimReport& r) override {
    sim_ = &s;
    auto it = orders_.find(r.id);
    if (it == orders_.end()) return;  // not ours (can't happen with one OMS per simulator)
    OrderView& o = it->second;
    const uint32_t open_before = o.open();
    switch (r.type) {
      case sim::RType::kAck:
        o.acked = true;
        apply(o, Event::kAck);
        audit(AuditEvent::kAck, o.id, o.tag, o.locate, o.side, o.price, o.qty, o.open(), o.state, 0);
        break;
      case sim::RType::kFill: {
        // Exchange truth: quantities and position always follow the fill,
        // even if the transition were illegal (it's then counted and logged).
        o.filled += r.qty;
        ++stats_.fills;
        stats_.filled_shares += r.qty;
        pos(o.locate) += o.side == Side::kBid ? static_cast<int64_t>(r.qty) : -static_cast<int64_t>(r.qty);
        apply(o, r.leaves == 0 ? Event::kFillLast : Event::kFillPartial);
        audit(AuditEvent::kFill, o.id, o.tag, o.locate, o.side, r.price, r.qty, o.open(), o.state,
              static_cast<uint8_t>(r.kind));
        break;
      }
      case sim::RType::kCancelled:
        apply(o, Event::kCancelled);
        audit(AuditEvent::kCancelled, o.id, o.tag, o.locate, o.side, o.price, r.qty, 0, o.state, 0);
        break;
      case sim::RType::kRejected:
        if (!o.acked) {  // the new order itself was rejected by the exchange
          apply(o, Event::kReject);
          audit(AuditEvent::kRejected, o.id, o.tag, o.locate, o.side, o.price, o.qty, 0, o.state, 0);
        } else {         // our cancel was rejected: order already done
          apply(o, Event::kCancelReject);
          audit(AuditEvent::kCancelRejected, o.id, o.tag, o.locate, o.side, o.price, 0, o.open(), o.state, 0);
        }
        break;
    }
    // Keep open-order bookkeeping consistent with the new state.
    const uint32_t open_after = o.open();
    if (open_after != open_before) open_qty(o.locate, o.side) -= (open_before - open_after);
    if (open_before > 0 && terminal(o.state)) --open_count_;
    if (algo_) algo_->on_update(*this, o, r);
  }

 private:
  RiskReason check(uint16_t loc, Side side, uint32_t px, uint32_t qty) {
    if (killed_) return RiskReason::kKillSwitch;
    if (qty == 0 || px == 0) return RiskReason::kBadOrder;
    if (qty > lim_.max_order_qty) return RiskReason::kOrderSize;
    if (open_count_ >= lim_.max_open_orders) return RiskReason::kMaxOpen;
    prune_msgs();
    if (msgs_.size() >= lim_.max_msgs) return RiskReason::kThrottle;
    const int64_t p = position(loc);
    if (side == Side::kBid) {
      if (p + static_cast<int64_t>(open_qty(loc, Side::kBid)) + qty > lim_.max_position) return RiskReason::kPosition;
    } else {
      if (p - static_cast<int64_t>(open_qty(loc, Side::kAsk)) - static_cast<int64_t>(qty) < -lim_.max_position)
        return RiskReason::kPosition;
    }
    const auto& st = sim_->book().stock(loc);
    double ref;
    if (!st.bids.empty() && !st.asks.empty()) ref = (static_cast<double>(st.bids.best().price) + st.asks.best().price) / 2.0;
    else if (!st.bids.empty()) ref = st.bids.best().price;
    else if (!st.asks.empty()) ref = st.asks.best().price;
    else return RiskReason::kNoReference;
    if (std::fabs(static_cast<double>(px) - ref) / ref * 1e4 > lim_.price_band_bps) return RiskReason::kPriceBand;
    return RiskReason::kNone;
  }

  void apply(OrderView& o, Event e) {
    const Transition t = next_state(o.state, e, o.filled > 0);
    if (!t.legal) {
      ++stats_.illegal;
      audit(AuditEvent::kIllegal, o.id, o.tag, o.locate, o.side, o.price, static_cast<uint32_t>(e), o.open(), o.state, 0);
      return;
    }
    o.state = t.next;
  }

  void note_msg() { msgs_.push_back(sim_->now()); }
  void prune_msgs() {
    const uint64_t t = sim_->now();
    while (!msgs_.empty() && msgs_.front() + lim_.msg_window_ns <= t) msgs_.pop_front();
  }

  int64_t& pos(uint16_t loc) { return pos_[loc]; }
  uint64_t& open_qty(uint16_t loc, Side s) { return s == Side::kBid ? open_buy_[loc] : open_sell_[loc]; }
  uint64_t open_qty(uint16_t loc, Side s) const {
    const auto& m = s == Side::kBid ? open_buy_ : open_sell_;
    auto it = m.find(loc);
    return it == m.end() ? 0 : it->second;
  }

  void audit(AuditEvent e, uint64_t id, uint64_t tag, uint16_t loc, Side side, uint32_t px, uint32_t qty,
             uint32_t leaves, State st, uint8_t reason) {
    AuditRecord r{};
    r.time = sim_ ? sim_->now() : 0;
    r.order_id = id;
    r.tag = tag;
    r.position_after = position(loc);
    r.price = px;
    r.qty = qty;
    r.locate = loc;
    r.event = static_cast<uint8_t>(e);
    r.side = side == Side::kBid ? 0 : 1;
    r.state_after = static_cast<uint8_t>(st);
    r.reason = reason;
    r.leaves = static_cast<uint16_t>(leaves > 65535 ? 65535 : leaves);
    log_.add(r);
  }

  RiskLimits lim_;
  Algo* algo_;
  Simulator* sim_ = nullptr;
  std::unordered_map<uint64_t, OrderView> orders_;
  std::unordered_map<uint16_t, int64_t> pos_;
  std::unordered_map<uint16_t, uint64_t> open_buy_, open_sell_;
  uint32_t open_count_ = 0;
  std::deque<uint64_t> msgs_;
  bool killed_ = false;
  AuditLog log_;
  OmsStats stats_;
};

}  // namespace lob::oms

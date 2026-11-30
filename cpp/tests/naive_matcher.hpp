#pragma once
// Deliberately naive reference matcher for property tests of lob::match::Engine.
// All resting orders live in one flat vector with an arrival sequence number;
// the best contra order is found by a full O(n) scan every time. Same rules as
// engine.hpp, implemented without any of its data structures.
#include <cstdint>
#include <optional>
#include <vector>

#include "lob/match/engine.hpp"

namespace testutil {

using lob::match::ExecType;
using lob::match::NewOrder;
using lob::match::OrdType;
using lob::match::Reason;
using lob::match::Report;
using lob::match::Side;

class NaiveMatcher {
 public:
  struct Rest { uint64_t id; uint32_t owner; Side side; uint32_t price; uint32_t qty; uint64_t seq; };
  std::vector<Rest> rest;
  std::vector<Report> out;

  void submit(const NewOrder& o) {
    if (o.qty == 0) return rej(o.id, Reason::kZeroQty);
    if (o.type != OrdType::kMarket && o.price == 0) return rej(o.id, Reason::kBadPrice);
    if (find(o.id)) return rej(o.id, Reason::kDuplicateId);
    out.push_back({ExecType::kAck, Reason::kNone, o.id, 0, o.price, o.qty, o.qty});
    run(o.id, o.owner, o.side, o.type, o.price, o.qty);
  }
  void cancel(uint64_t id) {
    auto i = find(id);
    if (!i) return rej(id, Reason::kUnknownId);
    const uint32_t q = rest[*i].qty;
    rest.erase(rest.begin() + static_cast<long>(*i));
    out.push_back({ExecType::kCancelled, Reason::kUserCancel, id, 0, 0, q, 0});
  }
  void replace(uint64_t id, uint32_t px, uint32_t qty) {
    auto i = find(id);
    if (!i) return rej(id, Reason::kUnknownId);
    if (qty == 0) return rej(id, Reason::kZeroQty);
    if (px == 0) return rej(id, Reason::kBadPrice);
    Rest& r = rest[*i];
    if (px == r.price && qty <= r.qty) {
      r.qty = qty;
      out.push_back({ExecType::kReplaced, Reason::kNone, id, 0, px, qty, qty});
      return;
    }
    const uint32_t owner = r.owner;
    const Side side = r.side;
    rest.erase(rest.begin() + static_cast<long>(*i));
    out.push_back({ExecType::kReplaced, Reason::kNone, id, 0, px, qty, qty});
    run(id, owner, side, OrdType::kLimit, px, qty);
  }
  std::optional<uint32_t> best(Side s) const {
    std::optional<uint32_t> b;
    for (const auto& r : rest)
      if (r.side == s && (!b || (s == Side::kBid ? r.price > *b : r.price < *b))) b = r.price;
    return b;
  }

 private:
  uint64_t seq_ = 0;
  std::optional<size_t> find(uint64_t id) const {
    for (size_t i = 0; i < rest.size(); ++i) if (rest[i].id == id) return i;
    return std::nullopt;
  }
  void rej(uint64_t id, Reason r) { out.push_back({ExecType::kReject, r, id, 0, 0, 0, 0}); }

  // Index of the best resting order on side s: best price, then lowest seq.
  std::optional<size_t> best_contra(Side s) const {
    std::optional<size_t> b;
    for (size_t i = 0; i < rest.size(); ++i) {
      const Rest& r = rest[i];
      if (r.side != s) continue;
      if (!b) { b = i; continue; }
      const Rest& c = rest[*b];
      const bool better = s == Side::kBid ? r.price > c.price : r.price < c.price;
      if (better || (r.price == c.price && r.seq < c.seq)) b = i;
    }
    return b;
  }

  void run(uint64_t id, uint32_t owner, Side side, OrdType type, uint32_t px, uint32_t qty) {
    const Side contra = side == Side::kBid ? Side::kAsk : Side::kBid;
    uint32_t left = qty;
    while (left > 0) {
      auto bi = best_contra(contra);
      if (!bi) break;
      Rest& r = rest[*bi];
      if (type != OrdType::kMarket && (side == Side::kBid ? r.price > px : r.price < px)) break;
      if (owner != 0 && r.owner == owner) {
        out.push_back({ExecType::kCancelled, Reason::kSelfMatch, id, 0, 0, left, 0});
        return;
      }
      const uint32_t q = left < r.qty ? left : r.qty;
      left -= q;
      r.qty -= q;
      const uint64_t rid = r.id;
      const uint32_t rpx = r.price, rleft = r.qty;
      out.push_back({ExecType::kFill, Reason::kNone, rid, id, rpx, q, rleft});
      out.push_back({ExecType::kFill, Reason::kNone, id, rid, rpx, q, left});
      if (rleft == 0) rest.erase(rest.begin() + static_cast<long>(*bi));
    }
    if (left == 0) return;
    if (type == OrdType::kLimit) { rest.push_back({id, owner, side, px, left, seq_++}); return; }
    out.push_back({ExecType::kCancelled,
                   type == OrdType::kIOC ? Reason::kIOCRemainder : Reason::kMarketRemainder, id, 0,
                   0, left, 0});
  }
};

}  // namespace testutil

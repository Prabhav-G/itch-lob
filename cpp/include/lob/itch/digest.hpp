#pragma once
// Verification digest of an ITCH stream, computed from the *decoded* structs.
// The independent Python decoder (python/lobref/decoder.py) computes the same
// digest straight from the wire bytes; the two must agree exactly.
//
// Digest definition (also in docs/VERIFICATION.md):
//   Every field of a message, in spec order, is read as an unsigned integer:
//   integer/price fields as their value, alpha fields as the big-endian integer
//   of their bytes. Field i (0 = Message Type, 1 = Stock Locate, 2 = Tracking
//   Number, 3 = Timestamp, 4.. = body fields) gets weight (i + 1).
//   msg_digest = sum_i (i + 1) * value_i            (mod 2^64)
//   Position weights make a swapped pair of same-width fields change the sum.
//   Per message type and per stock locate we keep count and sum of msg_digest.
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "lob/itch/parser.hpp"

namespace lob::itch {

namespace dg {
inline uint64_t v(char c) { return static_cast<uint8_t>(c); }
inline uint64_t v(uint16_t x) { return x; }
inline uint64_t v(uint32_t x) { return x; }
inline uint64_t v(uint64_t x) { return x; }
template <size_t N>
inline uint64_t v(const std::array<char, N>& a) {
  uint64_t r = 0;
  for (char c : a) r = (r << 8) | static_cast<uint8_t>(c);
  return r;
}
// Weighted sum of header fields followed by body fields.
template <class... Ts>
inline uint64_t fields(const Header& h, const Ts&... body) {
  uint64_t w = 1;
  uint64_t s = w++ * v(h.type);
  s += w++ * v(h.stock_locate);
  s += w++ * v(h.tracking_number);
  s += w++ * v(h.timestamp);
  ((s += w++ * v(body)), ...);
  return s;
}
}  // namespace dg

struct Digest : NullHandler {
  struct Cell { uint64_t count = 0; uint64_t sum = 0; };
  std::array<Cell, 256> by_type{};
  std::vector<Cell> by_locate = std::vector<Cell>(65536);
  std::vector<std::string> symbol = std::vector<std::string>(65536);
  uint64_t last_ts = 0;
  uint64_t ts_decreases = 0;  // timestamp went backwards vs previous message
  uint64_t max_ts = 0;

  // Field sanity counters (printed by itch_stats, not part of the JSON digest).
  // Spec: Price(4) max is 200,000.0000; side is 'B' or 'S'; ts < 24h.
  static constexpr uint32_t kMaxPrice4 = 2'000'000'000u;
  static constexpr uint64_t kDayNs = 86'400'000'000'000ull;
  uint64_t bad_side = 0, bad_price = 0, bad_ts = 0;
  // Completeness: a full ITCH day ends with System Event 'C' (End of Messages).
  char last_type = 0, last_event_code = 0;
  void check_order(char side, uint32_t price) {
    bad_side += (side != 'B' && side != 'S');
    bad_price += price > kMaxPrice4;
  }

  void add(const Header& h, uint64_t d) {
    last_type = h.type;
    bad_ts += h.timestamp >= kDayNs;
    auto& t = by_type[static_cast<uint8_t>(h.type)];
    ++t.count; t.sum += d;
    auto& l = by_locate[h.stock_locate];
    ++l.count; l.sum += d;
    if (h.timestamp < last_ts) ++ts_decreases;
    last_ts = h.timestamp;
    if (h.timestamp > max_ts) max_ts = h.timestamp;
  }

  using NullHandler::on;
  void on(const SystemEvent& m) {
    add(m.h, dg::fields(m.h, m.event_code));
    last_event_code = m.event_code;
  }
  void on(const StockDirectory& m) {
    std::string s(m.stock.data(), m.stock.size());
    while (!s.empty() && s.back() == ' ') s.pop_back();
    // Keep JSON output safe on arbitrary bytes: same rule as the Python side.
    for (char& c : s)
      if (c < 0x20 || c > 0x7e || c == '"' || c == '\\') c = '?';
    symbol[m.h.stock_locate] = s;
    add(m.h, dg::fields(m.h, m.stock, m.market_category, m.financial_status, m.round_lot_size,
                        m.round_lots_only, m.issue_classification, m.issue_subtype,
                        m.authenticity, m.short_sale_threshold, m.ipo_flag,
                        m.luld_ref_price_tier, m.etp_flag, m.etp_leverage_factor,
                        m.inverse_indicator));
  }
  void on(const StockTradingAction& m) {
    add(m.h, dg::fields(m.h, m.stock, m.trading_state, m.reserved, m.reason));
  }
  void on(const RegShoRestriction& m) { add(m.h, dg::fields(m.h, m.stock, m.reg_sho_action)); }
  void on(const MarketParticipantPosition& m) {
    add(m.h, dg::fields(m.h, m.mpid, m.stock, m.primary_market_maker, m.market_maker_mode,
                        m.market_participant_state));
  }
  void on(const MwcbDeclineLevel& m) { add(m.h, dg::fields(m.h, m.level1, m.level2, m.level3)); }
  void on(const MwcbStatus& m) { add(m.h, dg::fields(m.h, m.breached_level)); }
  void on(const IpoQuotingPeriodUpdate& m) {
    add(m.h, dg::fields(m.h, m.stock, m.ipo_quotation_release_time,
                        m.ipo_quotation_release_qualifier, m.ipo_price));
  }
  void on(const LuldAuctionCollar& m) {
    add(m.h, dg::fields(m.h, m.stock, m.reference_price, m.upper_price, m.lower_price,
                        m.extension));
  }
  void on(const OperationalHalt& m) {
    add(m.h, dg::fields(m.h, m.stock, m.market_code, m.operational_halt_action));
  }
  void on(const AddOrder& m) {
    check_order(m.side, m.price);
    add(m.h, dg::fields(m.h, m.order_ref, m.side, m.shares, m.stock, m.price));
  }
  void on(const AddOrderMpid& m) {
    check_order(m.side, m.price);
    add(m.h, dg::fields(m.h, m.order_ref, m.side, m.shares, m.stock, m.price, m.attribution));
  }
  void on(const OrderExecuted& m) {
    add(m.h, dg::fields(m.h, m.order_ref, m.executed_shares, m.match_number));
  }
  void on(const OrderExecutedWithPrice& m) {
    add(m.h, dg::fields(m.h, m.order_ref, m.executed_shares, m.match_number, m.printable,
                        m.execution_price));
  }
  void on(const OrderCancel& m) { add(m.h, dg::fields(m.h, m.order_ref, m.cancelled_shares)); }
  void on(const OrderDelete& m) { add(m.h, dg::fields(m.h, m.order_ref)); }
  void on(const OrderReplace& m) {
    add(m.h, dg::fields(m.h, m.original_order_ref, m.new_order_ref, m.shares, m.price));
  }
  void on(const Trade& m) {
    check_order(m.side, m.price);
    add(m.h, dg::fields(m.h, m.order_ref, m.side, m.shares, m.stock, m.price, m.match_number));
  }
  void on(const CrossTrade& m) {
    add(m.h, dg::fields(m.h, m.shares, m.stock, m.cross_price, m.match_number, m.cross_type));
  }
  void on(const BrokenTrade& m) { add(m.h, dg::fields(m.h, m.match_number)); }
  void on(const Noii& m) {
    add(m.h, dg::fields(m.h, m.paired_shares, m.imbalance_shares, m.imbalance_direction, m.stock,
                        m.far_price, m.near_price, m.current_reference_price, m.cross_type,
                        m.price_variation_indicator));
  }
  void on(const RetailInterest& m) { add(m.h, dg::fields(m.h, m.stock, m.interest_flag)); }
  void on(const DlcrPriceDiscovery& m) {
    add(m.h, dg::fields(m.h, m.stock, m.open_eligibility_status, m.min_allowable_price,
                        m.max_allowable_price, m.near_execution_price, m.near_execution_time,
                        m.lower_price_range_collar, m.upper_price_range_collar));
  }

  // Deterministic JSON: keys sorted, u64 values as decimal strings.
  void write_json(std::FILE* out, const ParseResult& r) const {
    std::fprintf(out, "{\n  \"status\": %d,\n  \"messages\": \"%llu\",\n  \"bytes\": \"%llu\",\n",
                 static_cast<int>(r.status), static_cast<unsigned long long>(r.messages),
                 static_cast<unsigned long long>(r.consumed));
    std::fprintf(out, "  \"ts_decreases\": \"%llu\",\n  \"max_ts\": \"%llu\",\n",
                 static_cast<unsigned long long>(ts_decreases),
                 static_cast<unsigned long long>(max_ts));
    std::fprintf(out, "  \"by_type\": {");
    bool first = true;
    for (int t = 0; t < 256; ++t) {
      if (!by_type[static_cast<size_t>(t)].count) continue;
      std::fprintf(out, "%s\n    \"%c\": [\"%llu\", \"%llu\"]", first ? "" : ",", t,
                   static_cast<unsigned long long>(by_type[static_cast<size_t>(t)].count),
                   static_cast<unsigned long long>(by_type[static_cast<size_t>(t)].sum));
      first = false;
    }
    std::fprintf(out, "\n  },\n  \"by_locate\": {");
    first = true;
    for (size_t l = 0; l < by_locate.size(); ++l) {
      if (!by_locate[l].count) continue;
      std::fprintf(out, "%s\n    \"%zu\": [\"%s\", \"%llu\", \"%llu\"]", first ? "" : ",", l,
                   symbol[l].c_str(), static_cast<unsigned long long>(by_locate[l].count),
                   static_cast<unsigned long long>(by_locate[l].sum));
      first = false;
    }
    std::fprintf(out, "\n  }\n}\n");
  }
};

}  // namespace lob::itch

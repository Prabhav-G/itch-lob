// fifo_check: test, on real data, how Nasdaq assigns time priority after an
// Order Replace (U). The ITCH spec doesn't state it. Each displayed order gets a
// priority sequence number under three hypotheses:
//   a   replace = new arrival (new priority)
//   b1  same-price replace with size <= old keeps the original priority
//   b2  any same-price replace keeps the original priority
// For every execution (E, C) of a resting order we check whether some OTHER
// order resting at the same price/side has an EARLIER priority under each
// hypothesis (a FIFO violation). The hypothesis that matches the exchange
// should show ~0 violations in continuous trading.
//
//   fifo_check <file|.gz>
#include <cstdio>
#include <exception>
#include <memory>
#include <unordered_map>
#include <vector>

#include "lob/book/fast_book.hpp"
#include "lob/io/input.hpp"

namespace {

struct Pri { uint64_t a, b1, b2; };

struct Check : lob::book::OpenVecBook {
  using Base = lob::book::OpenVecBook;
  using Base::on;
  uint64_t seq = 0;
  std::unordered_map<uint64_t, Pri> pri;
  std::vector<char> state = std::vector<char>(65536, '?');
  uint64_t execs = 0, execs_T = 0;
  uint64_t viol[3] = {}, viol_T[3] = {};
  uint64_t u_total = 0, u_same_px = 0, u_same_px_down = 0;
  // violations under (a) where the older order in front was itself a replace
  uint64_t viol_a_from_replace = 0;
  // breakdown of hypothesis (a) violations
  uint64_t execs_by_type[2] = {}, viol_a_by_type[2] = {};  // 0 = E, 1 = C
  uint64_t execs_by_hour[24] = {}, viol_a_by_hour[24] = {};
  uint64_t viol_a_front_is_F = 0, viol_a_front_is_A = 0;
  std::unordered_map<uint64_t, bool> is_mpid;  // ref -> added via F (attributed)
  std::unordered_map<uint64_t, bool> is_replace_new;

  Check() : Base(size_t{1} << 23) { pri.reserve(1u << 23); }

  void on(const lob::itch::StockTradingAction& m) { state[m.h.stock_locate] = m.trading_state; Base::on(m); }
  void on(const lob::itch::AddOrder& m) { pri[m.order_ref] = {seq, seq, seq}; ++seq; Base::on(m); }
  void on(const lob::itch::AddOrderMpid& m) { pri[m.order_ref] = {seq, seq, seq}; ++seq; is_mpid[m.order_ref] = true; Base::on(m); }
  void on(const lob::itch::OrderReplace& m) {
    const lob::book::PoolOrder* o = find(m.original_order_ref);
    auto it = pri.find(m.original_order_ref);
    if (o && it != pri.end()) {
      ++u_total;
      const bool same = o->price == m.price;
      const bool down = same && m.shares <= o->shares;
      u_same_px += same;
      u_same_px_down += down;
      Pri p{seq, down ? it->second.b1 : seq, same ? it->second.b2 : seq};
      ++seq;
      pri.erase(it);
      pri[m.new_order_ref] = p;
      is_replace_new[m.new_order_ref] = true;
    }
    is_replace_new.erase(m.original_order_ref);
    Base::on(m);
  }
  void on(const lob::itch::OrderDelete& m) { Base::on(m); gone(m.order_ref); }
  void on(const lob::itch::OrderCancel& m) { Base::on(m); gone(m.order_ref); }
  void on(const lob::itch::OrderExecuted& m) { exec(m.h.stock_locate, m.order_ref, 0, m.h.timestamp); Base::on(m); gone(m.order_ref); }
  void on(const lob::itch::OrderExecutedWithPrice& m) { exec(m.h.stock_locate, m.order_ref, 1, m.h.timestamp); Base::on(m); gone(m.order_ref); }

  void gone(uint64_t ref) {
    if (!find(ref)) { pri.erase(ref); is_replace_new.erase(ref); is_mpid.erase(ref); }
  }

  void exec(uint16_t loc, uint64_t ref, int type, uint64_t ts) {
    const lob::book::PoolOrder* o = find(ref);
    auto it = pri.find(ref);
    if (!o || it == pri.end()) return;
    ++execs;
    const bool T = state[loc] == 'T';
    execs_T += T;
    const auto& st = stock(loc);
    const auto refs = o->side == lob::book::Side::kBid ? fifo_of(st.bids, o->price) : fifo_of(st.asks, o->price);
    bool v[3] = {false, false, false};
    bool front_is_replace = false, front_is_F = false, front_is_A = false;
    for (uint64_t r : refs) {
      if (r == ref) continue;
      auto p = pri.find(r);
      if (p == pri.end()) continue;
      if (p->second.a < it->second.a) {
        v[0] = true;
        if (is_replace_new.count(r)) front_is_replace = true;
        else if (is_mpid.count(r)) front_is_F = true;
        else front_is_A = true;
      }
      if (p->second.b1 < it->second.b1) v[1] = true;
      if (p->second.b2 < it->second.b2) v[2] = true;
    }
    for (int k = 0; k < 3; ++k) { viol[k] += v[k]; if (T) viol_T[k] += v[k]; }
    if (v[0] && front_is_replace) ++viol_a_from_replace;
    if (v[0] && front_is_F) ++viol_a_front_is_F;
    if (v[0] && front_is_A) ++viol_a_front_is_A;
    const int hr = static_cast<int>(ts / 3'600'000'000'000ull);
    ++execs_by_type[type]; viol_a_by_type[type] += v[0];
    ++execs_by_hour[hr]; viol_a_by_hour[hr] += v[0];
  }
};

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) { std::fprintf(stderr, "usage: %s <file>\n", argv[0]); return 2; }
  auto c = std::make_unique<Check>();
  try {
    lob::io::parse_file(argv[1], *c);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "ERROR: %s\n", e.what());
    return 1;
  }
  std::printf("replaces=%llu same_price=%llu same_price_size_down=%llu\n", (unsigned long long)c->u_total,
              (unsigned long long)c->u_same_px, (unsigned long long)c->u_same_px_down);
  std::printf("executions of displayed orders=%llu (while symbol in state T: %llu)\n",
              (unsigned long long)c->execs, (unsigned long long)c->execs_T);
  const char* names[3] = {"a  (replace = new arrival)", "b1 (same-price size-down keeps priority)",
                          "b2 (same-price replace keeps priority)"};
  for (int k = 0; k < 3; ++k)
    std::printf("FIFO violations %s: all=%llu in_T=%llu\n", names[k], (unsigned long long)c->viol[k],
                (unsigned long long)c->viol_T[k]);
  std::printf("violations under (a) where an older order in front was itself a replace: %llu\n",
              (unsigned long long)c->viol_a_from_replace);
  std::printf("(a) violations by execution type: E %llu of %llu, C %llu of %llu\n",
              (unsigned long long)c->viol_a_by_type[0], (unsigned long long)c->execs_by_type[0],
              (unsigned long long)c->viol_a_by_type[1], (unsigned long long)c->execs_by_type[1]);
  std::printf("(a) violations where an older order in front was: a replace %llu, an attributed add (F) %llu, an unattributed add (A) %llu (not exclusive)\n",
              (unsigned long long)c->viol_a_from_replace, (unsigned long long)c->viol_a_front_is_F,
              (unsigned long long)c->viol_a_front_is_A);
  std::printf("(a) violations by hour (ET): hour executions violations rate\n");
  for (int h = 0; h < 24; ++h)
    if (c->execs_by_hour[h])
      std::printf("  %02d  %10llu %9llu  %.4f\n", h, (unsigned long long)c->execs_by_hour[h],
                  (unsigned long long)c->viol_a_by_hour[h],
                  static_cast<double>(c->viol_a_by_hour[h]) / static_cast<double>(c->execs_by_hour[h]));
  return 0;
}

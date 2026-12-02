// ticker_stats: per-stock statistics over one ITCH day, for choosing the M5
// research tickers from measured data (the dev day, which is excluded from
// the research itself).
//
//   ticker_stats <file|.gz> --csv out.csv [--open-ns N] [--close-ns N]
//
// Per symbol, over regular hours [open, close) (defaults 09:30 and 16:00):
//   messages       all messages carrying the symbol's locate (whole day)
//   adds, cancels  A/F adds; X partial cancels + D deletes (whole day)
//   exec_shares    shares executed in regular hours: E + C (displayed) + P (hidden)
//   notional_usd   executed notional in regular hours, in dollars
//   spread_ticks   time-weighted mean of (ask - bid) / $0.01 while both sides
//                  are present and not crossed
//   one_tick_frac  fraction of that time the spread is exactly one cent
//   depth_shares   time-weighted mean of (bid shares + ask shares) at the touch
//   mid_usd        time-weighted mean mid
//   two_sided_frac fraction of regular hours with an uncrossed two-sided quote
// Time weighting: the top of book after each message holds until the next
// message for that symbol (or the close).
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <string>
#include <vector>

#include "lob/book/fast_book.hpp"
#include "lob/io/input.hpp"

namespace {

struct S {
  std::string sym;
  uint64_t messages = 0, adds = 0, cancels = 0, exec_shares = 0;
  double notional = 0;
  uint64_t last_t = 0;
  bool live = false;  // last_t is inside regular hours
  lob::book::TopOfBook top{};
  double t_two = 0, w_spread = 0, t_one = 0, w_depth = 0, w_mid = 0;
};

struct Stats {
  lob::book::OpenVecBook book;
  std::vector<S> s = std::vector<S>(65536);
  uint64_t open_ns, close_ns;

  // Credit the quote that held since the symbol's last message, up to t.
  void accrue(S& x, uint64_t t) {
    const uint64_t a = std::max(x.last_t, open_ns), b = std::min(t, close_ns);
    if (b > a && x.top.bid_px && x.top.ask_px && x.top.ask_px > x.top.bid_px) {
      const double dt = static_cast<double>(b - a) / 1e9;
      const double spr = (x.top.ask_px - x.top.bid_px) / 100.0;
      x.t_two += dt;
      x.w_spread += spr * dt;
      if (x.top.ask_px - x.top.bid_px == 100) x.t_one += dt;
      x.w_depth += static_cast<double>(x.top.bid_sh + x.top.ask_sh) * dt;
      x.w_mid += (x.top.bid_px + x.top.ask_px) / 2.0 / 1e4 * dt;
    }
    x.last_t = t;
  }
  bool regular(uint64_t t) const { return t >= open_ns && t < close_ns; }

  template <class M>
  void on(const M& m) { on_generic(m); }
  template <class M> void count(S&, const M&) {}
  void count(S& x, const lob::itch::AddOrder&) { ++x.adds; }
  void count(S& x, const lob::itch::AddOrderMpid&) { ++x.adds; }
  void count(S& x, const lob::itch::OrderCancel&) { ++x.cancels; }
  void count(S& x, const lob::itch::OrderDelete&) { ++x.cancels; }
  void exec(S& x, uint64_t t, uint32_t sh, uint32_t px) {
    if (!regular(t)) return;
    x.exec_shares += sh;
    x.notional += static_cast<double>(sh) * px / 1e4;
  }
  // Executions: price from the resting order before the book applies them.
  void on(const lob::itch::OrderExecuted& m) {
    S& x = s[m.h.stock_locate];
    const auto* o = book.find(m.order_ref);
    if (o) exec(x, m.h.timestamp, m.executed_shares, o->price);
    on_generic(m);
  }
  void on(const lob::itch::OrderExecutedWithPrice& m) {
    exec(s[m.h.stock_locate], m.h.timestamp, m.executed_shares, m.execution_price);
    on_generic(m);
  }
  void on(const lob::itch::Trade& m) {
    exec(s[m.h.stock_locate], m.h.timestamp, m.shares, m.price);
    on_generic(m);
  }
  void on(const lob::itch::StockDirectory& m) {
    std::string sym(m.stock.data(), m.stock.size());
    while (!sym.empty() && sym.back() == ' ') sym.pop_back();
    s[m.h.stock_locate].sym = sym;
    on_generic(m);
  }
  template <class M>
  void on_generic(const M& m) {
    S& x = s[m.h.stock_locate];
    accrue(x, m.h.timestamp);
    book.on(m);
    ++x.messages;
    count(x, m);
    x.top = book.top(m.h.stock_locate);
  }
  void finish() {
    for (auto& x : s) accrue(x, close_ns);
  }
};

}  // namespace

int main(int argc, char** argv) {
  std::string path, csv;
  uint64_t open_ns = 34'200'000'000'000ull, close_ns = 57'600'000'000'000ull;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--csv") == 0 && i + 1 < argc) csv = argv[++i];
    else if (std::strcmp(argv[i], "--open-ns") == 0 && i + 1 < argc) open_ns = std::stoull(argv[++i]);
    else if (std::strcmp(argv[i], "--close-ns") == 0 && i + 1 < argc) close_ns = std::stoull(argv[++i]);
    else path = argv[i];
  }
  if (path.empty() || csv.empty()) {
    std::fprintf(stderr, "usage: %s <file|.gz> --csv out.csv [--open-ns N] [--close-ns N]\n", argv[0]);
    return 2;
  }
  auto st = std::make_unique<Stats>();
  st->open_ns = open_ns;
  st->close_ns = close_ns;
  lob::itch::ParseResult r;
  try {
    r = lob::io::parse_file(path, *st);
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "ERROR: %s\n", ex.what());
    return 1;
  }
  if (r.status != lob::itch::ParseStatus::kOk) { std::fprintf(stderr, "parse error\n"); return 1; }
  st->finish();
  std::FILE* f = std::fopen(csv.c_str(), "w");
  if (!f) { std::perror("fopen"); return 1; }
  const double hours = static_cast<double>(close_ns - open_ns) / 1e9;
  std::fprintf(f, "locate,symbol,messages,adds,cancels,exec_shares,notional_usd,spread_ticks,one_tick_frac,"
                  "depth_shares,mid_usd,two_sided_frac\n");
  size_t n = 0;
  for (size_t l = 0; l < st->s.size(); ++l) {
    const S& x = st->s[l];
    if (x.sym.empty() || x.messages == 0) continue;
    const double t = x.t_two;
    std::fprintf(f, "%zu,%s,%llu,%llu,%llu,%llu,%.0f,%.4f,%.4f,%.1f,%.4f,%.4f\n", l, x.sym.c_str(),
                 (unsigned long long)x.messages, (unsigned long long)x.adds, (unsigned long long)x.cancels,
                 (unsigned long long)x.exec_shares, x.notional, t > 0 ? x.w_spread / t : NAN,
                 t > 0 ? x.t_one / t : NAN, t > 0 ? x.w_depth / t : NAN, t > 0 ? x.w_mid / t : NAN, t / hours);
    ++n;
  }
  std::fclose(f);
  std::printf("ticker_stats: %llu messages, %zu symbols -> %s (regular hours %llu..%llu ns)\n",
              (unsigned long long)r.messages, n, csv.c_str(), (unsigned long long)open_ns,
              (unsigned long long)close_ns);
  return 0;
}

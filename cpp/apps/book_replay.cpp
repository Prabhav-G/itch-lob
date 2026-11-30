// book_replay: rebuild the full order-level book for every symbol from an
// ITCH 5.0 file (raw or .gz) and report counters, anomalies and end-of-day
// invariant check.
//
//   book_replay <file> [--no-invariants]
#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <exception>
#include <vector>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>

#include "lob/book/order_book.hpp"
#include "lob/io/input.hpp"

namespace {
// Wraps the book to attribute crossed/locked updates to time of day (30-min
// buckets) and symbol, so they can be explained rather than ignored.
struct Diag : lob::book::OrderBook {
  using lob::book::OrderBook::on;
  uint64_t crossed_by_bucket[48] = {};
  std::vector<uint64_t> crossed_by_locate = std::vector<uint64_t>(65536);
  std::vector<std::string> symbol = std::vector<std::string>(65536);
  // Trading state per locate from 'H' messages ('T' trading, 'H' halted,
  // 'P' paused, 'Q' quotation only). Unknown until the first 'H'.
  std::vector<char> state = std::vector<char>(65536, '?');
  uint64_t crossed_by_state[256] = {};
  struct Ex { uint64_t ts; uint16_t loc; uint64_t since; };
  std::vector<Ex> t_examples;  // crossed while 'T', more than 10 ms after a resume
  uint64_t t_within_10ms = 0;
  std::vector<uint64_t> last_resume_ts = std::vector<uint64_t>(65536, 0);
  // State the symbol was in just before its last switch to 'T' ('?' = no
  // earlier 'H' message that day, i.e. the day's first trading-state message).
  std::vector<char> resumed_from = std::vector<char>(65536, '?');
  uint64_t t_within_10ms_from[256] = {};
  void on(const lob::itch::StockTradingAction& m) {
    if (m.trading_state == 'T' && state[m.h.stock_locate] != 'T') {
      last_resume_ts[m.h.stock_locate] = m.h.timestamp;
      resumed_from[m.h.stock_locate] = state[m.h.stock_locate];
    }
    state[m.h.stock_locate] = m.trading_state;
  }
  void after(const lob::itch::Header& h, uint64_t before) {
    const uint64_t d = counters().crossed_after_update - before;
    if (!d) return;
    crossed_by_state[static_cast<uint8_t>(state[h.stock_locate])] += d;
    if (state[h.stock_locate] == 'T') {
      const uint64_t since = last_resume_ts[h.stock_locate] ? h.timestamp - last_resume_ts[h.stock_locate] : ~0ull;
      if (since < 10'000'000ull) {  // within 10 ms of switching to 'T'
        t_within_10ms += d;
        t_within_10ms_from[static_cast<uint8_t>(resumed_from[h.stock_locate])] += d;
      }
      else if (t_examples.size() < 15) t_examples.push_back({h.timestamp, h.stock_locate, since});
    }
    crossed_by_bucket[h.timestamp / 1'800'000'000'000ull] += d;
    crossed_by_locate[h.stock_locate] += d;
  }
  void on(const lob::itch::StockDirectory& m) {
    std::string s(m.stock.data(), 8);
    while (!s.empty() && s.back() == ' ') s.pop_back();
    symbol[m.h.stock_locate] = s;
  }
  void on(const lob::itch::AddOrder& m) { auto b = counters().crossed_after_update; OrderBook::on(m); after(m.h, b); }
  void on(const lob::itch::AddOrderMpid& m) { auto b = counters().crossed_after_update; OrderBook::on(m); after(m.h, b); }
  void on(const lob::itch::OrderReplace& m) { auto b = counters().crossed_after_update; OrderBook::on(m); after(m.h, b); }
};
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s <itch file|.gz> [--no-invariants]\n", argv[0]);
    return 2;
  }
  bool invariants = true;
  for (int i = 2; i < argc; ++i)
    if (std::strcmp(argv[i], "--no-invariants") == 0) invariants = false;

  auto book = std::make_unique<Diag>();
  const auto t0 = std::chrono::steady_clock::now();
  lob::itch::ParseResult r;
  try {
    r = lob::io::parse_file(argv[1], *book);
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "ERROR: %s\n", ex.what());
    return 1;
  }
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

  const auto& c = book->counters();
  const auto& e = book->errors();
  std::printf("file: %s\nparse status: %d (0=ok)\nmessages: %llu\n", argv[1],
              static_cast<int>(r.status), static_cast<unsigned long long>(r.messages));
  std::printf("wall time: %.3f s (single run, includes I/O; not a benchmark)\n", secs);
  std::printf("adds=%llu executes=%llu executes_with_price=%llu cancels=%llu deletes=%llu "
              "replaces=%llu\nhidden_trades=%llu cross_trades=%llu broken_trades=%llu "
              "executed_shares=%llu\n",
              (unsigned long long)c.adds, (unsigned long long)c.executes,
              (unsigned long long)c.executes_with_price, (unsigned long long)c.cancels,
              (unsigned long long)c.deletes, (unsigned long long)c.replaces,
              (unsigned long long)c.hidden_trades, (unsigned long long)c.cross_trades,
              (unsigned long long)c.broken_trades, (unsigned long long)c.executed_shares);
  std::printf("live_orders_end=%llu peak_live_orders=%llu\n",
              (unsigned long long)book->live_orders(), (unsigned long long)c.peak_live_orders);
  std::printf("crossed_after_update=%llu locked_after_update=%llu\n",
              (unsigned long long)c.crossed_after_update, (unsigned long long)c.locked_after_update);
  std::printf("ERRORS: unknown_ref=%llu duplicate_ref=%llu over_execute=%llu over_cancel=%llu "
              "bad_side=%llu locate_mismatch=%llu total=%llu\n",
              (unsigned long long)e.unknown_ref, (unsigned long long)e.duplicate_ref,
              (unsigned long long)e.over_execute, (unsigned long long)e.over_cancel,
              (unsigned long long)e.bad_side, (unsigned long long)e.locate_mismatch,
              (unsigned long long)e.any());
  std::printf("crossed updates by 30-min bucket (ET):\n");
  for (int i = 0; i < 48; ++i)
    if (book->crossed_by_bucket[i])
      std::printf("  %02d:%02d  %llu\n", i / 2, (i % 2) * 30,
                  (unsigned long long)book->crossed_by_bucket[i]);
  std::printf("crossed updates by symbol trading state at the time:\n");
  for (int i = 0; i < 256; ++i)
    if (book->crossed_by_state[i])
      std::printf("  state '%c': %llu\n", i, (unsigned long long)book->crossed_by_state[i]);
  std::printf("crossed while 'T' within 10 ms of a resume to 'T': %llu\n",
              (unsigned long long)book->t_within_10ms);
  for (int i = 0; i < 256; ++i)
    if (book->t_within_10ms_from[i])
      std::printf("  of which switched to 'T' from state '%c': %llu\n", i,
                  (unsigned long long)book->t_within_10ms_from[i]);
  std::printf("crossed while 'T' otherwise (first %zu shown; time, symbol, ms since resume or 'never'):\n",
              book->t_examples.size());
  for (auto& x : book->t_examples) {
    char since[32];
    if (x.since == ~0ull) std::snprintf(since, sizeof since, "never halted");
    else std::snprintf(since, sizeof since, "%.3f ms", static_cast<double>(x.since) / 1e6);
    std::printf("  %02llu:%02llu:%06.3f %-6s %s\n", (unsigned long long)(x.ts / 3600000000000ull),
                (unsigned long long)(x.ts / 60000000000ull % 60), static_cast<double>(x.ts % 60000000000ull) / 1e9,
                book->symbol[x.loc].c_str(), since);
  }
  std::vector<std::pair<uint64_t, size_t>> top;
  size_t n_sym = 0;
  for (size_t l = 0; l < 65536; ++l)
    if (book->crossed_by_locate[l]) { top.push_back({book->crossed_by_locate[l], l}); ++n_sym; }
  std::sort(top.rbegin(), top.rend());
  std::printf("symbols with crossed updates: %zu; top 10:\n", n_sym);
  for (size_t i = 0; i < top.size() && i < 10; ++i)
    std::printf("  %-8s %llu\n", book->symbol[top[i].second].c_str(), (unsigned long long)top[i].first);
  rusage ru{};
  getrusage(RUSAGE_SELF, &ru);
#if defined(__APPLE__)
  const double rss_mb = static_cast<double>(ru.ru_maxrss) / (1024.0 * 1024.0);  // bytes on macOS
#else
  const double rss_mb = static_cast<double>(ru.ru_maxrss) / 1024.0;  // kilobytes on Linux
#endif
  std::printf("peak_rss_MB=%.1f\n", rss_mb);
  if (invariants) {
    const auto ti = std::chrono::steady_clock::now();
    const bool ok = book->check_invariants();
    // Note: at end of day the book is normally empty, so this check is weak;
    // book_bench digest mode runs the same check mid-day with millions live.
    std::printf("end_of_day_invariants=%s (%.1f s, %zu live orders checked)\n", ok ? "PASS" : "FAIL",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - ti).count(),
                book->live_orders());
    if (!ok) return 1;
  }
  return (r.status == lob::itch::ParseStatus::kOk && e.any() == 0) ? 0 : 1;
}

// ofi_grid: per-second quotes and order-flow imbalance for chosen symbols over
// one ITCH day (M5; definitions in lob/research/ofi.hpp and
// research/prereg/EVAL_PLAN.md section 2).
//
//   ofi_grid <file|.gz> --symbols SPY,NVDA,... --csv out.csv [--first-s N] [--last-s N]
//            [--spread out.csv]
//
// --spread writes, per symbol, the time-weighted mean spread in ticks over the
// rows t in (09:45:00, 15:45:00] (valid quote time only; EVAL_PLAN sections 1 and 5):
//   symbol,spread_ticks,valid_s
//
// Default grid: whole seconds 09:30:01 .. 16:00:00 (rows cover (t-1 s, t]).
// One CSV row per symbol per second:
//   symbol,t,bid,ask,bid_sh,ask_sh,ofi,events,invalid,depth_ns,valid_ns
// Prices in ITCH units (1e-4 $). Quotes are Nasdaq displayed best bid/ask.
#include <cstdio>
#include <cstring>
#include <exception>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "lob/book/fast_book.hpp"
#include "lob/io/input.hpp"
#include "lob/research/ofi.hpp"

using lob::research::Grid;
using lob::research::Quote;

namespace {

struct Handler {
  lob::book::OpenVecBook book;
  std::set<std::string> want;
  uint64_t first_s, last_s;
  std::vector<int> slot = std::vector<int>(65536, -1);
  std::vector<std::string> names;
  std::vector<std::unique_ptr<Grid>> grids;
  uint64_t last_ts = 0, out_of_order = 0;

  template <class M>
  void on(const M& m) {
    book.on(m);
    const int k = slot[m.h.stock_locate];
    if (k < 0) return;
    if (m.h.timestamp < last_ts) ++out_of_order;
    last_ts = m.h.timestamp;
    const auto t = book.top(m.h.stock_locate);
    grids[static_cast<size_t>(k)]->on_quote(m.h.timestamp, Quote{t.bid_px, t.ask_px, t.bid_sh, t.ask_sh});
  }
  void on(const lob::itch::StockDirectory& m) {
    book.on(m);
    std::string s(m.stock.data(), m.stock.size());
    while (!s.empty() && s.back() == ' ') s.pop_back();
    if (want.count(s) && slot[m.h.stock_locate] < 0) {
      slot[m.h.stock_locate] = static_cast<int>(names.size());
      names.push_back(s);
      grids.push_back(std::make_unique<Grid>(first_s, last_s));
    }
  }
};

}  // namespace

int main(int argc, char** argv) {
  std::string path, csv, syms, spread_csv;
  uint64_t first_s = 34201, last_s = 57600;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--symbols") == 0 && i + 1 < argc) syms = argv[++i];
    else if (std::strcmp(argv[i], "--csv") == 0 && i + 1 < argc) csv = argv[++i];
    else if (std::strcmp(argv[i], "--spread") == 0 && i + 1 < argc) spread_csv = argv[++i];
    else if (std::strcmp(argv[i], "--first-s") == 0 && i + 1 < argc) first_s = std::stoull(argv[++i]);
    else if (std::strcmp(argv[i], "--last-s") == 0 && i + 1 < argc) last_s = std::stoull(argv[++i]);
    else path = argv[i];
  }
  if (path.empty() || csv.empty() || syms.empty() || last_s < first_s) {
    std::fprintf(stderr, "usage: %s <file|.gz> --symbols A,B --csv out.csv [--first-s N] [--last-s N]\n", argv[0]);
    return 2;
  }
  auto h = std::make_unique<Handler>();
  h->first_s = first_s;
  h->last_s = last_s;
  size_t a = 0;
  while (a <= syms.size()) {
    const size_t b = syms.find(',', a);
    h->want.insert(syms.substr(a, b == std::string::npos ? std::string::npos : b - a));
    if (b == std::string::npos) break;
    a = b + 1;
  }
  lob::itch::ParseResult r;
  try {
    r = lob::io::parse_file(path, *h);
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "ERROR: %s\n", ex.what());
    return 1;
  }
  if (r.status != lob::itch::ParseStatus::kOk) { std::fprintf(stderr, "parse error\n"); return 1; }
  if (h->names.size() != h->want.size()) {
    std::fprintf(stderr, "ERROR: found %zu of %zu symbols\n", h->names.size(), h->want.size());
    return 1;
  }
  std::FILE* f = std::fopen(csv.c_str(), "w");
  if (!f) { std::perror("fopen"); return 1; }
  std::fprintf(f, "symbol,t,bid,ask,bid_sh,ask_sh,ofi,events,invalid,depth_ns,valid_ns\n");
  uint64_t events = 0, invalid = 0;
  for (size_t k = 0; k < h->names.size(); ++k) {
    h->grids[k]->finish();
    const auto& rows = h->grids[k]->rows();
    for (size_t i = 0; i < rows.size(); ++i) {
      const auto& x = rows[i];
      events += x.events;
      invalid += x.invalid;
      std::fprintf(f, "%s,%llu,%u,%u,%llu,%llu,%lld,%u,%u,%.0f,%llu\n", h->names[k].c_str(),
                   (unsigned long long)(first_s + i), x.q.bid_px, x.q.ask_px, (unsigned long long)x.q.bid_sh,
                   (unsigned long long)x.q.ask_sh, (long long)x.ofi, x.events, x.invalid, x.depth_ns,
                   (unsigned long long)x.valid_ns);
    }
  }
  std::fclose(f);
  if (!spread_csv.empty()) {
    constexpr uint64_t kFrom = 9 * 3600 + 45 * 60, kTo = 15 * 3600 + 45 * 60;  // rows (kFrom, kTo]
    if (first_s > kFrom + 1 || last_s < kTo) { std::fprintf(stderr, "ERROR: grid does not cover the window\n"); return 1; }
    std::FILE* g = std::fopen(spread_csv.c_str(), "w");
    if (!g) { std::perror("fopen"); return 1; }
    std::fprintf(g, "symbol,spread_ticks,valid_s\n");
    for (size_t k = 0; k < h->names.size(); ++k) {
      double sp = 0, valid = 0;
      for (uint64_t t = kFrom + 1; t <= kTo; ++t) {
        const auto& x = h->grids[k]->rows()[t - first_s];
        sp += x.spread_ns;
        valid += static_cast<double>(x.valid_ns);
      }
      std::fprintf(g, "%s,%.17g,%.9f\n", h->names[k].c_str(), valid > 0 ? sp / valid / 100.0 : 0.0, valid / 1e9);
    }
    std::fclose(g);
  }
  std::printf("ofi_grid: %llu messages, %zu symbols, %llu seconds each, %llu quote-change events in the grid "
              "(%llu with an invalid quote), out_of_order=%llu -> %s\n",
              (unsigned long long)r.messages, h->names.size(), (unsigned long long)(last_s - first_s + 1),
              (unsigned long long)events, (unsigned long long)invalid, (unsigned long long)h->out_of_order,
              csv.c_str());
  return h->out_of_order == 0 ? 0 : 1;
}

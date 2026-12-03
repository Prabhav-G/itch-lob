// volume_curve: historical intraday volume curves for the VWAP algorithm (M4d).
//
//   volume_curve <day1> [<day2> ...] --symbols A,B,... --out curve.csv [--bins bins.csv]
//
// For each day and symbol, executed shares per 1-minute bin from 09:30:00 to
// 16:00:00 (390 bins; bin k covers [09:30 + k min, 09:30 + k+1 min)). Executed
// shares are counted exactly as the simulator's market volume
// (Simulator::traded_volume): E and C executions and P (hidden) trades; Q
// crosses are not counted. Each day's bins are divided by that day's total in
// the 390 bins, the days are averaged with equal weight, and the cumulative sum
// is written:
//   curve.csv  symbol,t0_ns,bin_ns,k,cum   k = 0..390, cum[0] = 0, cum[390] = 1
//   bins.csv   day,symbol,k,shares         (the raw counts, for checking)
// The days passed must not include the day the curve is used on.
#include <array>
#include <cstdio>
#include <cstring>
#include <exception>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "lob/io/input.hpp"

namespace {

constexpr uint64_t kT0 = 34200ull * 1'000'000'000ull;  // 09:30:00
constexpr uint64_t kBin = 60ull * 1'000'000'000ull;
constexpr size_t kBins = 390;

struct Counter {
  std::set<std::string> want;
  std::vector<int> slot = std::vector<int>(65536, -1);
  std::vector<std::string> names;
  std::vector<std::array<uint64_t, kBins>> bins;

  void count(uint16_t loc, uint64_t ts, uint64_t q) {
    const int k = slot[loc];
    if (k < 0 || ts < kT0) return;
    const uint64_t b = (ts - kT0) / kBin;
    if (b < kBins) bins[static_cast<size_t>(k)][b] += q;
  }
  template <class M>
  void on(const M&) {}
  void on(const lob::itch::StockDirectory& m) {
    std::string s(m.stock.data(), m.stock.size());
    while (!s.empty() && s.back() == ' ') s.pop_back();
    if (want.count(s) && slot[m.h.stock_locate] < 0) {
      slot[m.h.stock_locate] = static_cast<int>(names.size());
      names.push_back(s);
      bins.push_back({});
    }
  }
  void on(const lob::itch::OrderExecuted& m) { count(m.h.stock_locate, m.h.timestamp, m.executed_shares); }
  void on(const lob::itch::OrderExecutedWithPrice& m) { count(m.h.stock_locate, m.h.timestamp, m.executed_shares); }
  void on(const lob::itch::Trade& m) { count(m.h.stock_locate, m.h.timestamp, m.shares); }
};

std::string base(const std::string& p) {
  const size_t s = p.find_last_of('/');
  return s == std::string::npos ? p : p.substr(s + 1);
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> files;
  std::string syms, out, bins_out;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--symbols") == 0 && i + 1 < argc) syms = argv[++i];
    else if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc) out = argv[++i];
    else if (std::strcmp(argv[i], "--bins") == 0 && i + 1 < argc) bins_out = argv[++i];
    else if (argv[i][0] == '-') { std::fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    else files.push_back(argv[i]);
  }
  if (files.empty() || syms.empty() || out.empty()) {
    std::fprintf(stderr, "usage: %s <day> [<day> ...] --symbols A,B --out curve.csv [--bins bins.csv]\n", argv[0]);
    return 2;
  }
  std::set<std::string> want;
  for (size_t a = 0;;) {
    const size_t b = syms.find(',', a);
    want.insert(syms.substr(a, b == std::string::npos ? std::string::npos : b - a));
    if (b == std::string::npos) break;
    a = b + 1;
  }
  std::map<std::string, std::array<double, kBins>> frac_sum;
  std::FILE* bf = bins_out.empty() ? nullptr : std::fopen(bins_out.c_str(), "w");
  if (!bins_out.empty() && !bf) { std::perror("fopen"); return 1; }
  if (bf) std::fprintf(bf, "day,symbol,k,shares\n");
  for (const auto& path : files) {
    Counter c;
    c.want = want;
    lob::itch::ParseResult r;
    try {
      r = lob::io::parse_file(path, c);
    } catch (const std::exception& e) {
      std::fprintf(stderr, "ERROR: %s\n", e.what());
      return 1;
    }
    if (r.status != lob::itch::ParseStatus::kOk) { std::fprintf(stderr, "parse error in %s\n", path.c_str()); return 1; }
    if (c.names.size() != want.size()) {
      std::fprintf(stderr, "ERROR: %s has %zu of %zu symbols\n", path.c_str(), c.names.size(), want.size());
      return 1;
    }
    for (size_t k = 0; k < c.names.size(); ++k) {
      uint64_t tot = 0;
      for (uint64_t v : c.bins[k]) tot += v;
      if (tot == 0) { std::fprintf(stderr, "ERROR: no volume for %s in %s\n", c.names[k].c_str(), path.c_str()); return 1; }
      auto& fs = frac_sum[c.names[k]];
      for (size_t b = 0; b < kBins; ++b) {
        fs[b] += static_cast<double>(c.bins[k][b]) / static_cast<double>(tot);
        if (bf) std::fprintf(bf, "%s,%s,%zu,%llu\n", base(path).c_str(), c.names[k].c_str(), b,
                             (unsigned long long)c.bins[k][b]);
      }
      std::printf("%s %s: %llu shares in 09:30-16:00\n", base(path).c_str(), c.names[k].c_str(), (unsigned long long)tot);
    }
  }
  if (bf) std::fclose(bf);
  std::FILE* f = std::fopen(out.c_str(), "w");
  if (!f) { std::perror("fopen"); return 1; }
  std::fprintf(f, "symbol,t0_ns,bin_ns,k,cum\n");
  for (const auto& [sym, fs] : frac_sum) {
    double total = 0;
    for (double v : fs) total += v;
    double cum = 0;
    std::fprintf(f, "%s,%llu,%llu,0,0\n", sym.c_str(), (unsigned long long)kT0, (unsigned long long)kBin);
    for (size_t b = 0; b < kBins; ++b) {
      cum += fs[b];
      const double v = b + 1 == kBins ? 1.0 : cum / total;
      std::fprintf(f, "%s,%llu,%llu,%zu,%.17g\n", sym.c_str(), (unsigned long long)kT0, (unsigned long long)kBin, b + 1, v);
    }
  }
  std::fclose(f);
  std::printf("volume_curve: %zu days, %zu symbols -> %s\n", files.size(), frac_sum.size(), out.c_str());
  return 0;
}

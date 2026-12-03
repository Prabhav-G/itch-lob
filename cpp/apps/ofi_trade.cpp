// ofi_trade: M5 step 5.4. Trade the frozen OFI forecast on one ITCH day through
// the OMS (risk checks, audit log) and the simulator (lob/research/ofi_strategy.hpp).
//
//   ofi_trade <itch file> --signals <csv> --theta T [--exit aggressive|passive]
//             [--model queue|tradethrough|touch] [--lat-in NS] [--lat-md NS]
//             [--trades out.csv] [--audit out.bin] [--hold-ns NS]
//
// --hold-ns changes the hold (default 10 s, measured from the decision time);
// used only for the audit's sensitivity check.
//
// signals csv: symbol,t,yhat,c  (t in whole seconds since midnight; yhat and c in ticks)
// The OMS position limit is set to the trade size, so it enforces "at most
// 100 shares per ticker" as a pre-trade risk check.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "lob/io/input.hpp"
#include "lob/research/ofi_strategy.hpp"

using namespace lob::research;

namespace {

std::vector<Candidate> read_signals(const std::string& path) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot open " + path);
  std::string line;
  std::getline(in, line);
  if (line != "symbol,t,yhat,c") throw std::runtime_error("bad header in " + path);
  std::vector<Candidate> v;
  while (std::getline(in, line)) {
    if (line.empty()) continue;
    std::stringstream ss(line);
    std::string f[4];
    for (auto& x : f) std::getline(ss, x, ',');
    v.push_back(Candidate{f[0], std::stoull(f[1]) * 1'000'000'000ull, std::stod(f[2]), std::stod(f[3])});
    if (!(v.back().c > 0)) throw std::runtime_error("c must be > 0: " + line);
  }
  return v;
}

const char* status_name(TStatus s) {
  switch (s) {
    case TStatus::kEntering: return "entering";
    case TStatus::kHolding: return "holding";
    case TStatus::kExitCancel: return "exit_cancel";
    case TStatus::kExiting: return "exiting";
    case TStatus::kDone: return "done";
    case TStatus::kNoFill: return "nofill";
    case TStatus::kRejected: return "rejected";
  }
  return "?";
}

}  // namespace

int main(int argc, char** argv) {
  std::string path, signals, model = "queue", exit_kind = "aggressive", trades_path, audit_path;
  uint64_t lat_in = 0, lat_md = 0;
  StratParams prm;
  bool have_theta = false;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() {
      if (i + 1 >= argc) { std::fprintf(stderr, "missing value for %s\n", a.c_str()); std::exit(2); }
      return std::string(argv[++i]);
    };
    if (a == "--signals") signals = next();
    else if (a == "--theta") { prm.theta = std::stod(next()); have_theta = true; }
    else if (a == "--exit") exit_kind = next();
    else if (a == "--model") model = next();
    else if (a == "--lat-in") lat_in = std::stoull(next());
    else if (a == "--lat-md") lat_md = std::stoull(next());
    else if (a == "--trades") trades_path = next();
    else if (a == "--audit") audit_path = next();
    else if (a == "--hold-ns") prm.hold_ns = std::stoull(next());
    else if (!a.empty() && a[0] == '-') { std::fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    else path = a;
  }
  if (path.empty() || signals.empty() || !have_theta) {
    std::fprintf(stderr, "usage: %s <itch file> --signals <csv> --theta T [options]\n", argv[0]);
    return 2;
  }
  if (exit_kind != "aggressive" && exit_kind != "passive") { std::fprintf(stderr, "bad --exit\n"); return 2; }
  if (model != "queue" && model != "tradethrough" && model != "touch") { std::fprintf(stderr, "bad --model\n"); return 2; }
  prm.passive_exit = exit_kind == "passive";
  const lob::sim::FillModel fm = model == "touch" ? lob::sim::FillModel::kTouch
                                 : model == "tradethrough" ? lob::sim::FillModel::kTradeThrough
                                 : lob::sim::FillModel::kQueue;
  std::unique_ptr<OfiStrategy> strat;
  try {
    strat = std::make_unique<OfiStrategy>(prm, read_signals(signals));
  } catch (const std::exception& e) {
    std::fprintf(stderr, "ERROR: %s\n", e.what());
    return 1;
  }
  lob::oms::RiskLimits lim;
  lim.max_position = prm.qty;
  auto oms = std::make_unique<lob::oms::Oms>(lim, strat.get());
  auto sim = std::make_unique<lob::sim::Simulator>(lob::sim::Config{lat_in, lat_md, fm}, oms.get());
  const auto t0 = std::chrono::steady_clock::now();
  lob::itch::ParseResult r;
  try {
    sim->start();
    r = lob::io::parse_file(path, *sim);
    sim->finish();
  } catch (const std::exception& e) {
    std::fprintf(stderr, "ERROR: %s\n", e.what());
    return 1;
  }
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  if (r.status != lob::itch::ParseStatus::kOk) { std::fprintf(stderr, "parse error\n"); return 1; }
  if (!audit_path.empty()) oms->log().write(audit_path);
  if (!trades_path.empty()) {
    std::FILE* f = std::fopen(trades_path.c_str(), "w");
    if (!f) { std::fprintf(stderr, "cannot write %s\n", trades_path.c_str()); return 1; }
    std::fprintf(f, "trade,symbol,locate,side,t_ns,yhat,c,sig_bid,sig_ask,status,entry_filled,entry_notional,"
                    "exit_filled,exit_notional,exit_passive,exit_aggressive,exit_attempts,stranded,mark_bid,mark_ask,end_ns\n");
    size_t k = 0;
    for (const auto& t : strat->trades())
      std::fprintf(f, "%zu,%s,%u,%c,%llu,%.17g,%.17g,%u,%u,%s,%u,%llu,%u,%llu,%u,%u,%u,%u,%u,%u,%llu\n", ++k,
                   t.symbol.c_str(), t.locate, t.side == Side::kBid ? 'B' : 'S', (unsigned long long)t.t_ns, t.yhat,
                   t.c, t.sig_bid, t.sig_ask, status_name(t.status), t.entry_filled,
                   (unsigned long long)t.entry_notional, t.exit_filled, (unsigned long long)t.exit_notional,
                   t.exit_passive, t.exit_aggressive, t.exit_attempts, t.stranded, t.mark_bid, t.mark_ask,
                   (unsigned long long)t.end_ns);
    std::fclose(f);
  }
  const auto& s = strat->stats();
  uint64_t traded = 0, stranded = 0, retried = 0, open = 0;
  for (const auto& t : strat->trades()) {
    traded += t.entry_filled > 0;
    stranded += t.stranded > 0;
    retried += t.exit_attempts > 1;
    open += t.status != TStatus::kDone && t.status != TStatus::kNoFill && t.status != TStatus::kRejected;
  }
  const auto& os = oms->stats();
  std::printf("file=%s signals=%s theta=%.3f exit=%s model=%s lat_in_ns=%llu lat_md_ns=%llu hold_ns=%llu\n",
              path.c_str(), signals.c_str(), prm.theta, exit_kind.c_str(), model.c_str(), (unsigned long long)lat_in,
              (unsigned long long)lat_md, (unsigned long long)prm.hold_ns);
  std::printf("messages=%llu wall_s=%.2f book_hash=%016llx\n", (unsigned long long)r.messages, secs,
              (unsigned long long)sim->book_hash());
  std::printf("candidates=%llu below_threshold=%llu signals=%llu skipped_busy=%llu skipped_no_market=%llu "
              "risk_rejects=%llu\n",
              (unsigned long long)s.candidates, (unsigned long long)s.below_threshold, (unsigned long long)s.signals,
              (unsigned long long)s.skipped_busy, (unsigned long long)s.skipped_no_market,
              (unsigned long long)s.risk_rejects);
  std::printf("trades=%zu with_fill=%llu exit_retried=%llu stranded=%llu not_finished=%llu oms_illegal=%llu "
              "oms_sent=%llu audit_records=%zu\n",
              strat->trades().size(), (unsigned long long)traded, (unsigned long long)retried,
              (unsigned long long)stranded, (unsigned long long)open, (unsigned long long)os.illegal,
              (unsigned long long)os.sent, oms->log().records().size());
  return os.illegal == 0 && open == 0 ? 0 : 1;
}

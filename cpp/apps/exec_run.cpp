// exec_run: run one execution algorithm over a saved set of parent orders on a
// full ITCH day, through the OMS (risk checks, audit log) and the simulator.
//
//   exec_run <itch file> --parents <csv> --algo twap|pov|pa|vwap [--curve <csv>]
//            [--model queue|tradethrough|touch] [--lat-in NS] [--lat-md NS]
//            [--slices N] [--rate R] [--check-ms MS] [--urgency U] [--drift-bps B] [--take-bps B]
//            [--no-cleanup] [--audit out.bin] [--results out.csv]
//
// VWAP needs --curve: the volume curves from scripts/volume_curve (other days
// only), CSV symbol,t0_ns,bin_ns,k,cum with k = 0..n consecutive per symbol,
// cum[0] = 0, cum[n] = 1, non-decreasing.
//
// Writes the binary audit log (every child order and fill, tagged with its
// parent id) and a per-parent results CSV (the parent, market snapshots at
// its window start and end, and what was filled). Prints a summary. The
// transaction cost analysis (M4e) recomputes everything from these two files.
//
// Summary measures (share-weighted over parents with fills):
//   cost vs arrival mid (bps) = side * (avg fill price - arrival mid) / arrival mid
//   cost vs interval VWAP (bps) = side * (avg fill price - market VWAP over [start, end]) / VWAP
//   side = +1 buy, -1 sell, so positive = we paid more than the benchmark.
// Unfilled shares are not charged here (opportunity cost is part of the TCA).
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "lob/algo/exec_algos.hpp"
#include "lob/io/input.hpp"

using namespace lob::algo;

namespace {

std::vector<Parent> read_parents(const std::string& path) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot open " + path);
  std::string line;
  std::getline(in, line);
  if (line != "id,symbol,side,qty,start_ns,end_ns") throw std::runtime_error("bad header in " + path);
  std::vector<Parent> v;
  while (std::getline(in, line)) {
    if (line.empty()) continue;
    std::stringstream ss(line);
    std::string f[6];
    for (auto& x : f) std::getline(ss, x, ',');
    if (f[2] != "B" && f[2] != "S") throw std::runtime_error("bad side: " + line);
    v.push_back(Parent{static_cast<uint32_t>(std::stoul(f[0])), f[1], f[2] == "B" ? Side::kBid : Side::kAsk,
                       static_cast<uint32_t>(std::stoul(f[3])), std::stoull(f[4]), std::stoull(f[5])});
    if (v.back().id == 0) throw std::runtime_error("parent id 0 is reserved");
  }
  return v;
}

// Same-symbol parents must not overlap, including the cleanup tail.
void check_overlap(const std::vector<Parent>& ps, uint64_t tail) {
  std::map<std::string, std::vector<const Parent*>> by;
  for (const auto& p : ps) by[p.symbol].push_back(&p);
  for (auto& [sym, v] : by)
    for (size_t i = 0; i < v.size(); ++i)
      for (size_t j = i + 1; j < v.size(); ++j)
        if (v[i]->start_ns < v[j]->end_ns + tail && v[j]->start_ns < v[i]->end_ns + tail)
          throw std::runtime_error("parents " + std::to_string(v[i]->id) + " and " + std::to_string(v[j]->id) +
                                   " overlap in " + sym);
}

std::shared_ptr<const VolumeCurves> read_curves(const std::string& path) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot open " + path);
  std::string line;
  std::getline(in, line);
  if (line != "symbol,t0_ns,bin_ns,k,cum") throw std::runtime_error("bad header in " + path);
  auto out = std::make_shared<VolumeCurves>();
  while (std::getline(in, line)) {
    if (line.empty()) continue;
    std::stringstream ss(line);
    std::string f[5];
    for (auto& x : f) std::getline(ss, x, ',');
    VolumeCurve& c = (*out)[f[0]];
    const uint64_t t0 = std::stoull(f[1]), bin = std::stoull(f[2]);
    const size_t k = std::stoul(f[3]);
    const double cum = std::stod(f[4]);
    if (c.cum.empty()) { c.t0_ns = t0; c.bin_ns = bin; }
    if (t0 != c.t0_ns || bin != c.bin_ns || bin == 0 || k != c.cum.size() ||
        (k == 0 && cum != 0.0) || (k > 0 && cum < c.cum.back()))
      throw std::runtime_error("bad curve row: " + line);
    c.cum.push_back(cum);
  }
  for (const auto& [sym, c] : *out)
    if (c.cum.size() < 2 || std::abs(c.cum.back() - 1.0) > 1e-9) throw std::runtime_error("curve for " + sym + " does not end at 1");
  return out;
}

const char* status_name(Status s) {
  switch (s) {
    case Status::kPending: return "pending";
    case Status::kActive: return "active";
    case Status::kCleanup: return "cleanup";
    case Status::kDone: return "done";
    case Status::kSkipped: return "skipped";
  }
  return "?";
}

}  // namespace

int main(int argc, char** argv) {
  std::string path, parents_path, algo = "twap", model = "queue", audit_path, results_path, curve_path;
  uint64_t lat_in = 0, lat_md = 0;
  Params prm;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() {
      if (i + 1 >= argc) { std::fprintf(stderr, "missing value for %s\n", a.c_str()); std::exit(2); }
      return std::string(argv[++i]);
    };
    if (a == "--parents") parents_path = next();
    else if (a == "--algo") algo = next();
    else if (a == "--curve") curve_path = next();
    else if (a == "--model") model = next();
    else if (a == "--lat-in") lat_in = std::stoull(next());
    else if (a == "--lat-md") lat_md = std::stoull(next());
    else if (a == "--slices") prm.twap_slices = static_cast<uint32_t>(std::stoul(next()));
    else if (a == "--rate") prm.pov_rate = std::stod(next());
    else if (a == "--check-ms") prm.check_ns = static_cast<uint64_t>(std::stod(next()) * 1e6);
    else if (a == "--urgency") prm.urgency = std::stod(next());
    else if (a == "--drift-bps") prm.drift_bps = std::stod(next());
    else if (a == "--take-bps") prm.take_bps = std::stod(next());
    else if (a == "--no-cleanup") prm.cleanup = false;
    else if (a == "--audit") audit_path = next();
    else if (a == "--results") results_path = next();
    else if (!a.empty() && a[0] == '-') { std::fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    else path = a;
  }
  if (path.empty() || parents_path.empty()) {
    std::fprintf(stderr, "usage: %s <itch file> --parents <csv> --algo twap|pov|pa|vwap [--curve csv] [options]\n", argv[0]);
    return 2;
  }
  if (algo == "twap") prm.kind = Kind::kTwap;
  else if (algo == "pov") prm.kind = Kind::kPov;
  else if (algo == "pa") prm.kind = Kind::kPassiveAggressive;
  else if (algo == "vwap") prm.kind = Kind::kVwap;
  else { std::fprintf(stderr, "unknown algo %s\n", algo.c_str()); return 2; }
  if (prm.pov_rate <= 0 || prm.pov_rate >= 1 || prm.urgency < 0 || prm.urgency > 1) {
    std::fprintf(stderr, "rate must be in (0,1) and urgency in [0,1]\n");
    return 2;
  }
  const lob::sim::FillModel fm = model == "touch" ? lob::sim::FillModel::kTouch
                                 : model == "tradethrough" ? lob::sim::FillModel::kTradeThrough
                                 : lob::sim::FillModel::kQueue;

  std::vector<Parent> parents;
  try {
    parents = read_parents(parents_path);
    if (prm.kind == Kind::kVwap) {
      if (curve_path.empty()) throw std::runtime_error("--algo vwap needs --curve");
      prm.curves = read_curves(curve_path);
    }
    check_overlap(parents, prm.cleanup ? uint64_t{prm.cleanup_tries} * prm.cleanup_gap_ns : 0);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "ERROR: %s\n", e.what());
    return 1;
  }

  std::unique_ptr<Runner> runner;
  try {
    runner = std::make_unique<Runner>(prm, parents);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "ERROR: %s\n", e.what());
    return 1;
  }
  auto oms = std::make_unique<lob::oms::Oms>(lob::oms::RiskLimits{}, runner.get());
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
  if (!results_path.empty()) {
    std::FILE* f = std::fopen(results_path.c_str(), "w");
    if (!f) { std::fprintf(stderr, "cannot write %s\n", results_path.c_str()); return 1; }
    std::fprintf(f, "id,symbol,locate,side,qty,start_ns,end_ns,status,skip_reason,arrival_bid,arrival_ask,"
                    "vol_start,notional_start,vol_end,notional_end,filled,filled_at_deadline,fill_notional,"
                    "passive_shares,aggressive_shares,children,risk_rejects,cancels,end_bid,end_ask,quote_sum_passive,"
                    "quote_sum_aggressive,unquoted_shares\n");
    for (const auto& x : runner->results())
      std::fprintf(f, "%u,%s,%u,%c,%u,%llu,%llu,%s,%s,%u,%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%u,%u,%u,%u,%u,%llu,%llu,%llu\n",
                   x.p.id, x.p.symbol.c_str(), x.locate, x.p.side == Side::kBid ? 'B' : 'S', x.p.qty,
                   (unsigned long long)x.p.start_ns, (unsigned long long)x.p.end_ns, status_name(x.status),
                   x.skip_reason.c_str(), x.arrival_bid, x.arrival_ask, (unsigned long long)x.vol_start,
                   (unsigned long long)x.notional_start, (unsigned long long)x.vol_end,
                   (unsigned long long)x.notional_end, (unsigned long long)x.filled,
                   (unsigned long long)x.filled_at_deadline, (unsigned long long)x.fill_notional,
                   (unsigned long long)x.passive_shares, (unsigned long long)x.aggressive_shares, x.children,
                   x.risk_rejects, x.cancels, x.end_bid, x.end_ask, (unsigned long long)x.quote_sum_passive,
                   (unsigned long long)x.quote_sum_aggressive, (unsigned long long)x.unquoted_shares);
    std::fclose(f);
  }

  // ---- summary ----
  uint64_t run = 0, skipped = 0, complete = 0, complete_by_deadline = 0, qty = 0, filled = 0, at_deadline = 0,
           passive = 0, children = 0, rejects = 0;
  double w_arr = 0, w_vwap = 0, w_shares = 0, w_vwap_shares = 0;
  for (const auto& x : runner->results()) {
    if (x.status == Status::kSkipped) { ++skipped; continue; }
    ++run;
    qty += x.p.qty;
    filled += x.filled;
    at_deadline += x.filled_at_deadline;
    passive += x.passive_shares;
    children += x.children;
    rejects += x.risk_rejects;
    complete += x.filled == x.p.qty;
    complete_by_deadline += x.filled_at_deadline == x.p.qty;
    if (x.filled == 0) continue;
    const double sgn = x.p.side == Side::kBid ? 1.0 : -1.0;
    const double avg = static_cast<double>(x.fill_notional) / static_cast<double>(x.filled);
    const double mid = (static_cast<double>(x.arrival_bid) + x.arrival_ask) / 2.0;
    w_arr += sgn * (avg - mid) / mid * 1e4 * static_cast<double>(x.filled);
    w_shares += static_cast<double>(x.filled);
    const uint64_t dv = x.vol_end - x.vol_start;
    if (dv > 0) {
      const double vwap = static_cast<double>(x.notional_end - x.notional_start) / static_cast<double>(dv);
      w_vwap += sgn * (avg - vwap) / vwap * 1e4 * static_cast<double>(x.filled);
      w_vwap_shares += static_cast<double>(x.filled);
    }
  }
  const auto& os = oms->stats();
  std::printf("file=%s parents=%s algo=%s model=%s lat_in_ns=%llu lat_md_ns=%llu%s%s\n", path.c_str(),
              parents_path.c_str(), algo.c_str(), model.c_str(), (unsigned long long)lat_in,
              (unsigned long long)lat_md, curve_path.empty() ? "" : " curve=", curve_path.c_str());
  std::printf("params: slices=%u rate=%.4f check_ms=%.3f urgency=%.3f drift_bps=%.2f take_bps=%.1f cleanup=%d tries=%u "
              "gap_ms=%.1f sweep_bps=%.1f\n",
              prm.twap_slices, prm.pov_rate, static_cast<double>(prm.check_ns) / 1e6, prm.urgency, prm.drift_bps,
              prm.take_bps, prm.cleanup ? 1 : 0, prm.cleanup_tries, static_cast<double>(prm.cleanup_gap_ns) / 1e6,
              prm.sweep_bps);
  std::printf("messages=%llu wall_s=%.2f book_hash=%016llx\n", (unsigned long long)r.messages, secs,
              (unsigned long long)sim->book_hash());
  std::printf("parents_run=%llu skipped=%llu complete=%llu complete_by_deadline=%llu\n", (unsigned long long)run,
              (unsigned long long)skipped, (unsigned long long)complete, (unsigned long long)complete_by_deadline);
  std::printf("shares: parent=%llu filled=%llu (%.4f) filled_by_deadline=%llu (%.4f) passive=%llu (%.4f of filled)\n",
              (unsigned long long)qty, (unsigned long long)filled, qty ? double(filled) / double(qty) : 0.0,
              (unsigned long long)at_deadline, qty ? double(at_deadline) / double(qty) : 0.0,
              (unsigned long long)passive, filled ? double(passive) / double(filled) : 0.0);
  std::printf("cost_vs_arrival_mid_bps=%.3f cost_vs_interval_vwap_bps=%.3f (share-weighted, filled shares only)\n",
              w_shares > 0 ? w_arr / w_shares : 0.0, w_vwap_shares > 0 ? w_vwap / w_vwap_shares : 0.0);
  std::printf("children=%llu risk_rejects=%llu oms_illegal=%llu oms_sent=%llu oms_cancels=%llu audit_records=%zu\n",
              (unsigned long long)children, (unsigned long long)rejects, (unsigned long long)os.illegal,
              (unsigned long long)os.sent, (unsigned long long)os.cancels_sent, oms->log().records().size());
  for (const auto& x : runner->results())
    if (x.status == Status::kSkipped) std::printf("skipped parent %u %s: %s\n", x.p.id, x.p.symbol.c_str(), x.skip_reason.c_str());
  return os.illegal == 0 ? 0 : 1;
}

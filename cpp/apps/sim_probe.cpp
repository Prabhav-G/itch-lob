// sim_probe: full-day validation of the execution simulator.
//
//   sim_probe <file> --model queue|tradethrough|touch [--lat-in NS] [--lat-md NS]
//             [--probes N] [--hold-s S] [--seed K] [--none]
//
// --none: no shadow orders; prints the book hash, which must equal the plain
//         book's hash (R-019) - the simulator must not disturb the replay.
// Otherwise, a probe strategy: for each of a fixed list of liquid symbols, at
// N random times (seeded) between 09:45 and 12:30 ET, it joins the best bid
// and the best ask with 100 shares each (passive Day orders), holds them for
// S seconds, then cancels what is left. Reports fill rates by mechanism and the
// model sanity counter.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "lob/io/input.hpp"
#include "lob/sim/sim.hpp"

using namespace lob::sim;

namespace {

constexpr uint64_t kSec = 1'000'000'000ull;
const char* kSymbols[] = {"AAPL", "MSFT", "NVDA", "AMD", "INTC", "QQQ", "TSLA", "AMZN"};

struct Probe : Strategy {
  int probes;
  uint64_t hold;
  uint64_t seed;
  struct Slot { const char* sym; uint64_t at; };
  std::vector<Slot> slots;
  std::vector<uint64_t> to_cancel;  // timer tag offset space
  uint64_t sent = 0, sent_shares = 0, skipped_no_quote = 0;
  uint64_t filled_shares = 0;
  std::vector<std::vector<uint64_t>> pending;  // per slot: shadow ids to cancel
  Probe(int n, uint64_t h, uint64_t s) : probes(n), hold(h), seed(s) {}

  void on_start(Simulator& sim) override {
    std::mt19937_64 rng(seed);
    const uint64_t t0 = (9 * 3600 + 45 * 60) * kSec, t1 = (12 * 3600 + 30 * 60) * kSec;
    for (const char* sym : kSymbols)
      for (int i = 0; i < probes; ++i) slots.push_back({sym, t0 + rng() % (t1 - t0)});
    pending.resize(slots.size());
    for (size_t i = 0; i < slots.size(); ++i) sim.timer(slots[i].at, 2 * i);  // even tag: place
  }
  void on_timer(Simulator& sim, uint64_t tag) override {
    const size_t i = tag / 2;
    if (tag % 2) {  // odd tag: cancel leftovers
      for (uint64_t id : pending[i]) sim.cancel(id);
      return;
    }
    const uint16_t loc = sim.locate_of(slots[i].sym);
    if (!loc) { ++skipped_no_quote; return; }
    const auto& st = sim.book().stock(loc);
    if (st.bids.empty() || st.asks.empty()) { ++skipped_no_quote; return; }
    pending[i].push_back(sim.send(loc, Side::kBid, st.bids.best().price, 100, Tif::kDay));
    pending[i].push_back(sim.send(loc, Side::kAsk, st.asks.best().price, 100, Tif::kDay));
    sent += 2;
    sent_shares += 200;
    sim.timer(sim.now() + hold, 2 * i + 1);
  }
  void on_report(Simulator&, const SimReport& r) override {
    if (r.type == RType::kFill) filled_shares += r.qty;
  }
};

}  // namespace

int main(int argc, char** argv) {
  std::string path, model = "queue";
  uint64_t lat_in = 0, lat_md = 0, seed = 1;
  int probes = 50;
  double hold_s = 60;
  bool none = false;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() { return std::string(argv[++i]); };
    if (a == "--model") model = next();
    else if (a == "--lat-in") lat_in = std::stoull(next());
    else if (a == "--lat-md") lat_md = std::stoull(next());
    else if (a == "--probes") probes = std::stoi(next());
    else if (a == "--hold-s") hold_s = std::stod(next());
    else if (a == "--seed") seed = std::stoull(next());
    else if (a == "--none") none = true;
    else path = a;
  }
  Config cfg{lat_in, lat_md, model == "touch" ? FillModel::kTouch
                             : model == "tradethrough" ? FillModel::kTradeThrough : FillModel::kQueue};
  Probe probe(probes, static_cast<uint64_t>(hold_s * kSec), seed);
  auto sim = std::make_unique<Simulator>(cfg, none ? nullptr : &probe);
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
  const auto& st = sim->stats();
  std::printf("file=%s model=%s lat_in_ns=%llu lat_md_ns=%llu seed=%llu probes_per_symbol=%d hold_s=%.0f\n",
              path.c_str(), none ? "none" : model.c_str(), (unsigned long long)lat_in,
              (unsigned long long)lat_md, (unsigned long long)seed, probes, hold_s);
  std::printf("messages=%llu wall_s=%.2f Mmsg_per_s=%.2f book_hash=%016llx\n",
              (unsigned long long)r.messages, secs, static_cast<double>(r.messages) / secs / 1e6,
              (unsigned long long)sim->book_hash());
  if (none) return 0;
  std::printf("orders=%llu shares=%llu skipped_no_quote=%llu filled_shares=%llu fill_rate=%.4f\n",
              (unsigned long long)probe.sent, (unsigned long long)probe.sent_shares,
              (unsigned long long)probe.skipped_no_quote, (unsigned long long)probe.filled_shares,
              probe.sent_shares ? static_cast<double>(probe.filled_shares) / static_cast<double>(probe.sent_shares) : 0.0);
  const char* kinds[5] = {"none", "aggressive", "queue", "trade_through", "crossing_add"};
  for (int k = 1; k < 5; ++k)
    std::printf("  fills_%s=%llu shares_%s=%llu\n", kinds[k], (unsigned long long)st.fills_by_kind[k],
                kinds[k], (unsigned long long)st.shares_by_kind[k]);
  std::printf("rejects=%llu (of which cancel_too_late=%llu) behind_exec_while_ahead=%llu\n",
              (unsigned long long)st.rejects, (unsigned long long)st.cancel_too_late,
              (unsigned long long)st.behind_exec_while_ahead);
  std::printf("c_execs_ignored_for_fills=%llu crossing_add_blocked_by_queue=%llu fills_blocked_halted=%llu "
              "self_cross_cancelled=%llu\n",
              (unsigned long long)st.c_execs_ignored_for_fills,
              (unsigned long long)st.crossing_add_blocked_by_queue,
              (unsigned long long)st.fills_blocked_halted,
              (unsigned long long)st.self_cross_cancelled);
  return 0;
}

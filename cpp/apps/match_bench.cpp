// match_bench: matching engine throughput and per-operation latency on a
// synthetic order flow.
//
//   match_bench <throughput|latency> [ops=10000000] [runs=5] [seed=1]
//
// The order flow is generated up front (untimed) with a fixed seed:
//   reference price random-walks by +-1 tick about every 50 ops
//   55% passive limit orders 1-10 ticks from the reference price
//   10% marketable limit orders (cross up to 3 ticks), 3% IOC, 2% market
//   25% cancels of a random live order, 5% replaces (half size-down, half reprice)
// Only engine calls are timed. Every run processes the identical stream and
// must produce the identical count of fills (checked).
#if defined(__APPLE__)
#include <mach/mach_time.h>
#endif
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

#include "lob/match/engine.hpp"

using namespace lob::match;

namespace {

inline uint64_t ticks() {
#if defined(__APPLE__)
  return mach_absolute_time();
#else
  return static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}
inline double tick_ns() {
#if defined(__APPLE__)
  mach_timebase_info_data_t tb;
  mach_timebase_info(&tb);
  return static_cast<double>(tb.numer) / static_cast<double>(tb.denom);
#else
  return 1.0;
#endif
}

enum class Op : uint8_t { kNew, kCancel, kReplace };
struct Cmd { Op op; NewOrder o; };  // for cancel/replace: o.id, o.price, o.qty used

// Generates the flow while driving a generation-time engine, so cancels and
// replaces always target an order that is actually resting at that point (an
// approximate live list would produce many cheap unknown-id rejects and
// inflate throughput). The benchmark replays the same commands on a fresh
// engine, which reaches identical states.
std::vector<Cmd> make_flow(size_t n, uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::vector<Cmd> v;
  v.reserve(n);
  std::vector<uint64_t> live;
  std::unordered_map<uint64_t, size_t> pos;  // id -> index in live
  auto drop = [&](uint64_t id) {
    auto it = pos.find(id);
    if (it == pos.end()) return;
    const size_t k = it->second;
    pos[live.back()] = k;
    live[k] = live.back();
    live.pop_back();
    pos.erase(id);
  };
  auto keep = [&](uint64_t id) {
    if (!pos.count(id)) { pos[id] = live.size(); live.push_back(id); }
  };
  Engine gen(size_t{1} << 20);
  auto sink = [&](const Report& r) {
    if ((r.type == ExecType::kFill || r.type == ExecType::kCancelled) && r.leaves == 0) drop(r.order_id);
  };
  uint32_t ref = 10'000;
  uint64_t next = 1;
  for (size_t i = 0; i < n; ++i) {
    if (rng() % 50 == 0) { if (rng() % 2) ++ref; else --ref; }
    const uint32_t r = static_cast<uint32_t>(rng() % 100);
    const Side side = rng() % 2 ? Side::kBid : Side::kAsk;
    const uint32_t qty = 1 + static_cast<uint32_t>(rng() % 500);
    const uint32_t off = 1 + static_cast<uint32_t>(rng() % 10);
    Cmd c;
    if (r < 55 || live.empty()) {
      const uint32_t px = side == Side::kBid ? ref - off : ref + off;
      c = {Op::kNew, {next++, 0, side, OrdType::kLimit, px, qty}};
    } else if (r < 70) {
      const uint32_t cross = static_cast<uint32_t>(rng() % 4);
      const uint32_t px = side == Side::kBid ? ref + cross : ref - cross;
      const OrdType t = r < 65 ? OrdType::kLimit : (r < 68 ? OrdType::kIOC : OrdType::kMarket);
      c = {Op::kNew, {next++, 0, side, t, px, qty}};
    } else if (r < 95) {
      c = {Op::kCancel, {live[rng() % live.size()], 0, side, OrdType::kLimit, 0, 0}};
    } else {
      const uint64_t id = live[rng() % live.size()];
      const uint32_t px = rng() % 2 ? 0 : (side == Side::kBid ? ref - off : ref + off);
      c = {Op::kReplace, {id, 0, side, OrdType::kLimit, px, qty}};
    }
    v.push_back(c);
    // advance the generation-time engine with exactly what the benchmark will do
    switch (c.op) {
      case Op::kNew:
        gen.submit(c.o, sink);
        if (gen.leaves(c.o.id) > 0) keep(c.o.id);
        break;
      case Op::kCancel: gen.cancel(c.o.id, sink); drop(c.o.id); break;
      case Op::kReplace:
        if (c.o.price == 0) {
          const uint32_t px = gen.price_of(c.o.id), lv = gen.leaves(c.o.id);
          gen.replace(c.o.id, px, lv > 1 ? lv / 2 : 1, sink);
        } else {
          gen.replace(c.o.id, c.o.price, c.o.qty, sink);
        }
        if (gen.leaves(c.o.id) == 0) drop(c.o.id); else keep(c.o.id);
        break;
    }
  }
  return v;
}

struct Counter {
  uint64_t fills = 0, acks = 0, rejects = 0, cancels = 0;
  void operator()(const Report& r) {
    switch (r.type) {
      case ExecType::kFill: ++fills; break;
      case ExecType::kAck: ++acks; break;
      case ExecType::kReject: ++rejects; break;
      case ExecType::kCancelled: ++cancels; break;
      default: break;
    }
  }
};

// Replace with price 0 in the flow means "keep the price, size down": the
// current price/leaves are looked up (outside the timed region in latency
// mode they are part of the op; see below) so the replace keeps priority.
inline void apply(Engine& e, const Cmd& c, Counter& k) {
  switch (c.op) {
    case Op::kNew: e.submit(c.o, k); break;
    case Op::kCancel: e.cancel(c.o.id, k); break;
    case Op::kReplace:
      if (c.o.price == 0) {
        const uint32_t px = e.price_of(c.o.id);
        const uint32_t lv = e.leaves(c.o.id);
        e.replace(c.o.id, px, lv > 1 ? lv / 2 : 1, k);
      } else {
        e.replace(c.o.id, c.o.price, c.o.qty, k);
      }
      break;
  }
}

struct Hist {
  std::vector<uint64_t> h = std::vector<uint64_t>(1 << 16);
  uint64_t n = 0, max = 0;
  void add(uint64_t t) { ++n; if (t > max) max = t; ++h[t < h.size() ? t : h.size() - 1]; }
  uint64_t pct(double p) const {
    const uint64_t target = static_cast<uint64_t>(p * static_cast<double>(n - 1));
    uint64_t acc = 0;
    for (size_t i = 0; i < h.size(); ++i) { acc += h[i]; if (acc > target) return i; }
    return h.size() - 1;
  }
};

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s <throughput|latency> [ops=10000000] [runs=5] [seed=1]\n", argv[0]);
    return 2;
  }
  const std::string mode = argv[1];
  const size_t n = argc > 2 ? static_cast<size_t>(std::atoll(argv[2])) : 10'000'000;
  const int runs = argc > 3 ? std::atoi(argv[3]) : 5;
  const uint64_t seed = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 1;
  const std::vector<Cmd> flow = make_flow(n, seed);

  if (mode == "throughput") {
    std::vector<double> t;
    uint64_t fills0 = 0;
    for (int r = 0; r < runs; ++r) {
      auto e = std::make_unique<Engine>(size_t{1} << 20);
      Counter k;
      const auto t0 = std::chrono::steady_clock::now();
      for (const Cmd& c : flow) apply(*e, c, k);
      const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
      if (!e->check_invariants()) { std::fprintf(stderr, "ERROR: invariants\n"); return 1; }
      if (r == 0) fills0 = k.fills;
      else if (k.fills != fills0) { std::fprintf(stderr, "ERROR: runs differ\n"); return 1; }
      std::printf("run=%d secs=%.6f ops=%zu Mops_per_s=%.3f ns_per_op=%.2f fills=%llu acks=%llu "
                  "rejects=%llu cancels=%llu resting_end=%zu\n",
                  r, secs, n, static_cast<double>(n) / secs / 1e6, secs / static_cast<double>(n) * 1e9,
                  (unsigned long long)k.fills, (unsigned long long)k.acks,
                  (unsigned long long)k.rejects, (unsigned long long)k.cancels, e->resting());
      std::fflush(stdout);
      t.push_back(secs);
    }
    std::sort(t.begin(), t.end());
    const double med = t.size() % 2 ? t[t.size() / 2] : (t[t.size() / 2 - 1] + t[t.size() / 2]) / 2;
    std::printf("SUMMARY mode=throughput runs=%d ops=%zu median_secs=%.6f median_Mops_per_s=%.3f "
                "min_Mops_per_s=%.3f max_Mops_per_s=%.3f median_ns_per_op=%.2f\n",
                runs, n, med, static_cast<double>(n) / med / 1e6, static_cast<double>(n) / t.back() / 1e6,
                static_cast<double>(n) / t.front() / 1e6, med / static_cast<double>(n) * 1e9);
    return 0;
  }

  if (mode == "latency") {
    const double tns = tick_ns();
    Hist ovh;
    for (int i = 0; i < 10'000'000; ++i) { const uint64_t a = ticks(); ovh.add(ticks() - a); }
    std::printf("timer: tick=%.3f ns overhead p50=%llu p99=%llu ticks\n", tns,
                (unsigned long long)ovh.pct(0.5), (unsigned long long)ovh.pct(0.99));
    auto e = std::make_unique<Engine>(size_t{1} << 20);
    Counter k;
    Hist all, by[5];  // 0 passive new, 1 aggressive new (limit/IOC/market crossing), 2 cancel, 3 replace
    const char* names[4] = {"new_passive", "new_aggressive", "cancel", "replace"};
    for (const Cmd& c : flow) {
      const uint64_t f0 = k.fills;
      const uint64_t a = ticks();
      apply(*e, c, k);
      const uint64_t d = ticks() - a;
      int cls = c.op == Op::kCancel ? 2 : c.op == Op::kReplace ? 3 : (k.fills != f0 ? 1 : 0);
      by[cls].add(d);
      all.add(d);
    }
    std::printf("LATENCY (ns; tick resolution %.2f ns; includes timer overhead); fills=%llu\n", tns,
                (unsigned long long)k.fills);
    auto line = [&](const char* nm, const Hist& h) {
      std::printf("  %-15s n=%-10llu p50=%-7.1f p90=%-7.1f p99=%-7.1f p99.9=%-8.1f max=%.1f\n", nm,
                  (unsigned long long)h.n, static_cast<double>(h.pct(0.5)) * tns,
                  static_cast<double>(h.pct(0.9)) * tns, static_cast<double>(h.pct(0.99)) * tns,
                  static_cast<double>(h.pct(0.999)) * tns, static_cast<double>(h.max) * tns);
    };
    line("ALL", all);
    for (int i = 0; i < 4; ++i) if (by[i].n) line(names[i], by[i]);
    return e->check_invariants() ? 0 : 1;
  }
  std::fprintf(stderr, "unknown mode\n");
  return 2;
}

// book_bench: benchmark order book implementations on a full ITCH day.
//
//   book_bench <mode> <impl> <raw .bin file> [runs]
//
// impl:  std      baseline: std::unordered_map + std::map + std::list per order
//        pool     pooled intrusive orders, std::unordered_map index, std::map levels
//        open     pooled orders, open-addressing index, std::map levels
//        vec      pooled orders, open-addressing index, sorted-vector levels
// mode:  throughput  parse + book update for every message; the file is read in
//                    1 GiB chunks (untimed) and only parse+update is timed.
//        latency     same, but every message is timed individually with the arm64
//                    mach_absolute_time; per-type p50/p99/p99.9/max.
//                    Resolution is one tick (41.67 ns on Apple silicon).
//        digest      top-of-book hash after every message (for cross-impl
//                    agreement on real data); not a performance number.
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
#include <string>
#include <vector>

#include "lob/book/fast_book.hpp"
#include "lob/book/order_book.hpp"
#include "lob/book/top_digest.hpp"
#include "lob/itch/parser.hpp"

namespace {

// Timer: mach_absolute_time (documented macOS API; on Apple silicon it ticks at
// 24 MHz = 41.67 ns). An earlier version read cntvct_el0/cntfrq_el0 directly and
// produced invalid results on this machine (see RESULTS_LOG R-016).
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

// Read the file chunk by chunk; fn(ptr, size) returns bytes consumed.
template <class Fn>
void chunks(const std::string& path, std::vector<uint8_t>& buf, Fn&& fn) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) { std::perror("fopen"); std::exit(1); }
  size_t have = 0;
  for (;;) {
    const size_t n = std::fread(buf.data() + have, 1, buf.size() - have, f);
    have += n;
    const size_t used = fn(buf.data(), have);
    std::memmove(buf.data(), buf.data() + used, have - used);
    have -= used;
    if (n == 0) break;
  }
  std::fclose(f);
  if (have) { std::fprintf(stderr, "ERROR: trailing bytes\n"); std::exit(1); }
}

struct Hist {  // per message type, in counter ticks
  std::vector<uint64_t> h = std::vector<uint64_t>(1 << 16);
  uint64_t n = 0, max = 0;
  void add(uint64_t t) {
    ++n;
    if (t > max) max = t;
    ++h[t < h.size() ? t : h.size() - 1];
  }
  uint64_t pct(double p) const {
    const uint64_t target = static_cast<uint64_t>(p * static_cast<double>(n - 1));
    uint64_t acc = 0;
    for (size_t i = 0; i < h.size(); ++i) {
      acc += h[i];
      if (acc > target) return i;
    }
    return h.size() - 1;
  }
};

template <class Book>
int run(const std::string& mode, const std::string& path, int runs) {
  std::vector<uint8_t> buf((size_t{1} << 30) + 70000, 1);
  const double tns = tick_ns();

  if (mode == "digest") {
    // The full invariant check runs after every 1 GiB chunk (about 11 times
    // over a day), while millions of orders are live. Checking only at end of
    // day would be vacuous: every order is gone by then.
    auto b = std::make_unique<lob::book::TopDigest<Book>>();
    uint64_t msgs = 0, checks = 0, failed = 0, min_live = ~0ull, max_live = 0;
    chunks(path, buf, [&](const uint8_t* p, size_t n) {
      auto r = lob::itch::parse(p, n, *b);
      msgs += r.messages;
      if (r.messages) {
        ++checks;
        if (!b->check_invariants()) ++failed;
        const uint64_t live = b->live_orders();
        min_live = std::min(min_live, live);
        max_live = std::max(max_live, live);
        std::printf("  check %llu after %llu msgs: live_orders=%llu invariants=%s\n",
                    (unsigned long long)checks, (unsigned long long)msgs,
                    (unsigned long long)live, failed ? "FAIL" : "PASS");
        std::fflush(stdout);
      }
      return r.consumed;
    });
    std::printf("DIGEST messages=%llu updates=%llu hash=%016llx errors=%llu live_end=%zu "
                "peak_live=%llu crossed=%llu locked=%llu mid_day_invariant_checks=%llu "
                "failed=%llu live_orders_at_checks=[%llu..%llu]\n",
                (unsigned long long)msgs, (unsigned long long)b->updates,
                (unsigned long long)b->hash, (unsigned long long)b->errors().any(),
                b->live_orders(), (unsigned long long)b->counters().peak_live_orders,
                (unsigned long long)b->counters().crossed_after_update,
                (unsigned long long)b->counters().locked_after_update,
                (unsigned long long)checks, (unsigned long long)failed,
                (unsigned long long)min_live, (unsigned long long)max_live);
    return failed ? 1 : 0;
  }

  if (mode == "throughput") {
    std::vector<double> t;
    uint64_t msgs = 0;
    for (int i = 0; i < runs; ++i) {
      auto b = std::make_unique<Book>();
      double secs = 0;
      msgs = 0;
      chunks(path, buf, [&](const uint8_t* p, size_t n) {
        const auto t0 = std::chrono::steady_clock::now();
        auto r = lob::itch::parse(p, n, *b);
        secs += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        msgs += r.messages;
        return r.consumed;
      });
      if (b->errors().any()) { std::fprintf(stderr, "ERROR: book errors\n"); return 1; }
      std::printf("run=%d secs=%.6f messages=%llu Mmsg_per_s=%.3f ns_per_msg=%.2f\n", i, secs,
                  (unsigned long long)msgs, static_cast<double>(msgs) / secs / 1e6,
                  secs / static_cast<double>(msgs) * 1e9);
      std::fflush(stdout);
      t.push_back(secs);
    }
    std::sort(t.begin(), t.end());
    const double med = t.size() % 2 ? t[t.size() / 2] : (t[t.size() / 2 - 1] + t[t.size() / 2]) / 2;
    std::printf("SUMMARY mode=throughput runs=%d messages=%llu median_secs=%.6f min_secs=%.6f "
                "max_secs=%.6f median_Mmsg_per_s=%.3f min_Mmsg_per_s=%.3f max_Mmsg_per_s=%.3f "
                "median_ns_per_msg=%.2f\n",
                runs, (unsigned long long)msgs, med, t.front(), t.back(), static_cast<double>(msgs) / med / 1e6,
                static_cast<double>(msgs) / t.back() / 1e6, static_cast<double>(msgs) / t.front() / 1e6,
                med / static_cast<double>(msgs) * 1e9);
    return 0;
  }

  if (mode == "latency") {
    // Timer overhead: back-to-back reads.
    Hist ovh;
    for (int i = 0; i < 10'000'000; ++i) { const uint64_t a = ticks(); ovh.add(ticks() - a); }
    std::printf("timer: tick=%.3f ns overhead p50=%llu p99=%llu ticks\n", tns,
                (unsigned long long)ovh.pct(0.5), (unsigned long long)ovh.pct(0.99));
    for (int run_i = 0; run_i < runs; ++run_i) {
      auto b = std::make_unique<Book>();
      auto hist = std::make_unique<std::array<Hist, 256>>();
      Hist all;
      chunks(path, buf, [&](const uint8_t* p, size_t size) {
        size_t off = 0;
        while (off + 2 <= size) {
          const uint16_t len = lob::itch::load_be16(p + off);
          if (off + 2 + len > size) break;
          const uint8_t* m = p + off + 2;
          if (len == 0 || lob::itch::kMessageLength[m[0]] != len) {  // check len before reading m[0]
            std::fprintf(stderr, "bad msg\n");
            std::exit(1);
          }
          const uint64_t a = ticks();
          lob::itch::detail::dispatch(m, *b);
          const uint64_t d = ticks() - a;
          (*hist)[m[0]].add(d);
          all.add(d);
          off += 2 + size_t{len};
        }
        return off;
      });
      std::printf("run=%d LATENCY (ns; tick resolution %.2f ns; includes timer overhead)\n", run_i, tns);
      auto line = [&](const char* name, const Hist& h) {
        std::printf("  %-4s n=%-11llu p50=%-7.1f p90=%-7.1f p99=%-7.1f p99.9=%-8.1f max=%.1f\n", name,
                    (unsigned long long)h.n, static_cast<double>(h.pct(0.5)) * tns, static_cast<double>(h.pct(0.9)) * tns,
                    static_cast<double>(h.pct(0.99)) * tns, static_cast<double>(h.pct(0.999)) * tns,
                    static_cast<double>(h.max) * tns);
      };
      line("ALL", all);
      for (char t : std::string("AFEXCDUPQ")) {
        const Hist& h = (*hist)[static_cast<uint8_t>(t)];
        if (h.n) { char nm[2] = {t, 0}; line(nm, h); }
      }
      std::fflush(stdout);
    }
    return 0;
  }
  std::fprintf(stderr, "unknown mode %s\n", mode.c_str());
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 4) {
    std::fprintf(stderr, "usage: %s <throughput|latency|digest> <std|pool|open|vec> <file.bin> [runs]\n", argv[0]);
    return 2;
  }
  const std::string mode = argv[1], impl = argv[2], path = argv[3];
  const int runs = argc > 4 ? std::atoi(argv[4]) : 5;
  using namespace lob::book;
  if (impl == "std") return run<OrderBook>(mode, path, runs);
  if (impl == "pool") return run<PoolMapBook>(mode, path, runs);
  if (impl == "open") return run<OpenMapBook>(mode, path, runs);
  if (impl == "vec") return run<OpenVecBook>(mode, path, runs);
  std::fprintf(stderr, "unknown impl %s\n", impl.c_str());
  return 2;
}

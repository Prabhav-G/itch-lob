#include <chrono>
#include <cstdio>
#include <unordered_map>
#include "lob/book/fast_book.hpp"
// Time the single insert that triggers each resize while the table holds millions of keys.
int main() {
  using clk = std::chrono::steady_clock;
  lob::book::OpenIndex ix;
  double worst = 0; size_t at = 0;
  for (uint64_t k = 1; k <= 5'200'000; ++k) {
    auto t0 = clk::now(); ix.insert(k * 7919, static_cast<uint32_t>(k));
    double ms = std::chrono::duration<double, std::milli>(clk::now() - t0).count();
    if (ms > worst) { worst = ms; at = k; }
  }
  std::printf("OpenIndex: slowest single insert %.1f ms at key #%zu (resize threshold 2^22/2=%u, 2^23/2=%u)\n", worst, at, 1u<<21, 1u<<22);
  std::unordered_map<uint64_t, uint32_t> m; m.reserve(1u << 20);
  worst = 0; at = 0;
  for (uint64_t k = 1; k <= 5'200'000; ++k) {
    auto t0 = clk::now(); m.emplace(k * 7919, static_cast<uint32_t>(k));
    double ms = std::chrono::duration<double, std::milli>(clk::now() - t0).count();
    if (ms > worst) { worst = ms; at = k; }
  }
  std::printf("std::unordered_map: slowest single insert %.1f ms at key #%zu (bucket_count now %zu)\n", worst, at, m.bucket_count());
}

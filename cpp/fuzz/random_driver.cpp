// Standalone driver for the fuzz targets where libFuzzer isn't available
// (Apple clang ships without it). Feeds N random inputs of random length to
// LLVMFuzzerTestOneInput. This is plain random testing: CI on Linux runs the
// real coverage-guided libFuzzer build.
//
//   fuzz_<target>_random <iterations> <seed> [max_len]
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size);

int main(int argc, char** argv) {
  const long iters = argc > 1 ? std::atol(argv[1]) : 100000;
  const unsigned long long seed = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1;
  const size_t max_len = argc > 3 ? static_cast<size_t>(std::atol(argv[3])) : 4096;
  std::mt19937_64 rng(seed);
  std::vector<uint8_t> buf;
  for (long i = 0; i < iters; ++i) {
    buf.resize(rng() % (max_len + 1));
    for (auto& b : buf) b = static_cast<uint8_t>(rng());
    LLVMFuzzerTestOneInput(buf.data(), buf.size());
  }
  std::printf("ran %ld random inputs (seed %llu, max_len %zu): no failures\n", iters, seed, max_len);
  return 0;
}

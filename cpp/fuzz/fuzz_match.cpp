// Fuzz target: matching engine vs the naive O(n) reference matcher on
// arbitrary operation streams (submit limit/IOC/market, cancel, replace) over a
// small id/price/owner space, so duplicates, self-matches and rejects are
// frequent. Every report must be identical and the engine's invariants must
// hold after every operation.
#include <cstdint>
#include <cstdlib>

#include "lob/match/engine.hpp"
#include "naive_matcher.hpp"

using namespace lob::match;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* d, size_t n) {
  Engine e(16);
  testutil::NaiveMatcher ref;
  size_t got = 0;
  auto sink = [&](const Report& r) {
    if (got >= ref.out.size() || !(ref.out[got] == r)) std::abort();
    ++got;
  };
  for (size_t i = 0; i + 5 <= n; i += 5) {
    const uint8_t op = d[i] % 6;
    const uint64_t id = 1 + d[i + 1] % 48;
    const Side side = d[i + 2] & 1 ? Side::kBid : Side::kAsk;
    const uint32_t owner = (d[i + 2] >> 1) % 3;           // 0 = no self-match prevention
    const uint32_t px = d[i + 3] % 13;                    // 0 sometimes: reject path
    const uint32_t qty = d[i + 4] % 17;                   // 0 sometimes: reject path
    if (op <= 2) {
      const OrdType t = op == 0 ? OrdType::kLimit : (op == 1 ? OrdType::kIOC : OrdType::kMarket);
      const NewOrder o{id, owner, side, t, px, qty};
      ref.submit(o);
      e.submit(o, sink);
    } else if (op == 3) {
      ref.cancel(id);
      e.cancel(id, sink);
    } else {
      ref.replace(id, px, qty);
      e.replace(id, px, qty, sink);
    }
    if (got != ref.out.size() || !e.check_invariants() || e.resting() != ref.rest.size()) std::abort();
  }
  return 0;
}

// Fuzz target: all four order book implementations on arbitrary operation
// streams. The input bytes are decoded into ITCH order messages over a small
// reference/price/locate space (so references collide and anomalies happen
// often). After the whole stream:
//  - all four books must agree on the top-of-book hash after every message,
//    on every anomaly counter and on the live order count
//  - every book must pass its full invariant check
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <type_traits>
#include <vector>

#include "lob/book/fast_book.hpp"
#include "lob/book/order_book.hpp"
#include "lob/book/top_digest.hpp"
#include "lob/itch/parser.hpp"

namespace {

void put(std::vector<uint8_t>& b, size_t off, int width, uint64_t v) {
  for (int i = width - 1; i >= 0; --i) { b[off + static_cast<size_t>(i)] = static_cast<uint8_t>(v); v >>= 8; }
}

std::vector<uint8_t> build_stream(const uint8_t* d, size_t n) {
  std::vector<uint8_t> out;
  uint64_t ts = 1;
  for (size_t i = 0; i + 6 <= n; i += 6) {
    const uint8_t op = d[i] % 7, a = d[i + 1], c = d[i + 2], e = d[i + 3], f = d[i + 4], g = d[i + 5];
    const uint64_t ref = 1 + a % 64;                         // small ref space: collisions
    const uint16_t loc = static_cast<uint16_t>(1 + c % 3);
    const uint32_t shares = 1 + static_cast<uint32_t>(e) * 3;
    const uint32_t price = 1000 + static_cast<uint32_t>(f % 32);
    static const char kType[7] = {'A', 'F', 'E', 'C', 'X', 'D', 'U'};
    static const uint16_t kLen[7] = {36, 40, 31, 36, 23, 19, 35};
    const char t = kType[op];
    std::vector<uint8_t> m(2 + kLen[op], 0);
    put(m, 0, 2, kLen[op]);
    m[2] = static_cast<uint8_t>(t);
    put(m, 3, 2, loc);
    put(m, 7, 6, ts++);
    const size_t b = 2;  // payload offset
    switch (t) {
      case 'A': case 'F':
        put(m, b + 11, 8, ref);
        m[b + 19] = g % 9 == 0 ? 'Z' : (g % 2 ? 'B' : 'S');  // occasional bad side
        put(m, b + 20, 4, shares);
        std::memcpy(&m[b + 24], "FUZZ    ", 8);
        put(m, b + 32, 4, price);
        if (t == 'F') std::memcpy(&m[b + 36], "FUZZ", 4);
        break;
      case 'E': put(m, b + 11, 8, ref); put(m, b + 19, 4, shares); put(m, b + 23, 8, 1); break;
      case 'C': put(m, b + 11, 8, ref); put(m, b + 19, 4, shares); put(m, b + 23, 8, 1);
                m[b + 31] = 'Y'; put(m, b + 32, 4, price); break;
      case 'X': put(m, b + 11, 8, ref); put(m, b + 19, 4, shares); break;
      case 'D': put(m, b + 11, 8, ref); break;
      case 'U': put(m, b + 11, 8, ref); put(m, b + 19, 8, 1 + g % 64);
                put(m, b + 27, 4, shares); put(m, b + 31, 4, price); break;
    }
    out.insert(out.end(), m.begin(), m.end());
  }
  return out;
}

template <class B>
std::unique_ptr<lob::book::TopDigest<B>> replay(const std::vector<uint8_t>& s) {
  // Small capacity hints: the full-day defaults reserve hundreds of MB per book.
  std::unique_ptr<lob::book::TopDigest<B>> b;
  // 4 symbol slots: the stream only uses locates 1..3.
  if constexpr (std::is_same_v<B, lob::book::OrderBook>) b = std::make_unique<lob::book::TopDigest<B>>(64, 4);
  else b = std::make_unique<lob::book::TopDigest<B>>(64, 64, 4);
  const auto r = lob::itch::parse(s.data(), s.size(), *b);
  if (r.status != lob::itch::ParseStatus::kOk) std::abort();  // we built valid frames
  if (!b->check_invariants()) std::abort();
  return b;
}

template <class X, class Y>
void same(const X& x, const Y& y) {
  const auto &ex = x->errors(), &ey = y->errors();
  if (x->hash != y->hash || x->updates != y->updates || x->live_orders() != y->live_orders() ||
      ex.unknown_ref != ey.unknown_ref || ex.duplicate_ref != ey.duplicate_ref ||
      ex.over_execute != ey.over_execute || ex.over_cancel != ey.over_cancel ||
      ex.bad_side != ey.bad_side || ex.locate_mismatch != ey.locate_mismatch ||
      x->counters().executed_shares != y->counters().executed_shares)
    std::abort();
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const auto s = build_stream(data, size);
  auto base = replay<lob::book::OrderBook>(s);
  same(base, replay<lob::book::PoolMapBook>(s));
  same(base, replay<lob::book::OpenMapBook>(s));
  same(base, replay<lob::book::OpenVecBook>(s));
  return 0;
}

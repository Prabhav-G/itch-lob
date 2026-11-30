#pragma once
// TopNChain<Book>: per-symbol hash chain of the top 5 price levels on each
// side, folded after EVERY book-changing message (A, F, E, C, X, D, U). Used
// for the M3 differential against the independent Python reference book
// (python/lobref/ref_book.py), which computes the same chain.
//
// Definition (also in docs/VERIFICATION.md):
//   chain[L] starts at the FNV-1a offset basis; for each book-changing message
//   whose header stock locate is L, after the book update:
//     words = [L] + for bids then asks: the best 5 levels as (price, shares,
//             orders), best first, padded with (0, 0, 0)
//     for w in words: h = (h XOR w) * 0x100000001b3  (mod 2^64)
//   Per locate we also keep the number of folds and the executed shares
//   (E and C, after clamping).
#include <cstdint>
#include <vector>

#include "lob/book/fast_book.hpp"
#include "lob/book/order_book.hpp"

namespace lob::book {

template <class Book>
struct TopNChain : Book {
  using Book::Book;
  static constexpr size_t kDepth = 5;
  struct Chain { uint64_t updates = 0; uint64_t hash = 0xcbf29ce484222325ull; uint64_t executed = 0; };
  std::vector<Chain> chain = std::vector<Chain>(65536);

  void fold(uint16_t loc) {
    Chain& c = chain[loc];
    uint64_t h = c.hash;
    auto mix = [&](uint64_t w) { h = (h ^ w) * 0x100000001b3ull; };
    mix(loc);
    for (Side s : {Side::kBid, Side::kAsk}) {
      size_t k = 0;
      this->best_levels(loc, s, kDepth, [&](uint64_t px, uint64_t sh, uint64_t n) {
        mix(px); mix(sh); mix(n); ++k;
      });
      for (; k < kDepth; ++k) { mix(0); mix(0); mix(0); }
    }
    c.hash = h;
    ++c.updates;
  }

  template <class M>
  void apply(const M& m) {
    const uint64_t before = this->counters().executed_shares;
    Book::on(m);
    chain[m.h.stock_locate].executed += this->counters().executed_shares - before;
    fold(m.h.stock_locate);
  }

  using Book::on;
  void on(const itch::AddOrder& m) { apply(m); }
  void on(const itch::AddOrderMpid& m) { apply(m); }
  void on(const itch::OrderExecuted& m) { apply(m); }
  void on(const itch::OrderExecutedWithPrice& m) { apply(m); }
  void on(const itch::OrderCancel& m) { apply(m); }
  void on(const itch::OrderDelete& m) { apply(m); }
  void on(const itch::OrderReplace& m) { apply(m); }
};

}  // namespace lob::book

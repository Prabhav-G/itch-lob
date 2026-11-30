#pragma once
// TopDigest<Book>: wraps any book and, after EVERY book-changing message,
// folds the touched symbol's top of book (best bid px/shares, best ask
// px/shares) into a running 64-bit hash. Two book implementations that agree
// on this hash agree on the top of book after every message of the day.
#include <cstdint>

#include "lob/book/fast_book.hpp"
#include "lob/book/order_book.hpp"

namespace lob::book {

inline TopOfBook top_of(const OrderBook& b, uint16_t loc) { return b.top_as<TopOfBook>(loc); }
template <class I, class L>
inline TopOfBook top_of(const BasicBook<I, L>& b, uint16_t loc) { return b.top(loc); }

template <class Book>
struct TopDigest : Book {
  using Book::Book;
  uint64_t hash = 0xcbf29ce484222325ull;
  uint64_t updates = 0;

  void fold(uint16_t loc) {
    const TopOfBook t = top_of(static_cast<const Book&>(*this), loc);
    const uint64_t words[5] = {loc, t.bid_px, t.bid_sh, t.ask_px, t.ask_sh};
    for (uint64_t w : words) hash = (hash ^ w) * 0x100000001b3ull;  // FNV-1a over words
    ++updates;
  }

  using Book::on;
  void on(const itch::AddOrder& m) { Book::on(m); fold(m.h.stock_locate); }
  void on(const itch::AddOrderMpid& m) { Book::on(m); fold(m.h.stock_locate); }
  void on(const itch::OrderExecuted& m) { Book::on(m); fold(m.h.stock_locate); }
  void on(const itch::OrderExecutedWithPrice& m) { Book::on(m); fold(m.h.stock_locate); }
  void on(const itch::OrderCancel& m) { Book::on(m); fold(m.h.stock_locate); }
  void on(const itch::OrderDelete& m) { Book::on(m); fold(m.h.stock_locate); }
  void on(const itch::OrderReplace& m) { Book::on(m); fold(m.h.stock_locate); }
};

}  // namespace lob::book

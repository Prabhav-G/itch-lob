#pragma once
// Zero-copy ITCH 5.0 parser over a contiguous buffer of length-prefixed
// messages (the layout of Nasdaq's daily ITCH files: [u16 BE length][payload]).
//
// Dispatch is static: the Handler is a template parameter, so every on_*()
// call can be inlined. Handlers derive from NullHandler and hide only the
// callbacks they care about.
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "lob/itch/endian.hpp"
#include "lob/itch/messages.hpp"

namespace lob::itch {

struct NullHandler {
  void on(const SystemEvent&) {}
  void on(const StockDirectory&) {}
  void on(const StockTradingAction&) {}
  void on(const RegShoRestriction&) {}
  void on(const MarketParticipantPosition&) {}
  void on(const MwcbDeclineLevel&) {}
  void on(const MwcbStatus&) {}
  void on(const IpoQuotingPeriodUpdate&) {}
  void on(const LuldAuctionCollar&) {}
  void on(const OperationalHalt&) {}
  void on(const AddOrder&) {}
  void on(const AddOrderMpid&) {}
  void on(const OrderExecuted&) {}
  void on(const OrderExecutedWithPrice&) {}
  void on(const OrderCancel&) {}
  void on(const OrderDelete&) {}
  void on(const OrderReplace&) {}
  void on(const Trade&) {}
  void on(const CrossTrade&) {}
  void on(const BrokenTrade&) {}
  void on(const Noii&) {}
  void on(const RetailInterest&) {}
  void on(const DlcrPriceDiscovery&) {}
};

enum class ParseStatus { kOk, kNeedMoreData, kUnknownType, kBadLength };

struct ParseResult {
  ParseStatus status = ParseStatus::kOk;
  size_t consumed = 0;       // bytes fully consumed (always a message boundary)
  uint64_t messages = 0;     // messages decoded and dispatched
  uint8_t bad_type = 0;      // set for kUnknownType / kBadLength
  uint16_t bad_length = 0;
};

namespace detail {

template <size_t N>
inline std::array<char, N> alpha(const uint8_t* p) noexcept {
  std::array<char, N> a;
  std::memcpy(a.data(), p, N);
  return a;
}
inline char ch(const uint8_t* p) noexcept { return static_cast<char>(*p); }

inline Header header(const uint8_t* m) noexcept {
  return Header{ch(m), load_be16(m + 1), load_be16(m + 3), load_be48(m + 5)};
}

// Decode one message whose type and length have already been validated.
template <class Handler>
inline void dispatch(const uint8_t* m, Handler& h) {
  const Header hd = header(m);
  switch (m[0]) {
    case 'S': h.on(SystemEvent{hd, ch(m + 11)}); break;
    case 'R':
      h.on(StockDirectory{hd, alpha<8>(m + 11), ch(m + 19), ch(m + 20), load_be32(m + 21),
                          ch(m + 25), ch(m + 26), alpha<2>(m + 27), ch(m + 29), ch(m + 30),
                          ch(m + 31), ch(m + 32), ch(m + 33), load_be32(m + 34), ch(m + 38)});
      break;
    case 'H':
      h.on(StockTradingAction{hd, alpha<8>(m + 11), ch(m + 19), ch(m + 20), alpha<4>(m + 21)});
      break;
    case 'Y': h.on(RegShoRestriction{hd, alpha<8>(m + 11), ch(m + 19)}); break;
    case 'L':
      h.on(MarketParticipantPosition{hd, alpha<4>(m + 11), alpha<8>(m + 15), ch(m + 23),
                                     ch(m + 24), ch(m + 25)});
      break;
    case 'V':
      h.on(MwcbDeclineLevel{hd, load_be64(m + 11), load_be64(m + 19), load_be64(m + 27)});
      break;
    case 'W': h.on(MwcbStatus{hd, ch(m + 11)}); break;
    case 'K':
      h.on(IpoQuotingPeriodUpdate{hd, alpha<8>(m + 11), load_be32(m + 19), ch(m + 23),
                                  load_be32(m + 24)});
      break;
    case 'J':
      h.on(LuldAuctionCollar{hd, alpha<8>(m + 11), load_be32(m + 19), load_be32(m + 23),
                             load_be32(m + 27), load_be32(m + 31)});
      break;
    case 'h': h.on(OperationalHalt{hd, alpha<8>(m + 11), ch(m + 19), ch(m + 20)}); break;
    case 'A':
      h.on(AddOrder{hd, load_be64(m + 11), ch(m + 19), load_be32(m + 20), alpha<8>(m + 24),
                    load_be32(m + 32)});
      break;
    case 'F':
      h.on(AddOrderMpid{hd, load_be64(m + 11), ch(m + 19), load_be32(m + 20), alpha<8>(m + 24),
                        load_be32(m + 32), alpha<4>(m + 36)});
      break;
    case 'E':
      h.on(OrderExecuted{hd, load_be64(m + 11), load_be32(m + 19), load_be64(m + 23)});
      break;
    case 'C':
      h.on(OrderExecutedWithPrice{hd, load_be64(m + 11), load_be32(m + 19), load_be64(m + 23),
                                  ch(m + 31), load_be32(m + 32)});
      break;
    case 'X': h.on(OrderCancel{hd, load_be64(m + 11), load_be32(m + 19)}); break;
    case 'D': h.on(OrderDelete{hd, load_be64(m + 11)}); break;
    case 'U':
      h.on(OrderReplace{hd, load_be64(m + 11), load_be64(m + 19), load_be32(m + 27),
                        load_be32(m + 31)});
      break;
    case 'P':
      h.on(Trade{hd, load_be64(m + 11), ch(m + 19), load_be32(m + 20), alpha<8>(m + 24),
                 load_be32(m + 32), load_be64(m + 36)});
      break;
    case 'Q':
      h.on(CrossTrade{hd, load_be64(m + 11), alpha<8>(m + 19), load_be32(m + 27),
                      load_be64(m + 31), ch(m + 39)});
      break;
    case 'B': h.on(BrokenTrade{hd, load_be64(m + 11)}); break;
    case 'I':
      h.on(Noii{hd, load_be64(m + 11), load_be64(m + 19), ch(m + 27), alpha<8>(m + 28),
                load_be32(m + 36), load_be32(m + 40), load_be32(m + 44), ch(m + 48),
                ch(m + 49)});
      break;
    case 'N': h.on(RetailInterest{hd, alpha<8>(m + 11), ch(m + 19)}); break;
    case 'O':
      h.on(DlcrPriceDiscovery{hd, alpha<8>(m + 11), ch(m + 19), load_be32(m + 20),
                              load_be32(m + 24), load_be32(m + 28), load_be64(m + 32),
                              load_be32(m + 40), load_be32(m + 44)});
      break;
    default: __builtin_unreachable();  // caller validated the type
  }
}

}  // namespace detail

// Parse as many complete messages as `buf` holds. Stops at the first
// incomplete message (kNeedMoreData, so a streaming caller can append more
// bytes), or at the first message that violates the spec (strict: an unknown
// type or a length that differs from the spec length is an error, never
// skipped silently).
template <class Handler>
ParseResult parse(const uint8_t* buf, size_t size, Handler& h) {
  ParseResult r;
  size_t off = 0;
  while (off + 2 <= size) {
    const uint16_t len = load_be16(buf + off);
    if (off + 2 + len > size) {
      r.status = ParseStatus::kNeedMoreData;
      break;
    }
    const uint8_t* m = buf + off + 2;
    const uint16_t expect = len ? kMessageLength[m[0]] : 0;
    if (expect == 0 || expect != len) {
      r.status = (len && expect == 0) ? ParseStatus::kUnknownType : ParseStatus::kBadLength;
      r.bad_type = len ? m[0] : 0;
      r.bad_length = len;
      break;
    }
    detail::dispatch(m, h);
    ++r.messages;
    off += 2 + size_t{len};
  }
  if (r.status == ParseStatus::kOk && off < size) r.status = ParseStatus::kNeedMoreData;
  r.consumed = off;
  return r;
}

}  // namespace lob::itch

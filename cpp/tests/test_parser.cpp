// Unit tests: hand-built wire messages (offsets typed in from the spec tables,
// independently of parser.hpp) are decoded and every field is checked.
#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <vector>

#include "lob/io/input.hpp"
#include "lob/itch/digest.hpp"
#include "lob/itch/parser.hpp"

using namespace lob::itch;

namespace {

// Builds one message: [u16 BE length][payload], payload initialised to zeros.
struct Msg {
  std::vector<uint8_t> b;
  Msg(char type, size_t len) : b(2 + len, 0) {
    b[0] = static_cast<uint8_t>(len >> 8);
    b[1] = static_cast<uint8_t>(len);
    b[2] = static_cast<uint8_t>(type);
  }
  Msg& be(size_t off, int width, uint64_t v) {  // off = payload offset from spec
    for (int i = width - 1; i >= 0; --i) { b[2 + off + static_cast<size_t>(i)] = static_cast<uint8_t>(v & 0xff); v >>= 8; }
    return *this;
  }
  Msg& str(size_t off, const std::string& s) {
    std::memcpy(&b[2 + off], s.data(), s.size());
    return *this;
  }
  Msg& hdr(uint16_t locate, uint16_t tracking, uint64_t ts) {
    return be(1, 2, locate).be(3, 2, tracking).be(5, 6, ts);
  }
};

std::vector<uint8_t> cat(std::initializer_list<Msg> ms) {
  std::vector<uint8_t> out;
  for (auto& m : ms) out.insert(out.end(), m.b.begin(), m.b.end());
  return out;
}

struct Rec : NullHandler {
  using NullHandler::on;
  std::vector<AddOrder> a; std::vector<AddOrderMpid> f; std::vector<OrderExecuted> e;
  std::vector<OrderExecutedWithPrice> c; std::vector<OrderCancel> x; std::vector<OrderDelete> d;
  std::vector<OrderReplace> u; std::vector<Trade> p; std::vector<CrossTrade> q;
  std::vector<BrokenTrade> bk; std::vector<StockDirectory> r; std::vector<SystemEvent> s;
  std::vector<Noii> i; std::vector<DlcrPriceDiscovery> o; std::vector<MwcbDeclineLevel> v;
  void on(const AddOrder& m) { a.push_back(m); }
  void on(const AddOrderMpid& m) { f.push_back(m); }
  void on(const OrderExecuted& m) { e.push_back(m); }
  void on(const OrderExecutedWithPrice& m) { c.push_back(m); }
  void on(const OrderCancel& m) { x.push_back(m); }
  void on(const OrderDelete& m) { d.push_back(m); }
  void on(const OrderReplace& m) { u.push_back(m); }
  void on(const Trade& m) { p.push_back(m); }
  void on(const CrossTrade& m) { q.push_back(m); }
  void on(const BrokenTrade& m) { bk.push_back(m); }
  void on(const StockDirectory& m) { r.push_back(m); }
  void on(const SystemEvent& m) { s.push_back(m); }
  void on(const Noii& m) { i.push_back(m); }
  void on(const DlcrPriceDiscovery& m) { o.push_back(m); }
  void on(const MwcbDeclineLevel& m) { v.push_back(m); }
};

template <class H>
ParseResult run(const std::vector<uint8_t>& buf, H& h) { return parse(buf.data(), buf.size(), h); }

std::string s8(const Alpha8& a) { return std::string(a.data(), 8); }

constexpr uint64_t kTs = 0x0000123456789ABCull;  // uses all 6 timestamp bytes

}  // namespace

TEST(Lengths, MatchSpecTable) {
  // Typed in from the spec's message tables (total length incl. type byte).
  const std::pair<char, int> spec[] = {
      {'S', 12}, {'R', 39}, {'H', 25}, {'Y', 20}, {'L', 26}, {'V', 35}, {'W', 12}, {'K', 28},
      {'J', 35}, {'h', 21}, {'A', 36}, {'F', 40}, {'E', 31}, {'C', 36}, {'X', 23}, {'D', 19},
      {'U', 35}, {'P', 44}, {'Q', 40}, {'B', 19}, {'I', 50}, {'N', 20}, {'O', 48}};
  int known = 0;
  for (auto [t, len] : spec) EXPECT_EQ(kMessageLength[static_cast<uint8_t>(t)], len) << t;
  for (auto l : kMessageLength) known += l != 0;
  EXPECT_EQ(known, 23);
}

TEST(Endian, Loads) {
  const uint8_t b[8] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
  EXPECT_EQ(load_be16(b), 0x0102u);
  EXPECT_EQ(load_be32(b), 0x01020304u);
  EXPECT_EQ(load_be48(b), 0x010203040506ull);
  EXPECT_EQ(load_be64(b), 0x0102030405060708ull);
}

TEST(Decode, AddOrderAllFields) {
  Rec h;
  auto buf = cat({Msg('A', 36).hdr(0xBEEF, 0x1234, kTs).be(11, 8, 0x1122334455667788ull)
                      .str(19, "B").be(20, 4, 0xDEADBEEF).str(24, "AAPL    ").be(32, 4, 1234500)});
  auto r = run(buf, h);
  ASSERT_EQ(r.status, ParseStatus::kOk);
  ASSERT_EQ(h.a.size(), 1u);
  const auto& m = h.a[0];
  EXPECT_EQ(m.h.type, 'A');
  EXPECT_EQ(m.h.stock_locate, 0xBEEF);
  EXPECT_EQ(m.h.tracking_number, 0x1234);
  EXPECT_EQ(m.h.timestamp, kTs);
  EXPECT_EQ(m.order_ref, 0x1122334455667788ull);
  EXPECT_EQ(m.side, 'B');
  EXPECT_EQ(m.shares, 0xDEADBEEFu);
  EXPECT_EQ(s8(m.stock), "AAPL    ");
  EXPECT_EQ(m.price, 1234500u);
}

TEST(Decode, AddOrderMpid) {
  Rec h;
  auto buf = cat({Msg('F', 40).hdr(7, 8, kTs).be(11, 8, 42).str(19, "S").be(20, 4, 100)
                      .str(24, "MSFT    ").be(32, 4, 4000000).str(36, "GSCO")});
  ASSERT_EQ(run(buf, h).status, ParseStatus::kOk);
  const auto& m = h.f.at(0);
  EXPECT_EQ(m.order_ref, 42u); EXPECT_EQ(m.side, 'S'); EXPECT_EQ(m.shares, 100u);
  EXPECT_EQ(s8(m.stock), "MSFT    "); EXPECT_EQ(m.price, 4000000u);
  EXPECT_EQ(std::string(m.attribution.data(), 4), "GSCO");
}

TEST(Decode, ExecutionsCancelDeleteReplace) {
  Rec h;
  auto buf = cat({
      Msg('E', 31).hdr(1, 2, kTs).be(11, 8, 99).be(19, 4, 300).be(23, 8, 0xA1A2A3A4A5A6A7A8ull),
      Msg('C', 36).hdr(1, 2, kTs).be(11, 8, 98).be(19, 4, 50).be(23, 8, 77).str(31, "Y").be(32, 4, 1999900),
      Msg('X', 23).hdr(1, 2, kTs).be(11, 8, 97).be(19, 4, 25),
      Msg('D', 19).hdr(1, 2, kTs).be(11, 8, 96),
      Msg('U', 35).hdr(1, 2, kTs).be(11, 8, 95).be(19, 8, 1095).be(27, 4, 600).be(31, 4, 555500),
  });
  auto r = run(buf, h);
  ASSERT_EQ(r.status, ParseStatus::kOk);
  EXPECT_EQ(r.messages, 5u);
  EXPECT_EQ(h.e.at(0).order_ref, 99u); EXPECT_EQ(h.e[0].executed_shares, 300u);
  EXPECT_EQ(h.e[0].match_number, 0xA1A2A3A4A5A6A7A8ull);
  EXPECT_EQ(h.c.at(0).order_ref, 98u); EXPECT_EQ(h.c[0].executed_shares, 50u);
  EXPECT_EQ(h.c[0].match_number, 77u); EXPECT_EQ(h.c[0].printable, 'Y');
  EXPECT_EQ(h.c[0].execution_price, 1999900u);
  EXPECT_EQ(h.x.at(0).order_ref, 97u); EXPECT_EQ(h.x[0].cancelled_shares, 25u);
  EXPECT_EQ(h.d.at(0).order_ref, 96u);
  EXPECT_EQ(h.u.at(0).original_order_ref, 95u); EXPECT_EQ(h.u[0].new_order_ref, 1095u);
  EXPECT_EQ(h.u[0].shares, 600u); EXPECT_EQ(h.u[0].price, 555500u);
}

TEST(Decode, TradesAndBroken) {
  Rec h;
  auto buf = cat({
      Msg('P', 44).hdr(3, 4, kTs).be(11, 8, 0).str(19, "B").be(20, 4, 200).str(24, "QQQ     ")
          .be(32, 4, 5000000).be(36, 8, 123456789),
      Msg('Q', 40).hdr(3, 4, kTs).be(11, 8, 0x0102030405060708ull).str(19, "QQQ     ")
          .be(27, 4, 5010000).be(31, 8, 987).str(39, "O"),
      Msg('B', 19).hdr(3, 4, kTs).be(11, 8, 987),
  });
  ASSERT_EQ(run(buf, h).status, ParseStatus::kOk);
  EXPECT_EQ(h.p.at(0).side, 'B'); EXPECT_EQ(h.p[0].shares, 200u);
  EXPECT_EQ(s8(h.p[0].stock), "QQQ     "); EXPECT_EQ(h.p[0].price, 5000000u);
  EXPECT_EQ(h.p[0].match_number, 123456789u);
  EXPECT_EQ(h.q.at(0).shares, 0x0102030405060708ull); EXPECT_EQ(h.q[0].cross_price, 5010000u);
  EXPECT_EQ(h.q[0].match_number, 987u); EXPECT_EQ(h.q[0].cross_type, 'O');
  EXPECT_EQ(h.bk.at(0).match_number, 987u);
}

TEST(Decode, DirectorySystemNoiiDlcrMwcb) {
  Rec h;
  auto buf = cat({
      Msg('S', 12).hdr(0, 0, kTs).str(11, "O"),
      Msg('R', 39).hdr(5, 0, kTs).str(11, "NVDA    ").str(19, "Q").str(20, "N").be(21, 4, 100)
          .str(25, "N").str(26, "C").str(27, "Z ").str(29, "P").str(30, "N").str(31, " ")
          .str(32, "1").str(33, "N").be(34, 4, 30000).str(38, "N"),
      Msg('I', 50).hdr(5, 0, kTs).be(11, 8, 1000).be(19, 8, 200).str(27, "B").str(28, "NVDA    ")
          .be(36, 4, 1).be(40, 4, 2).be(44, 4, 3).str(48, "C").str(49, "L"),
      Msg('O', 48).hdr(5, 0, kTs).str(11, "NEWCO   ").str(19, "Y").be(20, 4, 10).be(24, 4, 20)
          .be(28, 4, 30).be(32, 8, 0x0A0B0C0D0E0F1011ull).be(40, 4, 40).be(44, 4, 50),
      Msg('V', 35).hdr(0, 0, kTs).be(11, 8, 111).be(19, 8, 222).be(27, 8, 333),
  });
  ASSERT_EQ(run(buf, h).status, ParseStatus::kOk);
  EXPECT_EQ(h.s.at(0).event_code, 'O');
  const auto& r = h.r.at(0);
  EXPECT_EQ(s8(r.stock), "NVDA    "); EXPECT_EQ(r.market_category, 'Q');
  EXPECT_EQ(r.financial_status, 'N'); EXPECT_EQ(r.round_lot_size, 100u);
  EXPECT_EQ(r.issue_classification, 'C'); EXPECT_EQ(r.authenticity, 'P');
  EXPECT_EQ(r.luld_ref_price_tier, '1'); EXPECT_EQ(r.etp_leverage_factor, 30000u);
  EXPECT_EQ(r.inverse_indicator, 'N');
  const auto& i = h.i.at(0);
  EXPECT_EQ(i.paired_shares, 1000u); EXPECT_EQ(i.imbalance_shares, 200u);
  EXPECT_EQ(i.imbalance_direction, 'B'); EXPECT_EQ(i.far_price, 1u); EXPECT_EQ(i.near_price, 2u);
  EXPECT_EQ(i.current_reference_price, 3u); EXPECT_EQ(i.cross_type, 'C');
  EXPECT_EQ(i.price_variation_indicator, 'L');
  const auto& o = h.o.at(0);
  EXPECT_EQ(o.min_allowable_price, 10u); EXPECT_EQ(o.max_allowable_price, 20u);
  EXPECT_EQ(o.near_execution_price, 30u); EXPECT_EQ(o.near_execution_time, 0x0A0B0C0D0E0F1011ull);
  EXPECT_EQ(o.lower_price_range_collar, 40u); EXPECT_EQ(o.upper_price_range_collar, 50u);
  EXPECT_EQ(h.v.at(0).level1, 111u); EXPECT_EQ(h.v[0].level3, 333u);
}

TEST(Framing, TruncatedMessageNeedsMoreData) {
  Rec h;
  auto buf = cat({Msg('D', 19).hdr(1, 1, 1).be(11, 8, 5), Msg('D', 19).hdr(1, 1, 2).be(11, 8, 6)});
  buf.resize(buf.size() - 3);
  auto r = run(buf, h);
  EXPECT_EQ(r.status, ParseStatus::kNeedMoreData);
  EXPECT_EQ(r.messages, 1u);
  EXPECT_EQ(r.consumed, 21u);
}

TEST(Framing, WrongLengthIsAnError) {
  Rec h;
  auto buf = cat({Msg('D', 20).hdr(1, 1, 1)});  // D must be 19
  auto r = run(buf, h);
  EXPECT_EQ(r.status, ParseStatus::kBadLength);
  EXPECT_EQ(r.bad_type, 'D');
  EXPECT_EQ(r.messages, 0u);
}

TEST(Framing, UnknownTypeIsAnError) {
  Rec h;
  auto buf = cat({Msg('S', 12).hdr(0, 0, 1).str(11, "O"), Msg('Z', 12)});
  auto r = run(buf, h);
  EXPECT_EQ(r.status, ParseStatus::kUnknownType);
  EXPECT_EQ(r.bad_type, 'Z');
  EXPECT_EQ(r.messages, 1u);
  EXPECT_EQ(r.consumed, 14u);
}

TEST(Framing, ZeroLengthIsAnError) {
  Rec h;
  std::vector<uint8_t> buf = {0, 0, 0, 0};
  EXPECT_EQ(run(buf, h).status, ParseStatus::kBadLength);
}

TEST(Framing, EmptyBufferOk) {
  Rec h;
  std::vector<uint8_t> buf;
  auto r = run(buf, h);
  EXPECT_EQ(r.status, ParseStatus::kOk);
  EXPECT_EQ(r.messages, 0u);
}

// Streaming: every chunk size (1..64 bytes per read) must produce the same
// digest as a single contiguous parse, so messages split across reads are
// reassembled correctly.
TEST(Stream, ChunkBoundariesDoNotChangeResult) {
  std::vector<Msg> ms;
  for (int k = 0; k < 50; ++k) {
    ms.push_back(Msg('A', 36).hdr(static_cast<uint16_t>(k), 1, 1000u + static_cast<uint64_t>(k))
                     .be(11, 8, static_cast<uint64_t>(k)).str(19, "B").be(20, 4, 100).str(24, "AAPL    ").be(32, 4, 1));
    ms.push_back(Msg('E', 31).hdr(static_cast<uint16_t>(k), 1, 2000u + static_cast<uint64_t>(k))
                     .be(11, 8, static_cast<uint64_t>(k)).be(19, 4, 10).be(23, 8, 5));
    ms.push_back(Msg('I', 50).hdr(static_cast<uint16_t>(k), 1, 3000u + static_cast<uint64_t>(k)).str(27, "S"));
  }
  std::vector<uint8_t> all;
  for (auto& m : ms) all.insert(all.end(), m.b.begin(), m.b.end());

  Digest ref;
  ASSERT_EQ(parse(all.data(), all.size(), ref).status, ParseStatus::kOk);

  for (size_t step = 1; step <= 64; ++step) {
    size_t pos = 0;
    auto reader = [&](uint8_t* dst, size_t cap) -> size_t {
      const size_t n = std::min({step, cap, all.size() - pos});
      std::memcpy(dst, all.data() + pos, n);
      pos += n;
      return n;
    };
    Digest d;
    auto r = lob::io::parse_stream(reader, d, 128);
    ASSERT_EQ(r.status, ParseStatus::kOk) << step;
    ASSERT_EQ(r.messages, 150u) << step;
    for (size_t t = 0; t < 256; ++t) {
      ASSERT_EQ(d.by_type[t].count, ref.by_type[t].count) << step;
      ASSERT_EQ(d.by_type[t].sum, ref.by_type[t].sum) << step;
    }
  }
}

TEST(Stream, TruncatedStreamReported) {
  auto all = cat({Msg('D', 19).hdr(1, 1, 1).be(11, 8, 5)});
  all.pop_back();
  size_t pos = 0;
  auto reader = [&](uint8_t* dst, size_t cap) -> size_t {
    const size_t n = std::min(cap, all.size() - pos);
    std::memcpy(dst, all.data() + pos, n);
    pos += n;
    return n;
  };
  Digest d;
  EXPECT_EQ(lob::io::parse_stream(reader, d, 64).status, ParseStatus::kNeedMoreData);
}

TEST(Digest, WeightsDetectSwappedFields) {
  // Same field values, but shares and price swapped: digests must differ.
  Digest d1, d2;
  auto a = cat({Msg('A', 36).hdr(1, 1, 1).be(11, 8, 1).str(19, "B").be(20, 4, 100).str(24, "X       ").be(32, 4, 200)});
  auto b = cat({Msg('A', 36).hdr(1, 1, 1).be(11, 8, 1).str(19, "B").be(20, 4, 200).str(24, "X       ").be(32, 4, 100)});
  parse(a.data(), a.size(), d1);
  parse(b.data(), b.size(), d2);
  EXPECT_NE(d1.by_type['A'].sum, d2.by_type['A'].sum);
}

TEST(Digest, KnownValue) {
  // msg_digest for a 'D' message = 1*'D' + 2*locate + 3*tracking + 4*ts + 5*ref
  Digest d;
  auto b = cat({Msg('D', 19).hdr(7, 9, 1000).be(11, 8, 42)});
  parse(b.data(), b.size(), d);
  EXPECT_EQ(d.by_type['D'].sum, 1u * 'D' + 2u * 7 + 3u * 9 + 4u * 1000 + 5u * 42);
}

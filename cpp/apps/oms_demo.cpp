// oms_demo: runs a fixed synthetic scenario through Simulator + OMS, writes the
// binary audit log, and prints a JSON summary (positions, fills per order).
// Used by python/tests to check that the Python audit-log reader reconstructs
// exactly what the C++ OMS recorded (cross-language format check).
//
//   oms_demo <audit_log_out.bin>
#include <cstdio>
#include <string>
#include <vector>

#include "lob/oms/oms.hpp"

using namespace lob::oms;

namespace {
constexpr uint16_t kLoc = 7;
void put(std::vector<uint8_t>& b, size_t off, int w, uint64_t v) {
  for (int i = w - 1; i >= 0; --i) { b[off + static_cast<size_t>(i)] = static_cast<uint8_t>(v); v >>= 8; }
}
void msg(std::vector<uint8_t>& out, char t, uint64_t ts, std::initializer_list<std::pair<size_t, std::pair<int, uint64_t>>> f,
         std::initializer_list<std::pair<size_t, char>> chars, size_t len) {
  std::vector<uint8_t> m(2 + len, 0);
  put(m, 0, 2, len);
  m[2] = static_cast<uint8_t>(t);
  put(m, 3, 2, kLoc);
  put(m, 7, 6, ts);
  for (auto& [off, wv] : f) put(m, 2 + off, wv.first, wv.second);
  for (auto& [off, c] : chars) m[2 + off] = static_cast<uint8_t>(c);
  out.insert(out.end(), m.begin(), m.end());
}
void add(std::vector<uint8_t>& o, uint64_t ts, uint64_t ref, char side, uint32_t sh, uint32_t px) {
  msg(o, 'A', ts, {{11, {8, ref}}, {20, {4, sh}}, {32, {4, px}}}, {{19, side}}, 36);
}
void exec(std::vector<uint8_t>& o, uint64_t ts, uint64_t ref, uint32_t sh) {
  msg(o, 'E', ts, {{11, {8, ref}}, {19, {4, sh}}, {23, {8, 1}}}, {}, 31);
}

struct Demo : Algo {
  std::vector<uint64_t> ids;
  void on_start(Oms& o) override {
    for (uint64_t t : {uint64_t{15}, uint64_t{16}, uint64_t{17}, uint64_t{18}, uint64_t{50}}) o.timer(t, t);
  }
  void on_timer(Oms& o, uint64_t t) override {
    if (t == 15) ids.push_back(o.send(kLoc, Side::kBid, 102, 30, Tif::kIOC).id);   // takes 12 @102, rest cancelled
    if (t == 16) ids.push_back(o.send(kLoc, Side::kAsk, 100, 20, Tif::kDay).id);   // takes 20 of the bid @100
    if (t == 17) ids.push_back(o.send(kLoc, Side::kBid, 100, 7, Tif::kDay).id);    // rests behind real bid (stays unfilled: see below)
    if (t == 18) o.send(kLoc, Side::kBid, 100, 50'000, Tif::kDay);                 // risk reject: order size
    if (t == 50) o.cancel(ids.back());
  }
};
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) { std::fprintf(stderr, "usage: %s <audit_out.bin>\n", argv[0]); return 2; }
  std::vector<uint8_t> buf;
  msg(buf, 'H', 0, {}, {{19, 'T'}}, 25);
  add(buf, 10, 1, 'S', 12, 102);
  add(buf, 11, 2, 'B', 40, 100);
  // The real bid (40) was partly taken by our sell (20). The simulator still counts
  // its full 40 shares as ahead of our resting buy, so this execution of 25 does
  // not reach it (documented limitation in sim.hpp; conservative).
  exec(buf, 40, 2, 25);
  Demo d;
  RiskLimits lim;
  Oms oms(lim, &d);
  lob::sim::Simulator sim(lob::sim::Config{}, &oms);
  sim.start();
  lob::itch::parse(buf.data(), buf.size(), sim);
  sim.finish();
  oms.log().write(argv[1]);
  std::printf("{\"records\": %zu, \"position\": %lld, \"orders\": {", oms.log().records().size(),
              static_cast<long long>(oms.position(kLoc)));
  for (size_t i = 0; i < d.ids.size(); ++i) {
    const OrderView* v = oms.order(d.ids[i]);
    std::printf("%s\"%llu\": {\"filled\": %u, \"state\": \"%s\"}", i ? ", " : "",
                static_cast<unsigned long long>(v->id), v->filled, name(v->state));
  }
  std::printf("}, \"risk_rejects\": %llu}\n",
              static_cast<unsigned long long>(oms.stats().risk_rejects[static_cast<int>(RiskReason::kOrderSize)]));
  return 0;
}

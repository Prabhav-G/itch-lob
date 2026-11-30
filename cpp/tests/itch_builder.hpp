#pragma once
// Test helper: build ITCH 5.0 wire messages by spec offset.
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

namespace testutil {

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

inline std::vector<uint8_t> cat(std::initializer_list<Msg> ms) {
  std::vector<uint8_t> out;
  for (auto& m : ms) out.insert(out.end(), m.b.begin(), m.b.end());
  return out;
}

}  // namespace testutil

using testutil::Msg;
using testutil::cat;

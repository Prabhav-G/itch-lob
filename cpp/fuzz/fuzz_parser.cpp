// Fuzz target: the ITCH parser on arbitrary bytes.
//  - must never crash or read out of bounds (run under ASan/UBSan)
//  - parsing the input in one piece and streaming it in small chunks must give
//    the same status, message count and digest (differential property)
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "lob/io/input.hpp"
#include "lob/itch/digest.hpp"
#include "lob/itch/parser.hpp"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size < 1) return 0;
  const size_t step = 1 + data[0] % 64;  // first byte picks the streaming chunk size
  const uint8_t* p = data + 1;
  const size_t n = size - 1;

  auto whole = std::make_unique<lob::itch::Digest>();
  const auto r1 = lob::itch::parse(p, n, *whole);

  auto streamed = std::make_unique<lob::itch::Digest>();
  size_t pos = 0;
  auto reader = [&](uint8_t* dst, size_t cap) -> size_t {
    const size_t k = std::min({step, cap, n - pos});
    std::memcpy(dst, p + pos, k);
    pos += k;
    return k;
  };
  const auto r2 = lob::io::parse_stream(reader, *streamed, 256);

  // Contiguous parse stops at the first error or incomplete message; the
  // stream must agree on how many messages were decoded and on their digest.
  const bool r1_err = r1.status == lob::itch::ParseStatus::kUnknownType ||
                      r1.status == lob::itch::ParseStatus::kBadLength;
  const bool r2_err = r2.status == lob::itch::ParseStatus::kUnknownType ||
                      r2.status == lob::itch::ParseStatus::kBadLength;
  if (r1.messages != r2.messages || r1_err != r2_err) std::abort();
  for (size_t t = 0; t < 256; ++t)
    if (whole->by_type[t].count != streamed->by_type[t].count ||
        whole->by_type[t].sum != streamed->by_type[t].sum)
      std::abort();
  return 0;
}

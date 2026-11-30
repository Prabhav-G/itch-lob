// itch_bench: throughput benchmark for the ITCH parser.
//
//   itch_bench <mode> <file> [runs]
//
// Modes (throughput always counts uncompressed ITCH bytes):
//   framing       walk length prefixes and count message types only (no field decode)
//   decode        full decode of every field into structs + verification digest
//                 framing/decode read the file into RAM in 1 GiB chunks (untimed)
//                 and time ONLY the parsing; parser state carries across chunks,
//                 so the whole file is covered. Measures CPU cost, excludes I/O.
//   mmap_decode   end-to-end: decode from an mmap of the raw file (includes page
//                 faults / disk reads when the file does not fit in page cache)
//   gz            end-to-end: decode streaming from the .gz file (includes inflate)
//
// Prints one line per run and a summary line with median/min/max, as
// machine-readable "key=value" pairs for scripts/record_result.py.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "lob/io/input.hpp"
#include "lob/itch/digest.hpp"

namespace {

struct RunOut { double secs; uint64_t messages; uint64_t bytes; uint64_t check; };

size_t frame_buf(const uint8_t* p, size_t size, std::array<uint64_t, 256>& counts, uint64_t& n) {
  size_t off = 0;
  while (off + 2 <= size) {
    const uint16_t len = lob::itch::load_be16(p + off);
    if (off + 2 + len > size) break;
    if (len == 0) {  // a zero-length frame has no type byte; reading p[off + 2] could overrun
      std::fprintf(stderr, "ERROR: zero-length frame at byte %zu\n", off);
      std::exit(1);
    }
    ++counts[p[off + 2]];
    off += 2 + size_t{len};
    ++n;
  }
  return off;
}

// Reads `path` into `buf` chunk by chunk (untimed); calls parse_fn(ptr, size)
// -> bytes consumed, timing only that call. Unconsumed tail bytes (a message
// split across chunks) are carried to the front of the next chunk.
template <class Fn>
double timed_chunks(const std::string& path, std::vector<uint8_t>& buf, Fn&& parse_fn,
                    uint64_t& bytes) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) { std::perror("fopen"); std::exit(1); }
  double secs = 0;
  size_t have = 0;
  bytes = 0;
  for (;;) {
    const size_t n = std::fread(buf.data() + have, 1, buf.size() - have, f);
    have += n;
    const auto t0 = std::chrono::steady_clock::now();
    const size_t used = parse_fn(buf.data(), have);
    secs += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    bytes += used;
    std::memmove(buf.data(), buf.data() + used, have - used);
    have -= used;
    if (n == 0) break;
  }
  std::fclose(f);
  if (have != 0) { std::fprintf(stderr, "ERROR: %zu trailing bytes\n", have); std::exit(1); }
  return secs;
}

RunOut run_framing(const std::string& path, std::vector<uint8_t>& buf) {
  std::array<uint64_t, 256> counts{};
  uint64_t n = 0, bytes = 0;
  const double s = timed_chunks(path, buf, [&](const uint8_t* p, size_t size) {
    return frame_buf(p, size, counts, n);
  }, bytes);
  uint64_t check = 0;
  for (size_t i = 0; i < 256; ++i) check += counts[i] * (i + 1);
  return {s, n, bytes, check};
}

RunOut run_decode(const std::string& path, std::vector<uint8_t>& buf) {
  auto d = std::make_unique<lob::itch::Digest>();
  uint64_t n = 0, bytes = 0;
  const double s = timed_chunks(path, buf, [&](const uint8_t* p, size_t size) {
    const auto r = lob::itch::parse(p, size, *d);
    if (r.status == lob::itch::ParseStatus::kUnknownType ||
        r.status == lob::itch::ParseStatus::kBadLength) {
      std::fprintf(stderr, "ERROR: parse error\n");
      std::exit(1);
    }
    n += r.messages;
    return r.consumed;
  }, bytes);
  uint64_t check = 0;
  for (const auto& c : d->by_type) check += c.sum;
  return {s, n, bytes, check};
}

RunOut run_mmap_decode(const std::string& path) {
  lob::io::MappedFile mf(path);
  auto d = std::make_unique<lob::itch::Digest>();
  const auto t0 = std::chrono::steady_clock::now();
  const auto r = lob::itch::parse(mf.data(), mf.size(), *d);
  const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  uint64_t check = 0;
  for (const auto& c : d->by_type) check += c.sum;
  return {s, r.messages, r.consumed, check};
}

RunOut run_gz(const std::string& path) {
  auto d = std::make_unique<lob::itch::Digest>();
  const auto t0 = std::chrono::steady_clock::now();
  const auto r = lob::io::parse_gz_file(path, *d);
  const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  uint64_t check = 0;
  for (const auto& c : d->by_type) check += c.sum;
  return {s, r.messages, r.consumed, check};
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: %s <framing|decode|mmap_decode|gz> <file> [runs=10]\n", argv[0]);
    return 2;
  }
  const std::string mode = argv[1], path = argv[2];
  const int runs = argc > 3 ? std::atoi(argv[3]) : 10;

  // 1 GiB chunk + room for a carried-over partial message; touched up front so
  // first-touch page faults are not timed.
  std::vector<uint8_t> buf;
  if (mode == "framing" || mode == "decode") buf.assign((size_t{1} << 30) + 70000, 1);

  std::vector<RunOut> out;
  for (int i = 0; i < runs; ++i) {
    RunOut r;
    if (mode == "framing") r = run_framing(path, buf);
    else if (mode == "decode") r = run_decode(path, buf);
    else if (mode == "mmap_decode") r = run_mmap_decode(path);
    else if (mode == "gz") r = run_gz(path);
    else { std::fprintf(stderr, "unknown mode %s\n", mode.c_str()); return 2; }
    std::printf("run=%d secs=%.6f messages=%llu bytes=%llu Mmsg_per_s=%.3f GB_per_s=%.3f check=%llu\n",
                i, r.secs, static_cast<unsigned long long>(r.messages),
                static_cast<unsigned long long>(r.bytes), static_cast<double>(r.messages) / r.secs / 1e6,
                static_cast<double>(r.bytes) / r.secs / 1e9, static_cast<unsigned long long>(r.check));
    std::fflush(stdout);
    if (!out.empty() && (r.check != out[0].check || r.messages != out[0].messages)) {
      std::fprintf(stderr, "ERROR: run results differ between runs\n");
      return 1;
    }
    out.push_back(r);
  }
  std::vector<double> t;
  for (auto& r : out) t.push_back(r.secs);
  std::sort(t.begin(), t.end());
  const double med = t.size() % 2 ? t[t.size() / 2] : (t[t.size() / 2 - 1] + t[t.size() / 2]) / 2;
  const double msgs = static_cast<double>(out[0].messages), bytes = static_cast<double>(out[0].bytes);
  // Throughput uses uncompressed ITCH bytes in every mode.
  std::printf("SUMMARY mode=%s runs=%d messages=%llu bytes=%llu median_secs=%.6f min_secs=%.6f "
              "max_secs=%.6f median_Mmsg_per_s=%.3f min_Mmsg_per_s=%.3f max_Mmsg_per_s=%.3f "
              "median_GB_per_s=%.3f\n",
              mode.c_str(), runs, static_cast<unsigned long long>(out[0].messages),
              static_cast<unsigned long long>(out[0].bytes), med, t.front(), t.back(),
              msgs / med / 1e6, msgs / t.back() / 1e6, msgs / t.front() / 1e6, bytes / med / 1e9);
  return 0;
}

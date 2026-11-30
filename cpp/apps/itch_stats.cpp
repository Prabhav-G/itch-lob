// itch_stats: decode a whole ITCH 5.0 file (raw or .gz), print message counts
// by type, and write the verification digest as JSON.
//
//   itch_stats <file> [--json out.json]
#include <chrono>
#include <exception>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

#include "lob/io/input.hpp"
#include "lob/itch/digest.hpp"

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s <itch file|.gz> [--json out.json]\n", argv[0]);
    return 2;
  }
  const std::string path = argv[1];
  std::string json_path;
  for (int i = 2; i + 1 < argc; ++i)
    if (std::strcmp(argv[i], "--json") == 0) json_path = argv[i + 1];

  auto d = std::make_unique<lob::itch::Digest>();  // large; keep off the stack
  const auto t0 = std::chrono::steady_clock::now();
  lob::itch::ParseResult r;
  try {
    r = lob::io::parse_file(path, *d);
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "ERROR: %s\n", ex.what());
    return 1;
  }
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

  std::printf("file: %s\nstatus: %d (0=ok)\nmessages: %llu\nbytes consumed: %llu\n", path.c_str(),
              static_cast<int>(r.status), static_cast<unsigned long long>(r.messages),
              static_cast<unsigned long long>(r.consumed));
  if (r.status != lob::itch::ParseStatus::kOk)
    std::printf("ERROR at byte %llu: type=0x%02x length=%u\n",
                static_cast<unsigned long long>(r.consumed), r.bad_type, r.bad_length);
  std::printf("timestamp decreases: %llu   max timestamp (ns): %llu\n",
              static_cast<unsigned long long>(d->ts_decreases),
              static_cast<unsigned long long>(d->max_ts));
  std::printf("sanity: side not B/S in A/F/P: %llu   price > 200000.0000 in A/F/P: %llu   "
              "timestamp >= 24h: %llu\n",
              static_cast<unsigned long long>(d->bad_side),
              static_cast<unsigned long long>(d->bad_price),
              static_cast<unsigned long long>(d->bad_ts));
  const bool eom = d->last_type == 'S' && d->last_event_code == 'C';
  std::printf("ends with End of Messages (S/C): %s\n", eom ? "yes" : "NO");
  std::printf("wall time: %.3f s (single run, not a benchmark)\n\n%-6s %15s\n", secs, "type",
              "count");
  for (int t = 0; t < 256; ++t)
    if (d->by_type[static_cast<size_t>(t)].count)
      std::printf("%-6c %15llu\n", t,
                  static_cast<unsigned long long>(d->by_type[static_cast<size_t>(t)].count));

  if (!json_path.empty()) {
    std::FILE* f = std::fopen(json_path.c_str(), "w");
    if (!f) { std::perror("fopen"); return 1; }
    d->write_json(f, r);
    std::fclose(f);
    std::printf("\ndigest written to %s\n", json_path.c_str());
  }
  return r.status == lob::itch::ParseStatus::kOk ? 0 : 1;
}

// itch_filter: copy the ITCH frames of chosen symbols out of a day file,
// unchanged, so every existing tool (parser, book, simulator) reads the
// result like a normal day file.
//
//   itch_filter <in .gz|raw> --symbols SPY,NVDA,... --out out.bin
//
// Kept: every frame whose stock locate belongs to a chosen symbol (learned
// from that day's Stock Directory messages; locates differ between days),
// and every frame with locate 0 (System Event messages: start/end of day).
// Each frame is [u16 big-endian length][payload], payload[0] = type,
// payload[1..2] = stock locate (big-endian). Books are kept per locate, so a
// symbol's book on the filtered file is identical to its book on the full day
// (checked by comparing book_topn chains, see scripts/filter_day.sh).
#include <zlib.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

std::set<std::string> split(const std::string& s) {
  std::set<std::string> out;
  size_t a = 0;
  while (a <= s.size()) {
    const size_t b = s.find(',', a);
    const std::string t = s.substr(a, b == std::string::npos ? std::string::npos : b - a);
    if (!t.empty()) out.insert(t);
    if (b == std::string::npos) break;
    a = b + 1;
  }
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  std::string in, out, syms;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--symbols") == 0 && i + 1 < argc) syms = argv[++i];
    else if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc) out = argv[++i];
    else in = argv[i];
  }
  if (in.empty() || out.empty() || syms.empty()) {
    std::fprintf(stderr, "usage: %s <in .gz|raw> --symbols A,B --out out.bin\n", argv[0]);
    return 2;
  }
  const std::set<std::string> want = split(syms);
  gzFile f = ::gzopen(in.c_str(), "rb");  // also reads uncompressed files transparently
  if (!f) { std::fprintf(stderr, "cannot open %s\n", in.c_str()); return 1; }
  ::gzbuffer(f, 1u << 20);
  std::FILE* o = std::fopen(out.c_str(), "wb");
  if (!o) { std::fprintf(stderr, "cannot write %s\n", out.c_str()); return 1; }
  std::vector<char> obuf(1u << 22);
  std::setvbuf(o, obuf.data(), _IOFBF, obuf.size());

  std::vector<uint8_t> keep(65536, 0);
  keep[0] = 1;
  std::vector<std::string> found;
  std::vector<uint8_t> buf(size_t{1} << 22);
  size_t have = 0, pos = 0;
  uint64_t frames = 0, kept = 0, kept_bytes = 0;
  bool eof = false;
  for (;;) {
    if (have - pos < 2 + 65535 && !eof) {  // refill: keep any partial frame
      std::memmove(buf.data(), buf.data() + pos, have - pos);
      have -= pos;
      pos = 0;
      const int n = ::gzread(f, buf.data() + have, static_cast<unsigned>(buf.size() - have));
      if (n < 0) { int e; std::fprintf(stderr, "gzread: %s\n", ::gzerror(f, &e)); return 1; }
      if (n == 0) eof = true;
      have += static_cast<size_t>(n);
    }
    if (have - pos < 2) break;
    const size_t len = (size_t{buf[pos]} << 8) | buf[pos + 1];
    if (len < 3) { std::fprintf(stderr, "bad frame length %zu at frame %llu\n", len, (unsigned long long)frames); return 1; }
    if (have - pos < 2 + len) {
      if (eof) break;
      continue;
    }
    const uint8_t* p = buf.data() + pos + 2;
    const uint16_t loc = static_cast<uint16_t>((p[1] << 8) | p[2]);
    if (p[0] == 'R' && len >= 19) {  // Stock Directory: stock at payload offset 11, 8 bytes, space padded
      std::string s(reinterpret_cast<const char*>(p + 11), 8);
      while (!s.empty() && s.back() == ' ') s.pop_back();
      if (want.count(s) && !keep[loc]) { keep[loc] = 1; found.push_back(s + "=" + std::to_string(loc)); }
    }
    if (keep[loc]) {
      std::fwrite(buf.data() + pos, 1, 2 + len, o);
      ++kept;
      kept_bytes += 2 + len;
    }
    ++frames;
    pos += 2 + len;
  }
  int err = Z_OK;
  const char* msg = ::gzerror(f, &err);
  const std::string emsg = msg ? msg : "";
  ::gzclose(f);
  if (std::fclose(o) != 0) { std::fprintf(stderr, "write failed\n"); return 1; }
  if (err != Z_OK) { std::fprintf(stderr, "gzip stream error: %s\n", emsg.c_str()); return 1; }
  if (have != pos) { std::fprintf(stderr, "trailing partial frame (%zu bytes)\n", have - pos); return 1; }
  std::printf("itch_filter: %llu frames read, %llu kept (%llu bytes); symbols:", (unsigned long long)frames,
              (unsigned long long)kept, (unsigned long long)kept_bytes);
  for (const auto& s : found) std::printf(" %s", s.c_str());
  std::printf("\n");
  if (found.size() != want.size()) {
    std::fprintf(stderr, "ERROR: %zu of %zu symbols found in the directory\n", found.size(), want.size());
    return 1;
  }
  return 0;
}

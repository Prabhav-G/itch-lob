// book_topn: per-symbol top-5 hash chain over a whole ITCH day, written as
// JSON in the same format as python/lobref/ref_book.py, for the M3
// C++-vs-Python order book differential.
//
//   book_topn <file|.gz> --json out.json [--impl std|vec]
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <string>

#include "lob/book/fast_book.hpp"
#include "lob/book/order_book.hpp"
#include "lob/book/topn_chain.hpp"
#include "lob/io/input.hpp"

namespace {

template <class Book>
int run(const std::string& path, const std::string& json_path) {
  auto b = std::make_unique<lob::book::TopNChain<Book>>();
  lob::itch::ParseResult r;
  try {
    r = lob::io::parse_file(path, *b);
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "ERROR: %s\n", ex.what());
    return 1;
  }
  if (r.status != lob::itch::ParseStatus::kOk) {
    std::fprintf(stderr, "ERROR: parse status %d\n", static_cast<int>(r.status));
    return 1;
  }
  const auto& e = b->errors();
  uint64_t updates = 0;
  for (const auto& c : b->chain) updates += c.updates;
  std::FILE* f = std::fopen(json_path.c_str(), "w");
  if (!f) { std::perror("fopen"); return 1; }
  // Same keys and formatting as the Python side, so the two files compare directly.
  std::fprintf(f, "{\n \"messages\": \"%llu\",\n \"updates\": \"%llu\",\n \"live_end\": \"%zu\",\n",
               (unsigned long long)r.messages, (unsigned long long)updates, b->live_orders());
  std::fprintf(f, " \"anomalies\": {\n  \"bad_side\": \"%llu\",\n  \"duplicate_ref\": \"%llu\",\n"
                  "  \"over_cancel\": \"%llu\",\n  \"over_execute\": \"%llu\",\n  \"unknown_ref\": \"%llu\"\n },\n",
               (unsigned long long)e.bad_side, (unsigned long long)e.duplicate_ref,
               (unsigned long long)e.over_cancel, (unsigned long long)e.over_execute,
               (unsigned long long)e.unknown_ref);
  std::fprintf(f, " \"by_locate\": {");
  bool first = true;
  for (size_t l = 0; l < b->chain.size(); ++l) {
    const auto& c = b->chain[l];
    if (!c.updates) continue;
    std::fprintf(f, "%s\n  \"%zu\": [\"%llu\", \"%016llx\", \"%llu\"]", first ? "" : ",", l,
                 (unsigned long long)c.updates, (unsigned long long)c.hash,
                 (unsigned long long)c.executed);
    first = false;
  }
  std::fprintf(f, "\n }\n}\n");
  std::fclose(f);
  std::printf("book_topn: %llu messages, %llu updates, live_end=%zu, anomalies=%llu, "
              "locate_mismatch=%llu -> %s\n",
              (unsigned long long)r.messages, (unsigned long long)updates, b->live_orders(),
              (unsigned long long)e.any(), (unsigned long long)e.locate_mismatch, json_path.c_str());
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  std::string path, json, impl = "std";
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--json") == 0 && i + 1 < argc) json = argv[++i];
    else if (std::strcmp(argv[i], "--impl") == 0 && i + 1 < argc) impl = argv[++i];
    else path = argv[i];
  }
  if (path.empty() || json.empty()) {
    std::fprintf(stderr, "usage: %s <file|.gz> --json out.json [--impl std|vec]\n", argv[0]);
    return 2;
  }
  if (impl == "std") return run<lob::book::OrderBook>(path, json);
  if (impl == "vec") return run<lob::book::OpenVecBook>(path, json);
  std::fprintf(stderr, "unknown impl %s\n", impl.c_str());
  return 2;
}

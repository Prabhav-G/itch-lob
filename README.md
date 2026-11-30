# itch-lob: Nasdaq ITCH 5.0 parser (order book in progress)

A C++20 parser for Nasdaq TotalView-ITCH 5.0, the binary message-by-message market data feed. It's checked against an independently written Python decoder on a full trading day of real Nasdaq data, and benchmarked on stated hardware.

This is stage 1 of a larger project: order-level book reconstruction, a price-time matching engine with a queue-position fill model, and order-flow-imbalance research. See [PLAN.md](PLAN.md).

## Results (dev day: Nasdaq ITCH file `S112825-v50`, Fri 2025-11-28, half trading day)

<!-- RESULTS:BEGIN -->
Every number below links to a row in [RESULTS_LOG.md](RESULTS_LOG.md). Hardware is an Apple M3 MacBook Air (fanless), 24 GB RAM, Apple clang 17 `-O3 -mcpu=native`, **running on battery** ([docs/HARDWARE.md](docs/HARDWARE.md)).

**Verification:**

| Check | Result | Log |
|---|---|---|
| Messages decoded | **353,357,889** (11.27 GB uncompressed, 17 message types, 12,077 stocks) | R-001 |
| C++ vs independent Python decoder (per-type + per-stock field checksum) | **exact match** | R-002 |
| C++ mmap vs C++ `.gz` streaming | **exact match** | R-003 |
| Framing/spec errors | 0 unknown types, 0 bad lengths, 0 trailing bytes | R-004 |
| Sanity checks | 0 timestamp reversals, 0 out-of-range timestamps, sides or prices | R-005 |

**Throughput, full day.** 10 runs each; the table shows the median, with the range in brackets.

| Mode | M msg/s | GB/s | What it measures | Log |
|---|---|---|---|---|
| `framing` | **428.5** [400.1–450.0] | 13.67 | length walk + type count, data in RAM | R-008 |
| `decode` | **120.4** [113.2–121.9] | 3.84 | every field decoded into typed structs + digest, data in RAM (≈8.3 ns/msg amortized) | R-009 |
| `gz` | 22.7 [21.5–23.2] | 0.73 | end-to-end from the 4.7 GB `.gz`, limited by single-threaded zlib inflate | R-011 |
| `mmap_decode` | 20.1 [18.3–21.1] | 0.64 | end-to-end from an mmap of the 11.3 GB raw file, limited by paging (the file doesn't stay resident in 24 GB RAM) | R-010 |

**Takeaways:**
- In memory, full decoding (120.4M msg/s) is about 5.3× faster than the fastest way of getting the bytes off disk, which is streaming from `.gz` (22.7M msg/s). So for whole-day replay on this machine, the bottleneck is decompression and I/O, not the parser.
- R-007 records a first benchmark harness that was invalid: it accidentally measured paging. I found it, explained it and kept it in the log rather than deleting it.
<!-- RESULTS:END -->

## Design

- **Zero-copy, strict parsing** ([parser.hpp](cpp/include/lob/itch/parser.hpp)).
  - Parsing works in place over any byte buffer (a memory-mapped file or a read chunk), with no copying. Each `[u16 length][payload]` frame is checked against the spec length for its type.
  - An unknown type or a wrong length stops parsing with an error. Nothing is skipped silently.
  - Fields are decoded with `memcpy` + byte-swap. With Apple clang 17 `-O3` on arm64, each 16/32/64-bit field compiles to one load plus one byte-reverse instruction (`ldr` + `rev`). The 48-bit timestamp takes two loads.
- **Static dispatch.**
  - The message handler is a template parameter, so each decoded message is passed to an inlinable `on(const T&)` overload with no virtual calls.
  - Handlers derive from `NullHandler` and override only the message types they need.
- **Streaming `.gz` input** ([input.hpp](cpp/include/lob/io/input.hpp)). zlib decompresses into a chunk buffer, and a message split across chunk boundaries is carried over to the next chunk. Unit tests check every chunk size from 1 to 64 bytes.
- **All 23 ITCH 5.0 message types**, including the 2023 `O` (Direct Listing with Capital Raise) message.

## Verification

Summary below. Full details are in [docs/VERIFICATION.md](docs/VERIFICATION.md).

1. **Independent Python decoder** ([decoder.py](python/lobref/decoder.py)). Layouts are `(name, width)` tables compiled to `struct` formats, not the C++ byte offsets.
2. **Shared digest.** Both implementations compute a position-weighted checksum of every decoded field, for each message type and each stock. On real data, C++ via mmap, C++ via `.gz` streaming and Python must agree **exactly**.
3. **Unit tests** (GoogleTest, also run under ASan and UBSan): every field of hand-built messages, malformed input, and streaming reassembly.
4. **Synthetic cross-check.** Random field values for all 23 types, compared C++ vs Python. This also covers types that are rare in real data.
5. **Sanity checks.** Timestamps must never decrease and stay under 24h. In A, F and P messages, the side field must be B/S and prices must be at most the spec maximum.

## Build and run

```bash
cmake --preset release && cmake --build --preset release -j
cmake --preset asan && cmake --build --preset asan -j && ctest --preset asan
(cd python && uv run --with pytest pytest -q)

scripts/download_itch.sh S112825-v50.txt.gz        # ~4.7 GB, from emi.nasdaq.com
scripts/verify_day.sh data/raw/S112825-v50.txt.gz  # C++ vs Python full-day cross-check
scripts/run_bench.sh  data/raw/S112825-v50.txt.gz  # benchmarks, raw output in results/raw/
```

**Freeing disk space.** All bulky market data lives in `data/raw/` and `data/derived/`, and both are gitignored. One script deletes it:

```bash
scripts/cleanup_data.sh                  # dry run: lists files and total size
scripts/cleanup_data.sh --bin-only --yes # delete only the uncompressed .bin files (keeps the .gz)
scripts/cleanup_data.sh --yes            # delete all data, but only if results are committed and pushed
scripts/cleanup_data.sh --yes --force    # delete all data without the safety checks
```

Everything can be re-downloaded and checked against [data/MANIFEST.md](data/MANIFEST.md).

## Benchmark method

The hardware is in [docs/HARDWARE.md](docs/HARDWARE.md).

- **`framing`:** walks the length prefixes and counts message types. This is an upper bound on parse speed.
- **`decode`:** decodes every field of every message into typed structs and computes the verification digest. This is the conservative number, because the digest is extra work on each message.
- **`gz`:** the same as `decode`, but decompressing the `.gz` file as it streams.
- **`mmap_decode`:** the same as `decode`, reading from a memory-mapped raw file. This includes page faults.

For `framing` and `decode`, the file is read into RAM in 1 GiB chunks, and that reading isn't timed. Only the parse calls are timed, and parser state carries across chunks, so the measurement still covers the whole file. `gz` and `mmap_decode` are timed end to end. Each mode reports the median, min and max of 10 runs, and the digest has to be identical on every run. Throughput in GB/s always counts **uncompressed** ITCH bytes.

## Limitations

- This stage is only a parser. Order book reconstruction is the next milestone.
- Throughput comes from a single fanless laptop (MacBook Air M3) running on battery, with no core pinning, which macOS doesn't support. Numbers on other machines will differ.
- The throughput figures are amortized over the day, not per-message latency. Per-message latency percentiles (p50/p99) come in the order book milestone, where operations are heavier.
- Both decoders come from the same reading of the spec, so a misreading the two share would not be caught (see docs/VERIFICATION.md).
- The dev day is a half trading day (the day after Thanksgiving). Its compressed file (4.7 GB) is smaller than those of the full December 2025 days (7.9–12.8 GB), so a full session very likely has more messages. That hasn't been measured yet.

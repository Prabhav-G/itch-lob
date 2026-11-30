# Verification method (parser)

## What has to agree
Two implementations written separately from the same spec (Nasdaq TotalView-ITCH 5.0, revision log entry dated April 28, 2023):

| | C++ (`cpp/include/lob/itch/`) | Python (`python/lobref/decoder.py`) |
|---|---|---|
| Field layout | hand-written byte offsets per message type | `(name, width)` tables per type, compiled to `struct` format strings |
| Decoding | `memcpy` + byte-swap into typed structs | `struct.unpack_from` big-endian |
| Digest computed from | the **decoded struct fields** | the raw wire bytes |

Both produce the same JSON **digest**. `python -m lobref.compare` requires an exact match on every entry.

## Digest definition
Every field of a message, in spec order, is read as an unsigned integer. Integer and price fields are read as their value. Alpha fields are read as the big-endian integer of their bytes. Field *i* has weight *i + 1*: index 0 is Message Type, 1 Stock Locate, 2 Tracking Number, 3 Timestamp, and 4 onward the body fields.

```
msg_digest = Σ_i (i + 1) · value_i   (mod 2^64)
```

The digest file holds:
- for each message type: the count, and the sum of `msg_digest` (mod 2^64)
- for each stock locate: the symbol (from the last 'R' message), the count, and the sum of `msg_digest`
- the total messages and bytes, the maximum timestamp, and how many times the timestamp went *backwards* from one message to the next.

The position weights mean that reading two same-width fields in swapped order (for example shares and price in 'A') changes the digest whenever the two values differ. There's a unit test for this: `Digest.WeightsDetectSwappedFields`.

## Strictness
Both parsers stop with an error on:
- an unknown message type
- a length prefix that differs from the spec length for that type
- a truncated final message.

Nothing is skipped silently, so a clean run means every byte of the file was framed as a valid ITCH 5.0 message.

## Test layers
1. **C++ unit tests** (`cpp/tests/test_parser.cpp`, GoogleTest; also run under ASan and UBSan):
   - hand-built messages for every order and trade type (A, F, E, C, X, D, U, P, Q, B) plus R, S, I, O and V, with every body field checked. The header (locate, tracking number, 48-bit timestamp) is decoded by one shared function, and that's checked field by field on A, R and P. The other 8 types (H, Y, L, W, K, J, h, N) are covered by the synthetic cross-check below.
   - error cases: truncated message, wrong length, unknown type, zero length
   - streaming reassembly at every chunk size from 1 to 64 bytes.
2. **Synthetic cross-check** (`python/tests/test_decoder.py`): random field values for all 23 message types, so every byte of every field is exercised, including types that are rare in real data. The C++ and Python digests must match exactly.
3. **Real-data cross-check** (`scripts/verify_day.sh`): a full Nasdaq trading day through both implementations, plus the C++ `.gz` streaming path. The three digests must match.

## Limits (what this does *not* prove)
- Both implementations come from the same reading of the spec, so a field the spec defines ambiguously could be misread the same way in both. Mitigations: every length on a real day matched the spec table; timestamps are checked to stay under 24h and never decrease; field values get sanity checks (see the results log).
- The digest is a checksum, not a full field-by-field comparison. Different decodings could in principle produce colliding sums. That's unlikely, but not impossible.

# Verification method (order book, M3)

## Independent reference
[`python/lobref/ref_book.py`](../python/lobref/ref_book.py) is an order book written from the ITCH spec, separately from the C++ books. It uses plain dicts and a sorted price list per side, and shares no code or data structures with the C++. It's parallelized by stock locate: every ITCH message carries its symbol's locate, so each worker owns a disjoint set of symbols, still processes every message for them, and replays the whole file.

## Per-symbol top-5 hash chain
Both sides compute, for every symbol L, a hash chain that's updated after every book-changing message (A, F, E, C, X, D, U) whose header locate is L:

```
h = FNV-1a offset basis
after each such message:
    words = [L] + bids then asks: best 5 levels as (price, shares, order count), best first, padded with (0, 0, 0)
    for w in words: h = (h XOR w) * 0x100000001b3   (mod 2^64)
```

Per symbol, both sides also keep the number of updates and the executed shares (E and C, after clamping). The global outputs are message count, update count, live orders at end of day, and the five anomaly counters.

A difference at **any** message in **any** of the top 5 levels of either side changes that symbol's final hash, and the differing symbol identifies where to look. C++ produces the chain with `book_topn` (for the `std` and `vec` books), and [`scripts/verify_book.sh`](../scripts/verify_book.sh) runs both sides and compares them.

## Showing the check can fail
`test_differential_detects_a_divergence` breaks one rule in the Python book: fully executed orders never leave the book. It confirms that the chains then differ from the C++ chains.

## Fuzzing
- `cpp/fuzz/fuzz_parser.cpp` feeds arbitrary bytes to the parser. Parsing in one piece and streaming in chunks of 1–64 bytes must agree on the message count and digest.
- `cpp/fuzz/fuzz_book.cpp` turns arbitrary bytes into order operations over a small reference, price and symbol space, so references collide and anomalies are frequent. It runs them through all four C++ books, which must agree on hashes, anomaly counters and executed shares, and pass the full invariant check.
- Both run under ASan and UBSan. Linux CI runs coverage-guided libFuzzer. On macOS, `*_random` drivers feed random inputs instead, because Apple clang doesn't ship libFuzzer.

## Limits
- "Independent" here means independent **code**: different language, data structures and implementation, with no shared logic. Both books were still written by the same author from the same reading of the spec, so a shared misreading of ITCH semantics would pass both. The mitigation comes from the real data, which no misreading controls: 0 unknown or duplicate references and 0 over-executions or over-cancels across the day, and every order gone by end of day. A wrong reading of E, C, X, D or U would almost certainly leave orphaned or missing orders.
- The chain covers the top 5 levels. Deeper levels are checked only by the C++ invariant checks and the C++ cross-implementation tests.
- Order queue *sequence* within a level isn't part of the chain. Only aggregate shares and order count are. FIFO order is covered by the C++ unit and property tests.
- Fuzzing in CI is time-boxed (120 s per target per run), and the corpus isn't kept between runs, so it's a smoke test, not exhaustive. The first CI run (R-032) was shallower than intended (book inputs ≤17 bytes). After the fix (R-033), book inputs reach 6,000 bytes, which is up to 1,000 operations.

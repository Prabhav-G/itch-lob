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

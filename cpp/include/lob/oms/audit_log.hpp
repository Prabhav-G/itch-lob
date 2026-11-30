#pragma once
// Binary audit log of every OMS event (M4c), and reconstruction of fills and
// positions from the log ALONE.
//
// File format: a sequence of 56-byte little-endian records (layout below) with
// no header; docs/DESIGN.md and python/lobref/audit_log.py describe the same
// layout. All supported targets (arm64, x86-64) are little-endian, so records
// are written with memcpy.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace lob::oms {

enum class AuditEvent : uint8_t {
  kNewSent = 1, kRiskReject = 2, kAck = 3, kFill = 4, kCancelSent = 5, kCancelled = 6,
  kRejected = 7, kCancelRejected = 8, kIllegal = 9, kKill = 10
};

enum class RiskReason : uint8_t {
  kNone = 0, kBadOrder = 1, kOrderSize = 2, kPosition = 3, kPriceBand = 4, kNoReference = 5,
  kThrottle = 6, kMaxOpen = 7, kKillSwitch = 8
};

#pragma pack(push, 1)
struct AuditRecord {
  uint64_t seq;            //  0 record sequence number, from 0
  uint64_t time;           //  8 simulator time (ns since midnight) when the OMS saw the event
  uint64_t order_id;       // 16 exchange order id (0 for a risk reject: never sent)
  uint64_t tag;            // 24 strategy's tag for the order (e.g. parent order id)
  int64_t position_after;  // 32 position in this symbol after the event
  uint32_t price;          // 40 order price, or fill price for kFill
  uint32_t qty;            // 44 order qty (new/reject), fill qty (kFill), cancelled qty (kCancelled)
  uint16_t locate;         // 48
  uint8_t event;           // 50 AuditEvent
  uint8_t side;            // 51 0 = buy, 1 = sell
  uint8_t state_after;     // 52 State after the event
  uint8_t reason;          // 53 RiskReason for kRiskReject; FillKind for kFill
  uint16_t leaves;         // 54 remaining open qty after the event, saturated at 65535
};
#pragma pack(pop)
static_assert(sizeof(AuditRecord) == 56, "audit record layout");

class AuditLog {
 public:
  void add(AuditRecord r) {
    r.seq = recs_.size();
    recs_.push_back(r);
  }
  const std::vector<AuditRecord>& records() const { return recs_; }

  void write(const std::string& path) const {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) throw std::runtime_error("cannot open " + path);
    if (!recs_.empty() && std::fwrite(recs_.data(), sizeof(AuditRecord), recs_.size(), f) != recs_.size()) {
      std::fclose(f);
      throw std::runtime_error("short write " + path);
    }
    std::fclose(f);
  }
  static std::vector<AuditRecord> read(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) throw std::runtime_error("cannot open " + path);
    std::vector<AuditRecord> v;
    AuditRecord r;
    while (std::fread(&r, sizeof r, 1, f) == 1) v.push_back(r);
    std::fclose(f);
    return v;
  }

 private:
  std::vector<AuditRecord> recs_;
};

// What can be rebuilt from the log alone.
struct Reconstruction {
  std::map<uint64_t, uint64_t> filled;      // order id -> filled shares
  std::map<uint64_t, uint64_t> cancelled;   // order id -> cancelled shares
  std::map<uint16_t, int64_t> position;     // locate -> net position from fills
  uint64_t fills = 0, risk_rejects = 0, illegal = 0;
};

inline Reconstruction reconstruct(const std::vector<AuditRecord>& log) {
  Reconstruction rc;
  for (const auto& r : log) {
    switch (static_cast<AuditEvent>(r.event)) {
      case AuditEvent::kFill:
        rc.filled[r.order_id] += r.qty;
        rc.position[r.locate] += r.side == 0 ? static_cast<int64_t>(r.qty) : -static_cast<int64_t>(r.qty);
        ++rc.fills;
        break;
      case AuditEvent::kCancelled: rc.cancelled[r.order_id] += r.qty; break;
      case AuditEvent::kRiskReject: ++rc.risk_rejects; break;
      case AuditEvent::kIllegal: ++rc.illegal; break;
      default: break;
    }
  }
  return rc;
}

}  // namespace lob::oms

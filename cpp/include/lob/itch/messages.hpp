#pragma once
// Decoded (host-order) representations of every Nasdaq TotalView-ITCH 5.0
// message type. Field order and widths follow the spec (revision log entry
// dated April 28, 2023). Prices are Price(4) integers (implied 4 decimals)
// unless noted as Price(8).
#include <array>
#include <cstdint>

namespace lob::itch {

using Alpha8 = std::array<char, 8>;  // symbols, right-padded with spaces
using Alpha4 = std::array<char, 4>;
using Alpha2 = std::array<char, 2>;

struct Header {
  char type;
  uint16_t stock_locate;
  uint16_t tracking_number;
  uint64_t timestamp;  // ns since midnight (48-bit on the wire)
};

struct SystemEvent { Header h; char event_code; };                           // 'S'
struct StockDirectory {                                                     // 'R'
  Header h; Alpha8 stock; char market_category; char financial_status;
  uint32_t round_lot_size; char round_lots_only; char issue_classification;
  Alpha2 issue_subtype; char authenticity; char short_sale_threshold;
  char ipo_flag; char luld_ref_price_tier; char etp_flag;
  uint32_t etp_leverage_factor; char inverse_indicator;
};
struct StockTradingAction {                                                 // 'H'
  Header h; Alpha8 stock; char trading_state; char reserved; Alpha4 reason;
};
struct RegShoRestriction { Header h; Alpha8 stock; char reg_sho_action; };  // 'Y'
struct MarketParticipantPosition {                                          // 'L'
  Header h; Alpha4 mpid; Alpha8 stock; char primary_market_maker;
  char market_maker_mode; char market_participant_state;
};
struct MwcbDeclineLevel {                                                   // 'V'
  Header h; uint64_t level1; uint64_t level2; uint64_t level3;              // Price(8)
};
struct MwcbStatus { Header h; char breached_level; };                       // 'W'
struct IpoQuotingPeriodUpdate {                                             // 'K'
  Header h; Alpha8 stock; uint32_t ipo_quotation_release_time;
  char ipo_quotation_release_qualifier; uint32_t ipo_price;
};
struct LuldAuctionCollar {                                                  // 'J'
  Header h; Alpha8 stock; uint32_t reference_price; uint32_t upper_price;
  uint32_t lower_price; uint32_t extension;
};
struct OperationalHalt {                                                    // 'h'
  Header h; Alpha8 stock; char market_code; char operational_halt_action;
};
struct AddOrder {                                                           // 'A'
  Header h; uint64_t order_ref; char side; uint32_t shares; Alpha8 stock;
  uint32_t price;
};
struct AddOrderMpid {                                                       // 'F'
  Header h; uint64_t order_ref; char side; uint32_t shares; Alpha8 stock;
  uint32_t price; Alpha4 attribution;
};
struct OrderExecuted {                                                      // 'E'
  Header h; uint64_t order_ref; uint32_t executed_shares; uint64_t match_number;
};
struct OrderExecutedWithPrice {                                             // 'C'
  Header h; uint64_t order_ref; uint32_t executed_shares; uint64_t match_number;
  char printable; uint32_t execution_price;
};
struct OrderCancel {                                                        // 'X'
  Header h; uint64_t order_ref; uint32_t cancelled_shares;
};
struct OrderDelete { Header h; uint64_t order_ref; };                       // 'D'
struct OrderReplace {                                                       // 'U'
  Header h; uint64_t original_order_ref; uint64_t new_order_ref;
  uint32_t shares; uint32_t price;
};
struct Trade {                                                              // 'P'
  Header h; uint64_t order_ref; char side; uint32_t shares; Alpha8 stock;
  uint32_t price; uint64_t match_number;
};
struct CrossTrade {                                                         // 'Q'
  Header h; uint64_t shares; Alpha8 stock; uint32_t cross_price;
  uint64_t match_number; char cross_type;
};
struct BrokenTrade { Header h; uint64_t match_number; };                    // 'B'
struct Noii {                                                               // 'I'
  Header h; uint64_t paired_shares; uint64_t imbalance_shares;
  char imbalance_direction; Alpha8 stock; uint32_t far_price;
  uint32_t near_price; uint32_t current_reference_price; char cross_type;
  char price_variation_indicator;
};
struct RetailInterest { Header h; Alpha8 stock; char interest_flag; };      // 'N'
struct DlcrPriceDiscovery {                                                 // 'O'
  Header h; Alpha8 stock; char open_eligibility_status;
  uint32_t min_allowable_price; uint32_t max_allowable_price;
  uint32_t near_execution_price; uint64_t near_execution_time;
  uint32_t lower_price_range_collar; uint32_t upper_price_range_collar;
};

// Wire length of each message type (bytes after the 2-byte length prefix).
// 0 = not a known ITCH 5.0 type.
constexpr std::array<uint16_t, 256> make_length_table() {
  std::array<uint16_t, 256> t{};
  t['S'] = 12; t['R'] = 39; t['H'] = 25; t['Y'] = 20; t['L'] = 26;
  t['V'] = 35; t['W'] = 12; t['K'] = 28; t['J'] = 35; t['h'] = 21;
  t['A'] = 36; t['F'] = 40; t['E'] = 31; t['C'] = 36; t['X'] = 23;
  t['D'] = 19; t['U'] = 35; t['P'] = 44; t['Q'] = 40; t['B'] = 19;
  t['I'] = 50; t['N'] = 20; t['O'] = 48;
  return t;
}
inline constexpr std::array<uint16_t, 256> kMessageLength = make_length_table();

}  // namespace lob::itch

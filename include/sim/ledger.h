#pragma once

#include "sim/domain.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace sim {

struct FeeConfig {
  Money fixed_per_lot{0};
  std::uint64_t rate_numerator{0};
  std::uint64_t rate_denominator{1000000};
  bool operator==(const FeeConfig&) const = default;
};

enum class MarkQuality : std::uint8_t { Flat = 0, Quote = 1, LastTrade = 2, Missing = 3 };
enum class LedgerStatus : std::uint8_t {
  Ok = 1,
  Duplicate,
  TradeConflict,
  InvalidTrade,
  NumericOverflow,
  InexactNotional,
  InvalidFee,
};

struct LedgerResult {
  LedgerStatus status{LedgerStatus::Ok};
  bool ok() const { return status == LedgerStatus::Ok || status == LedgerStatus::Duplicate; }
};

struct Position {
  Quantity quantity{0};
  Money basis{0};
  Money realized_gross{0};
  Price last_trade_price{0};
  Money marked_value{0};
  MarkQuality mark_quality{MarkQuality::Flat};
  bool operator==(const Position&) const = default;
};

struct AppliedTrade {
  OrderId order_id{0};
  InstrumentId instrument_id{0};
  Side side{Side::Buy};
  Price price{0};
  Quantity quantity{0};
  bool operator==(const AppliedTrade&) const = default;
};

struct LedgerSnapshot {
  Money initial_cash{0};
  Money cash{0};
  Money total_fees{0};
  Money realized_gross{0};
  std::map<InstrumentId, Position> positions;
  std::map<TradeId, AppliedTrade> applied;
  bool operator==(const LedgerSnapshot&) const = default;
};

struct Valuation {
  Money equity{0};
  Money unrealized{0};
  bool complete{true};
};

class AccountLedger {
 public:
  explicit AccountLedger(Money initial_cash = 0) : initial_cash_(initial_cash), cash_(initial_cash) {}
  LedgerStatus precheck(Price worst_price, Quantity quantity, const Instrument& instrument,
                        const FeeConfig& fee) const;
  LedgerResult apply(const Trade& trade, OrderId order_id, Side side, const Instrument& instrument,
                     const FeeConfig& fee);
  void mark(const Instrument& instrument, Price bid, Price ask, bool allow_last_trade = true);
  Valuation valuation() const;
  Money cash() const { return cash_; }
  Money initial_cash() const { return initial_cash_; }
  Money total_fees() const { return total_fees_; }
  Money realized_gross() const { return realized_gross_; }
  const Position* position(InstrumentId instrument_id) const;
  LedgerSnapshot capture_snapshot() const;
  bool restore_snapshot(const LedgerSnapshot& snapshot);
  std::uint64_t final_hash() const;

 private:
  Money initial_cash_{0};
  Money cash_{0};
  Money total_fees_{0};
  Money realized_gross_{0};
  std::map<InstrumentId, Position> positions_;
  std::map<TradeId, AppliedTrade> applied_;
};

const char* to_string(LedgerStatus status);

}  // namespace sim

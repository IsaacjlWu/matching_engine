#include "sim/ledger.h"

#include "sim/full_book.h"

#include <algorithm>
#include <limits>

namespace sim {
namespace {

__extension__ using Int128 = __int128;

bool to_money(Int128 value, Money& output) {
  if (value < std::numeric_limits<Money>::min() || value > std::numeric_limits<Money>::max()) {
    return false;
  }
  output = static_cast<Money>(value);
  return true;
}

bool add_money(Money left, Money right, Money& output) {
  return to_money(static_cast<Int128>(left) + static_cast<Int128>(right), output);
}

LedgerStatus notional(Price price, Quantity quantity, const Instrument& instrument, Money& output) {
  if (price <= 0 || quantity <= 0 || instrument.volume_multiple <= 0 || instrument.price_scale == 0 ||
      instrument.amount_scale == 0) {
    return LedgerStatus::InvalidTrade;
  }
  const Int128 numerator = static_cast<Int128>(price) * quantity * instrument.volume_multiple *
                           instrument.amount_scale;
  if (numerator % instrument.price_scale != 0) {
    return LedgerStatus::InexactNotional;
  }
  return to_money(numerator / instrument.price_scale, output) ? LedgerStatus::Ok
                                                               : LedgerStatus::NumericOverflow;
}

LedgerStatus calculate_fee(Money notional, Quantity quantity, const FeeConfig& config, Money& output) {
  if (config.fixed_per_lot < 0 || config.rate_denominator == 0) {
    return LedgerStatus::InvalidFee;
  }
  const Int128 fixed = static_cast<Int128>(config.fixed_per_lot) * quantity;
  const Int128 rated = (static_cast<Int128>(notional) * config.rate_numerator +
                        config.rate_denominator - 1) /
                       config.rate_denominator;
  return to_money(fixed + rated, output) ? LedgerStatus::Ok : LedgerStatus::NumericOverflow;
}

template <typename T>
void hash_value(std::uint64_t& hash, const T& value) {
  hash = hash_bytes(hash, &value, sizeof(value));
}

}  // namespace

const char* to_string(LedgerStatus status) {
  switch (status) {
    case LedgerStatus::Ok: return "ok";
    case LedgerStatus::Duplicate: return "duplicate";
    case LedgerStatus::TradeConflict: return "trade_conflict";
    case LedgerStatus::InvalidTrade: return "invalid_trade";
    case LedgerStatus::NumericOverflow: return "numeric_overflow";
    case LedgerStatus::InexactNotional: return "inexact_notional";
    case LedgerStatus::InvalidFee: return "invalid_fee";
  }
  return "unknown";
}

LedgerStatus AccountLedger::precheck(Price worst_price, Quantity quantity, const Instrument& instrument,
                                     const FeeConfig& fee_config) const {
  Money trade_notional = 0;
  const auto status = notional(worst_price, quantity, instrument, trade_notional);
  if (status != LedgerStatus::Ok) return status;
  Money fee = 0;
  return calculate_fee(trade_notional, quantity, fee_config, fee);
}

LedgerResult AccountLedger::apply(const Trade& trade, OrderId order_id, Side side,
                                  const Instrument& instrument, const FeeConfig& fee_config) {
  const AppliedTrade identity{order_id, trade.instrument_id, side, trade.price, trade.quantity};
  if (const auto existing = applied_.find(trade.trade_id); existing != applied_.end()) {
    return {existing->second == identity ? LedgerStatus::Duplicate : LedgerStatus::TradeConflict};
  }
  if (trade.trade_id == 0 || trade.instrument_id != instrument.id || trade.quantity <= 0 ||
      trade.price <= 0 || (side != Side::Buy && side != Side::Sell) ||
      (side == Side::Buy ? trade.buy_order_id : trade.sell_order_id) != order_id) {
    return {LedgerStatus::InvalidTrade};
  }
  Money trade_notional = 0;
  auto status = notional(trade.price, trade.quantity, instrument, trade_notional);
  if (status != LedgerStatus::Ok) return {status};
  Money fee = 0;
  status = calculate_fee(trade_notional, trade.quantity, fee_config, fee);
  if (status != LedgerStatus::Ok) return {status};

  const auto existing = positions_.find(instrument.id);
  Position updated = existing == positions_.end() ? Position{} : existing->second;
  Money realized_delta = 0;
  const Quantity delta = side == Side::Buy ? trade.quantity : -trade.quantity;
  if (updated.quantity == 0 || (updated.quantity > 0) == (delta > 0)) {
    if (!to_money(static_cast<Int128>(updated.basis) + trade_notional, updated.basis)) {
      return {LedgerStatus::NumericOverflow};
    }
  } else {
    const Quantity old_quantity = updated.quantity;
    const Int128 old_absolute_wide = old_quantity < 0 ? -static_cast<Int128>(old_quantity)
                                                      : static_cast<Int128>(old_quantity);
    if (old_absolute_wide > std::numeric_limits<Quantity>::max()) return {LedgerStatus::NumericOverflow};
    const Quantity old_absolute = static_cast<Quantity>(old_absolute_wide);
    const Quantity closing = std::min(old_absolute, trade.quantity);
    const Int128 basis_wide = updated.basis;
    const Int128 removed_wide = closing == old_absolute ? basis_wide
                                                        : basis_wide * closing / old_absolute;
    Money removed = 0;
    if (!to_money(removed_wide, removed)) return {LedgerStatus::NumericOverflow};
    const Quantity remaining = trade.quantity - closing;
    const Int128 opening_wide = static_cast<Int128>(trade_notional) * remaining / trade.quantity;
    Money opening = 0;
    if (!to_money(opening_wide, opening)) return {LedgerStatus::NumericOverflow};
    const Money closing_notional = trade_notional - opening;
    if (!to_money(old_quantity > 0 ? static_cast<Int128>(closing_notional) - removed
                                   : static_cast<Int128>(removed) - closing_notional,
                  realized_delta)) {
      return {LedgerStatus::NumericOverflow};
    }
    updated.basis = remaining == 0 ? updated.basis - removed : opening;
  }
  if (!to_money(static_cast<Int128>(updated.quantity) + delta, updated.quantity)) {
    return {LedgerStatus::NumericOverflow};
  }
  if (updated.quantity == 0) updated.basis = 0;
  if (!add_money(updated.realized_gross, realized_delta, updated.realized_gross)) {
    return {LedgerStatus::NumericOverflow};
  }
  Money new_realized = 0;
  Money new_fees = 0;
  Money new_cash = 0;
  if (!add_money(realized_gross_, realized_delta, new_realized) ||
      !add_money(total_fees_, fee, new_fees) ||
      !to_money(static_cast<Int128>(cash_) + (side == Side::Buy ? -trade_notional : trade_notional) - fee,
                new_cash)) {
    return {LedgerStatus::NumericOverflow};
  }
  updated.last_trade_price = trade.price;
  updated.mark_quality = updated.quantity == 0 ? MarkQuality::Flat : MarkQuality::Missing;
  updated.marked_value = 0;

  positions_[instrument.id] = updated;
  applied_.emplace(trade.trade_id, identity);
  realized_gross_ = new_realized;
  total_fees_ = new_fees;
  cash_ = new_cash;
  return {LedgerStatus::Ok};
}

const Position* AccountLedger::position(InstrumentId instrument_id) const {
  const auto found = positions_.find(instrument_id);
  return found == positions_.end() ? nullptr : &found->second;
}

void AccountLedger::mark(const Instrument& instrument, Price bid, Price ask, bool allow_last_trade) {
  const auto found = positions_.find(instrument.id);
  if (found == positions_.end()) return;
  auto& position = found->second;
  if (position.quantity == 0) {
    position.mark_quality = MarkQuality::Flat;
    position.marked_value = 0;
    return;
  }
  const Price selected = position.quantity > 0 ? bid : ask;
  Price mark_price = selected;
  MarkQuality quality = MarkQuality::Quote;
  if (mark_price <= 0 && allow_last_trade && position.last_trade_price > 0) {
    mark_price = position.last_trade_price;
    quality = MarkQuality::LastTrade;
  }
  if (mark_price <= 0) {
    position.mark_quality = MarkQuality::Missing;
    position.marked_value = 0;
    return;
  }
  const Quantity absolute = position.quantity < 0 ? -position.quantity : position.quantity;
  Money value = 0;
  if (notional(mark_price, absolute, instrument, value) != LedgerStatus::Ok) {
    position.mark_quality = MarkQuality::Missing;
    position.marked_value = 0;
    return;
  }
  position.marked_value = position.quantity > 0 ? value : -value;
  position.mark_quality = quality;
}

Valuation AccountLedger::valuation() const {
  Valuation result;
  Int128 unrealized = 0;
  Int128 market_value = 0;
  for (const auto& [instrument_id, position] : positions_) {
    (void)instrument_id;
    if (position.quantity == 0) continue;
    if (position.mark_quality == MarkQuality::Missing) result.complete = false;
    unrealized += position.quantity > 0 ? static_cast<Int128>(position.marked_value) - position.basis
                                        : static_cast<Int128>(position.basis) + position.marked_value;
    market_value += position.marked_value;
  }
  const Int128 equity = static_cast<Int128>(initial_cash_) + realized_gross_ - total_fees_ + unrealized;
  const Int128 independent = static_cast<Int128>(cash_) + market_value;
  if (equity != independent || equity < std::numeric_limits<Money>::min() ||
      equity > std::numeric_limits<Money>::max() || unrealized < std::numeric_limits<Money>::min() ||
      unrealized > std::numeric_limits<Money>::max()) {
    result.complete = false;
    result.equity = 0;
    return result;
  }
  result.unrealized = static_cast<Money>(unrealized);
  result.equity = static_cast<Money>(equity);
  return result;
}

LedgerSnapshot AccountLedger::capture_snapshot() const {
  return LedgerSnapshot{initial_cash_, cash_, total_fees_, realized_gross_, positions_, applied_};
}

bool AccountLedger::restore_snapshot(const LedgerSnapshot& snapshot) {
  for (const auto& [instrument_id, position] : snapshot.positions) {
    if (instrument_id == 0 || (position.quantity == 0 && position.basis != 0)) return false;
  }
  initial_cash_ = snapshot.initial_cash;
  cash_ = snapshot.cash;
  total_fees_ = snapshot.total_fees;
  realized_gross_ = snapshot.realized_gross;
  positions_ = snapshot.positions;
  applied_ = snapshot.applied;
  return true;
}

std::uint64_t AccountLedger::final_hash() const {
  std::uint64_t hash = 1469598103934665603ULL;
  hash_value(hash, initial_cash_);
  hash_value(hash, cash_);
  hash_value(hash, total_fees_);
  hash_value(hash, realized_gross_);
  for (const auto& [instrument_id, position] : positions_) {
    hash_value(hash, instrument_id);
    hash_value(hash, position.quantity);
    hash_value(hash, position.basis);
    hash_value(hash, position.realized_gross);
    hash_value(hash, position.last_trade_price);
    hash_value(hash, position.marked_value);
    hash_value(hash, position.mark_quality);
  }
  for (const auto& [trade_id, applied] : applied_) {
    hash_value(hash, trade_id);
    hash_value(hash, applied.order_id);
    hash_value(hash, applied.instrument_id);
    hash_value(hash, applied.side);
    hash_value(hash, applied.price);
    hash_value(hash, applied.quantity);
  }
  return hash;
}

}  // namespace sim

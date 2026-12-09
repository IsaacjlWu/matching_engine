#include "check.h"
#include "sim/ledger.h"

#include <iostream>
#include <limits>

namespace {

sim::Trade trade(sim::TradeId id, sim::Price price, sim::Quantity quantity,
                 sim::Side account_side = sim::Side::Buy) {
  sim::Trade trade;
  trade.trade_id = id;
  trade.instrument_id = 1;
  trade.price = price;
  trade.quantity = quantity;
  trade.buy_order_id = account_side == sim::Side::Buy ? 10 : 20;
  trade.sell_order_id = account_side == sim::Side::Sell ? 10 : 20;
  return trade;
}

void open_close_mark_and_fees() {
  sim::AccountLedger ledger(1000000);
  const sim::Instrument instrument{1, 10, 2, 10000, 100, 10};
  const sim::FeeConfig fee{2, 1, 1000000};
  CHECK(ledger.apply(trade(1, 1000, 4), 10, sim::Side::Buy, instrument, fee).status == sim::LedgerStatus::Ok);
  CHECK(ledger.cash() == 999591);
  CHECK(ledger.total_fees() == 9);
  CHECK(ledger.position(1)->quantity == 4 && ledger.position(1)->basis == 400);
  CHECK(!ledger.valuation().complete);

  CHECK(ledger.apply(trade(2, 1100, 2, sim::Side::Sell), 10, sim::Side::Sell, instrument, fee).ok());
  CHECK(ledger.cash() == 999806);
  CHECK(ledger.total_fees() == 14);
  CHECK(ledger.realized_gross() == 20);
  CHECK(ledger.position(1)->quantity == 2 && ledger.position(1)->basis == 200);
  ledger.mark(instrument, 1200, 1210);
  const auto value = ledger.valuation();
  CHECK(value.complete && value.equity == 1000046 && value.unrealized == 40);
  CHECK(ledger.cash() + ledger.position(1)->marked_value == value.equity);

  const auto before = ledger.capture_snapshot();
  CHECK(ledger.apply(trade(2, 1100, 2, sim::Side::Sell), 10, sim::Side::Sell, instrument, fee).status ==
        sim::LedgerStatus::Duplicate);
  CHECK(ledger.capture_snapshot() == before);
  CHECK(ledger.apply(trade(2, 1200, 2, sim::Side::Sell), 10, sim::Side::Sell, instrument, fee).status ==
        sim::LedgerStatus::TradeConflict);
}

void reversal_and_snapshot() {
  sim::AccountLedger ledger(1000000);
  const sim::Instrument instrument{1, 10, 2, 10000, 100, 10};
  const sim::FeeConfig fee{2, 1, 1000000};
  CHECK(ledger.apply(trade(1, 1000, 4), 10, sim::Side::Buy, instrument, fee).ok());
  CHECK(ledger.apply(trade(2, 1100, 2, sim::Side::Sell), 10, sim::Side::Sell, instrument, fee).ok());
  CHECK(ledger.apply(trade(3, 1200, 4, sim::Side::Sell), 10, sim::Side::Sell, instrument, fee).ok());
  CHECK(ledger.position(1)->quantity == -2);
  CHECK(ledger.position(1)->basis == 240);
  CHECK(ledger.realized_gross() == 60);
  CHECK(ledger.total_fees() == 23);
  CHECK(ledger.cash() == 1000277);
  ledger.mark(instrument, 1090, 1100);
  const auto value = ledger.valuation();
  CHECK(value.complete && value.unrealized == 20 && value.equity == 1000057);
  CHECK(ledger.cash() + ledger.position(1)->marked_value == value.equity);

  sim::AccountLedger restored;
  CHECK(restored.restore_snapshot(ledger.capture_snapshot()));
  CHECK(restored.final_hash() == ledger.final_hash());
  CHECK(restored.valuation().equity == value.equity);
  CHECK(ledger.apply(trade(4, 1100, 2), 10, sim::Side::Buy, instrument, fee).ok());
  CHECK(ledger.position(1)->quantity == 0 && ledger.position(1)->basis == 0);
  CHECK(ledger.valuation().equity == ledger.cash());
}

void failure_is_atomic() {
  sim::AccountLedger ledger(1000000);
  const sim::Instrument instrument{1, 10, 2, 10000, 100, 10};
  const sim::FeeConfig fee{0, 0, 1000000};
  const sim::Instrument overflowing{1, 1, 1, 1, 1, 1};
  CHECK(ledger.apply(trade(1, std::numeric_limits<sim::Price>::max(), 2), 10, sim::Side::Buy,
                     overflowing, fee).status == sim::LedgerStatus::NumericOverflow);
  CHECK(ledger.capture_snapshot() == sim::AccountLedger(1000000).capture_snapshot());

  const sim::Instrument inexact{1, 1, 1, 100, 1, 1};
  CHECK(ledger.apply(trade(1, 1, 1), 10, sim::Side::Buy, inexact, fee).status ==
        sim::LedgerStatus::InexactNotional);
  CHECK(ledger.cash() == 1000000);
  CHECK(ledger.apply(trade(1, 1000, 4), 10, sim::Side::Buy, instrument,
                     sim::FeeConfig{-1, 0, 1}).status == sim::LedgerStatus::InvalidFee);
  CHECK(ledger.cash() == 1000000);
}

}  // namespace

int main() {
  try {
    open_close_mark_and_fees();
    reversal_and_snapshot();
    failure_is_atomic();
    std::cout << "ledger_tests: PASS\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

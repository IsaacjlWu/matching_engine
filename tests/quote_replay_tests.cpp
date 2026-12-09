#include "check.h"
#include "sim/quote_replay.h"

#include <algorithm>
#include <iostream>
#include <string>
#include <vector>

namespace {

sim::NewOrder order(sim::OrderId id, sim::Side side, sim::Price price, sim::Quantity quantity,
                    sim::TimeNs time) {
  sim::NewOrder command;
  command.event_time_ns = time;
  command.order_id = id;
  command.instrument_id = 1;
  command.owner_id = 1;
  command.side = side;
  command.price = price;
  command.quantity = quantity;
  return command;
}

sim::MarketData quote(sim::TimeNs time) {
  (void)time;
  sim::MarketData market;
  market.instrument_id = 1;
  market.kind = sim::MarketData::Kind::Quote;
  market.quote.depth = 2;
  market.quote.last_price = 1000;
  market.quote.bid_prices = {990, 980};
  market.quote.ask_prices = {1000, 1010};
  market.quote.bid_quantities = {5, 8};
  market.quote.ask_quantities = {4, 6};
  return market;
}

sim::MarketData historical(sim::Price price, sim::Quantity quantity) {
  sim::MarketData market;
  market.instrument_id = 1;
  market.kind = sim::MarketData::Kind::Trade;
  market.trade.price = price;
  market.trade.quantity = quantity;
  return market;
}

std::vector<sim::Event> trades(const std::vector<sim::Event>& events) {
  std::vector<sim::Event> result;
  std::copy_if(events.begin(), events.end(), std::back_inserter(result),
               [](const auto& event) { return event.type == sim::EventType::Trade; });
  return result;
}

void aggressive_depth_ioc_and_impact() {
  sim::QuoteReplay replay;
  CHECK(replay.add_instrument(sim::Instrument{1, 10, 1, 10000, 100, 1}));
  CHECK(replay.on_market(quote(10), 10).empty());
  auto events = replay.submit(order(1, sim::Side::Buy, 1010, 12, 11));
  const auto filled = trades(events);
  CHECK(filled.size() == 2);
  CHECK(filled[0].trade.price == 1000 && filled[0].trade.quantity == 4);
  CHECK(filled[1].trade.price == 1010 && filled[1].trade.quantity == 6);
  CHECK(replay.find_order(1)->leaves_quantity == 2);
  CHECK(replay.top(1).best_ask_quantity == 0);
  CHECK(replay.validate_invariants());

  auto ioc = order(2, sim::Side::Buy, 1010, 6, 12);
  ioc.tif = sim::TimeInForce::IOC;
  events = replay.submit(ioc);
  CHECK(trades(events).empty());
  CHECK(events.back().type == sim::EventType::Canceled && events.back().canceled_quantity == 6);

  sim::QuoteReplay impact(1);
  CHECK(impact.add_instrument(sim::Instrument{1, 10, 1, 10000, 100, 1}));
  CHECK(impact.on_market(quote(10), 10).empty());
  events = impact.submit(order(1, sim::Side::Buy, 1010, 4, 11));
  CHECK(trades(events).size() == 1 && trades(events)[0].trade.price == 1010);
  CHECK(impact.on_market(quote(12), 12).empty());
  auto too_tight = order(2, sim::Side::Buy, 1000, 4, 13);
  too_tight.tif = sim::TimeInForce::IOC;
  events = impact.submit(too_tight);
  CHECK(trades(events).empty() && events.back().type == sim::EventType::Canceled);
}

void passive_queue_and_no_snapshot_fill() {
  sim::QuoteReplay replay;
  CHECK(replay.add_instrument(sim::Instrument{1, 10, 1, 10000, 100, 1}));
  auto market = quote(10);
  market.quote.bid_prices[0] = 1000;
  market.quote.bid_quantities[0] = 5;
  market.quote.ask_prices = {1010, 1020};
  CHECK(replay.on_market(market, 10).empty());
  CHECK(replay.submit(order(1, sim::Side::Buy, 1000, 3, 11)).size() == 1);
  CHECK(replay.on_market(market, 12).empty());
  CHECK(replay.find_order(1)->filled_quantity == 0);
  CHECK(trades(replay.on_market(historical(1001, 10), 13)).empty());
  CHECK(trades(replay.on_market(historical(1000, 4), 14)).empty());
  CHECK(replay.find_order(1)->leaves_quantity == 3);
  auto events = replay.on_market(historical(1000, 3), 15);
  CHECK(trades(events).size() == 1 && trades(events)[0].trade.quantity == 2);
  CHECK(replay.find_order(1)->leaves_quantity == 1);
  CHECK(trades(events)[0].trade.passive_order_id == 1);
  CHECK(trades(events)[0].trade.event_time_ns == 15);
  CHECK(replay.find_order(1)->command.event_time_ns == 11);

  const auto snapshot = replay.capture_snapshot();
  sim::QuoteReplay restored;
  CHECK(restored.restore_snapshot(snapshot));
  CHECK(restored.final_hash() == replay.final_hash());
  const auto continued = replay.on_market(historical(1000, 1), 16);
  const auto recovered = restored.on_market(historical(1000, 1), 16);
  CHECK(continued == recovered);
  CHECK(restored.find_order(1)->status == sim::OrderStatus::Filled);
  CHECK(replay.validate_invariants() && restored.validate_invariants());
}

void volume_is_not_reused_and_cancel_is_terminal() {
  sim::QuoteReplay replay;
  CHECK(replay.add_instrument(sim::Instrument{1, 10, 1, 10000, 100, 1}));
  auto market = quote(10);
  market.quote.bid_prices[0] = 1000;
  market.quote.bid_quantities[0] = 0;
  market.quote.ask_prices = {1010, 1020};
  CHECK(replay.on_market(market, 10).empty());
  CHECK(replay.submit(order(1, sim::Side::Buy, 1000, 2, 11)).size() == 1);
  CHECK(replay.submit(order(2, sim::Side::Buy, 1000, 2, 12)).size() == 1);
  const auto events = replay.on_market(historical(1000, 4), 13);
  CHECK(trades(events).size() == 1);
  CHECK(replay.find_order(1)->status == sim::OrderStatus::Filled);
  CHECK(replay.find_order(2)->filled_quantity == 0);
  CHECK(replay.cancel({14, 2}).front().type == sim::EventType::Canceled);
  CHECK(replay.cancel({15, 2}).front().reject_reason == sim::RejectReason::TerminalOrder);
  CHECK(replay.on_market(historical(1000, 1), 10).front().reject_reason == sim::RejectReason::InvalidTime);
  CHECK(replay.validate_invariants());
}

}  // namespace

int main() {
  try {
    aggressive_depth_ioc_and_impact();
    passive_queue_and_no_snapshot_fill();
    volume_is_not_reused_and_cancel_is_terminal();
    std::cout << "quote_replay_tests: PASS\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

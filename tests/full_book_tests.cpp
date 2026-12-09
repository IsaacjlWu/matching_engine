#include "check.h"
#include "sim/full_book.h"

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace {

sim::Instrument instrument(sim::InstrumentId id = 1) {
  return sim::Instrument{id, 10, 2, 10000, 100, 10};
}

sim::NewOrder order(sim::OrderId id, sim::Side side, sim::Price price,
                    sim::Quantity quantity, std::uint64_t owner = 1) {
  sim::NewOrder command;
  command.event_time_ns = static_cast<sim::TimeNs>(id * 100);
  command.order_id = id;
  command.instrument_id = 1;
  command.owner_id = owner;
  command.strategy_id = 7;
  command.side = side;
  command.price = price;
  command.quantity = quantity;
  return command;
}

std::vector<sim::Event> type(const std::vector<sim::Event>& events, sim::EventType wanted) {
  std::vector<sim::Event> selected;
  std::copy_if(events.begin(), events.end(), std::back_inserter(selected),
               [wanted](const auto& event) { return event.type == wanted; });
  return selected;
}

void valid(sim::FullBook& book) {
  std::string error;
  CHECK(book.validate_invariants(&error));
}

void price_time_priority_and_passive_price() {
  sim::FullBook book;
  CHECK(book.add_instrument(instrument()));
  CHECK(type(book.submit(order(1, sim::Side::Sell, 1010, 4, 2)), sim::EventType::Accepted).size() == 1);
  CHECK(type(book.submit(order(2, sim::Side::Sell, 1000, 6, 2)), sim::EventType::Accepted).size() == 1);
  CHECK(type(book.submit(order(3, sim::Side::Sell, 1000, 4, 2)), sim::EventType::Accepted).size() == 1);
  CHECK(book.top(1).best_ask == 1000);
  CHECK(book.top(1).best_ask_quantity == 10);
  valid(book);

  auto events = book.submit(order(4, sim::Side::Buy, 1030, 12, 3));
  const auto trades = type(events, sim::EventType::Trade);
  CHECK(trades.size() == 3);
  CHECK(trades[0].trade.price == 1000 && trades[0].trade.quantity == 6);
  CHECK(trades[0].trade.passive_order_id == 2);
  CHECK(trades[1].trade.price == 1000 && trades[1].trade.quantity == 4);
  CHECK(trades[1].trade.passive_order_id == 3);
  CHECK(trades[2].trade.price == 1010 && trades[2].trade.quantity == 2);
  CHECK(trades[2].trade.passive_order_id == 1);
  CHECK(book.find_order(4)->leaves_quantity == 0);
  CHECK(book.find_order(4)->filled_quantity == 12);
  CHECK(book.find_order(1)->leaves_quantity == 2);
  CHECK(book.top(1).best_ask == 1010 && book.top(1).best_ask_quantity == 2);
  valid(book);
}

void lifecycle_and_reject_atomicity() {
  sim::FullBook book;
  CHECK(book.add_instrument(instrument()));
  auto rejected = book.submit(order(1, sim::Side::Buy, 1001, 4));
  CHECK(type(rejected, sim::EventType::Rejected).size() == 1);
  CHECK(book.find_order(1) == nullptr);
  CHECK(book.active_order_count() == 0);

  auto invalid_lot = order(1, sim::Side::Buy, 1000, 3);
  CHECK(type(book.submit(invalid_lot), sim::EventType::Rejected)[0].reject_reason ==
        sim::RejectReason::InvalidLot);
  auto duplicate_source = order(2, sim::Side::Buy, 1000, 4);
  CHECK(type(book.submit(duplicate_source), sim::EventType::Accepted).size() == 1);
  auto duplicate = book.submit(duplicate_source);
  CHECK(type(duplicate, sim::EventType::Rejected)[0].reject_reason ==
        sim::RejectReason::DuplicateOrderId);
  CHECK(book.find_order(2)->leaves_quantity == 4);
  CHECK(type(book.cancel({200, 999}), sim::EventType::CancelRejected).size() == 1);
  CHECK(type(book.cancel({201, 2}), sim::EventType::Canceled).size() == 1);
  CHECK(book.find_order(2)->canceled_quantity == 4);
  CHECK(type(book.cancel({202, 2}), sim::EventType::CancelRejected)[0].reject_reason ==
        sim::RejectReason::TerminalOrder);
  CHECK(book.active_order_count() == 0);
  valid(book);

  auto ioc = order(3, sim::Side::Buy, 1000, 6);
  ioc.tif = sim::TimeInForce::IOC;
  auto ioc_events = book.submit(ioc);
  CHECK(type(ioc_events, sim::EventType::Canceled)[0].canceled_quantity == 6);
  CHECK(book.active_order_count() == 0);
  auto market = order(4, sim::Side::Buy, 0, 6);
  market.type = sim::OrderType::Market;
  CHECK(type(book.submit(market), sim::EventType::Canceled).size() == 1);
  market.price = 1000;
  CHECK(type(book.submit(market), sim::EventType::Rejected)[0].reject_reason ==
        sim::RejectReason::DuplicateOrderId);
  valid(book);
}

void ioc_market_and_slippage() {
  sim::FullBook book;
  CHECK(book.add_instrument(instrument()));
  CHECK(type(book.submit(order(1, sim::Side::Sell, 1000, 4, 2)), sim::EventType::Accepted).size() == 1);
  CHECK(type(book.submit(order(2, sim::Side::Sell, 1010, 6, 2)), sim::EventType::Accepted).size() == 1);
  auto ioc = order(3, sim::Side::Buy, 1000, 8, 3);
  ioc.tif = sim::TimeInForce::IOC;
  const auto events = book.submit(ioc);
  CHECK(type(events, sim::EventType::Trade).size() == 1);
  CHECK(type(events, sim::EventType::Canceled)[0].canceled_quantity == 4);
  CHECK(book.top(1).best_ask == 1010);
  valid(book);

  auto market = order(4, sim::Side::Buy, 0, 8, 3);
  market.type = sim::OrderType::Market;
  market.max_slippage_ticks = 0;
  CHECK(type(book.submit(market), sim::EventType::Trade)[0].trade.price == 1010);
  auto protected_market = order(5, sim::Side::Buy, 0, 2, 3);
  protected_market.type = sim::OrderType::Market;
  protected_market.max_slippage_ticks = 1;
  const auto remaining = book.submit(protected_market);
  CHECK(type(remaining, sim::EventType::Trade).empty());
  CHECK(type(remaining, sim::EventType::Canceled)[0].canceled_quantity == 2);
  valid(book);
}

void self_trade_cancels_only_aggressor() {
  sim::FullBook book;
  CHECK(book.add_instrument(instrument()));
  CHECK(type(book.submit(order(1, sim::Side::Sell, 1000, 4, 1)), sim::EventType::Accepted).size() == 1);
  auto first = book.submit(order(2, sim::Side::Buy, 1000, 4, 1));
  CHECK(type(first, sim::EventType::Trade).empty());
  CHECK(type(first, sim::EventType::SelfTradePrevented).size() == 1);
  CHECK(type(first, sim::EventType::Canceled)[0].canceled_quantity == 4);
  CHECK(book.find_order(1)->leaves_quantity == 4);
  valid(book);

  CHECK(type(book.submit(order(3, sim::Side::Sell, 990, 4, 2)), sim::EventType::Accepted).size() == 1);
  auto second = book.submit(order(4, sim::Side::Buy, 1000, 8, 1));
  const auto trades = type(second, sim::EventType::Trade);
  CHECK(trades.size() == 1 && trades[0].trade.price == 990);
  CHECK(type(second, sim::EventType::SelfTradePrevented).size() == 1);
  CHECK(type(second, sim::EventType::Canceled)[0].canceled_quantity == 4);
  CHECK(book.find_order(4)->filled_quantity == 4);
  CHECK(book.find_order(4)->canceled_quantity == 4);
  CHECK(book.find_order(1)->leaves_quantity == 4);
  CHECK(book.top(1).best_ask == 1000);
  valid(book);
}

void snapshot_preserves_fifo_and_future_events() {
  sim::FullBook original;
  CHECK(original.add_instrument(instrument()));
  CHECK(type(original.submit(order(1, sim::Side::Sell, 1000, 4, 2)), sim::EventType::Accepted).size() == 1);
  CHECK(type(original.submit(order(2, sim::Side::Sell, 1000, 6, 3)), sim::EventType::Accepted).size() == 1);
  CHECK(type(original.submit(order(3, sim::Side::Buy, 990, 4, 4)), sim::EventType::Accepted).size() == 1);
  const auto snapshot = original.capture_snapshot();
  sim::FullBook restored;
  std::string error;
  CHECK(sim::FullBook::restore_snapshot(snapshot, restored, &error));
  CHECK(restored.final_hash() == original.final_hash());
  auto incoming = order(4, sim::Side::Buy, 1000, 8, 5);
  const auto continued = original.submit(incoming);
  const auto replayed = restored.submit(incoming);
  CHECK(continued == replayed);
  CHECK(type(replayed, sim::EventType::Trade)[0].trade.passive_order_id == 1);
  valid(original);
  valid(restored);
}

void deterministic_hash_and_event_causes() {
  sim::FullBook left;
  sim::FullBook right;
  CHECK(left.add_instrument(instrument()));
  CHECK(right.add_instrument(instrument()));
  for (int round = 0; round < 20; ++round) {
    const auto id = static_cast<sim::OrderId>(round + 1);
    auto command = order(id, round % 2 == 0 ? sim::Side::Buy : sim::Side::Sell,
                         1000 + (round % 3) * 10, 4, static_cast<std::uint64_t>(round + 2));
    command.event_time_ns = 1000;
    const auto left_events = left.submit(command, 77);
    const auto right_events = right.submit(command, 77);
    CHECK(left_events == right_events);
    for (const auto& event : left_events) {
      CHECK(event.cause_event_seq == 77);
    }
  }
  CHECK(left.final_hash() == right.final_hash());
  valid(left);
  valid(right);
}

}  // namespace

int main() {
  try {
    price_time_priority_and_passive_price();
    lifecycle_and_reject_atomicity();
    ioc_market_and_slippage();
    self_trade_cancels_only_aggressor();
    snapshot_preserves_fifo_and_future_events();
    deterministic_hash_and_event_causes();
    std::cout << "full_book_tests: PASS\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

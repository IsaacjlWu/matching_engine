#include "check.h"
#include "sim/snapshot.h"
#include "sim/strategy.h"

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <unistd.h>
#include <vector>

namespace {

class VectorSource final : public sim::IEventSource {
 public:
  explicit VectorSource(std::vector<sim::InputEvent> events) : events_(std::move(events)) {}
  sim::SourceResult next() override {
    if (index_ == events_.size()) return {};
    sim::SourceResult result;
    result.status = sim::SourceStatus::Ok;
    result.event = events_[index_++];
    return result;
  }

 private:
  std::vector<sim::InputEvent> events_;
  std::size_t index_{0};
};

sim::InputEvent input(sim::TimeNs time, std::uint16_t source, std::int64_t sequence,
                      sim::InputPayload payload) {
  sim::InputEvent event;
  event.event_time_ns = time;
  event.source_id = source;
  event.source_sequence = sequence;
  event.record_index = static_cast<std::uint64_t>(sequence);
  event.local_sequence = static_cast<std::uint64_t>(sequence);
  event.payload = std::move(payload);
  return event;
}

sim::NewOrder external_sell() {
  sim::NewOrder order;
  order.order_id = 900001;
  order.instrument_id = 1;
  order.owner_id = 2;
  order.side = sim::Side::Sell;
  order.price = 1000;
  order.quantity = 2;
  return order;
}

sim::MarketData quote() {
  sim::MarketData market;
  market.instrument_id = 1;
  market.kind = sim::MarketData::Kind::Quote;
  market.quote.depth = 1;
  market.quote.last_price = 990;
  market.quote.bid_prices[0] = 990;
  market.quote.ask_prices[0] = 1000;
  market.quote.bid_quantities[0] = 10;
  market.quote.ask_quantities[0] = 10;
  return market;
}

struct Result {
  std::uint64_t trace_hash{0};
  std::uint64_t final_hash{0};
  sim::TimeNs strategy_order_time{0};
  sim::Money cash{0};
  std::uint64_t inputs{0};
};

Result run_taker(bool multi_source) {
  sim::FullBook book;
  CHECK(book.add_instrument(sim::Instrument{1, 10, 1, 10000, 100, 1}));
  sim::AccountLedger ledger(100000);
  VectorSource liquidity({input(10, 1, 1, external_sell())});
  VectorSource single({input(10, 1, 1, external_sell()), input(20, 1, 2, quote())});
  VectorSource market({input(20, 2, 2, quote())});
  sim::DeterministicScheduler scheduler(book, &ledger, 1, 0);
  sim::TakerConfig config;
  config.owner_id = 1;
  config.strategy_id = 2;
  config.quantity = 1;
  sim::TakerStrategy strategy(config);
  std::vector<sim::IEventSource*> sources;
  if (multi_source) sources = {&liquidity, &market};
  else sources = {&single};
  const auto result = scheduler.run(sources, strategy);
  CHECK(result.ok);
  const sim::OrderId id = (std::uint64_t{2} << 32) | 1;
  const auto* order = book.find_order(id);
  CHECK(order != nullptr && order->filled_quantity == 1 && order->leaves_quantity == 0);
  CHECK(order->command.event_time_ns == 21);
  CHECK(ledger.position(1)->quantity == 1 && ledger.cash() == 99990);
  ledger.mark(sim::Instrument{1, 10, 1, 10000, 100, 1}, 1000, 1000);
  CHECK(ledger.valuation().complete && ledger.valuation().equity == 100000);
  return Result{scheduler.trace().canonical_hash(), book.final_hash(), order->command.event_time_ns,
                ledger.cash(), result.inputs};
}

void deterministic_merge_and_latency() {
  const auto single = run_taker(false);
  const auto merged = run_taker(true);
  CHECK(single.trace_hash == merged.trace_hash);
  CHECK(single.final_hash == merged.final_hash);
  CHECK(single.strategy_order_time == 21 && merged.strategy_order_time == 21);
  CHECK(single.inputs == 3 && merged.inputs == 3);
}

void maker_and_invalid_source() {
  sim::FullBook book;
  CHECK(book.add_instrument(sim::Instrument{1, 10, 1, 10000, 100, 1}));
  VectorSource source({input(20, 1, 1, quote())});
  sim::DeterministicScheduler scheduler(book);
  sim::MakerConfig config;
  config.quantity = 2;
  sim::MakerStrategy strategy(config);
  const auto result = scheduler.run({&source}, strategy);
  CHECK(result.ok);
  CHECK(book.active_order_count() == 2);
  for (const auto& order : book.open_orders(1)) CHECK(order.command.event_time_ns == 21);
  CHECK(book.validate_invariants());

  sim::FullBook invalid_book;
  CHECK(invalid_book.add_instrument(sim::Instrument{1, 10, 1, 10000, 100, 1}));
  VectorSource backwards({input(20, 1, 2, quote()), input(19, 1, 1, quote())});
  sim::DeterministicScheduler invalid(invalid_book);
  sim::TakerStrategy taker(sim::TakerConfig{});
  CHECK(!invalid.run({&backwards}, taker).ok);
}

void quote_replay_scheduler_path() {
  sim::QuoteReplay replay;
  CHECK(replay.add_instrument(sim::Instrument{1, 10, 1, 10000, 100, 1}));
  VectorSource source({input(20, 1, 1, quote())});
  sim::DeterministicScheduler scheduler(replay);
  sim::TakerConfig config;
  config.owner_id = 1;
  config.strategy_id = 2;
  sim::TakerStrategy strategy(config);
  const auto result = scheduler.run({&source}, strategy);
  CHECK(result.ok && result.inputs == 2);
  const auto* order = replay.find_order((std::uint64_t{2} << 32) | 1);
  CHECK(order != nullptr && order->filled_quantity == 1 && order->command.event_time_ns == 21);
  CHECK(replay.validate_invariants());
}

void snapshot_recovery_matches_uninterrupted() {
  sim::FullBook full_book;
  CHECK(full_book.add_instrument(sim::Instrument{1, 10, 1, 10000, 100, 1}));
  sim::AccountLedger full_ledger(100000);
  VectorSource full_source({input(10, 1, 1, external_sell()), input(20, 1, 2, quote())});
  sim::DeterministicScheduler full(full_book, &full_ledger, 1);
  sim::TakerStrategy full_strategy(sim::TakerConfig{});
  CHECK(full.run({&full_source}, full_strategy).ok);

  sim::FullBook prefix_book;
  CHECK(prefix_book.add_instrument(sim::Instrument{1, 10, 1, 10000, 100, 1}));
  sim::AccountLedger prefix_ledger(100000);
  VectorSource prefix_source({input(10, 1, 1, external_sell())});
  sim::DeterministicScheduler prefix(prefix_book, &prefix_ledger, 1);
  sim::TakerStrategy prefix_strategy(sim::TakerConfig{});
  CHECK(prefix.run({&prefix_source}, prefix_strategy).ok);
  sim::StateSnapshot state;
  state.book = prefix_book.capture_snapshot();
  state.input_sequence = 1;
  const auto path = std::filesystem::temp_directory_path() /
                    ("project3-recovery-" + std::to_string(::getpid()) + ".snap");
  sim::write_snapshot_atomic(path, state);
  const auto loaded = sim::read_snapshot(path);
  CHECK(loaded.ok());
  std::filesystem::remove(path);

  sim::FullBook restored_book;
  std::string error;
  CHECK(sim::FullBook::restore_snapshot(loaded.snapshot.book, restored_book, &error));
  sim::AccountLedger restored_ledger;
  CHECK(restored_ledger.restore_snapshot(prefix_ledger.capture_snapshot()));
  VectorSource suffix({input(20, 1, 2, quote())});
  sim::DeterministicScheduler restored(restored_book, &restored_ledger, 1);
  restored.restore_trace(prefix.trace());
  sim::TakerStrategy restored_strategy(sim::TakerConfig{});
  CHECK(restored.run({&suffix}, restored_strategy).ok);
  CHECK(restored.trace().canonical_hash() == full.trace().canonical_hash());
  CHECK(restored_book.final_hash() == full_book.final_hash());
  CHECK(restored_ledger.final_hash() == full_ledger.final_hash());
}

}  // namespace

int main() {
  try {
    deterministic_merge_and_latency();
    maker_and_invalid_source();
    quote_replay_scheduler_path();
    snapshot_recovery_matches_uninterrupted();
    std::cout << "strategy_tests: PASS\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

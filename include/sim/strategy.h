#pragma once

#include "sim/event_source.h"
#include "sim/full_book.h"
#include "sim/ledger.h"
#include "sim/quote_replay.h"
#include "sim/trace.h"

#include <cstdint>
#include <map>
#include <memory>
#include <string>

namespace sim {

class DeterministicScheduler;

class StrategyView {
 public:
  const Order* find_order(OrderId order_id) const;
  const MarketData* market(InstrumentId instrument_id) const;
  const Instrument* instrument(InstrumentId instrument_id) const;
  const Position* position(InstrumentId instrument_id) const;
  BookTop top(InstrumentId instrument_id) const;

 private:
  friend class DeterministicScheduler;
  const FullBook* full_book{nullptr};
  const QuoteReplay* quote_replay{nullptr};
  const AccountLedger* ledger{nullptr};
  const std::map<InstrumentId, MarketData>* markets{nullptr};
};

class StrategyContext {
 public:
  bool submit(NewOrder command);
  bool cancel(OrderId order_id);
  TimeNs current_time_ns() const { return current_time_ns_; }

 private:
  friend class DeterministicScheduler;
  DeterministicScheduler* scheduler{nullptr};
  TimeNs current_time_ns_{0};
};

class Strategy {
 public:
  virtual ~Strategy() = default;
  virtual void on_start(StrategyView&, StrategyContext&) {}
  virtual void on_market(const MarketData&, StrategyView&, StrategyContext&) {}
  virtual void on_event(const Event&, StrategyView&, StrategyContext&) {}
  virtual void on_finish(StrategyView&, StrategyContext&) {}
};

struct ScheduleResult {
  bool ok{true};
  std::uint64_t inputs{0};
  std::uint64_t outputs{0};
  std::string error;
};

class DeterministicScheduler {
 public:
  DeterministicScheduler(FullBook& book, AccountLedger* ledger = nullptr, std::uint64_t account_owner = 0,
                         TimeNs strategy_latency_ns = 0);
  DeterministicScheduler(QuoteReplay& replay, AccountLedger* ledger = nullptr,
                         std::uint64_t account_owner = 0, TimeNs strategy_latency_ns = 0);
  ~DeterministicScheduler();
  DeterministicScheduler(const DeterministicScheduler&) = delete;
  DeterministicScheduler& operator=(const DeterministicScheduler&) = delete;
  ScheduleResult run(std::vector<IEventSource*> sources, Strategy& strategy);
  const EventTrace& trace() const { return trace_; }
  void restore_trace(const EventTrace& trace) { trace_ = trace; }
  const StrategyView& view() const { return view_; }
  void set_fee_config(InstrumentId instrument_id, FeeConfig fee) { fees_[instrument_id] = fee; }

 private:
  friend class StrategyContext;
  bool schedule(NewOrder command);
  bool schedule_cancel(OrderId order_id);
  EventId reserve_event_seq();
  const Order* find_order(OrderId order_id) const;
  BookTop top(InstrumentId instrument_id) const;
  ScheduleResult process(const InputEvent& input, Strategy& strategy, StrategyContext& context);
  void deliver(const std::vector<Event>& events, Strategy& strategy, StrategyContext& context);

  struct InternalQueue;
  FullBook* full_book_{nullptr};
  QuoteReplay* quote_replay_{nullptr};
  AccountLedger* ledger_{nullptr};
  std::uint64_t account_owner_{0};
  TimeNs strategy_latency_ns_{0};
  TimeNs current_time_ns_{0};
  std::uint64_t internal_sequence_{0};
  std::uint64_t last_input_sequence_{0};
  StrategyView view_;
  std::map<InstrumentId, MarketData> markets_;
  std::map<InstrumentId, FeeConfig> fees_;
  std::unique_ptr<InternalQueue> internal_;
  EventTrace trace_;
  std::string failure_;
};

struct MakerConfig {
  InstrumentId instrument_id{1};
  std::uint64_t owner_id{1};
  std::uint64_t strategy_id{1};
  Quantity quantity{1};
  Price tick_distance{1};
  Quantity max_inventory{10};
};

class MakerStrategy final : public Strategy {
 public:
  explicit MakerStrategy(MakerConfig config);
  void on_market(const MarketData& market, StrategyView& view, StrategyContext& context) override;
  void on_event(const Event& event, StrategyView& view, StrategyContext& context) override;

 private:
  void update_inventory(const Event& event);
  MakerConfig config_;
  OrderId buy_order_{0};
  OrderId sell_order_{0};
  OrderId next_order_id_{1};
  Quantity inventory_{0};
};

struct TakerConfig {
  InstrumentId instrument_id{1};
  std::uint64_t owner_id{1};
  std::uint64_t strategy_id{2};
  Quantity quantity{1};
  Quantity max_inventory{10};
};

class TakerStrategy final : public Strategy {
 public:
  TakerConfig config;
  explicit TakerStrategy(TakerConfig input) : config(input) {}
  void on_market(const MarketData& market, StrategyView& view, StrategyContext& context) override;
  void on_event(const Event& event, StrategyView& view, StrategyContext& context) override;

 private:
  OrderId active_order_{0};
  OrderId next_order_id_{1};
  Quantity inventory_{0};
};

}  // namespace sim

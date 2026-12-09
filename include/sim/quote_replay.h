#pragma once

#include "sim/domain.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace sim {

struct QuoteReplaySnapshot {
  std::uint32_t version{1};
  EventId next_event_seq{1};
  TradeId next_trade_id{1};
  TimeNs last_time_ns{0};
  std::map<InstrumentId, Instrument> instruments;
  std::map<InstrumentId, Quote> quotes;
  std::map<OrderId, Order> orders;
  std::map<OrderId, Quantity> queue_ahead;
  bool operator==(const QuoteReplaySnapshot&) const = default;
};

class QuoteReplay {
 public:
  explicit QuoteReplay(Price impact_ticks = 0) : impact_ticks_(impact_ticks) {}
  bool add_instrument(const Instrument& instrument);
  std::vector<Event> submit(const NewOrder& command, EventId cause_event_seq = 0);
  std::vector<Event> cancel(const CancelOrder& command, EventId cause_event_seq = 0);
  std::vector<Event> on_market(const MarketData& market, TimeNs event_time_ns,
                               EventId cause_event_seq = 0);

  const Instrument* find_instrument(InstrumentId instrument_id) const;
  const Order* find_order(OrderId order_id) const;
  std::vector<Order> open_orders(InstrumentId instrument_id) const;
  std::vector<Order> all_orders() const;
  BookTop top(InstrumentId instrument_id) const;
  EventId reserve_event_seq() { return next_event_seq_++; }
  bool validate_invariants(std::string* error = nullptr) const;
  std::uint64_t final_hash() const;
  QuoteReplaySnapshot capture_snapshot() const;
  bool restore_snapshot(const QuoteReplaySnapshot& snapshot);

 private:
  Event base_event(EventType type, const NewOrder& command, EventId cause);
  RejectReason validate(const NewOrder& command) const;
  Quantity visible_ahead(const Order& order) const;
  void fill(Order& order, Price price, Quantity quantity, bool aggressive, TimeNs time, EventId cause,
            std::vector<Event>& events);

  std::map<InstrumentId, Instrument> instruments_;
  std::map<InstrumentId, Quote> quotes_;
  std::map<OrderId, Order> orders_;
  std::map<OrderId, Quantity> queue_ahead_;
  EventId next_event_seq_{1};
  TradeId next_trade_id_{1};
  TimeNs last_time_ns_{0};
  Price impact_ticks_{0};
};

}  // namespace sim

#pragma once

#include "sim/domain.h"

#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace sim {

struct FullBookSnapshot {
  std::uint32_t version{1};
  EventId next_event_seq{1};
  TradeId next_trade_id{1};
  std::vector<Instrument> instruments;
  std::vector<Order> orders;
  std::vector<OrderId> fifo_order_ids;
  bool operator==(const FullBookSnapshot&) const = default;
};

class FullBook {
 public:
  bool add_instrument(const Instrument& instrument);
  std::vector<Event> submit(const NewOrder& command, EventId cause_event_seq = 0);
  std::vector<Event> cancel(const CancelOrder& command, EventId cause_event_seq = 0);

  const Instrument* find_instrument(InstrumentId instrument_id) const;
  const Order* find_order(OrderId order_id) const;
  BookTop top(InstrumentId instrument_id) const;
  std::vector<Order> open_orders(InstrumentId instrument_id) const;
  std::vector<Order> all_orders() const;
  std::size_t active_order_count() const;
  EventId reserve_event_seq() { return next_event_seq_++; }
  EventId next_event_seq() const { return next_event_seq_; }
  TradeId trade_count() const { return next_trade_id_ - 1; }
  bool validate_invariants(std::string* error = nullptr) const;
  std::uint64_t final_hash() const;
  FullBookSnapshot capture_snapshot() const;
  static bool restore_snapshot(const FullBookSnapshot& snapshot, FullBook& restored,
                               std::string* error = nullptr);

 private:
  struct PriceLevel {
    Quantity total_quantity{0};
    std::list<OrderId> fifo;
  };
  using Bids = std::map<Price, PriceLevel, std::greater<Price>>;
  using Asks = std::map<Price, PriceLevel>;
  struct Location {
    Side side{Side::Buy};
    Price price{0};
    std::list<OrderId>::iterator position;
  };
  struct InstrumentBook {
    Instrument config;
    Bids bids;
    Asks asks;
    std::unordered_map<OrderId, Order> orders;
    std::unordered_map<OrderId, Location> active;
  };

  Event make_event(EventType type, const NewOrder& command, EventId cause) const;
  Event make_book_event(const InstrumentBook& book, TimeNs time, EventId cause) const;
  RejectReason validate(const InstrumentBook& book, const NewOrder& command) const;
  void rest(InstrumentBook& book, Order& order);
  void erase_resting(InstrumentBook& book, Order& order);
  void append_book_top(Event& event, const InstrumentBook& book) const;

  std::map<InstrumentId, InstrumentBook> books_;
  std::unordered_map<OrderId, InstrumentId> order_instruments_;
  EventId next_event_seq_{1};
  TradeId next_trade_id_{1};
};

const char* to_string(RejectReason reason);
const char* to_string(EventType type);
std::uint64_t hash_bytes(std::uint64_t hash, const void* data, std::size_t size);

}  // namespace sim

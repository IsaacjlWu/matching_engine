#include "sim/trace.h"

#include "sim/full_book.h"

#include <fstream>
#include <stdexcept>
#include <string>

namespace sim {
namespace {

template <typename T>
void hash_value(std::uint64_t& hash, const T& value) {
  static_assert(std::is_trivially_copyable_v<T>);
  hash = hash_bytes(hash, &value, sizeof(value));
}

void hash_event(std::uint64_t& hash, const Event& event) {
  hash_value(hash, event.event_seq);
  hash_value(hash, event.cause_event_seq);
  hash_value(hash, event.event_time_ns);
  hash_value(hash, event.type);
  hash_value(hash, event.instrument_id);
  hash_value(hash, event.order_id);
  hash_value(hash, event.reject_reason);
  hash_value(hash, event.cumulative_quantity);
  hash_value(hash, event.leaves_quantity);
  hash_value(hash, event.canceled_quantity);
  hash_value(hash, event.best_bid);
  hash_value(hash, event.best_ask);
  hash_value(hash, event.best_bid_quantity);
  hash_value(hash, event.best_ask_quantity);
  if (event.type == EventType::Trade) {
    const auto& trade = event.trade;
    hash_value(hash, trade.trade_id);
    hash_value(hash, trade.event_time_ns);
    hash_value(hash, trade.instrument_id);
    hash_value(hash, trade.price);
    hash_value(hash, trade.quantity);
    hash_value(hash, trade.buy_order_id);
    hash_value(hash, trade.sell_order_id);
    hash_value(hash, trade.aggressor_order_id);
    hash_value(hash, trade.passive_order_id);
    hash_value(hash, trade.buy_owner_id);
    hash_value(hash, trade.sell_owner_id);
    hash_value(hash, trade.buy_cumulative_quantity);
    hash_value(hash, trade.buy_leaves_quantity);
    hash_value(hash, trade.sell_cumulative_quantity);
    hash_value(hash, trade.sell_leaves_quantity);
  }
}

std::ofstream output(const std::filesystem::path& path) {
  std::ofstream stream(path, std::ios::trunc);
  if (!stream) {
    throw std::runtime_error("cannot open output: " + path.string());
  }
  return stream;
}

}  // namespace

void EventTrace::append(const std::vector<Event>& events) {
  events_.insert(events_.end(), events.begin(), events.end());
}

void EventTrace::append(const Event& event) {
  events_.push_back(event);
}

std::uint64_t EventTrace::canonical_hash() const {
  std::uint64_t hash = 1469598103934665603ULL;
  for (const auto& event : events_) {
    hash_event(hash, event);
  }
  return hash;
}

void write_events_log(const std::filesystem::path& path, const std::vector<Event>& events) {
  auto stream = output(path);
  stream << "event_seq,cause_event_seq,event_time_ns,type,instrument_id,order_id,reject_reason,"
            "cumulative_quantity,leaves_quantity,canceled_quantity,trade_id,price,quantity\n";
  for (const auto& event : events) {
    stream << event.event_seq << ',' << event.cause_event_seq << ',' << event.event_time_ns << ','
           << to_string(event.type) << ',' << event.instrument_id << ',' << event.order_id << ','
           << to_string(event.reject_reason) << ',' << event.cumulative_quantity << ','
           << event.leaves_quantity << ',' << event.canceled_quantity << ','
           << event.trade.trade_id << ',' << event.trade.price << ',' << event.trade.quantity << '\n';
  }
}

void write_orders_csv(const std::filesystem::path& path, const std::vector<Order>& orders) {
  auto stream = output(path);
  stream << "order_id,instrument_id,owner_id,strategy_id,side,type,tif,price,quantity,"
            "filled_quantity,leaves_quantity,canceled_quantity,status,event_time_ns\n";
  for (const auto& order : orders) {
    const auto& command = order.command;
    stream << command.order_id << ',' << command.instrument_id << ',' << command.owner_id << ','
           << command.strategy_id << ',' << static_cast<unsigned>(command.side) << ','
           << static_cast<unsigned>(command.type) << ',' << static_cast<unsigned>(command.tif) << ','
           << command.price << ',' << command.quantity << ',' << order.filled_quantity << ','
           << order.leaves_quantity << ',' << order.canceled_quantity << ','
           << static_cast<unsigned>(order.status) << ',' << command.event_time_ns << '\n';
  }
}

void write_trades_csv(const std::filesystem::path& path, const std::vector<Event>& events) {
  auto stream = output(path);
  stream << "trade_id,event_seq,event_time_ns,instrument_id,price,quantity,buy_order_id,"
            "sell_order_id,aggressor_order_id,passive_order_id,buy_owner_id,sell_owner_id\n";
  for (const auto& event : events) {
    if (event.type != EventType::Trade) {
      continue;
    }
    const auto& trade = event.trade;
    stream << trade.trade_id << ',' << event.event_seq << ',' << trade.event_time_ns << ','
           << trade.instrument_id << ',' << trade.price << ',' << trade.quantity << ','
           << trade.buy_order_id << ',' << trade.sell_order_id << ',' << trade.aggressor_order_id
           << ',' << trade.passive_order_id << ',' << trade.buy_owner_id << ',' << trade.sell_owner_id
           << '\n';
  }
}

}  // namespace sim

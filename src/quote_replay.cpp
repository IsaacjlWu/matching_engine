#include "sim/quote_replay.h"

#include "sim/full_book.h"

#include <algorithm>
#include <limits>
#include <optional>

namespace sim {
namespace {

__extension__ using Int128 = __int128;

template <typename T>
void hash_value(std::uint64_t& hash, const T& value) {
  hash = hash_bytes(hash, &value, sizeof(value));
}

Event lifecycle(TimeNs time, RejectReason reason) {
  Event event;
  event.event_time_ns = time;
  event.type = EventType::ReplayLifecycle;
  event.reject_reason = reason;
  return event;
}

}  // namespace

bool QuoteReplay::add_instrument(const Instrument& instrument) {
  if (instrument.id == 0 || instrument.tick_size <= 0 || instrument.lot_size <= 0 ||
      instrument.price_scale == 0 || instrument.amount_scale == 0 || instrument.volume_multiple <= 0 ||
      instruments_.contains(instrument.id)) {
    return false;
  }
  instruments_.emplace(instrument.id, instrument);
  return true;
}

RejectReason QuoteReplay::validate(const NewOrder& command) const {
  const auto instrument = instruments_.find(command.instrument_id);
  if (instrument == instruments_.end()) return RejectReason::UnknownInstrument;
  if (command.order_id == 0 || orders_.contains(command.order_id)) return RejectReason::DuplicateOrderId;
  if (command.event_time_ns < last_time_ns_) return RejectReason::InvalidTime;
  if (command.side != Side::Buy && command.side != Side::Sell) return RejectReason::InvalidSide;
  if (command.type != OrderType::Limit && command.type != OrderType::Market) return RejectReason::InvalidOrderType;
  if (command.tif != TimeInForce::GFD && command.tif != TimeInForce::IOC) return RejectReason::InvalidTimeInForce;
  if (command.quantity <= 0) return RejectReason::InvalidQuantity;
  if (command.quantity % instrument->second.lot_size != 0) return RejectReason::InvalidLot;
  if (command.max_slippage_ticks < 0) return RejectReason::InvalidPrice;
  if (command.type == OrderType::Market) {
    return command.price == 0 ? RejectReason::None : RejectReason::InvalidMarketPrice;
  }
  if (command.price <= 0) return RejectReason::InvalidPrice;
  if (command.price % instrument->second.tick_size != 0) return RejectReason::InvalidTick;
  return RejectReason::None;
}

Event QuoteReplay::base_event(EventType type, const NewOrder& command, EventId cause) {
  Event event;
  event.event_seq = next_event_seq_++;
  event.cause_event_seq = cause;
  event.event_time_ns = command.event_time_ns;
  event.type = type;
  event.instrument_id = command.instrument_id;
  event.order_id = command.order_id;
  return event;
}

std::vector<Event> QuoteReplay::submit(const NewOrder& command, EventId cause) {
  std::vector<Event> events;
  events.reserve(8);
  const auto reason = validate(command);
  if (reason != RejectReason::None) {
    auto rejected = base_event(EventType::Rejected, command, cause);
    rejected.reject_reason = reason;
    events.push_back(rejected);
    return events;
  }
  Order order;
  order.command = command;
  order.leaves_quantity = command.quantity;
  orders_.emplace(command.order_id, order);
  Order& active = orders_.at(command.order_id);
  last_time_ns_ = command.event_time_ns;
  auto accepted = base_event(EventType::Accepted, command, cause);
  accepted.leaves_quantity = active.leaves_quantity;
  events.push_back(accepted);

  auto quote = quotes_.find(command.instrument_id);
  std::optional<Price> protection;
  if (command.type == OrderType::Market && command.max_slippage_ticks > 0 && quote != quotes_.end() &&
      quote->second.depth > 0) {
    const Price best = command.side == Side::Buy ? quote->second.ask_prices[0] : quote->second.bid_prices[0];
    if (best > 0) {
      const Int128 offset = static_cast<Int128>(command.max_slippage_ticks - 1) *
                            instruments_.at(command.instrument_id).tick_size;
      const Int128 value = command.side == Side::Buy ? static_cast<Int128>(best) + offset
                                                     : static_cast<Int128>(best) - offset;
      if (value <= 0 || value > std::numeric_limits<Price>::max()) {
        auto rejected = base_event(EventType::Rejected, command, cause);
        rejected.reject_reason = RejectReason::NumericOverflow;
        rejected.cumulative_quantity = active.filled_quantity;
        rejected.leaves_quantity = active.leaves_quantity;
        // The Accepted event was already emitted; reject only the remaining amount as a cancel.
        rejected.type = EventType::Canceled;
        active.canceled_quantity = active.leaves_quantity;
        active.leaves_quantity = 0;
        active.status = OrderStatus::Canceled;
        events.push_back(rejected);
        return events;
      }
      protection = static_cast<Price>(value);
    }
  }

  if (quote != quotes_.end()) {
    auto& levels = quote->second;
    const std::size_t depth = std::min<std::size_t>(levels.depth, kMaxDepth);
    for (std::size_t index = 0; index < depth && active.leaves_quantity > 0; ++index) {
      const Price raw_price = command.side == Side::Buy ? levels.ask_prices[index] : levels.bid_prices[index];
      Quantity& available = command.side == Side::Buy ? levels.ask_quantities[index] : levels.bid_quantities[index];
      if (raw_price <= 0 || available <= 0) continue;
      const bool raw_allowed = command.type == OrderType::Market
                                   ? (!protection.has_value() || (command.side == Side::Buy
                                                                 ? raw_price <= *protection
                                                                 : raw_price >= *protection))
                                   : (command.side == Side::Buy ? raw_price <= command.price
                                                               : raw_price >= command.price);
      if (!raw_allowed) {
        if (command.side == Side::Buy ? raw_price > command.price : raw_price < command.price) break;
        continue;
      }
      const Int128 impact = static_cast<Int128>(impact_ticks_) * instruments_.at(command.instrument_id).tick_size;
      const Int128 adjusted = command.side == Side::Buy ? static_cast<Int128>(raw_price) + impact
                                                        : static_cast<Int128>(raw_price) - impact;
      if (adjusted <= 0 || adjusted > std::numeric_limits<Price>::max()) break;
      const Price execution_price = static_cast<Price>(adjusted);
      if (command.type == OrderType::Limit &&
          (command.side == Side::Buy ? execution_price > command.price : execution_price < command.price)) {
        break;
      }
      const Quantity quantity = std::min(active.leaves_quantity, available);
      available -= quantity;
      fill(active, execution_price, quantity, true, command.event_time_ns, cause, events);
    }
  }

  if (active.leaves_quantity == 0) {
    active.status = OrderStatus::Filled;
  } else if (command.type == OrderType::Limit && command.tif == TimeInForce::GFD) {
    active.status = active.filled_quantity == 0 ? OrderStatus::Accepted : OrderStatus::PartiallyFilled;
    queue_ahead_[command.order_id] = visible_ahead(active);
  } else {
    active.canceled_quantity = active.leaves_quantity;
    active.leaves_quantity = 0;
    active.status = OrderStatus::Canceled;
    auto canceled = base_event(EventType::Canceled, command, cause);
    canceled.cumulative_quantity = active.filled_quantity;
    canceled.canceled_quantity = active.canceled_quantity;
    events.push_back(canceled);
  }
  return events;
}

Quantity QuoteReplay::visible_ahead(const Order& order) const {
  Quantity total = 0;
  const auto quote = quotes_.find(order.command.instrument_id);
  if (quote != quotes_.end()) {
    for (std::size_t index = 0; index < std::min<std::size_t>(quote->second.depth, kMaxDepth); ++index) {
      const Price price = order.command.side == Side::Buy ? quote->second.bid_prices[index]
                                                          : quote->second.ask_prices[index];
      const Quantity quantity = order.command.side == Side::Buy ? quote->second.bid_quantities[index]
                                                                : quote->second.ask_quantities[index];
      if (price == order.command.price && quantity > 0 &&
          total <= std::numeric_limits<Quantity>::max() - quantity) {
        total += quantity;
      }
    }
  }
  for (const auto& [order_id, other] : orders_) {
    if (order_id != order.command.order_id && other.leaves_quantity > 0 &&
        other.command.instrument_id == order.command.instrument_id &&
        other.command.side == order.command.side && other.command.price == order.command.price) {
      if (total <= std::numeric_limits<Quantity>::max() - other.leaves_quantity) {
        total += other.leaves_quantity;
      }
    }
  }
  return total;
}

void QuoteReplay::fill(Order& order, Price price, Quantity quantity, bool aggressive, TimeNs time,
                       EventId cause, std::vector<Event>& events) {
  order.filled_quantity += quantity;
  order.leaves_quantity -= quantity;
  order.status = order.leaves_quantity == 0 ? OrderStatus::Filled : OrderStatus::PartiallyFilled;
  Trade trade;
  trade.trade_id = next_trade_id_++;
  trade.event_time_ns = time;
  trade.instrument_id = order.command.instrument_id;
  trade.price = price;
  trade.quantity = quantity;
  trade.aggressor_order_id = aggressive ? order.command.order_id : 0;
  trade.passive_order_id = aggressive ? 0 : order.command.order_id;
  if (order.command.side == Side::Buy) {
    trade.buy_order_id = order.command.order_id;
    trade.buy_owner_id = order.command.owner_id;
    trade.buy_cumulative_quantity = order.filled_quantity;
    trade.buy_leaves_quantity = order.leaves_quantity;
  } else {
    trade.sell_order_id = order.command.order_id;
    trade.sell_owner_id = order.command.owner_id;
    trade.sell_cumulative_quantity = order.filled_quantity;
    trade.sell_leaves_quantity = order.leaves_quantity;
  }
  auto event = base_event(EventType::Trade, order.command, cause);
  event.event_time_ns = time;
  event.cumulative_quantity = order.filled_quantity;
  event.leaves_quantity = order.leaves_quantity;
  event.trade = trade;
  events.push_back(event);
  if (order.leaves_quantity == 0) queue_ahead_.erase(order.command.order_id);
}

std::vector<Event> QuoteReplay::on_market(const MarketData& market, TimeNs time, EventId cause) {
  std::vector<Event> events;
  if (time < last_time_ns_) {
    auto event = lifecycle(time, RejectReason::InvalidTime);
    event.event_seq = next_event_seq_++;
    event.cause_event_seq = cause;
    event.instrument_id = market.instrument_id;
    events.push_back(event);
    return events;
  }
  if (!instruments_.contains(market.instrument_id)) {
    auto event = lifecycle(time, RejectReason::UnknownInstrument);
    event.event_seq = next_event_seq_++;
    event.cause_event_seq = cause;
    event.instrument_id = market.instrument_id;
    events.push_back(event);
    return events;
  }
  if (market.kind == MarketData::Kind::Quote) {
    if (market.quote.depth > kMaxDepth) {
      auto event = lifecycle(time, RejectReason::InvalidQuantity);
      event.event_seq = next_event_seq_++;
      event.cause_event_seq = cause;
      events.push_back(event);
      return events;
    }
    quotes_[market.instrument_id] = market.quote;
    last_time_ns_ = time;
    return events;
  }
  if (market.trade.price <= 0 || market.trade.quantity <= 0) {
    auto event = lifecycle(time, RejectReason::InvalidQuantity);
    event.event_seq = next_event_seq_++;
    event.cause_event_seq = cause;
    event.instrument_id = market.instrument_id;
    events.push_back(event);
    return events;
  }
  last_time_ns_ = time;
  Quantity remaining = market.trade.quantity;
  std::vector<Order*> active;
  for (auto& [order_id, order] : orders_) {
    (void)order_id;
    if (order.leaves_quantity > 0 && order.command.instrument_id == market.instrument_id) {
      active.push_back(&order);
    }
  }
  std::sort(active.begin(), active.end(), [](const Order* left, const Order* right) {
    if (left->command.event_time_ns != right->command.event_time_ns) {
      return left->command.event_time_ns < right->command.event_time_ns;
    }
    return left->command.order_id < right->command.order_id;
  });
  for (Order* order : active) {
    if (remaining == 0) break;
    const bool eligible = order->command.side == Side::Buy ? market.trade.price <= order->command.price
                                                           : market.trade.price >= order->command.price;
    if (!eligible) continue;
    Quantity& ahead = queue_ahead_[order->command.order_id];
    if (ahead >= remaining) {
      ahead -= remaining;
      break;
    }
    remaining -= ahead;
    ahead = 0;
    const Quantity quantity = std::min(remaining, order->leaves_quantity);
    fill(*order, order->command.price, quantity, false, time, cause, events);
    remaining -= quantity;
  }
  return events;
}

std::vector<Event> QuoteReplay::cancel(const CancelOrder& command, EventId cause) {
  const auto found = orders_.find(command.order_id);
  if (found == orders_.end()) {
    Event event;
    event.event_seq = next_event_seq_++;
    event.cause_event_seq = cause;
    event.event_time_ns = command.event_time_ns;
    event.type = EventType::CancelRejected;
    event.order_id = command.order_id;
    event.reject_reason = RejectReason::UnknownOrder;
    return {event};
  }
  auto& order = found->second;
  auto event = base_event(EventType::CancelRejected, order.command, cause);
  event.event_time_ns = command.event_time_ns;
  if (command.event_time_ns < last_time_ns_) {
    event.reject_reason = RejectReason::InvalidTime;
  } else if (order.leaves_quantity == 0) {
    event.reject_reason = RejectReason::TerminalOrder;
  } else {
    event.type = EventType::Canceled;
    event.canceled_quantity = order.leaves_quantity;
    event.cumulative_quantity = order.filled_quantity;
    order.canceled_quantity += order.leaves_quantity;
    order.leaves_quantity = 0;
    order.status = OrderStatus::Canceled;
    queue_ahead_.erase(order.command.order_id);
    last_time_ns_ = command.event_time_ns;
  }
  return {event};
}

const Instrument* QuoteReplay::find_instrument(InstrumentId instrument_id) const {
  const auto found = instruments_.find(instrument_id);
  return found == instruments_.end() ? nullptr : &found->second;
}

const Order* QuoteReplay::find_order(OrderId order_id) const {
  const auto found = orders_.find(order_id);
  return found == orders_.end() ? nullptr : &found->second;
}

std::vector<Order> QuoteReplay::open_orders(InstrumentId instrument_id) const {
  std::vector<Order> result;
  for (const auto& [order_id, order] : orders_) {
    (void)order_id;
    if (order.command.instrument_id == instrument_id && order.leaves_quantity > 0) result.push_back(order);
  }
  return result;
}

std::vector<Order> QuoteReplay::all_orders() const {
  std::vector<Order> result;
  for (const auto& [order_id, order] : orders_) {
    (void)order_id;
    result.push_back(order);
  }
  return result;
}

BookTop QuoteReplay::top(InstrumentId instrument_id) const {
  const auto quote = quotes_.find(instrument_id);
  if (quote == quotes_.end() || quote->second.depth == 0) return {};
  return BookTop{quote->second.bid_prices[0], quote->second.ask_prices[0],
                 quote->second.bid_quantities[0], quote->second.ask_quantities[0]};
}

bool QuoteReplay::validate_invariants(std::string* error) const {
  for (const auto& [order_id, order] : orders_) {
    if (order_id == 0 || order.command.order_id != order_id || order.leaves_quantity < 0 ||
        order.filled_quantity < 0 || order.canceled_quantity < 0 ||
        order.command.quantity != order.filled_quantity + order.leaves_quantity + order.canceled_quantity) {
      if (error != nullptr) *error = "quote replay order identity mismatch";
      return false;
    }
    if ((order.leaves_quantity > 0) != queue_ahead_.contains(order_id)) {
      if (error != nullptr) *error = "quote replay queue index mismatch";
      return false;
    }
  }
  return queue_ahead_.size() <= orders_.size();
}

std::uint64_t QuoteReplay::final_hash() const {
  std::uint64_t hash = 1469598103934665603ULL;
  hash_value(hash, next_event_seq_);
  hash_value(hash, next_trade_id_);
  hash_value(hash, last_time_ns_);
  hash_value(hash, impact_ticks_);
  for (const auto& [instrument_id, quote] : quotes_) {
    hash_value(hash, instrument_id);
    hash_value(hash, quote.depth);
    hash_value(hash, quote.last_price);
    for (std::size_t index = 0; index < kMaxDepth; ++index) {
      hash_value(hash, quote.bid_prices[index]);
      hash_value(hash, quote.ask_prices[index]);
      hash_value(hash, quote.bid_quantities[index]);
      hash_value(hash, quote.ask_quantities[index]);
    }
  }
  for (const auto& [order_id, order] : orders_) {
    hash_value(hash, order_id);
    hash_value(hash, order.command.event_time_ns);
    hash_value(hash, order.command.instrument_id);
    hash_value(hash, order.command.owner_id);
    hash_value(hash, order.command.strategy_id);
    hash_value(hash, order.command.side);
    hash_value(hash, order.command.type);
    hash_value(hash, order.command.tif);
    hash_value(hash, order.command.price);
    hash_value(hash, order.command.quantity);
    hash_value(hash, order.filled_quantity);
    hash_value(hash, order.leaves_quantity);
    hash_value(hash, order.canceled_quantity);
    hash_value(hash, order.status);
    hash_value(hash, queue_ahead_.contains(order_id) ? queue_ahead_.at(order_id) : -1);
  }
  return hash;
}

QuoteReplaySnapshot QuoteReplay::capture_snapshot() const {
  return QuoteReplaySnapshot{1, next_event_seq_, next_trade_id_, last_time_ns_, instruments_, quotes_,
                             orders_, queue_ahead_};
}

bool QuoteReplay::restore_snapshot(const QuoteReplaySnapshot& snapshot) {
  if (snapshot.version != 1 || snapshot.next_event_seq == 0 || snapshot.next_trade_id == 0) return false;
  for (const auto& [order_id, order] : snapshot.orders) {
    if (!snapshot.instruments.contains(order.command.instrument_id) ||
        ((order.leaves_quantity > 0) != snapshot.queue_ahead.contains(order_id))) {
      return false;
    }
    (void)order_id;
  }
  next_event_seq_ = snapshot.next_event_seq;
  next_trade_id_ = snapshot.next_trade_id;
  last_time_ns_ = snapshot.last_time_ns;
  instruments_ = snapshot.instruments;
  quotes_ = snapshot.quotes;
  orders_ = snapshot.orders;
  queue_ahead_ = snapshot.queue_ahead;
  return validate_invariants();
}

}  // namespace sim

#include "sim/full_book.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <sstream>
#include <unordered_set>

namespace sim {
namespace {

__extension__ using Int128 = __int128;

template <typename T>
void hash_value(std::uint64_t& hash, const T& value) {
  static_assert(std::is_trivially_copyable_v<T>);
  hash = hash_bytes(hash, &value, sizeof(value));
}

bool add_overflow(Price left, Price right, Price& result) {
  const auto value = static_cast<Int128>(left) + static_cast<Int128>(right);
  if (value < std::numeric_limits<Price>::min() || value > std::numeric_limits<Price>::max()) {
    return true;
  }
  result = static_cast<Price>(value);
  return false;
}

}  // namespace

std::uint64_t hash_bytes(std::uint64_t hash, const void* data, std::size_t size) {
  const auto* bytes = static_cast<const std::byte*>(data);
  for (std::size_t index = 0; index < size; ++index) {
    hash ^= std::to_integer<unsigned>(bytes[index]);
    hash *= 1099511628211ULL;
  }
  return hash;
}

const char* to_string(RejectReason reason) {
  switch (reason) {
    case RejectReason::None: return "none";
    case RejectReason::UnknownInstrument: return "unknown_instrument";
    case RejectReason::DuplicateOrderId: return "duplicate_order_id";
    case RejectReason::InvalidQuantity: return "invalid_quantity";
    case RejectReason::InvalidLot: return "invalid_lot";
    case RejectReason::InvalidPrice: return "invalid_price";
    case RejectReason::InvalidTick: return "invalid_tick";
    case RejectReason::InvalidMarketPrice: return "invalid_market_price";
    case RejectReason::InvalidOrderType: return "invalid_order_type";
    case RejectReason::InvalidTimeInForce: return "invalid_time_in_force";
    case RejectReason::InvalidSide: return "invalid_side";
    case RejectReason::UnknownOrder: return "unknown_order";
    case RejectReason::TerminalOrder: return "terminal_order";
    case RejectReason::SelfTrade: return "self_trade";
    case RejectReason::NumericOverflow: return "numeric_overflow";
    case RejectReason::InexactNotional: return "inexact_notional";
    case RejectReason::InvalidInstrument: return "invalid_instrument";
    case RejectReason::InvalidTime: return "invalid_time";
  }
  return "unknown";
}

const char* to_string(EventType type) {
  switch (type) {
    case EventType::Accepted: return "accepted";
    case EventType::Rejected: return "rejected";
    case EventType::Trade: return "trade";
    case EventType::Canceled: return "canceled";
    case EventType::CancelRejected: return "cancel_rejected";
    case EventType::BookChanged: return "book_changed";
    case EventType::SelfTradePrevented: return "self_trade_prevented";
    case EventType::ReplayLifecycle: return "replay_lifecycle";
  }
  return "unknown";
}

bool FullBook::add_instrument(const Instrument& instrument) {
  if (instrument.id == 0 || instrument.tick_size <= 0 || instrument.lot_size <= 0 ||
      instrument.price_scale == 0 || instrument.amount_scale == 0 ||
      instrument.volume_multiple <= 0 || books_.contains(instrument.id)) {
    return false;
  }
  InstrumentBook book;
  book.config = instrument;
  books_.emplace(instrument.id, std::move(book));
  return true;
}

Event FullBook::make_event(EventType type, const NewOrder& command, EventId cause) const {
  Event event;
  event.cause_event_seq = cause;
  event.event_time_ns = command.event_time_ns;
  event.type = type;
  event.instrument_id = command.instrument_id;
  event.order_id = command.order_id;
  return event;
}

void FullBook::append_book_top(Event& event, const InstrumentBook& book) const {
  if (!book.bids.empty()) {
    event.best_bid = book.bids.begin()->first;
    event.best_bid_quantity = book.bids.begin()->second.total_quantity;
  }
  if (!book.asks.empty()) {
    event.best_ask = book.asks.begin()->first;
    event.best_ask_quantity = book.asks.begin()->second.total_quantity;
  }
}

Event FullBook::make_book_event(const InstrumentBook& book, TimeNs time, EventId cause) const {
  Event event;
  event.cause_event_seq = cause;
  event.event_time_ns = time;
  event.type = EventType::BookChanged;
  event.instrument_id = book.config.id;
  append_book_top(event, book);
  return event;
}

RejectReason FullBook::validate(const InstrumentBook& book, const NewOrder& command) const {
  if (order_instruments_.contains(command.order_id) || command.order_id == 0) {
    return RejectReason::DuplicateOrderId;
  }
  if (command.side != Side::Buy && command.side != Side::Sell) {
    return RejectReason::InvalidSide;
  }
  if (command.type != OrderType::Limit && command.type != OrderType::Market) {
    return RejectReason::InvalidOrderType;
  }
  if (command.tif != TimeInForce::GFD && command.tif != TimeInForce::IOC) {
    return RejectReason::InvalidTimeInForce;
  }
  if (command.quantity <= 0) {
    return RejectReason::InvalidQuantity;
  }
  if (command.quantity % book.config.lot_size != 0) {
    return RejectReason::InvalidLot;
  }
  if (command.max_slippage_ticks < 0) {
    return RejectReason::InvalidPrice;
  }
  if (command.type == OrderType::Market) {
    return command.price == 0 ? RejectReason::None : RejectReason::InvalidMarketPrice;
  }
  if (command.price <= 0) {
    return RejectReason::InvalidPrice;
  }
  if (command.price % book.config.tick_size != 0) {
    return RejectReason::InvalidTick;
  }
  return RejectReason::None;
}

std::vector<Event> FullBook::submit(const NewOrder& command, EventId cause) {
  std::vector<Event> events;
  events.reserve(8);
  const auto book_it = books_.find(command.instrument_id);
  if (book_it == books_.end()) {
    auto rejected = make_event(EventType::Rejected, command, cause);
    rejected.reject_reason = RejectReason::UnknownInstrument;
    rejected.event_seq = next_event_seq_++;
    events.push_back(rejected);
    return events;
  }
  auto& book = book_it->second;
  const auto reason = validate(book, command);
  if (reason != RejectReason::None) {
    auto rejected = make_event(EventType::Rejected, command, cause);
    rejected.reject_reason = reason;
    rejected.event_seq = next_event_seq_++;
    events.push_back(rejected);
    return events;
  }

  std::optional<Price> protected_price;
  if (command.type == OrderType::Market && command.max_slippage_ticks > 0) {
    const bool has_opposite = command.side == Side::Buy ? !book.asks.empty() : !book.bids.empty();
    if (has_opposite) {
      const Price best_opposite = command.side == Side::Buy ? book.asks.begin()->first
                                                            : book.bids.begin()->first;
      const auto distance = static_cast<Int128>(command.max_slippage_ticks - 1) *
                            static_cast<Int128>(book.config.tick_size);
      if (distance > std::numeric_limits<Price>::max()) {
        auto rejected = make_event(EventType::Rejected, command, cause);
        rejected.reject_reason = RejectReason::NumericOverflow;
        rejected.event_seq = next_event_seq_++;
        events.push_back(rejected);
        return events;
      }
      Price limit = 0;
      const Price offset = static_cast<Price>(distance);
      const bool overflow = command.side == Side::Buy
                                ? add_overflow(best_opposite, offset, limit)
                                : add_overflow(best_opposite, -offset, limit);
      if (overflow || limit <= 0) {
        auto rejected = make_event(EventType::Rejected, command, cause);
        rejected.reject_reason = RejectReason::NumericOverflow;
        rejected.event_seq = next_event_seq_++;
        events.push_back(rejected);
        return events;
      }
      protected_price = limit;
    }
  }

  Order order;
  order.command = command;
  order.leaves_quantity = command.quantity;
  order.status = OrderStatus::Accepted;
  book.orders.emplace(command.order_id, order);
  order_instruments_.emplace(command.order_id, command.instrument_id);
  Order& aggressor = book.orders.at(command.order_id);

  auto accepted = make_event(EventType::Accepted, command, cause);
  accepted.leaves_quantity = aggressor.leaves_quantity;
  events.push_back(accepted);
  bool book_changed = false;

  auto match = [&](auto& levels) {
    while (aggressor.leaves_quantity > 0) {
      if (levels.empty()) {
        break;
      }
      auto level_it = levels.begin();
      const Price execution_price = level_it->first;
      const bool price_allowed = command.type == OrderType::Limit
                                     ? (command.side == Side::Buy ? execution_price <= command.price
                                                                 : execution_price >= command.price)
                                     : (!protected_price.has_value() ||
                                        (command.side == Side::Buy
                                             ? execution_price <= *protected_price
                                             : execution_price >= *protected_price));
      if (!price_allowed) {
        break;
      }

      auto& level = level_it->second;
      const OrderId passive_id = level.fifo.front();
      Order& passive = book.orders.at(passive_id);
      if (passive.command.owner_id == aggressor.command.owner_id) {
        auto prevented = make_event(EventType::SelfTradePrevented, command, cause);
        prevented.reject_reason = RejectReason::SelfTrade;
        prevented.cumulative_quantity = aggressor.filled_quantity;
        prevented.leaves_quantity = aggressor.leaves_quantity;
        events.push_back(prevented);
        aggressor.canceled_quantity = aggressor.leaves_quantity;
        aggressor.leaves_quantity = 0;
        aggressor.status = OrderStatus::Canceled;
        auto canceled = make_event(EventType::Canceled, command, cause);
        canceled.reject_reason = RejectReason::SelfTrade;
        canceled.cumulative_quantity = aggressor.filled_quantity;
        canceled.canceled_quantity = aggressor.canceled_quantity;
        events.push_back(canceled);
        break;
      }

      const Quantity quantity = std::min(aggressor.leaves_quantity, passive.leaves_quantity);
      aggressor.filled_quantity += quantity;
      aggressor.leaves_quantity -= quantity;
      passive.filled_quantity += quantity;
      passive.leaves_quantity -= quantity;
      level.total_quantity -= quantity;
      book_changed = true;

      Trade trade;
      trade.trade_id = next_trade_id_++;
      trade.event_time_ns = command.event_time_ns;
      trade.instrument_id = command.instrument_id;
      trade.price = execution_price;
      trade.quantity = quantity;
      trade.aggressor_order_id = aggressor.command.order_id;
      trade.passive_order_id = passive.command.order_id;
      Order& buy = command.side == Side::Buy ? aggressor : passive;
      Order& sell = command.side == Side::Sell ? aggressor : passive;
      trade.buy_order_id = buy.command.order_id;
      trade.sell_order_id = sell.command.order_id;
      trade.buy_owner_id = buy.command.owner_id;
      trade.sell_owner_id = sell.command.owner_id;
      trade.buy_cumulative_quantity = buy.filled_quantity;
      trade.buy_leaves_quantity = buy.leaves_quantity;
      trade.sell_cumulative_quantity = sell.filled_quantity;
      trade.sell_leaves_quantity = sell.leaves_quantity;

      if (passive.leaves_quantity == 0) {
        passive.status = OrderStatus::Filled;
        book.active.erase(passive_id);
        level.fifo.pop_front();
        if (level.fifo.empty()) {
          levels.erase(level_it);
        }
      } else {
        passive.status = OrderStatus::PartiallyFilled;
      }

      auto trade_event = make_event(EventType::Trade, command, cause);
      trade_event.cumulative_quantity = aggressor.filled_quantity;
      trade_event.leaves_quantity = aggressor.leaves_quantity;
      trade_event.trade = trade;
      events.push_back(trade_event);
    }
  };
  if (command.side == Side::Buy) {
    match(book.asks);
  } else {
    match(book.bids);
  }

  if (aggressor.leaves_quantity == 0 && aggressor.status != OrderStatus::Canceled) {
    aggressor.status = OrderStatus::Filled;
  } else if (aggressor.leaves_quantity > 0) {
    if (command.type == OrderType::Limit && command.tif == TimeInForce::GFD) {
      aggressor.status = aggressor.filled_quantity == 0 ? OrderStatus::Accepted
                                                        : OrderStatus::PartiallyFilled;
      rest(book, aggressor);
      book_changed = true;
    } else {
      aggressor.canceled_quantity = aggressor.leaves_quantity;
      const Quantity canceled_quantity = aggressor.leaves_quantity;
      aggressor.leaves_quantity = 0;
      aggressor.status = OrderStatus::Canceled;
      auto canceled = make_event(EventType::Canceled, command, cause);
      canceled.cumulative_quantity = aggressor.filled_quantity;
      canceled.canceled_quantity = canceled_quantity;
      events.push_back(canceled);
    }
  }

  if (book_changed) {
    events.push_back(make_book_event(book, command.event_time_ns, cause));
  }
  for (auto& event : events) {
    event.event_seq = next_event_seq_++;
  }
  return events;
}

void FullBook::rest(InstrumentBook& book, Order& order) {
  auto add = [&](auto& levels) {
    auto [level_it, inserted] = levels.try_emplace(order.command.price);
    (void)inserted;
    level_it->second.total_quantity += order.leaves_quantity;
    level_it->second.fifo.push_back(order.command.order_id);
    const auto position = std::prev(level_it->second.fifo.end());
    book.active.emplace(order.command.order_id,
                        Location{order.command.side, order.command.price, position});
  };
  if (order.command.side == Side::Buy) {
    add(book.bids);
  } else {
    add(book.asks);
  }
}

void FullBook::erase_resting(InstrumentBook& book, Order& order) {
  const auto location = book.active.at(order.command.order_id);
  auto erase = [&](auto& levels) {
    auto level_it = levels.find(location.price);
    if (level_it == levels.end()) {
      return;
    }
    level_it->second.total_quantity -= order.leaves_quantity;
    level_it->second.fifo.erase(location.position);
    if (level_it->second.fifo.empty()) {
      levels.erase(level_it);
    }
  };
  if (location.side == Side::Buy) {
    erase(book.bids);
  } else {
    erase(book.asks);
  }
  book.active.erase(order.command.order_id);
}

std::vector<Event> FullBook::cancel(const CancelOrder& command, EventId cause) {
  std::vector<Event> events;
  events.reserve(2);
  const Order* existing = find_order(command.order_id);
  Event event;
  event.cause_event_seq = cause;
  event.event_time_ns = command.event_time_ns;
  event.order_id = command.order_id;
  if (existing != nullptr) {
    event.instrument_id = existing->command.instrument_id;
  }
  if (existing == nullptr) {
    event.type = EventType::CancelRejected;
    event.reject_reason = RejectReason::UnknownOrder;
    event.event_seq = next_event_seq_++;
    events.push_back(event);
    return events;
  }
  auto& book = books_.at(existing->command.instrument_id);
  if (!book.active.contains(command.order_id)) {
    event.type = EventType::CancelRejected;
    event.reject_reason = RejectReason::TerminalOrder;
    event.cumulative_quantity = existing->filled_quantity;
    event.event_seq = next_event_seq_++;
    events.push_back(event);
    return events;
  }

  Order& order = book.orders.at(command.order_id);
  const Quantity canceled_quantity = order.leaves_quantity;
  erase_resting(book, order);
  order.canceled_quantity += canceled_quantity;
  order.leaves_quantity = 0;
  order.status = OrderStatus::Canceled;
  event.type = EventType::Canceled;
  event.cumulative_quantity = order.filled_quantity;
  event.canceled_quantity = canceled_quantity;
  events.push_back(event);
  events.push_back(make_book_event(book, command.event_time_ns, cause));
  for (auto& output : events) {
    output.event_seq = next_event_seq_++;
  }
  return events;
}

const Instrument* FullBook::find_instrument(InstrumentId instrument_id) const {
  const auto it = books_.find(instrument_id);
  return it == books_.end() ? nullptr : &it->second.config;
}

const Order* FullBook::find_order(OrderId order_id) const {
  const auto instrument = order_instruments_.find(order_id);
  if (instrument == order_instruments_.end()) {
    return nullptr;
  }
  const auto book = books_.find(instrument->second);
  if (book == books_.end()) {
    return nullptr;
  }
  const auto order = book->second.orders.find(order_id);
  return order == book->second.orders.end() ? nullptr : &order->second;
}

BookTop FullBook::top(InstrumentId instrument_id) const {
  const auto it = books_.find(instrument_id);
  if (it == books_.end()) {
    return {};
  }
  Event event;
  append_book_top(event, it->second);
  return BookTop{event.best_bid, event.best_ask, event.best_bid_quantity,
                 event.best_ask_quantity};
}

std::vector<Order> FullBook::open_orders(InstrumentId instrument_id) const {
  std::vector<Order> result;
  const auto it = books_.find(instrument_id);
  if (it == books_.end()) {
    return result;
  }
  result.reserve(it->second.active.size());
  for (const auto& [order_id, location] : it->second.active) {
    (void)location;
    result.push_back(it->second.orders.at(order_id));
  }
  std::sort(result.begin(), result.end(), [](const Order& left, const Order& right) {
    return left.command.order_id < right.command.order_id;
  });
  return result;
}

std::vector<Order> FullBook::all_orders() const {
  std::vector<Order> result;
  for (const auto& [instrument_id, book] : books_) {
    (void)instrument_id;
    for (const auto& [order_id, order] : book.orders) {
      (void)order_id;
      result.push_back(order);
    }
  }
  std::sort(result.begin(), result.end(), [](const Order& left, const Order& right) {
    if (left.command.instrument_id != right.command.instrument_id) {
      return left.command.instrument_id < right.command.instrument_id;
    }
    return left.command.order_id < right.command.order_id;
  });
  return result;
}

std::size_t FullBook::active_order_count() const {
  std::size_t count = 0;
  for (const auto& [instrument_id, book] : books_) {
    (void)instrument_id;
    count += book.active.size();
  }
  return count;
}

bool FullBook::validate_invariants(std::string* error) const {
  auto fail = [error](const std::string& message) {
    if (error != nullptr) {
      *error = message;
    }
    return false;
  };
  std::size_t total_orders = 0;
  for (const auto& [instrument_id, book] : books_) {
    if (book.active.size() > book.orders.size()) {
      return fail("active index exceeds order index");
    }
    for (const auto& [order_id, order] : book.orders) {
      ++total_orders;
      if (order_id == 0 || order.command.order_id != order_id ||
          order_instruments_.at(order_id) != instrument_id) {
        return fail("order identity mismatch");
      }
      if (order.filled_quantity < 0 || order.leaves_quantity < 0 ||
          order.canceled_quantity < 0 ||
          static_cast<Int128>(order.command.quantity) !=
              static_cast<Int128>(order.filled_quantity) + order.leaves_quantity +
                  order.canceled_quantity) {
        return fail("order quantity identity mismatch");
      }
      if (book.active.contains(order_id) != (order.leaves_quantity > 0)) {
        return fail("active index and leaves quantity disagree");
      }
    }
    auto check_levels = [&](const auto& levels, Side side) -> bool {
      for (const auto& [price, level] : levels) {
        Quantity sum = 0;
        if (level.fifo.empty() || level.total_quantity <= 0 || price <= 0) {
          return fail("empty or invalid price level");
        }
        for (const OrderId order_id : level.fifo) {
          const auto order_it = book.orders.find(order_id);
          const auto location = book.active.find(order_id);
          if (order_it == book.orders.end() || location == book.active.end() ||
              location->second.price != price || location->second.side != side) {
            return fail("price level and order location disagree");
          }
          sum += order_it->second.leaves_quantity;
        }
        if (sum != level.total_quantity) {
          return fail("price level total mismatch");
        }
      }
      return true;
    };
    if (!check_levels(book.bids, Side::Buy) || !check_levels(book.asks, Side::Sell)) {
      return false;
    }
    if (!book.bids.empty() && !book.asks.empty() &&
        book.bids.begin()->first >= book.asks.begin()->first) {
      return fail("resting book remains crossed");
    }
  }
  if (total_orders != order_instruments_.size()) {
    return fail("global order index size mismatch");
  }
  return true;
}

std::uint64_t FullBook::final_hash() const {
  std::uint64_t hash = 1469598103934665603ULL;
  for (const auto& [instrument_id, book] : books_) {
    hash_value(hash, instrument_id);
    hash_value(hash, book.config.tick_size);
    hash_value(hash, book.config.lot_size);
    std::vector<OrderId> ids;
    ids.reserve(book.orders.size());
    for (const auto& [order_id, order] : book.orders) {
      (void)order;
      ids.push_back(order_id);
    }
    std::sort(ids.begin(), ids.end());
    for (const OrderId id : ids) {
      const auto& order = book.orders.at(id);
      hash_value(hash, id);
      hash_value(hash, order.command.event_time_ns);
      hash_value(hash, order.command.instrument_id);
      hash_value(hash, order.command.owner_id);
      hash_value(hash, order.command.strategy_id);
      hash_value(hash, order.command.side);
      hash_value(hash, order.command.type);
      hash_value(hash, order.command.tif);
      hash_value(hash, order.command.price);
      hash_value(hash, order.command.quantity);
      hash_value(hash, order.command.max_slippage_ticks);
      hash_value(hash, order.filled_quantity);
      hash_value(hash, order.leaves_quantity);
      hash_value(hash, order.canceled_quantity);
      hash_value(hash, order.status);
    }
    auto hash_levels = [&](const auto& levels) {
      for (const auto& [price, level] : levels) {
        hash_value(hash, price);
        hash_value(hash, level.total_quantity);
        for (const OrderId id : level.fifo) {
          hash_value(hash, id);
        }
      }
    };
    hash_levels(book.bids);
    hash_levels(book.asks);
  }
  hash_value(hash, next_event_seq_);
  hash_value(hash, next_trade_id_);
  return hash;
}

FullBookSnapshot FullBook::capture_snapshot() const {
  FullBookSnapshot snapshot;
  snapshot.next_event_seq = next_event_seq_;
  snapshot.next_trade_id = next_trade_id_;
  for (const auto& [instrument_id, book] : books_) {
    snapshot.instruments.push_back(book.config);
    std::vector<OrderId> ids;
    ids.reserve(book.orders.size());
    for (const auto& [order_id, order] : book.orders) {
      (void)order;
      ids.push_back(order_id);
    }
    std::sort(ids.begin(), ids.end());
    for (const OrderId id : ids) {
      snapshot.orders.push_back(book.orders.at(id));
    }
    auto append_fifo = [&](const auto& levels) {
      for (const auto& [price, level] : levels) {
        (void)price;
        snapshot.fifo_order_ids.insert(snapshot.fifo_order_ids.end(), level.fifo.begin(),
                                       level.fifo.end());
      }
    };
    append_fifo(book.bids);
    append_fifo(book.asks);
    (void)instrument_id;
  }
  return snapshot;
}

bool FullBook::restore_snapshot(const FullBookSnapshot& snapshot, FullBook& restored,
                                std::string* error) {
  auto fail = [error](const std::string& message) {
    if (error != nullptr) {
      *error = message;
    }
    return false;
  };
  if (snapshot.version != 1 || snapshot.next_event_seq == 0 || snapshot.next_trade_id == 0) {
    return fail("unsupported or invalid snapshot header");
  }
  FullBook candidate;
  for (const auto& instrument : snapshot.instruments) {
    if (!candidate.add_instrument(instrument)) {
      return fail("invalid snapshot instrument");
    }
  }
  for (const auto& order : snapshot.orders) {
    const auto book = candidate.books_.find(order.command.instrument_id);
    if (book == candidate.books_.end() || order.command.order_id == 0 ||
        candidate.order_instruments_.contains(order.command.order_id) ||
        order.filled_quantity < 0 || order.leaves_quantity < 0 || order.canceled_quantity < 0 ||
        static_cast<Int128>(order.command.quantity) !=
            static_cast<Int128>(order.filled_quantity) + order.leaves_quantity +
                order.canceled_quantity ||
        ((order.leaves_quantity > 0) == terminal(order.status)) ||
        (!terminal(order.status) && order.leaves_quantity == 0)) {
      return fail("invalid snapshot order");
    }
    book->second.orders.emplace(order.command.order_id, order);
    candidate.order_instruments_.emplace(order.command.order_id, order.command.instrument_id);
  }
  std::unordered_set<OrderId> restored_active;
  for (const OrderId id : snapshot.fifo_order_ids) {
    const auto instrument = candidate.order_instruments_.find(id);
    if (instrument == candidate.order_instruments_.end() || !restored_active.insert(id).second) {
      return fail("invalid snapshot FIFO reference");
    }
    auto& book = candidate.books_.at(instrument->second);
    auto& order = book.orders.at(id);
    if (order.leaves_quantity <= 0) {
      return fail("terminal order in snapshot FIFO");
    }
    candidate.rest(book, order);
  }
  if (candidate.active_order_count() != restored_active.size() || !candidate.validate_invariants(error)) {
    return false;
  }
  candidate.next_event_seq_ = snapshot.next_event_seq;
  candidate.next_trade_id_ = snapshot.next_trade_id;
  restored = std::move(candidate);
  return true;
}

}  // namespace sim

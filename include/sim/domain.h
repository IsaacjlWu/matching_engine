#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace sim {

using Price = std::int64_t;
using Quantity = std::int64_t;
using Money = std::int64_t;
using TimeNs = std::int64_t;
using OrderId = std::uint64_t;
using EventId = std::uint64_t;
using TradeId = std::uint64_t;
using InstrumentId = std::uint32_t;

inline constexpr std::size_t kMaxDepth = 10;

enum class Side : std::uint8_t { Buy = 1, Sell = 2 };
enum class OrderType : std::uint8_t { Limit = 1, Market = 2 };
enum class TimeInForce : std::uint8_t { GFD = 1, IOC = 2 };
enum class OrderStatus : std::uint8_t {
  Accepted = 1,
  PartiallyFilled = 2,
  Filled = 3,
  Canceled = 4,
  Rejected = 5,
};

enum class RejectReason : std::uint8_t {
  None = 0,
  UnknownInstrument = 1,
  DuplicateOrderId = 2,
  InvalidQuantity = 3,
  InvalidLot = 4,
  InvalidPrice = 5,
  InvalidTick = 6,
  InvalidMarketPrice = 7,
  InvalidOrderType = 8,
  InvalidTimeInForce = 9,
  InvalidSide = 10,
  UnknownOrder = 11,
  TerminalOrder = 12,
  SelfTrade = 13,
  NumericOverflow = 14,
  InexactNotional = 15,
  InvalidInstrument = 16,
  InvalidTime = 17,
};

enum class EventType : std::uint8_t {
  Accepted = 1,
  Rejected = 2,
  Trade = 3,
  Canceled = 4,
  CancelRejected = 5,
  BookChanged = 6,
  SelfTradePrevented = 7,
  ReplayLifecycle = 8,
};

struct Instrument {
  InstrumentId id{0};
  Price tick_size{1};
  Quantity lot_size{1};
  std::uint32_t price_scale{10000};
  std::uint32_t amount_scale{100};
  Quantity volume_multiple{1};
  bool operator==(const Instrument&) const = default;
};

struct NewOrder {
  TimeNs event_time_ns{0};
  OrderId order_id{0};
  InstrumentId instrument_id{0};
  std::uint64_t owner_id{0};
  std::uint64_t strategy_id{0};
  Side side{Side::Buy};
  OrderType type{OrderType::Limit};
  TimeInForce tif{TimeInForce::GFD};
  Price price{0};
  Quantity quantity{0};
  std::int64_t max_slippage_ticks{0};
  bool operator==(const NewOrder&) const = default;
};

struct CancelOrder {
  TimeNs event_time_ns{0};
  OrderId order_id{0};
  bool operator==(const CancelOrder&) const = default;
};

struct Quote {
  std::array<Price, kMaxDepth> bid_prices{};
  std::array<Price, kMaxDepth> ask_prices{};
  std::array<Quantity, kMaxDepth> bid_quantities{};
  std::array<Quantity, kMaxDepth> ask_quantities{};
  Price last_price{0};
  std::uint8_t depth{0};
  bool operator==(const Quote&) const = default;
};

struct HistoricalTrade {
  Price price{0};
  Quantity quantity{0};
  bool operator==(const HistoricalTrade&) const = default;
};

struct MarketData {
  InstrumentId instrument_id{0};
  Quote quote{};
  HistoricalTrade trade{};
  enum class Kind : std::uint8_t { Quote = 1, Trade = 2 } kind{Kind::Quote};
  bool operator==(const MarketData&) const = default;
};

struct Order {
  NewOrder command{};
  Quantity filled_quantity{0};
  Quantity leaves_quantity{0};
  Quantity canceled_quantity{0};
  OrderStatus status{OrderStatus::Accepted};
  bool operator==(const Order&) const = default;
};

struct Trade {
  TradeId trade_id{0};
  TimeNs event_time_ns{0};
  InstrumentId instrument_id{0};
  Price price{0};
  Quantity quantity{0};
  OrderId buy_order_id{0};
  OrderId sell_order_id{0};
  OrderId aggressor_order_id{0};
  OrderId passive_order_id{0};
  std::uint64_t buy_owner_id{0};
  std::uint64_t sell_owner_id{0};
  Quantity buy_cumulative_quantity{0};
  Quantity buy_leaves_quantity{0};
  Quantity sell_cumulative_quantity{0};
  Quantity sell_leaves_quantity{0};
  bool operator==(const Trade&) const = default;
};

struct Event {
  EventId event_seq{0};
  EventId cause_event_seq{0};
  TimeNs event_time_ns{0};
  EventType type{EventType::Accepted};
  InstrumentId instrument_id{0};
  OrderId order_id{0};
  RejectReason reject_reason{RejectReason::None};
  Quantity cumulative_quantity{0};
  Quantity leaves_quantity{0};
  Quantity canceled_quantity{0};
  Trade trade{};
  Price best_bid{0};
  Price best_ask{0};
  Quantity best_bid_quantity{0};
  Quantity best_ask_quantity{0};
  bool operator==(const Event&) const = default;
};

struct BookTop {
  Price best_bid{0};
  Price best_ask{0};
  Quantity best_bid_quantity{0};
  Quantity best_ask_quantity{0};
  bool operator==(const BookTop&) const = default;
};

constexpr Side opposite(Side side) {
  return side == Side::Buy ? Side::Sell : Side::Buy;
}

constexpr bool terminal(OrderStatus status) {
  return status == OrderStatus::Filled || status == OrderStatus::Canceled ||
         status == OrderStatus::Rejected;
}

}  // namespace sim

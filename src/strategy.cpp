#include "sim/strategy.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <tuple>
#include <utility>

namespace sim {
namespace {

__extension__ using Int128 = __int128;

struct EventKey {
  TimeNs time;
  std::uint16_t source_id;
  std::int64_t source_sequence;
  std::uint64_t record_index;
  auto tuple() const { return std::tie(time, source_id, source_sequence, record_index); }
  bool operator<(const EventKey& other) const { return tuple() < other.tuple(); }
  bool operator==(const EventKey& other) const { return tuple() == other.tuple(); }
};

EventKey key(const InputEvent& event) {
  return EventKey{event.event_time_ns, event.source_id, event.source_sequence, event.record_index};
}

RejectReason rejection(LedgerStatus status) {
  if (status == LedgerStatus::InexactNotional) return RejectReason::InexactNotional;
  return RejectReason::NumericOverflow;
}

}  // namespace

struct DeterministicScheduler::InternalQueue {
  std::map<EventKey, InputEvent> events;
};

const Order* StrategyView::find_order(OrderId order_id) const {
  if (full_book != nullptr) return full_book->find_order(order_id);
  return quote_replay == nullptr ? nullptr : quote_replay->find_order(order_id);
}

const MarketData* StrategyView::market(InstrumentId instrument_id) const {
  if (markets == nullptr) return nullptr;
  const auto found = markets->find(instrument_id);
  return found == markets->end() ? nullptr : &found->second;
}

const Instrument* StrategyView::instrument(InstrumentId instrument_id) const {
  if (full_book != nullptr) return full_book->find_instrument(instrument_id);
  return quote_replay == nullptr ? nullptr : quote_replay->find_instrument(instrument_id);
}

const Position* StrategyView::position(InstrumentId instrument_id) const {
  return ledger == nullptr ? nullptr : ledger->position(instrument_id);
}

BookTop StrategyView::top(InstrumentId instrument_id) const {
  if (full_book != nullptr) return full_book->top(instrument_id);
  return quote_replay == nullptr ? BookTop{} : quote_replay->top(instrument_id);
}

bool StrategyContext::submit(NewOrder command) {
  return scheduler != nullptr && scheduler->schedule(command);
}

bool StrategyContext::cancel(OrderId order_id) {
  return scheduler != nullptr && scheduler->schedule_cancel(order_id);
}

DeterministicScheduler::DeterministicScheduler(FullBook& book, AccountLedger* ledger,
                                               std::uint64_t account_owner, TimeNs latency)
    : full_book_(&book), ledger_(ledger), account_owner_(account_owner),
      strategy_latency_ns_(latency), internal_(std::make_unique<InternalQueue>()) {
  view_.full_book = &book;
  view_.ledger = ledger;
  view_.markets = &markets_;
}

DeterministicScheduler::DeterministicScheduler(QuoteReplay& replay, AccountLedger* ledger,
                                               std::uint64_t account_owner, TimeNs latency)
    : quote_replay_(&replay), ledger_(ledger), account_owner_(account_owner),
      strategy_latency_ns_(latency), internal_(std::make_unique<InternalQueue>()) {
  view_.quote_replay = &replay;
  view_.ledger = ledger;
  view_.markets = &markets_;
}

DeterministicScheduler::~DeterministicScheduler() = default;

EventId DeterministicScheduler::reserve_event_seq() {
  return full_book_ != nullptr ? full_book_->reserve_event_seq() : quote_replay_->reserve_event_seq();
}

const Order* DeterministicScheduler::find_order(OrderId order_id) const {
  return view_.find_order(order_id);
}

BookTop DeterministicScheduler::top(InstrumentId instrument_id) const {
  return view_.top(instrument_id);
}

bool DeterministicScheduler::schedule(NewOrder command) {
  const TimeNs delay = std::max<TimeNs>(1, strategy_latency_ns_);
  if (current_time_ns_ > std::numeric_limits<TimeNs>::max() - delay) {
    failure_ = "strategy command time overflow";
    return false;
  }
  command.event_time_ns = current_time_ns_ + delay;
  InputEvent input;
  input.event_time_ns = command.event_time_ns;
  input.source_id = std::numeric_limits<std::uint16_t>::max();
  input.source_sequence = static_cast<std::int64_t>(++internal_sequence_);
  input.record_index = internal_sequence_;
  input.payload = command;
  internal_->events.emplace(key(input), input);
  return true;
}

bool DeterministicScheduler::schedule_cancel(OrderId order_id) {
  const TimeNs delay = std::max<TimeNs>(1, strategy_latency_ns_);
  if (current_time_ns_ > std::numeric_limits<TimeNs>::max() - delay) {
    failure_ = "strategy cancel time overflow";
    return false;
  }
  InputEvent input;
  input.event_time_ns = current_time_ns_ + delay;
  input.source_id = std::numeric_limits<std::uint16_t>::max();
  input.source_sequence = static_cast<std::int64_t>(++internal_sequence_);
  input.record_index = internal_sequence_;
  input.payload = CancelOrder{input.event_time_ns, order_id};
  internal_->events.emplace(key(input), input);
  return true;
}

void DeterministicScheduler::deliver(const std::vector<Event>& events, Strategy& strategy,
                                     StrategyContext& context) {
  for (const auto& event : events) {
    trace_.append(event);
    if (ledger_ != nullptr && event.type == EventType::Trade && failure_.empty()) {
      const auto& trade = event.trade;
      const Instrument* instrument = full_book_ != nullptr
                                         ? full_book_->find_instrument(trade.instrument_id)
                                         : quote_replay_->find_instrument(trade.instrument_id);
      if (instrument == nullptr) {
        failure_ = "trade has unknown instrument";
        return;
      }
      LedgerResult result;
      if (account_owner_ != 0 && trade.buy_owner_id == account_owner_) {
        result = ledger_->apply(trade, trade.buy_order_id, Side::Buy, *instrument,
                                fees_[trade.instrument_id]);
      } else if (account_owner_ != 0 && trade.sell_owner_id == account_owner_) {
        result = ledger_->apply(trade, trade.sell_order_id, Side::Sell, *instrument,
                                fees_[trade.instrument_id]);
      } else {
        continue;
      }
      if (!result.ok()) {
        failure_ = std::string("ledger rejected trade: ") + to_string(result.status);
        return;
      }
    }
    strategy.on_event(event, view_, context);
  }
}

ScheduleResult DeterministicScheduler::process(const InputEvent& input, Strategy& strategy,
                                               StrategyContext& context) {
  ScheduleResult result;
  current_time_ns_ = input.event_time_ns;
  context.current_time_ns_ = current_time_ns_;
  const EventId cause = reserve_event_seq();
  Event lifecycle;
  lifecycle.event_seq = cause;
  lifecycle.event_time_ns = input.event_time_ns;
  lifecycle.type = EventType::ReplayLifecycle;
  if (const auto* market = std::get_if<MarketData>(&input.payload)) {
    lifecycle.instrument_id = market->instrument_id;
  } else if (const auto* command = std::get_if<NewOrder>(&input.payload)) {
    lifecycle.instrument_id = command->instrument_id;
    lifecycle.order_id = command->order_id;
  } else {
    lifecycle.order_id = std::get<CancelOrder>(input.payload).order_id;
  }
  trace_.append(lifecycle);
  result.inputs = 1;

  if (const auto* market = std::get_if<MarketData>(&input.payload)) {
    markets_[market->instrument_id] = *market;
    if (ledger_ != nullptr && market->kind == MarketData::Kind::Quote) {
      const Instrument* instrument = full_book_ != nullptr
                                         ? full_book_->find_instrument(market->instrument_id)
                                         : quote_replay_->find_instrument(market->instrument_id);
      if (instrument != nullptr) {
        ledger_->mark(*instrument, market->quote.bid_prices[0], market->quote.ask_prices[0]);
      }
    }
    if (quote_replay_ != nullptr) {
      deliver(quote_replay_->on_market(*market, input.event_time_ns, cause), strategy, context);
    }
    strategy.on_market(*market, view_, context);
  } else if (const auto* original = std::get_if<NewOrder>(&input.payload)) {
    NewOrder command = *original;
    command.event_time_ns = input.event_time_ns;
    const Instrument* instrument = full_book_ != nullptr
                                       ? full_book_->find_instrument(command.instrument_id)
                                       : quote_replay_->find_instrument(command.instrument_id);
    LedgerStatus status = LedgerStatus::Ok;
    if (ledger_ != nullptr && instrument != nullptr && command.owner_id == account_owner_ &&
        command.quantity > 0) {
      Price worst = command.price;
      if (command.type == OrderType::Market) {
        const auto current_top = top(command.instrument_id);
        worst = command.side == Side::Buy ? current_top.best_ask : current_top.best_bid;
        if (worst <= 0) {
          status = LedgerStatus::Ok;  // No liquidity means no fill; the execution model cancels it.
        } else if (command.max_slippage_ticks > 0 && instrument->tick_size > 0) {
          const Int128 adjusted = static_cast<Int128>(worst) +
              (command.side == Side::Buy ? 1 : -1) *
                  (command.max_slippage_ticks - 1) * instrument->tick_size;
          if (adjusted <= 0 || adjusted > std::numeric_limits<Price>::max()) {
            status = LedgerStatus::NumericOverflow;
          } else {
            worst = static_cast<Price>(adjusted);
          }
        }
      }
      if (status == LedgerStatus::Ok && worst > 0) {
        status = ledger_->precheck(worst, command.quantity, *instrument, fees_[command.instrument_id]);
      }
    }
    if (status != LedgerStatus::Ok) {
      Event rejected;
      rejected.event_seq = reserve_event_seq();
      rejected.cause_event_seq = cause;
      rejected.event_time_ns = input.event_time_ns;
      rejected.type = EventType::Rejected;
      rejected.instrument_id = command.instrument_id;
      rejected.order_id = command.order_id;
      rejected.reject_reason = rejection(status);
      deliver({rejected}, strategy, context);
    } else if (full_book_ != nullptr) {
      deliver(full_book_->submit(command, cause), strategy, context);
    } else {
      deliver(quote_replay_->submit(command, cause), strategy, context);
    }
  } else {
    const auto cancel = std::get<CancelOrder>(input.payload);
    if (full_book_ != nullptr) deliver(full_book_->cancel(cancel, cause), strategy, context);
    else deliver(quote_replay_->cancel(cancel, cause), strategy, context);
  }
  result.outputs = trace_.events().size();
  result.ok = failure_.empty();
  result.error = failure_;
  return result;
}

ScheduleResult DeterministicScheduler::run(std::vector<IEventSource*> sources, Strategy& strategy) {
  struct Cursor {
    IEventSource* source;
    InputEvent input;
    EventKey key;
    bool has_input{false};
    bool finished{false};
    std::uint64_t ordinal{0};
  };
  ScheduleResult total;
  std::vector<Cursor> cursors;
  cursors.reserve(sources.size());
  StrategyContext context;
  context.scheduler = this;
  context.current_time_ns_ = current_time_ns_;
  view_.markets = &markets_;
  strategy.on_start(view_, context);

  auto advance = [&](Cursor& cursor) -> bool {
    auto next = cursor.source->next();
    if (next.status == SourceStatus::End) {
      cursor.has_input = false;
      cursor.finished = true;
      return true;
    }
    if (next.status != SourceStatus::Ok) {
      total.ok = false;
      total.error = std::string(to_string(next.status)) + ": " + next.error;
      return false;
    }
    if (next.event.source_id == std::numeric_limits<std::uint16_t>::max()) {
      total.ok = false;
      total.error = "external source uses reserved internal source id";
      return false;
    }
    const auto next_key = key(next.event);
    if (cursor.has_input && next_key < cursor.key) {
      total.ok = false;
      total.error = "source event key moved backwards";
      return false;
    }
    if (cursor.has_input && next_key == cursor.key) {
      total.ok = false;
      total.error = "duplicate event key within source";
      return false;
    }
    cursor.input = next.event;
    cursor.key = next_key;
    cursor.has_input = true;
    return true;
  };

  for (std::size_t index = 0; index < sources.size() && total.ok; ++index) {
    if (sources[index] == nullptr) {
      total.ok = false;
      total.error = "null event source";
      break;
    }
    Cursor cursor;
    cursor.source = sources[index];
    cursor.ordinal = index;
    if (advance(cursor)) cursors.push_back(std::move(cursor));
  }

  while (total.ok && failure_.empty()) {
    std::size_t selected = cursors.size();
    bool use_internal = false;
    std::optional<EventKey> selected_key;
    for (std::size_t index = 0; index < cursors.size(); ++index) {
      if (!cursors[index].has_input) continue;
      if (!selected_key.has_value() || cursors[index].key < *selected_key) {
        selected = index;
        selected_key = cursors[index].key;
      } else if (cursors[index].key == *selected_key) {
        total.ok = false;
        total.error = "duplicate event key across sources";
        break;
      }
    }
    if (!total.ok) break;
    if (!internal_->events.empty() &&
        (!selected_key.has_value() || internal_->events.begin()->first < *selected_key)) {
      selected_key = internal_->events.begin()->first;
      use_internal = true;
    } else if (!internal_->events.empty() && selected_key.has_value() &&
               internal_->events.begin()->first == *selected_key) {
      total.ok = false;
      total.error = "internal and external event key collision";
      break;
    }
    if (!selected_key.has_value()) break;
    InputEvent input;
    if (use_internal) {
      auto node = internal_->events.extract(internal_->events.begin());
      input = node.mapped();
    } else {
      input = cursors[selected].input;
    }
    const auto result = process(input, strategy, context);
    total.inputs += result.inputs;
    if (!result.ok) {
      total.ok = false;
      total.error = result.error;
      break;
    }
    if (!use_internal && !advance(cursors[selected])) break;
  }
  total.outputs = trace_.events().size();
  if (total.ok && failure_.empty()) {
    context.current_time_ns_ = current_time_ns_;
    strategy.on_finish(view_, context);
    total.outputs = trace_.events().size();
  }
  if (!failure_.empty()) {
    total.ok = false;
    total.error = failure_;
  }
  return total;
}

MakerStrategy::MakerStrategy(MakerConfig config) : config_(config) {
  next_order_id_ = (config.strategy_id << 32) | 1;
}

void MakerStrategy::on_market(const MarketData& market, StrategyView& view, StrategyContext& context) {
  if (market.kind != MarketData::Kind::Quote || market.instrument_id != config_.instrument_id ||
      market.quote.depth == 0 || market.quote.bid_prices[0] <= 0 || market.quote.ask_prices[0] <= 0) {
    return;
  }
  const auto* instrument = view.instrument(config_.instrument_id);
  if (instrument == nullptr || config_.tick_distance <= 0) return;
  const Price bid = market.quote.bid_prices[0] - (config_.tick_distance - 1) * instrument->tick_size;
  const Price ask = market.quote.ask_prices[0] + (config_.tick_distance - 1) * instrument->tick_size;
  auto maintain = [&](OrderId& current, Side side, Price price, Quantity inventory_limit) {
    if (current != 0) {
      const auto* order = view.find_order(current);
      if (order != nullptr && order->leaves_quantity > 0) {
        if (order->command.price != price) context.cancel(current);
        return;
      }
      current = 0;
    }
    if ((side == Side::Buy && inventory_ >= inventory_limit) ||
        (side == Side::Sell && inventory_ <= -inventory_limit)) {
      return;
    }
    NewOrder command;
    command.order_id = next_order_id_++;
    command.instrument_id = config_.instrument_id;
    command.owner_id = config_.owner_id;
    command.strategy_id = config_.strategy_id;
    command.side = side;
    command.price = price;
    command.quantity = config_.quantity;
    if (context.submit(command)) current = command.order_id;
  };
  maintain(buy_order_, Side::Buy, bid, config_.max_inventory);
  maintain(sell_order_, Side::Sell, ask, config_.max_inventory);
}

void MakerStrategy::on_event(const Event& event, StrategyView&, StrategyContext&) {
  update_inventory(event);
  if (event.type == EventType::Canceled || event.type == EventType::Rejected ||
      (event.type == EventType::Trade && event.trade.aggressor_order_id == 0)) {
    if (event.order_id == buy_order_ && event.leaves_quantity == 0) buy_order_ = 0;
    if (event.order_id == sell_order_ && event.leaves_quantity == 0) sell_order_ = 0;
  }
  if (event.type == EventType::Trade) {
    if (event.trade.buy_order_id == buy_order_ && event.trade.buy_leaves_quantity == 0) buy_order_ = 0;
    if (event.trade.sell_order_id == sell_order_ && event.trade.sell_leaves_quantity == 0) sell_order_ = 0;
  }
}

void MakerStrategy::update_inventory(const Event& event) {
  if (event.type != EventType::Trade) return;
  if (event.trade.buy_owner_id == config_.owner_id) inventory_ += event.trade.quantity;
  if (event.trade.sell_owner_id == config_.owner_id) inventory_ -= event.trade.quantity;
}

void TakerStrategy::on_market(const MarketData& market, StrategyView&, StrategyContext& context) {
  if (active_order_ != 0 || market.kind != MarketData::Kind::Quote ||
      market.instrument_id != config.instrument_id || market.quote.depth == 0 ||
      market.quote.bid_prices[0] <= 0 || market.quote.ask_prices[0] <= 0) {
    return;
  }
  Side side;
  Price price;
  if (market.quote.last_price <= market.quote.bid_prices[0] && inventory_ < config.max_inventory) {
    side = Side::Buy;
    price = market.quote.ask_prices[0];
  } else if (market.quote.last_price >= market.quote.ask_prices[0] && inventory_ > -config.max_inventory) {
    side = Side::Sell;
    price = market.quote.bid_prices[0];
  } else {
    return;
  }
  NewOrder command;
  command.order_id = (config.strategy_id << 32) | next_order_id_++;
  command.instrument_id = config.instrument_id;
  command.owner_id = config.owner_id;
  command.strategy_id = config.strategy_id;
  command.side = side;
  command.tif = TimeInForce::IOC;
  command.price = price;
  command.quantity = config.quantity;
  if (context.submit(command)) active_order_ = command.order_id;
}

void TakerStrategy::on_event(const Event& event, StrategyView&, StrategyContext&) {
  if (event.type == EventType::Trade) {
    if (event.trade.buy_owner_id == config.owner_id) inventory_ += event.trade.quantity;
    if (event.trade.sell_owner_id == config.owner_id) inventory_ -= event.trade.quantity;
  }
  if (event.order_id != active_order_) return;
  if (event.type == EventType::Canceled || event.type == EventType::Rejected ||
      (event.type == EventType::Trade && event.leaves_quantity == 0)) {
    active_order_ = 0;
  }
}

}  // namespace sim

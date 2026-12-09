#include "check.h"
#include "sim/full_book.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstdint>
#include <deque>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

namespace {

struct Rng {
  std::uint64_t state;
  std::uint64_t next() {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
  }
  std::uint64_t below(std::uint64_t bound) { return next() % bound; }
};

class Reference {
 public:
  Reference() {
    for (sim::InstrumentId id = 1; id <= 4; ++id) {
      books_[id];
    }
  }

  std::vector<sim::Event> submit(const sim::NewOrder& command) {
    std::vector<sim::Event> out;
    auto& book = books_.at(command.instrument_id);
    auto accepted = event(sim::EventType::Accepted, command);
    accepted.leaves_quantity = command.quantity;
    out.push_back(accepted);
    auto aggressor = std::make_shared<sim::Order>();
    aggressor->command = command;
    aggressor->leaves_quantity = command.quantity;
    book.all.emplace(command.order_id, aggressor);
    auto clean = [](auto& levels) {
      while (!levels.empty()) {
        auto level = levels.begin();
        while (!level->second.empty() && level->second.front()->leaves_quantity == 0) {
          level->second.pop_front();
        }
        if (!level->second.empty()) {
          break;
        }
        levels.erase(level);
      }
    };
    clean(book.bids);
    clean(book.asks);
    std::optional<sim::Price> protection;
    if (command.type == sim::OrderType::Market && command.max_slippage_ticks > 0) {
      if (command.side == sim::Side::Buy && !book.asks.empty()) {
        protection = book.asks.begin()->first + (command.max_slippage_ticks - 1) * 10;
      } else if (command.side == sim::Side::Sell && !book.bids.empty()) {
        protection = book.bids.begin()->first - (command.max_slippage_ticks - 1) * 10;
      }
    }

    auto match = [&](auto& levels) {
      while (aggressor->leaves_quantity > 0 && !levels.empty()) {
        auto level = levels.begin();
        auto& queue = level->second;
        while (!queue.empty() && queue.front()->leaves_quantity == 0) {
          queue.pop_front();
        }
        if (queue.empty()) {
          levels.erase(level);
          continue;
        }
        const sim::Price price = level->first;
        const bool allowed = command.type == sim::OrderType::Limit
                                 ? (command.side == sim::Side::Buy ? price <= command.price
                                                                  : price >= command.price)
                                 : !protection.has_value() ||
                                       (command.side == sim::Side::Buy ? price <= *protection
                                                                       : price >= *protection);
        if (!allowed) {
          break;
        }
        auto passive = queue.front();
        if (passive->command.owner_id == command.owner_id) {
          auto prevented = event(sim::EventType::SelfTradePrevented, command);
          prevented.reject_reason = sim::RejectReason::SelfTrade;
          prevented.cumulative_quantity = aggressor->filled_quantity;
          prevented.leaves_quantity = aggressor->leaves_quantity;
          out.push_back(prevented);
          aggressor->canceled_quantity = aggressor->leaves_quantity;
          aggressor->leaves_quantity = 0;
          aggressor->status = sim::OrderStatus::Canceled;
          auto canceled = event(sim::EventType::Canceled, command);
          canceled.reject_reason = sim::RejectReason::SelfTrade;
          canceled.cumulative_quantity = aggressor->filled_quantity;
          canceled.canceled_quantity = aggressor->canceled_quantity;
          out.push_back(canceled);
          break;
        }
        const sim::Quantity quantity = std::min(aggressor->leaves_quantity, passive->leaves_quantity);
        aggressor->filled_quantity += quantity;
        aggressor->leaves_quantity -= quantity;
        passive->filled_quantity += quantity;
        passive->leaves_quantity -= quantity;
        if (passive->leaves_quantity == 0) {
          passive->status = sim::OrderStatus::Filled;
          queue.pop_front();
        } else {
          passive->status = sim::OrderStatus::PartiallyFilled;
        }
        sim::Trade trade;
        trade.trade_id = next_trade_++;
        trade.event_time_ns = command.event_time_ns;
        trade.instrument_id = command.instrument_id;
        trade.price = price;
        trade.quantity = quantity;
        trade.aggressor_order_id = command.order_id;
        trade.passive_order_id = passive->command.order_id;
        auto& buy = command.side == sim::Side::Buy ? *aggressor : *passive;
        auto& sell = command.side == sim::Side::Sell ? *aggressor : *passive;
        trade.buy_order_id = buy.command.order_id;
        trade.sell_order_id = sell.command.order_id;
        trade.buy_owner_id = buy.command.owner_id;
        trade.sell_owner_id = sell.command.owner_id;
        trade.buy_cumulative_quantity = buy.filled_quantity;
        trade.buy_leaves_quantity = buy.leaves_quantity;
        trade.sell_cumulative_quantity = sell.filled_quantity;
        trade.sell_leaves_quantity = sell.leaves_quantity;
        auto execution = event(sim::EventType::Trade, command);
        execution.cumulative_quantity = aggressor->filled_quantity;
        execution.leaves_quantity = aggressor->leaves_quantity;
        execution.trade = trade;
        out.push_back(execution);
      }
    };
    if (command.side == sim::Side::Buy) {
      match(book.asks);
    } else {
      match(book.bids);
    }
    if (aggressor->leaves_quantity == 0 && aggressor->status != sim::OrderStatus::Canceled) {
      aggressor->status = sim::OrderStatus::Filled;
    } else if (aggressor->leaves_quantity > 0) {
      if (command.type == sim::OrderType::Limit && command.tif == sim::TimeInForce::GFD) {
        aggressor->status = aggressor->filled_quantity == 0 ? sim::OrderStatus::Accepted
                                                            : sim::OrderStatus::PartiallyFilled;
        if (command.side == sim::Side::Buy) {
          book.bids[command.price].push_back(aggressor);
        } else {
          book.asks[command.price].push_back(aggressor);
        }
      } else {
        aggressor->canceled_quantity = aggressor->leaves_quantity;
        aggressor->leaves_quantity = 0;
        aggressor->status = sim::OrderStatus::Canceled;
        auto canceled = event(sim::EventType::Canceled, command);
        canceled.cumulative_quantity = aggressor->filled_quantity;
        canceled.canceled_quantity = aggressor->canceled_quantity;
        out.push_back(canceled);
      }
    }
    return out;
  }

  std::vector<sim::Event> cancel(const sim::CancelOrder& command) {
    for (auto& [instrument_id, book] : books_) {
      const auto found = book.all.find(command.order_id);
      if (found == book.all.end()) {
        continue;
      }
      sim::Event output;
      output.event_time_ns = command.event_time_ns;
      output.order_id = command.order_id;
      output.instrument_id = instrument_id;
      auto& order = *found->second;
      output.cumulative_quantity = order.filled_quantity;
      if (order.leaves_quantity == 0) {
        output.type = sim::EventType::CancelRejected;
        output.reject_reason = sim::RejectReason::TerminalOrder;
      } else {
        order.canceled_quantity = order.leaves_quantity;
        output.canceled_quantity = order.leaves_quantity;
        order.leaves_quantity = 0;
        order.status = sim::OrderStatus::Canceled;
        output.type = sim::EventType::Canceled;
      }
      return {output};
    }
    sim::Event output;
    output.event_time_ns = command.event_time_ns;
    output.order_id = command.order_id;
    output.type = sim::EventType::CancelRejected;
    output.reject_reason = sim::RejectReason::UnknownOrder;
    return {output};
  }

 private:
  struct Book {
    std::unordered_map<sim::OrderId, std::shared_ptr<sim::Order>> all;
    std::map<sim::Price, std::deque<std::shared_ptr<sim::Order>>, std::greater<>> bids;
    std::map<sim::Price, std::deque<std::shared_ptr<sim::Order>>> asks;
  };

  static sim::Event event(sim::EventType type, const sim::NewOrder& command) {
    sim::Event result;
    result.type = type;
    result.event_time_ns = command.event_time_ns;
    result.instrument_id = command.instrument_id;
    result.order_id = command.order_id;
    return result;
  }

  std::map<sim::InstrumentId, Book> books_;
  sim::TradeId next_trade_{1};
};

bool relevant(sim::EventType type) {
  return type != sim::EventType::BookChanged;
}

void compare(const std::vector<sim::Event>& actual, const std::vector<sim::Event>& expected) {
  std::vector<sim::Event> filtered;
  std::copy_if(actual.begin(), actual.end(), std::back_inserter(filtered),
               [](const auto& event) { return relevant(event.type); });
  if (filtered.size() != expected.size()) {
    std::cerr << "event count actual=" << filtered.size() << " expected=" << expected.size() << '\n';
    for (const auto& event : filtered) {
      std::cerr << "actual " << sim::to_string(event.type) << " order=" << event.order_id
                << " canceled=" << event.canceled_quantity << '\n';
    }
    for (const auto& event : expected) {
      std::cerr << "expected " << sim::to_string(event.type) << " order=" << event.order_id
                << " canceled=" << event.canceled_quantity << '\n';
    }
  }
  CHECK(filtered.size() == expected.size());
  for (std::size_t index = 0; index < filtered.size(); ++index) {
    const auto& left = filtered[index];
    const auto& right = expected[index];
    CHECK(left.type == right.type);
    CHECK(left.event_time_ns == right.event_time_ns);
    CHECK(left.instrument_id == right.instrument_id);
    CHECK(left.order_id == right.order_id);
    CHECK(left.reject_reason == right.reject_reason);
    CHECK(left.cumulative_quantity == right.cumulative_quantity);
    CHECK(left.leaves_quantity == right.leaves_quantity);
    CHECK(left.canceled_quantity == right.canceled_quantity);
    if (left.type == sim::EventType::Trade) {
      CHECK(left.trade.price == right.trade.price);
      CHECK(left.trade.quantity == right.trade.quantity);
      CHECK(left.trade.buy_order_id == right.trade.buy_order_id);
      CHECK(left.trade.sell_order_id == right.trade.sell_order_id);
      CHECK(left.trade.aggressor_order_id == right.trade.aggressor_order_id);
      CHECK(left.trade.passive_order_id == right.trade.passive_order_id);
      CHECK(left.trade.buy_cumulative_quantity == right.trade.buy_cumulative_quantity);
      CHECK(left.trade.buy_leaves_quantity == right.trade.buy_leaves_quantity);
      CHECK(left.trade.sell_cumulative_quantity == right.trade.sell_cumulative_quantity);
      CHECK(left.trade.sell_leaves_quantity == right.trade.sell_leaves_quantity);
    }
  }
}

template <typename T>
void hash_value(std::uint64_t& hash, const T& value) {
  hash = sim::hash_bytes(hash, &value, sizeof(value));
}

struct RunResult {
  std::uint64_t trace_hash{1469598103934665603ULL};
  std::uint64_t final_hash{0};
  std::uint64_t trades{0};
};

RunResult run(std::uint64_t commands) {
  sim::FullBook book;
  Reference reference;
  for (sim::InstrumentId id = 1; id <= 4; ++id) {
    CHECK(book.add_instrument(sim::Instrument{id, 10, 2, 10000, 100, 10}));
  }
  Rng rng{0x4d595df4d0f33173ULL};
  RunResult result;
  sim::OrderId next_id = 1;
  for (std::uint64_t index = 0; index < commands; ++index) {
    const sim::TimeNs time = static_cast<sim::TimeNs>(index + 1);
    if (next_id > 2 && rng.below(100) < 28) {
      const sim::OrderId id = 1 + static_cast<sim::OrderId>(rng.below(next_id - 1));
      const sim::CancelOrder command{time, id};
      const auto actual = book.cancel(command, index + 1);
      const auto expected = reference.cancel(command);
      compare(actual, expected);
      for (const auto& event : actual) {
        if (!relevant(event.type)) {
          continue;
        }
        hash_value(result.trace_hash, event.type);
        hash_value(result.trace_hash, event.event_time_ns);
        hash_value(result.trace_hash, event.order_id);
        hash_value(result.trace_hash, event.reject_reason);
        hash_value(result.trace_hash, event.canceled_quantity);
      }
    } else {
      sim::NewOrder command;
      command.event_time_ns = time;
      command.order_id = next_id++;
      command.instrument_id = 1 + static_cast<sim::InstrumentId>(rng.below(4));
      command.owner_id = 1 + rng.below(4);
      command.strategy_id = 1 + rng.below(3);
      command.side = rng.below(2) == 0 ? sim::Side::Buy : sim::Side::Sell;
      const auto kind = rng.below(10);
      command.type = kind == 0 ? sim::OrderType::Market : sim::OrderType::Limit;
      command.tif = kind >= 1 && kind <= 2 ? sim::TimeInForce::IOC : sim::TimeInForce::GFD;
      const sim::Price center = 1000 + static_cast<sim::Price>(rng.below(5) * 10);
      command.price = command.type == sim::OrderType::Market ? 0 : center;
      command.quantity = static_cast<sim::Quantity>((1 + rng.below(8)) * 2);
      command.max_slippage_ticks = static_cast<std::int64_t>(rng.below(3));
      const auto actual = book.submit(command, index + 1);
      const auto expected = reference.submit(command);
      compare(actual, expected);
      for (const auto& event : actual) {
        if (!relevant(event.type)) {
          continue;
        }
        hash_value(result.trace_hash, event.type);
        hash_value(result.trace_hash, event.event_time_ns);
        hash_value(result.trace_hash, event.order_id);
        hash_value(result.trace_hash, event.reject_reason);
        hash_value(result.trace_hash, event.cumulative_quantity);
        hash_value(result.trace_hash, event.leaves_quantity);
        hash_value(result.trace_hash, event.canceled_quantity);
        if (event.type == sim::EventType::Trade) {
          ++result.trades;
          hash_value(result.trace_hash, event.trade.price);
          hash_value(result.trace_hash, event.trade.quantity);
          hash_value(result.trace_hash, event.trade.buy_order_id);
          hash_value(result.trace_hash, event.trade.sell_order_id);
          hash_value(result.trace_hash, event.trade.aggressor_order_id);
          hash_value(result.trace_hash, event.trade.passive_order_id);
        }
      }
    }
    if (index % 4096 == 0) {
      CHECK(book.validate_invariants());
    }
    for (sim::OrderId id = next_id > 4 ? next_id - 4 : 1; id < next_id; ++id) {
      const auto* order = book.find_order(id);
      CHECK(order != nullptr);
      CHECK(order->command.quantity == order->filled_quantity + order->leaves_quantity +
                                           order->canceled_quantity);
    }
  }
  CHECK(book.validate_invariants());
  result.final_hash = book.final_hash();
  return result;
}

}  // namespace

int main() {
  try {
    const char* override_count = std::getenv("SIM_RANDOM_COMMANDS");
    const std::uint64_t commands = override_count == nullptr ? 1000000ULL
                                                             : std::stoull(override_count);
    const auto first = run(commands);
    const auto second = run(commands);
    CHECK(first.trace_hash == second.trace_hash);
    CHECK(first.final_hash == second.final_hash);
    CHECK(first.trades == second.trades);
    std::cout << "random_model_tests: PASS commands=" << commands << " trades=" << first.trades
              << " trace_hash=" << first.trace_hash << " final_hash=" << first.final_hash << '\n';
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

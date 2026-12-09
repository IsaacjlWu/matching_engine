#include "sim/full_book.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <numeric>
#include <stdexcept>
#include <string>
#include <sys/resource.h>
#include <vector>

namespace {

__extension__ using UInt128 = unsigned __int128;

struct Rng {
  std::uint64_t state{0x4d595df4d0f33173ULL};
  std::uint64_t next() {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
  }
  std::uint64_t below(std::uint64_t bound) { return next() % bound; }
};

struct Result {
  std::uint64_t hash{0};
  std::uint64_t trades{0};
  std::uint64_t new_orders{0};
  std::uint64_t cancels{0};
  std::uint64_t elapsed_ns{0};
  std::vector<std::uint64_t> latency_ns;
};

Result run(std::uint64_t commands) {
  sim::FullBook book;
  if (!book.add_instrument(sim::Instrument{1, 10, 2, 10000, 100, 10})) {
    throw std::runtime_error("cannot add benchmark instrument");
  }
  Rng rng;
  Result result;
  result.latency_ns.reserve(static_cast<std::size_t>(commands));
  sim::OrderId next_id = 1;
  const auto begin = std::chrono::steady_clock::now();
  for (std::uint64_t index = 0; index < commands; ++index) {
    std::vector<sim::Event> events;
    const auto command_begin = std::chrono::steady_clock::now();
    if (next_id > 2 && rng.below(100) < 28) {
      const sim::OrderId id = 1 + static_cast<sim::OrderId>(rng.below(next_id - 1));
      events = book.cancel(sim::CancelOrder{static_cast<sim::TimeNs>(index + 1), id});
      ++result.cancels;
    } else {
      sim::NewOrder command;
      command.event_time_ns = static_cast<sim::TimeNs>(index + 1);
      command.order_id = next_id++;
      command.instrument_id = 1;
      command.owner_id = 1 + rng.below(4);
      command.strategy_id = 1 + rng.below(3);
      command.side = rng.below(2) == 0 ? sim::Side::Buy : sim::Side::Sell;
      const auto kind = rng.below(10);
      command.type = kind == 0 ? sim::OrderType::Market : sim::OrderType::Limit;
      command.tif = kind >= 1 && kind <= 2 ? sim::TimeInForce::IOC : sim::TimeInForce::GFD;
      command.price = command.type == sim::OrderType::Market
                          ? 0
                          : 1000 + static_cast<sim::Price>(rng.below(5) * 10);
      command.quantity = static_cast<sim::Quantity>((1 + rng.below(8)) * 2);
      command.max_slippage_ticks = static_cast<std::int64_t>(rng.below(3));
      events = book.submit(command);
      ++result.new_orders;
    }
    const auto command_end = std::chrono::steady_clock::now();
    result.latency_ns.push_back(static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(command_end - command_begin).count()));
    for (const auto& event : events) {
      if (event.type == sim::EventType::Trade) ++result.trades;
    }
  }
  result.elapsed_ns = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin).count());
  result.hash = book.final_hash();
  return result;
}

std::uint64_t percentile(const std::vector<std::uint64_t>& sorted, std::uint64_t numerator,
                         std::uint64_t denominator) {
  if (sorted.empty()) return 0;
  const UInt128 scaled = static_cast<UInt128>(sorted.size()) * numerator;
  std::size_t index = static_cast<std::size_t>((scaled + denominator - 1) / denominator);
  if (index == 0) index = 1;
  if (index > sorted.size()) index = sorted.size();
  return sorted[index - 1];
}

struct Summary {
  double throughput{0};
  std::uint64_t p50{0};
  std::uint64_t p95{0};
  std::uint64_t p99{0};
  std::uint64_t p999{0};
  std::uint64_t elapsed_ns{0};
};

Summary summarize(const Result& result) {
  Summary summary;
  summary.elapsed_ns = result.elapsed_ns;
  summary.throughput = result.elapsed_ns == 0
                           ? 0.0
                           : static_cast<double>(result.latency_ns.size()) * 1000000000.0 /
                                 static_cast<double>(result.elapsed_ns);
  auto sorted = result.latency_ns;
  std::sort(sorted.begin(), sorted.end());
  summary.p50 = percentile(sorted, 50, 100);
  summary.p95 = percentile(sorted, 95, 100);
  summary.p99 = percentile(sorted, 99, 100);
  summary.p999 = percentile(sorted, 999, 1000);
  return summary;
}

double median(std::vector<double> values) {
  std::sort(values.begin(), values.end());
  if (values.empty()) return 0;
  const auto middle = values.size() / 2;
  return values.size() % 2 == 0 ? (values[middle - 1] + values[middle]) / 2.0 : values[middle];
}

std::uint64_t median(std::vector<std::uint64_t> values) {
  std::sort(values.begin(), values.end());
  if (values.empty()) return 0;
  const auto middle = values.size() / 2;
  return values.size() % 2 == 0 ? (values[middle - 1] + values[middle]) / 2 : values[middle];
}

}  // namespace

int main(int argc, char** argv) {
  try {
    std::uint64_t commands = 1000000;
    std::size_t rounds = 5;
    std::string output_path;
    for (int index = 1; index < argc; ++index) {
      const std::string argument = argv[index];
      if (argument == "--commands" && index + 1 < argc) {
        commands = std::stoull(argv[++index]);
      } else if (argument == "--rounds" && index + 1 < argc) {
        rounds = static_cast<std::size_t>(std::stoull(argv[++index]));
      } else if (argument == "--output" && index + 1 < argc) {
        output_path = argv[++index];
      } else {
        throw std::runtime_error("usage: benchmark [--commands N] [--rounds N] [--output PATH]");
      }
    }
    if (commands == 0 || rounds == 0) throw std::runtime_error("commands and rounds must be positive");
    std::vector<Summary> summaries;
    std::uint64_t expected_hash = 0;
    std::uint64_t trades = 0;
    std::uint64_t new_orders = 0;
    std::uint64_t cancels = 0;
    for (std::size_t round = 0; round < rounds; ++round) {
      const auto result = run(commands);
      if (round == 0) {
        expected_hash = result.hash;
        trades = result.trades;
        new_orders = result.new_orders;
        cancels = result.cancels;
      } else if (expected_hash != result.hash) {
        throw std::runtime_error("benchmark rounds are not deterministic");
      }
      summaries.push_back(summarize(result));
    }
    std::vector<double> throughputs;
    std::vector<std::uint64_t> p50;
    std::vector<std::uint64_t> p95;
    std::vector<std::uint64_t> p99;
    std::vector<std::uint64_t> p999;
    for (const auto& summary : summaries) {
      throughputs.push_back(summary.throughput);
      p50.push_back(summary.p50);
      p95.push_back(summary.p95);
      p99.push_back(summary.p99);
      p999.push_back(summary.p999);
    }
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) != 0) throw std::runtime_error("getrusage failed");
    std::ostream* output = &std::cout;
    std::ofstream file;
    if (!output_path.empty()) {
      file.open(output_path, std::ios::trunc);
      if (!file) throw std::runtime_error("cannot open benchmark output");
      output = &file;
    }
    *output << "{\n"
            << "  \"commands_per_round\": " << commands << ",\n"
            << "  \"rounds\": " << rounds << ",\n"
            << "  \"new_orders\": " << new_orders << ",\n"
            << "  \"cancels\": " << cancels << ",\n"
            << "  \"trades\": " << trades << ",\n"
            << "  \"final_hash\": " << expected_hash << ",\n"
            << "  \"median_commands_per_second\": " << median(throughputs) << ",\n"
            << "  \"median_p50_ns\": " << median(p50) << ",\n"
            << "  \"median_p95_ns\": " << median(p95) << ",\n"
            << "  \"median_p99_ns\": " << median(p99) << ",\n"
            << "  \"median_p999_ns\": " << median(p999) << ",\n"
            << "  \"peak_rss_kib\": " << usage.ru_maxrss << ",\n"
            << "  \"round_results\": [\n";
    for (std::size_t index = 0; index < summaries.size(); ++index) {
      const auto& summary = summaries[index];
      *output << "    {\"commands_per_second\": " << summary.throughput
              << ", \"elapsed_ns\": " << summary.elapsed_ns << ", \"p50_ns\": " << summary.p50
              << ", \"p95_ns\": " << summary.p95 << ", \"p99_ns\": " << summary.p99
              << ", \"p999_ns\": " << summary.p999 << "}"
              << (index + 1 == summaries.size() ? "\n" : ",\n");
    }
    *output << "  ]\n}\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

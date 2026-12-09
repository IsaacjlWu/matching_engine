#include "sim/strategy.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

namespace {

struct Options {
  std::string input;
  std::string shm;
  std::filesystem::path output;
  std::uint64_t from{0};
  std::uint64_t to{0};
  sim::TimeNs latency{0};
  sim::Price impact{0};
  bool quote_replay{false};
};

Options parse(int argc, char** argv) {
  Options options;
  for (int index = 1; index < argc; ++index) {
    const std::string argument = argv[index];
    if (argument == "--input" && index + 1 < argc) options.input = argv[++index];
    else if (argument == "--shm" && index + 1 < argc) options.shm = argv[++index];
    else if (argument == "--output" && index + 1 < argc) options.output = argv[++index];
    else if (argument == "--from-seq" && index + 1 < argc) options.from = std::stoull(argv[++index]);
    else if (argument == "--to-seq" && index + 1 < argc) options.to = std::stoull(argv[++index]);
    else if (argument == "--latency-ns" && index + 1 < argc) options.latency = std::stoll(argv[++index]);
    else if (argument == "--impact-ticks" && index + 1 < argc) options.impact = std::stoll(argv[++index]);
    else if (argument == "--quote-replay") options.quote_replay = true;
    else throw std::runtime_error("unknown or incomplete argument: " + argument);
  }
  if (options.input.empty() == options.shm.empty() || options.output.empty() || options.latency < 0 ||
      options.impact < 0) {
    throw std::runtime_error("usage: replay (--input FILE | --shm NAME) --output DIR [--from-seq N] "
                             "[--to-seq M] [--quote-replay] [--impact-ticks N] [--latency-ns N]");
  }
  return options;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const auto options = parse(argc, argv);
    const sim::Instrument instrument{1, 1, 1, 10000, 100, 1};
    sim::FullBook full_book;
    sim::QuoteReplay quote_replay(options.impact);
    sim::AccountLedger ledger(100000000);
    std::unique_ptr<sim::DeterministicScheduler> scheduler;
    if (options.quote_replay) {
      if (!quote_replay.add_instrument(instrument)) throw std::runtime_error("cannot configure replay");
      scheduler = std::make_unique<sim::DeterministicScheduler>(quote_replay, &ledger, 1, options.latency);
    } else {
      if (!full_book.add_instrument(instrument)) throw std::runtime_error("cannot configure book");
      scheduler = std::make_unique<sim::DeterministicScheduler>(full_book, &ledger, 1, options.latency);
    }
    std::unique_ptr<sim::IEventSource> source;
    if (!options.shm.empty()) {
      source = std::make_unique<sim::ShmReplaySource>(options.shm, options.from, options.to);
    } else {
      source = std::make_unique<sim::DiskReplaySource>(options.input, options.from, options.to);
    }
    sim::TakerConfig config;
    config.owner_id = 1;
    config.strategy_id = 2;
    sim::TakerStrategy strategy(config);
    const auto result = scheduler->run({source.get()}, strategy);
    if (!result.ok) throw std::runtime_error(result.error);
    if (const auto* market = scheduler->view().market(1); market != nullptr &&
        market->kind == sim::MarketData::Kind::Quote) {
      ledger.mark(instrument, market->quote.bid_prices[0], market->quote.ask_prices[0]);
    }
    const auto valuation = ledger.valuation();
    std::filesystem::create_directories(options.output);
    sim::write_events_log(options.output / "events.log", scheduler->trace().events());
    const auto orders = options.quote_replay ? quote_replay.all_orders() : full_book.all_orders();
    sim::write_orders_csv(options.output / "orders.csv", orders);
    sim::write_trades_csv(options.output / "trades.csv", scheduler->trace().events());
    {
      std::ofstream equity(options.output / "equity.csv", std::ios::trunc);
      equity << "equity,complete,cash,realized_gross_pnl,fees,unrealized\n"
             << valuation.equity << ',' << (valuation.complete ? 1 : 0) << ',' << ledger.cash() << ','
             << ledger.realized_gross() << ',' << ledger.total_fees() << ',' << valuation.unrealized << '\n';
    }
    {
      std::ofstream summary(options.output / "summary.json", std::ios::trunc);
      summary << "{\n"
              << "  \"model\": \"" << (options.quote_replay ? "quote_replay" : "full_book") << "\",\n"
              << "  \"inputs\": " << result.inputs << ",\n"
              << "  \"outputs\": " << result.outputs << ",\n"
              << "  \"cash\": " << ledger.cash() << ",\n"
              << "  \"fees\": " << ledger.total_fees() << ",\n"
              << "  \"realized_gross_pnl\": " << ledger.realized_gross() << ",\n"
              << "  \"equity\": " << valuation.equity << ",\n"
              << "  \"valuation_complete\": " << (valuation.complete ? "true" : "false") << ",\n"
              << "  \"trace_hash\": " << scheduler->trace().canonical_hash() << ",\n"
              << "  \"book_hash\": " << (options.quote_replay ? quote_replay.final_hash() : full_book.final_hash())
              << ",\n"
              << "  \"ledger_hash\": " << ledger.final_hash() << ",\n"
              << "  \"price_scale\": 10000,\n"
              << "  \"amount_scale\": 100,\n"
              << "  \"volume_multiple\": 1,\n"
              << "  \"fee_per_lot\": 0,\n"
              << "  \"fee_rate_numerator\": 0,\n"
              << "  \"fee_rate_denominator\": 1000000\n"
              << "}\n";
    }
    std::cout << "replay complete: inputs=" << result.inputs << " outputs=" << result.outputs
              << " trace_hash=" << scheduler->trace().canonical_hash() << '\n';
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

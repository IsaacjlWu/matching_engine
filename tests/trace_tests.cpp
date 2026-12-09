#include "check.h"
#include "sim/full_book.h"
#include "sim/trace.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <unistd.h>

int main() {
  try {
    sim::FullBook book;
    CHECK(book.add_instrument(sim::Instrument{1, 10, 2, 10000, 100, 10}));
    sim::NewOrder sell;
    sell.order_id = 1;
    sell.instrument_id = 1;
    sell.owner_id = 2;
    sell.side = sim::Side::Sell;
    sell.price = 1000;
    sell.quantity = 4;
    sim::NewOrder buy = sell;
    buy.order_id = 2;
    buy.owner_id = 3;
    buy.side = sim::Side::Buy;
    sim::EventTrace left;
    sim::EventTrace right;
    const auto resting = book.submit(sell);
    left.append(resting);
    right.append(resting);
    const auto executions = book.submit(buy);
    right.append(executions[0]);
    right.append(std::vector<sim::Event>(executions.begin() + 1, executions.end()));
    left.append(executions);
    CHECK(left.canonical_hash() == right.canonical_hash());
    const auto root = std::filesystem::temp_directory_path() /
                      ("project3-trace-" + std::to_string(::getpid()));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    sim::write_events_log(root / "events.log", left.events());
    sim::write_orders_csv(root / "orders.csv", book.all_orders());
    sim::write_trades_csv(root / "trades.csv", left.events());
    std::ifstream trades(root / "trades.csv");
    const std::string content((std::istreambuf_iterator<char>(trades)), std::istreambuf_iterator<char>());
    CHECK(content.find("1,4,0,1,1000,4,2,1,2,1,3,2") != std::string::npos);
    std::filesystem::remove_all(root);
    std::cout << "trace_tests: PASS hash=" << left.canonical_hash() << '\n';
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

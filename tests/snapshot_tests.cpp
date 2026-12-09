#include "check.h"
#include "sim/snapshot.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

sim::NewOrder order(sim::OrderId id, sim::Side side, sim::Price price) {
  sim::NewOrder command;
  command.order_id = id;
  command.instrument_id = 1;
  command.owner_id = id + 10;
  command.side = side;
  command.price = price;
  command.quantity = 4;
  return command;
}

}  // namespace

int main() {
  try {
    const auto root = std::filesystem::temp_directory_path() /
                      ("project3-snapshot-" + std::to_string(::getpid()));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    const auto path = root / "state.snap";
    sim::FullBook book;
    CHECK(book.add_instrument(sim::Instrument{1, 10, 2, 10000, 100, 10}));
    book.submit(order(1, sim::Side::Sell, 1000));
    book.submit(order(2, sim::Side::Sell, 1010));
    sim::StateSnapshot snapshot;
    snapshot.book = book.capture_snapshot();
    snapshot.input_sequence = 42;
    snapshot.input_record_index = 7;
    snapshot.extensions["account"] = {std::byte{1}, std::byte{2}, std::byte{3}};
    sim::write_snapshot_atomic(path, snapshot);
    auto loaded = sim::read_snapshot(path);
    CHECK(loaded.ok());
    CHECK(loaded.snapshot == snapshot);
    sim::FullBook restored;
    std::string error;
    CHECK(sim::FullBook::restore_snapshot(loaded.snapshot.book, restored, &error));
    CHECK(restored.final_hash() == book.final_hash());

    std::vector<std::byte> bytes;
    {
      std::ifstream stream(path, std::ios::binary);
      const std::vector<char> raw{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
      bytes.resize(raw.size());
      std::transform(raw.begin(), raw.end(), bytes.begin(),
                     [](char value) { return static_cast<std::byte>(static_cast<unsigned char>(value)); });
    }
    bytes.back() ^= std::byte{1};
    {
      std::ofstream stream(path, std::ios::binary | std::ios::trunc);
      stream.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    CHECK(sim::read_snapshot(path).status == sim::SnapshotStatus::Corrupt);
    bytes[8] ^= std::byte{1};
    {
      std::ofstream stream(path, std::ios::binary | std::ios::trunc);
      stream.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    CHECK(sim::read_snapshot(path).status == sim::SnapshotStatus::VersionMismatch);
    std::filesystem::remove_all(root);
    std::cout << "snapshot_tests: PASS\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

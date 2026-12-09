#include "check.h"
#include "sim/event_source.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

namespace fs = std::filesystem;

sim::InputEvent event(std::uint64_t sequence) {
  sim::InputEvent result;
  result.event_time_ns = static_cast<sim::TimeNs>(1000 + sequence);
  result.source_id = static_cast<std::uint16_t>(sequence % 2);
  result.source_sequence = static_cast<std::int64_t>(9000 + sequence);
  result.record_index = sequence * 10;
  result.local_sequence = sequence;
  sim::MarketData market;
  market.instrument_id = static_cast<sim::InstrumentId>(1 + sequence % 3);
  market.kind = sequence % 4 == 0 ? sim::MarketData::Kind::Trade : sim::MarketData::Kind::Quote;
  market.quote.depth = 2;
  market.quote.last_price = static_cast<sim::Price>(1000 + sequence);
  market.quote.bid_prices[0] = 999;
  market.quote.ask_prices[0] = 1001;
  market.quote.bid_quantities[0] = 10;
  market.quote.ask_quantities[0] = 20;
  market.trade.price = static_cast<sim::Price>(1000 + sequence);
  market.trade.quantity = static_cast<sim::Quantity>(sequence + 1);
  result.payload = market;
  return result;
}

std::vector<std::byte> bytes(const fs::path& path) {
  std::ifstream stream(path, std::ios::binary);
  const std::vector<char> raw{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
  std::vector<std::byte> output(raw.size());
  std::transform(raw.begin(), raw.end(), output.begin(), [](char value) {
    return static_cast<std::byte>(static_cast<unsigned char>(value));
  });
  return output;
}

void write_bytes(const fs::path& path, const std::vector<std::byte>& data) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
}

std::vector<sim::InputEvent> read_all(sim::IEventSource& source) {
  std::vector<sim::InputEvent> events;
  while (true) {
    auto result = source.next();
    if (result.status == sim::SourceStatus::End) break;
    CHECK(result.status == sim::SourceStatus::Ok);
    events.push_back(result.event);
  }
  return events;
}

void disk_integrity(const fs::path& root) {
  const auto path = root / "events.log";
  {
    sim::DiskLogWriter writer(path);
    for (std::uint64_t sequence = 1; sequence <= 6; ++sequence) CHECK(writer.append(event(sequence)));
    CHECK(writer.close());
  }
  sim::DiskReplaySource all_source(path);
  const auto all = read_all(all_source);
  CHECK(all.size() == 6);
  sim::DiskReplaySource range_source(path, 2, 5);
  const auto range = read_all(range_source);
  CHECK(range.size() == 4 && range.front().local_sequence == 2 && range.back().local_sequence == 5);
  std::vector<sim::InputEvent> expected{all.begin() + 1, all.begin() + 5};
  CHECK(sim::event_stream_hash(range) == sim::event_stream_hash(expected));

  auto corrupted = bytes(path);
  corrupted.back() ^= std::byte{1};
  const auto corrupt_path = root / "corrupt.log";
  write_bytes(corrupt_path, corrupted);
  sim::DiskReplaySource corrupt(corrupt_path);
  for (int index = 0; index < 5; ++index) CHECK(corrupt.next().status == sim::SourceStatus::Ok);
  CHECK(corrupt.next().status == sim::SourceStatus::CorruptRecord);

  auto tail = bytes(path);
  tail.resize(tail.size() - 3);
  const auto tail_path = root / "tail.log";
  write_bytes(tail_path, tail);
  sim::DiskReplaySource incomplete(tail_path);
  for (int index = 0; index < 5; ++index) CHECK(incomplete.next().status == sim::SourceStatus::Ok);
  CHECK(incomplete.next().status == sim::SourceStatus::IncompleteTail);

  auto version = bytes(path);
  version[8] ^= std::byte{1};
  const auto version_path = root / "version.log";
  write_bytes(version_path, version);
  sim::DiskReplaySource mismatch(version_path);
  CHECK(mismatch.next().status == sim::SourceStatus::VersionMismatch);
}

void shm_ranges_and_export(const fs::path& root) {
  const std::string name = "p3-event-" + std::to_string(::getpid());
  sim::ShmJournalWriter::unlink(name);
  {
    sim::ShmJournalWriter writer(name, 4);
    CHECK(writer.error().empty());
    for (std::uint64_t sequence = 1; sequence <= 6; ++sequence) CHECK(writer.publish(event(sequence)));
    CHECK(writer.committed_sequence() == 6 && writer.oldest_sequence() == 3);
    sim::ShmReplaySource first(name, 3, 6);
    sim::ShmReplaySource second(name, 4, 5);
    const auto direct = read_all(first);
    const auto other = read_all(second);
    CHECK(direct.size() == 4 && other.size() == 2);
    CHECK(other.front().local_sequence == 4 && other.back().local_sequence == 5);
    const auto output = root / "exported.log";
    const auto exported = sim::export_shm(name, 3, 6, output);
    CHECK(exported.ok);
    CHECK(exported.count == 4 && exported.hash == sim::event_stream_hash(direct));
    sim::DiskReplaySource disk(output);
    const auto replayed = read_all(disk);
    CHECK(sim::event_stream_hash(replayed) == sim::event_stream_hash(direct));
    writer.close();
    sim::ShmReplaySource after_close(name, 3, 6);
    CHECK(read_all(after_close) == direct);
  }
  CHECK(sim::ShmJournalWriter::unlink(name));
  sim::ShmReplaySource missing(name);
  CHECK(missing.next().status == sim::SourceStatus::Unavailable);
}

void shm_highwater_and_overrun() {
  const std::string high_name = "p3-high-" + std::to_string(::getpid());
  sim::ShmJournalWriter::unlink(high_name);
  {
    sim::ShmJournalWriter writer(high_name, 8);
    CHECK(writer.error().empty());
    CHECK(writer.publish(event(1)) && writer.publish(event(2)));
    sim::ShmReplaySource fixed(high_name);
    CHECK(writer.publish(event(3)) && writer.publish(event(4)));
    const auto fixed_events = read_all(fixed);
    CHECK(fixed_events.size() == 2 && fixed_events.back().local_sequence == 2);
  }
  CHECK(sim::ShmJournalWriter::unlink(high_name));

  const std::string overrun_name = "p3-overrun-" + std::to_string(::getpid());
  sim::ShmJournalWriter::unlink(overrun_name);
  {
    sim::ShmJournalWriter writer(overrun_name, 2);
    CHECK(writer.error().empty());
    CHECK(writer.publish(event(1)) && writer.publish(event(2)));
    sim::ShmReplaySource slow(overrun_name, 1, 2);
    CHECK(writer.publish(event(3)));
    CHECK(slow.next().status == sim::SourceStatus::Overrun);
  }
  CHECK(sim::ShmJournalWriter::unlink(overrun_name));
}

void shm_concurrent_overrun_is_defined() {
  const std::string name = "p3-concurrent-" + std::to_string(::getpid());
  sim::ShmJournalWriter::unlink(name);
  {
    sim::ShmJournalWriter writer(name, 4);
    CHECK(writer.error().empty());
    for (std::uint64_t sequence = 1; sequence <= 4; ++sequence) CHECK(writer.publish(event(sequence)));
    sim::ShmReplaySource reader(name, 1, 4);
    std::atomic<bool> start{false};
    std::thread producer([&] {
      while (!start.load(std::memory_order_acquire)) {
      }
      for (std::uint64_t sequence = 5; sequence <= 1000; ++sequence) {
        if (!writer.publish(event(sequence))) break;
      }
    });
    start.store(true, std::memory_order_release);
    for (int index = 0; index < 4; ++index) {
      const auto result = reader.next();
      if (result.status == sim::SourceStatus::End) break;
      CHECK(result.status == sim::SourceStatus::Ok || result.status == sim::SourceStatus::Overrun);
      if (!result.ok()) break;
    }
    producer.join();
  }
  CHECK(sim::ShmJournalWriter::unlink(name));
}

}  // namespace

int main() {
  try {
    const auto root = fs::temp_directory_path() / ("project3-events-" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root);
    disk_integrity(root);
    shm_ranges_and_export(root);
    shm_highwater_and_overrun();
    shm_concurrent_overrun_is_defined();
    fs::remove_all(root);
    std::cout << "event_source_tests: PASS\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

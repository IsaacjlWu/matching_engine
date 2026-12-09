#pragma once

#include "sim/domain.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace sim {

using InputPayload = std::variant<NewOrder, CancelOrder, MarketData>;

struct InputEvent {
  TimeNs event_time_ns{0};
  std::uint16_t source_id{0};
  std::int64_t source_sequence{-1};
  std::uint64_t record_index{0};
  std::uint64_t local_sequence{0};
  InputPayload payload{NewOrder{}};
  bool operator==(const InputEvent&) const = default;
};

enum class SourceStatus : std::uint8_t {
  Ok = 1,
  End,
  IncompleteTail,
  CorruptRecord,
  IoError,
  Unavailable,
  Overrun,
  Gap,
  VersionMismatch,
  Invalid,
};

struct SourceResult {
  SourceStatus status{SourceStatus::End};
  InputEvent event;
  std::string error;
  bool ok() const { return status == SourceStatus::Ok; }
};

class IEventSource {
 public:
  virtual ~IEventSource() = default;
  virtual SourceResult next() = 0;
};

std::vector<std::byte> encode_event(const InputEvent& event);
bool decode_event(std::span<const std::byte> bytes, InputEvent& event, std::string* error = nullptr);
std::uint32_t event_crc32(std::span<const std::byte> bytes);
std::uint64_t event_stream_hash(std::span<const InputEvent> events);

class DiskLogWriter {
 public:
  explicit DiskLogWriter(const std::filesystem::path& path);
  ~DiskLogWriter();
  bool append(const InputEvent& event);
  bool close();
  const std::string& error() const { return error_; }

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  std::string error_;
};

class DiskReplaySource final : public IEventSource {
 public:
  explicit DiskReplaySource(const std::filesystem::path& path, std::uint64_t from_seq = 0,
                            std::uint64_t to_seq = 0);
  ~DiskReplaySource() override;
  SourceResult next() override;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

class ShmJournalWriter {
 public:
  ShmJournalWriter(const std::string& name, std::uint64_t slots);
  ~ShmJournalWriter();
  bool publish(const InputEvent& event);
  void close();
  std::uint64_t committed_sequence() const;
  std::uint64_t oldest_sequence() const;
  const std::string& error() const { return error_; }
  static bool unlink(const std::string& name);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  std::string error_;
};

class ShmReplaySource final : public IEventSource {
 public:
  explicit ShmReplaySource(const std::string& name, std::uint64_t from_seq = 0,
                           std::uint64_t to_seq = 0);
  ~ShmReplaySource() override;
  SourceResult next() override;
  std::uint64_t from_sequence() const;
  std::uint64_t to_sequence() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

struct ExportResult {
  bool ok{false};
  std::uint64_t from_sequence{0};
  std::uint64_t to_sequence{0};
  std::uint64_t count{0};
  std::uint64_t hash{1469598103934665603ULL};
  std::string error;
};

ExportResult export_shm(const std::string& name, std::uint64_t from_seq, std::uint64_t to_seq,
                        const std::filesystem::path& output);
const char* to_string(SourceStatus status);

}  // namespace sim

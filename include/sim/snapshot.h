#pragma once

#include "sim/full_book.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace sim {

struct StateSnapshot {
  FullBookSnapshot book;
  std::uint64_t input_sequence{0};
  std::uint64_t input_record_index{0};
  std::map<std::string, std::vector<std::byte>, std::less<>> extensions;
  bool operator==(const StateSnapshot&) const = default;
};

enum class SnapshotStatus : std::uint8_t { Ok = 1, IoError, Corrupt, VersionMismatch };
struct SnapshotLoadResult {
  SnapshotStatus status{SnapshotStatus::Ok};
  StateSnapshot snapshot;
  std::string error;
  bool ok() const { return status == SnapshotStatus::Ok; }
};

void write_snapshot_atomic(const std::filesystem::path& path, const StateSnapshot& snapshot);
SnapshotLoadResult read_snapshot(const std::filesystem::path& path);

}  // namespace sim

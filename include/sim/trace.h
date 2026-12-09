#pragma once

#include "sim/domain.h"

#include <cstdint>
#include <filesystem>
#include <vector>

namespace sim {

class EventTrace {
 public:
  void append(const std::vector<Event>& events);
  void append(const Event& event);
  const std::vector<Event>& events() const { return events_; }
  std::uint64_t canonical_hash() const;

 private:
  std::vector<Event> events_;
};

void write_events_log(const std::filesystem::path& path, const std::vector<Event>& events);
void write_orders_csv(const std::filesystem::path& path, const std::vector<Order>& orders);
void write_trades_csv(const std::filesystem::path& path, const std::vector<Event>& events);

}  // namespace sim

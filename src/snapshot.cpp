#include "sim/snapshot.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <limits>
#include <stdexcept>

namespace sim {
namespace {

constexpr std::array<std::byte, 8> kMagic = {std::byte{'P'}, std::byte{'3'}, std::byte{'S'},
  std::byte{'N'}, std::byte{'A'}, std::byte{'P'}, std::byte{'0'}, std::byte{'1'}};
constexpr std::uint32_t kVersion = 1;
constexpr std::size_t kHeaderSize = 28;

std::uint32_t crc32(const std::byte* data, std::size_t size) {
  std::uint32_t crc = 0xffffffffU;
  for (std::size_t index = 0; index < size; ++index) {
    crc ^= std::to_integer<std::uint32_t>(data[index]);
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1) ^ ((crc & 1U) != 0 ? 0xedb88320U : 0U);
    }
  }
  return crc ^ 0xffffffffU;
}

void append_u64(std::vector<std::byte>& out, std::uint64_t value) {
  for (unsigned index = 0; index < 8; ++index) {
    out.push_back(static_cast<std::byte>((value >> (index * 8)) & 0xffU));
  }
}

void append_u32(std::vector<std::byte>& out, std::uint32_t value) {
  for (unsigned index = 0; index < 4; ++index) {
    out.push_back(static_cast<std::byte>((value >> (index * 8)) & 0xffU));
  }
}

template <typename T>
void append_unsigned(std::vector<std::byte>& out, T value) {
  append_u64(out, static_cast<std::uint64_t>(value));
}

void append_instrument(std::vector<std::byte>& out, const Instrument& instrument) {
  append_unsigned(out, instrument.id);
  append_unsigned(out, instrument.tick_size);
  append_unsigned(out, instrument.lot_size);
  append_unsigned(out, instrument.price_scale);
  append_unsigned(out, instrument.amount_scale);
  append_unsigned(out, instrument.volume_multiple);
}

void append_order(std::vector<std::byte>& out, const Order& order) {
  const auto& command = order.command;
  append_unsigned(out, command.event_time_ns);
  append_unsigned(out, command.order_id);
  append_unsigned(out, command.instrument_id);
  append_unsigned(out, command.owner_id);
  append_unsigned(out, command.strategy_id);
  append_unsigned(out, command.side);
  append_unsigned(out, command.type);
  append_unsigned(out, command.tif);
  append_unsigned(out, command.price);
  append_unsigned(out, command.quantity);
  append_unsigned(out, command.max_slippage_ticks);
  append_unsigned(out, order.filled_quantity);
  append_unsigned(out, order.leaves_quantity);
  append_unsigned(out, order.canceled_quantity);
  append_unsigned(out, order.status);
}

std::vector<std::byte> encode(const StateSnapshot& snapshot) {
  std::vector<std::byte> out;
  append_u32(out, snapshot.book.version);
  append_u64(out, snapshot.book.next_event_seq);
  append_u64(out, snapshot.book.next_trade_id);
  append_u64(out, snapshot.input_sequence);
  append_u64(out, snapshot.input_record_index);
  append_u64(out, snapshot.book.instruments.size());
  for (const auto& instrument : snapshot.book.instruments) {
    append_instrument(out, instrument);
  }
  append_u64(out, snapshot.book.orders.size());
  for (const auto& order : snapshot.book.orders) {
    append_order(out, order);
  }
  append_u64(out, snapshot.book.fifo_order_ids.size());
  for (const OrderId id : snapshot.book.fifo_order_ids) {
    append_u64(out, id);
  }
  append_u64(out, snapshot.extensions.size());
  for (const auto& [name, data] : snapshot.extensions) {
    append_u64(out, name.size());
    for (const char value : name) {
      out.push_back(static_cast<std::byte>(value));
    }
    append_u64(out, data.size());
    out.insert(out.end(), data.begin(), data.end());
  }
  return out;
}

class Decoder {
 public:
  Decoder(const std::byte* data, std::size_t size) : data_(data), size_(size) {}
  bool u64(std::uint64_t& value) {
    if (remaining() < 8) return false;
    value = 0;
    for (unsigned index = 0; index < 8; ++index) {
      value |= static_cast<std::uint64_t>(std::to_integer<unsigned>(data_[offset_++])) << (index * 8);
    }
    return true;
  }
  bool u32(std::uint32_t& value) {
    if (remaining() < 4) return false;
    value = 0;
    for (unsigned index = 0; index < 4; ++index) {
      value |= static_cast<std::uint32_t>(std::to_integer<unsigned>(data_[offset_++])) << (index * 8);
    }
    return true;
  }
  template <typename T>
  bool integer(T& value) {
    std::uint64_t decoded = 0;
    if (!u64(decoded)) return false;
    value = static_cast<T>(decoded);
    return true;
  }
  bool bytes(std::size_t count, std::vector<std::byte>& value) {
    if (remaining() < count) return false;
    value.assign(data_ + offset_, data_ + offset_ + count);
    offset_ += count;
    return true;
  }
  bool string(std::size_t count, std::string& value) {
    if (remaining() < count) return false;
    value.assign(reinterpret_cast<const char*>(data_ + offset_), count);
    offset_ += count;
    return true;
  }
  std::size_t remaining() const { return size_ - offset_; }

 private:
  const std::byte* data_;
  std::size_t size_;
  std::size_t offset_{0};
};

bool decode_instrument(Decoder& decoder, Instrument& instrument) {
  return decoder.integer(instrument.id) && decoder.integer(instrument.tick_size) &&
         decoder.integer(instrument.lot_size) && decoder.integer(instrument.price_scale) &&
         decoder.integer(instrument.amount_scale) && decoder.integer(instrument.volume_multiple);
}

bool decode_order(Decoder& decoder, Order& order) {
  auto& command = order.command;
  return decoder.integer(command.event_time_ns) && decoder.integer(command.order_id) &&
         decoder.integer(command.instrument_id) && decoder.integer(command.owner_id) &&
         decoder.integer(command.strategy_id) && decoder.integer(command.side) &&
         decoder.integer(command.type) && decoder.integer(command.tif) &&
         decoder.integer(command.price) && decoder.integer(command.quantity) &&
         decoder.integer(command.max_slippage_ticks) && decoder.integer(order.filled_quantity) &&
         decoder.integer(order.leaves_quantity) && decoder.integer(order.canceled_quantity) &&
         decoder.integer(order.status);
}

bool decode_count(Decoder& decoder, std::size_t remaining, std::uint64_t& count) {
  return decoder.u64(count) && count <= remaining;
}

SnapshotLoadResult decode_snapshot(const std::vector<std::byte>& payload) {
  SnapshotLoadResult result;
  Decoder decoder(payload.data(), payload.size());
  std::uint32_t version = 0;
  std::uint64_t count = 0;
  if (!decoder.u32(version) || !decoder.u64(result.snapshot.book.next_event_seq) ||
      !decoder.u64(result.snapshot.book.next_trade_id) ||
      !decoder.u64(result.snapshot.input_sequence) ||
      !decoder.u64(result.snapshot.input_record_index)) {
    result.status = SnapshotStatus::Corrupt;
    result.error = "truncated snapshot header";
    return result;
  }
  result.snapshot.book.version = version;
  if (version != 1) {
    result.status = SnapshotStatus::VersionMismatch;
    result.error = "unsupported snapshot book version";
    return result;
  }
  if (!decode_count(decoder, decoder.remaining(), count)) {
    result.status = SnapshotStatus::Corrupt;
    return result;
  }
  for (std::uint64_t index = 0; index < count; ++index) {
    Instrument instrument;
    if (!decode_instrument(decoder, instrument)) {
      result.status = SnapshotStatus::Corrupt;
      return result;
    }
    result.snapshot.book.instruments.push_back(instrument);
  }
  if (!decode_count(decoder, decoder.remaining(), count)) {
    result.status = SnapshotStatus::Corrupt;
    return result;
  }
  for (std::uint64_t index = 0; index < count; ++index) {
    Order order;
    if (!decode_order(decoder, order)) {
      result.status = SnapshotStatus::Corrupt;
      return result;
    }
    result.snapshot.book.orders.push_back(order);
  }
  if (!decode_count(decoder, decoder.remaining(), count)) {
    result.status = SnapshotStatus::Corrupt;
    return result;
  }
  for (std::uint64_t index = 0; index < count; ++index) {
    OrderId id = 0;
    if (!decoder.u64(id)) {
      result.status = SnapshotStatus::Corrupt;
      return result;
    }
    result.snapshot.book.fifo_order_ids.push_back(id);
  }
  if (!decode_count(decoder, decoder.remaining(), count)) {
    result.status = SnapshotStatus::Corrupt;
    return result;
  }
  for (std::uint64_t index = 0; index < count; ++index) {
    std::uint64_t name_size = 0;
    std::uint64_t data_size = 0;
    std::string name;
    std::vector<std::byte> data;
    if (!decoder.u64(name_size) || name_size > decoder.remaining() ||
        !decoder.string(static_cast<std::size_t>(name_size), name) || !decoder.u64(data_size) ||
        data_size > decoder.remaining() || !decoder.bytes(static_cast<std::size_t>(data_size), data)) {
      result.status = SnapshotStatus::Corrupt;
      return result;
    }
    result.snapshot.extensions.emplace(std::move(name), std::move(data));
  }
  if (decoder.remaining() != 0) {
    result.status = SnapshotStatus::Corrupt;
    result.error = "trailing snapshot payload";
  }
  return result;
}

}  // namespace

void write_snapshot_atomic(const std::filesystem::path& path, const StateSnapshot& snapshot) {
  const auto payload = encode(snapshot);
  const auto temporary = path.string() + ".tmp";
  std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
  if (!stream) throw std::runtime_error("cannot open snapshot temporary file");
  stream.write(reinterpret_cast<const char*>(kMagic.data()), kMagic.size());
  std::array<std::byte, 16> header{};
  const std::uint32_t header_size = kHeaderSize;
  for (unsigned index = 0; index < 4; ++index) {
    header[index] = static_cast<std::byte>((kVersion >> (index * 8)) & 0xffU);
    header[4 + index] = static_cast<std::byte>((header_size >> (index * 8)) & 0xffU);
  }
  const std::uint64_t size = payload.size();
  const std::uint32_t checksum = crc32(payload.data(), payload.size());
  for (unsigned index = 0; index < 8; ++index) {
    header[8 + index] = static_cast<std::byte>((size >> (index * 8)) & 0xffU);
  }
  stream.write(reinterpret_cast<const char*>(header.data()), header.size());
  std::array<std::byte, 4> crc_bytes{};
  for (unsigned index = 0; index < 4; ++index) {
    crc_bytes[index] = static_cast<std::byte>((checksum >> (index * 8)) & 0xffU);
  }
  stream.write(reinterpret_cast<const char*>(crc_bytes.data()), crc_bytes.size());
  stream.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
  stream.flush();
  if (!stream) {
    stream.close();
    std::filesystem::remove(temporary);
    throw std::runtime_error("cannot write snapshot");
  }
  stream.close();
  std::filesystem::rename(temporary, path);
}

SnapshotLoadResult read_snapshot(const std::filesystem::path& path) {
  SnapshotLoadResult result;
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    result.status = SnapshotStatus::IoError;
    result.error = "cannot open snapshot";
    return result;
  }
  const std::vector<char> raw((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
  std::vector<std::byte> bytes(raw.size());
  std::transform(raw.begin(), raw.end(), bytes.begin(),
                 [](char value) { return static_cast<std::byte>(static_cast<unsigned char>(value)); });
  if (bytes.size() < kHeaderSize || !std::equal(kMagic.begin(), kMagic.end(), bytes.begin())) {
    result.status = SnapshotStatus::Corrupt;
    result.error = "invalid snapshot magic or header";
    return result;
  }
  auto load32 = [&](std::size_t offset) {
    std::uint32_t value = 0;
    for (unsigned index = 0; index < 4; ++index) {
      value |= static_cast<std::uint32_t>(std::to_integer<unsigned>(bytes[offset + index])) << (index * 8);
    }
    return value;
  };
  auto load64 = [&](std::size_t offset) {
    std::uint64_t value = 0;
    for (unsigned index = 0; index < 8; ++index) {
      value |= static_cast<std::uint64_t>(std::to_integer<unsigned>(bytes[offset + index])) << (index * 8);
    }
    return value;
  };
  if (load32(8) != kVersion) {
    result.status = SnapshotStatus::VersionMismatch;
    result.error = "unsupported snapshot file version";
    return result;
  }
  const std::uint64_t size = load64(16);
  if (load32(12) != kHeaderSize || size != bytes.size() - kHeaderSize ||
      size > std::numeric_limits<std::size_t>::max()) {
    result.status = SnapshotStatus::Corrupt;
    result.error = "snapshot length mismatch";
    return result;
  }
  const std::vector<std::byte> payload(bytes.begin() + static_cast<std::ptrdiff_t>(kHeaderSize), bytes.end());
  if (crc32(payload.data(), payload.size()) != load32(24)) {
    result.status = SnapshotStatus::Corrupt;
    result.error = "snapshot CRC mismatch";
    return result;
  }
  return decode_snapshot(payload);
}

}  // namespace sim

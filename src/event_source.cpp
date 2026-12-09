#include "sim/event_source.h"
#include "sim/full_book.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <limits>
#include <stdexcept>

namespace sim {
namespace {

constexpr std::array<std::byte, 8> kMagic = {std::byte{'P'}, std::byte{'3'}, std::byte{'E'},
  std::byte{'V'}, std::byte{'L'}, std::byte{'O'}, std::byte{'G'}, std::byte{'1'}};
constexpr std::uint32_t kVersion = 1;
constexpr std::uint32_t kFileHeaderSize = 16;
constexpr std::size_t kMaxEventBytes = 2048;
constexpr std::uint64_t kNoLimit = std::numeric_limits<std::uint64_t>::max();

void put16(std::vector<std::byte>& out, std::uint16_t value) {
  for (unsigned index = 0; index < 2; ++index) {
    out.push_back(static_cast<std::byte>((value >> (index * 8)) & 0xffU));
  }
}

void put64(std::vector<std::byte>& out, std::uint64_t value) {
  for (unsigned index = 0; index < 8; ++index) {
    out.push_back(static_cast<std::byte>((value >> (index * 8)) & 0xffU));
  }
}

template <typename T>
void put(std::vector<std::byte>& out, T value) {
  put64(out, static_cast<std::uint64_t>(value));
}

struct Encoder {
  std::vector<std::byte> bytes;
  template <typename T>
  void value(const T& input) { put(bytes, input); }
};

class Decoder {
 public:
  Decoder(std::span<const std::byte> bytes) : bytes_(bytes) {}
  bool u16(std::uint16_t& value) {
    if (remaining() < 2) return false;
    std::uint32_t decoded = 0;
    for (unsigned index = 0; index < 2; ++index) {
      decoded |= static_cast<std::uint32_t>(std::to_integer<unsigned>(bytes_[offset_++])) << (index * 8);
    }
    value = static_cast<std::uint16_t>(decoded);
    return true;
  }
  bool u64(std::uint64_t& value) {
    if (remaining() < 8) return false;
    value = 0;
    for (unsigned index = 0; index < 8; ++index) {
      value |= static_cast<std::uint64_t>(std::to_integer<unsigned>(bytes_[offset_++])) << (index * 8);
    }
    return true;
  }
  template <typename T>
  bool value(T& output) {
    std::uint64_t decoded = 0;
    if (!u64(decoded)) return false;
    output = static_cast<T>(decoded);
    return true;
  }
  std::size_t remaining() const { return bytes_.size() - offset_; }

 private:
  std::span<const std::byte> bytes_;
  std::size_t offset_{0};
};

void encode_quote(Encoder& encoder, const MarketData& market) {
  encoder.value(market.instrument_id);
  encoder.value(market.kind);
  encoder.value(market.quote.depth);
  for (std::size_t index = 0; index < kMaxDepth; ++index) {
    encoder.value(market.quote.bid_prices[index]);
    encoder.value(market.quote.ask_prices[index]);
    encoder.value(market.quote.bid_quantities[index]);
    encoder.value(market.quote.ask_quantities[index]);
  }
  encoder.value(market.quote.last_price);
  encoder.value(market.trade.price);
  encoder.value(market.trade.quantity);
}

bool decode_quote(Decoder& decoder, MarketData& market) {
  if (!decoder.value(market.instrument_id) || !decoder.value(market.kind) ||
      !decoder.value(market.quote.depth) || market.quote.depth > kMaxDepth) {
    return false;
  }
  for (std::size_t index = 0; index < kMaxDepth; ++index) {
    if (!decoder.value(market.quote.bid_prices[index]) ||
        !decoder.value(market.quote.ask_prices[index]) ||
        !decoder.value(market.quote.bid_quantities[index]) ||
        !decoder.value(market.quote.ask_quantities[index])) {
      return false;
    }
  }
  return decoder.value(market.quote.last_price) && decoder.value(market.trade.price) &&
         decoder.value(market.trade.quantity);
}

void write32(std::ostream& stream, std::uint32_t value) {
  std::array<std::byte, 4> bytes{};
  for (unsigned index = 0; index < 4; ++index) {
    bytes[index] = static_cast<std::byte>((value >> (index * 8)) & 0xffU);
  }
  stream.write(reinterpret_cast<const char*>(bytes.data()), 4);
}

bool read_exact(std::istream& stream, std::byte* output, std::size_t size) {
  stream.read(reinterpret_cast<char*>(output), static_cast<std::streamsize>(size));
  return static_cast<std::size_t>(stream.gcount()) == size;
}

std::uint32_t load32(const std::array<std::byte, 8>& header, std::size_t offset) {
  std::uint32_t value = 0;
  for (unsigned index = 0; index < 4; ++index) {
    value |= static_cast<std::uint32_t>(std::to_integer<unsigned>(header[offset + index])) << (index * 8);
  }
  return value;
}

}  // namespace

const char* to_string(SourceStatus status) {
  switch (status) {
    case SourceStatus::Ok: return "ok";
    case SourceStatus::End: return "end";
    case SourceStatus::IncompleteTail: return "incomplete_tail";
    case SourceStatus::CorruptRecord: return "corrupt_record";
    case SourceStatus::IoError: return "io_error";
    case SourceStatus::Unavailable: return "unavailable";
    case SourceStatus::Overrun: return "overrun";
    case SourceStatus::Gap: return "gap";
    case SourceStatus::VersionMismatch: return "version_mismatch";
    case SourceStatus::Invalid: return "invalid";
  }
  return "unknown";
}

std::uint32_t event_crc32(std::span<const std::byte> bytes) {
  std::uint32_t crc = 0xffffffffU;
  for (const auto byte : bytes) {
    crc ^= std::to_integer<std::uint32_t>(byte);
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1) ^ ((crc & 1U) != 0 ? 0xedb88320U : 0U);
    }
  }
  return crc ^ 0xffffffffU;
}

std::vector<std::byte> encode_event(const InputEvent& event) {
  Encoder encoder;
  encoder.value(event.event_time_ns);
  put16(encoder.bytes, event.source_id);
  encoder.value(event.source_sequence);
  encoder.value(event.record_index);
  encoder.value(event.local_sequence);
  if (const auto* command = std::get_if<NewOrder>(&event.payload)) {
    encoder.value(std::uint64_t{1});
    encoder.value(command->event_time_ns);
    encoder.value(command->order_id);
    encoder.value(command->instrument_id);
    encoder.value(command->owner_id);
    encoder.value(command->strategy_id);
    encoder.value(command->side);
    encoder.value(command->type);
    encoder.value(command->tif);
    encoder.value(command->price);
    encoder.value(command->quantity);
    encoder.value(command->max_slippage_ticks);
  } else if (const auto* cancel = std::get_if<CancelOrder>(&event.payload)) {
    encoder.value(std::uint64_t{2});
    encoder.value(cancel->event_time_ns);
    encoder.value(cancel->order_id);
  } else {
    encoder.value(std::uint64_t{3});
    encode_quote(encoder, std::get<MarketData>(event.payload));
  }
  return encoder.bytes;
}

bool decode_event(std::span<const std::byte> bytes, InputEvent& event, std::string* error) {
  Decoder decoder(bytes);
  std::uint64_t kind = 0;
  InputEvent decoded;
  if (!decoder.value(decoded.event_time_ns) || !decoder.u16(decoded.source_id) ||
      !decoder.value(decoded.source_sequence) || !decoder.value(decoded.record_index) ||
      !decoder.value(decoded.local_sequence) || !decoder.u64(kind)) {
    if (error != nullptr) *error = "truncated event";
    return false;
  }
  if (kind == 1) {
    NewOrder command;
    if (!decoder.value(command.event_time_ns) || !decoder.value(command.order_id) ||
        !decoder.value(command.instrument_id) || !decoder.value(command.owner_id) ||
        !decoder.value(command.strategy_id) || !decoder.value(command.side) ||
        !decoder.value(command.type) || !decoder.value(command.tif) || !decoder.value(command.price) ||
        !decoder.value(command.quantity) || !decoder.value(command.max_slippage_ticks)) {
      if (error != nullptr) *error = "truncated new order";
      return false;
    }
    decoded.payload = command;
  } else if (kind == 2) {
    CancelOrder cancel;
    if (!decoder.value(cancel.event_time_ns) || !decoder.value(cancel.order_id)) {
      if (error != nullptr) *error = "truncated cancel";
      return false;
    }
    decoded.payload = cancel;
  } else if (kind == 3) {
    MarketData market;
    if (!decode_quote(decoder, market) ||
        (market.kind != MarketData::Kind::Quote && market.kind != MarketData::Kind::Trade)) {
      if (error != nullptr) *error = "invalid market data";
      return false;
    }
    decoded.payload = market;
  } else {
    if (error != nullptr) *error = "unknown event kind";
    return false;
  }
  if (decoder.remaining() != 0) {
    if (error != nullptr) *error = "trailing event bytes";
    return false;
  }
  event = decoded;
  return true;
}

std::uint64_t event_stream_hash(std::span<const InputEvent> events) {
  std::uint64_t hash = 1469598103934665603ULL;
  for (const auto& event : events) {
    const auto encoded = encode_event(event);
    const std::uint64_t size = encoded.size();
    hash = hash_bytes(hash, &size, sizeof(size));
    hash = hash_bytes(hash, encoded.data(), encoded.size());
  }
  return hash;
}

struct DiskLogWriter::Impl {
  explicit Impl(const std::filesystem::path& path) : stream(path, std::ios::binary | std::ios::trunc) {
    if (stream) {
      stream.write(reinterpret_cast<const char*>(kMagic.data()), kMagic.size());
      write32(stream, kVersion);
      write32(stream, kFileHeaderSize);
      stream.flush();
    }
  }
  std::ofstream stream;
  std::uint64_t last_sequence{0};
  bool closed{false};
};

DiskLogWriter::DiskLogWriter(const std::filesystem::path& path) : impl_(std::make_unique<Impl>(path)) {
  if (!impl_->stream) error_ = "cannot open event log";
}

DiskLogWriter::~DiskLogWriter() { close(); }

bool DiskLogWriter::append(const InputEvent& event) {
  if (impl_->closed || !error_.empty()) return false;
  if (event.local_sequence == 0 || (impl_->last_sequence != 0 &&
                                    event.local_sequence != impl_->last_sequence + 1)) {
    error_ = "non-contiguous event sequence";
    return false;
  }
  const auto encoded = encode_event(event);
  if (encoded.empty() || encoded.size() > kMaxEventBytes ||
      encoded.size() > std::numeric_limits<std::uint32_t>::max()) {
    error_ = "invalid encoded event size";
    return false;
  }
  write32(impl_->stream, static_cast<std::uint32_t>(encoded.size()));
  write32(impl_->stream, event_crc32(encoded));
  impl_->stream.write(reinterpret_cast<const char*>(encoded.data()),
                      static_cast<std::streamsize>(encoded.size()));
  if (!impl_->stream) {
    error_ = "event log write failed";
    return false;
  }
  impl_->last_sequence = event.local_sequence;
  return true;
}

bool DiskLogWriter::close() {
  if (impl_->closed) return error_.empty();
  impl_->closed = true;
  impl_->stream.flush();
  if (!impl_->stream && error_.empty()) error_ = "event log flush failed";
  impl_->stream.close();
  return error_.empty();
}

struct DiskReplaySource::Impl {
  Impl(const std::filesystem::path& path, std::uint64_t from, std::uint64_t to)
      : stream(path, std::ios::binary), from(from), to(to == 0 ? kNoLimit : to) {
    std::array<std::byte, 16> header{};
    if (!stream) {
      initial_status = SourceStatus::Unavailable;
      error = "cannot open event log";
      return;
    }
    if (!read_exact(stream, header.data(), header.size())) {
      initial_status = SourceStatus::IncompleteTail;
      error = "incomplete event log header";
      return;
    }
    std::array<std::byte, 8> magic{};
    std::copy_n(header.begin(), 8, magic.begin());
    if (!std::equal(kMagic.begin(), kMagic.end(), magic.begin())) {
      initial_status = SourceStatus::CorruptRecord;
      error = "invalid event log magic";
      return;
    }
    std::array<std::byte, 8> version_bytes{};
    std::copy_n(header.begin() + 8, 8, version_bytes.begin());
    if (load32(version_bytes, 0) != kVersion) {
      initial_status = SourceStatus::VersionMismatch;
      error = "unsupported event log version";
      return;
    }
    if (load32(version_bytes, 4) != kFileHeaderSize) {
      initial_status = SourceStatus::CorruptRecord;
      error = "invalid event log header size";
    }
  }

  std::ifstream stream;
  std::uint64_t from;
  std::uint64_t to;
  std::uint64_t expected{0};
  SourceStatus initial_status{SourceStatus::Ok};
  std::string error;
};

DiskReplaySource::DiskReplaySource(const std::filesystem::path& path, std::uint64_t from,
                                   std::uint64_t to)
    : impl_(std::make_unique<Impl>(path, from, to)) {}
DiskReplaySource::~DiskReplaySource() = default;

SourceResult DiskReplaySource::next() {
  SourceResult result;
  if (impl_->initial_status != SourceStatus::Ok) {
    result.status = impl_->initial_status;
    result.error = impl_->error;
    return result;
  }
  if (impl_->expected > 1 && impl_->expected - 1 >= impl_->to) {
    result.status = SourceStatus::End;
    return result;
  }
  while (true) {
    std::array<std::byte, 8> header{};
    impl_->stream.read(reinterpret_cast<char*>(header.data()), header.size());
    const auto read = impl_->stream.gcount();
    if (read == 0 && impl_->stream.eof()) {
      result.status = SourceStatus::End;
      return result;
    }
    if (read != static_cast<std::streamsize>(header.size())) {
      result.status = SourceStatus::IncompleteTail;
      result.error = "incomplete record header";
      return result;
    }
    const std::uint32_t length = load32(header, 0);
    const std::uint32_t expected_crc = load32(header, 4);
    if (length == 0 || length > kMaxEventBytes) {
      result.status = SourceStatus::CorruptRecord;
      result.error = "invalid record length";
      return result;
    }
    std::vector<std::byte> bytes(length);
    if (!read_exact(impl_->stream, bytes.data(), bytes.size())) {
      result.status = SourceStatus::IncompleteTail;
      result.error = "incomplete record payload";
      return result;
    }
    if (event_crc32(bytes) != expected_crc) {
      result.status = SourceStatus::CorruptRecord;
      result.error = "record CRC mismatch";
      return result;
    }
    InputEvent event;
    if (!decode_event(bytes, event, &result.error)) {
      result.status = SourceStatus::CorruptRecord;
      return result;
    }
    if (impl_->expected == 0) {
      impl_->expected = event.local_sequence;
      if (impl_->from != 0 && impl_->from < impl_->expected) {
        result.status = SourceStatus::Gap;
        result.error = "requested range precedes first record";
        return result;
      }
    }
    if (event.local_sequence == 0 || event.local_sequence != impl_->expected) {
      result.status = SourceStatus::Gap;
      result.error = "non-contiguous record sequence";
      return result;
    }
    ++impl_->expected;
    if (event.local_sequence > impl_->to) {
      result.status = SourceStatus::End;
      return result;
    }
    if ((impl_->from == 0 || event.local_sequence >= impl_->from) &&
        event.local_sequence <= impl_->to) {
      result.status = SourceStatus::Ok;
      result.event = std::move(event);
      return result;
    }
  }
}

ExportResult export_shm(const std::string& name, std::uint64_t from, std::uint64_t to,
                        const std::filesystem::path& output) {
  ExportResult result;
  ShmReplaySource source(name, from, to);
  result.from_sequence = source.from_sequence();
  result.to_sequence = source.to_sequence();
  const auto temporary = output.string() + ".tmp";
  bool success = false;
  {
    DiskLogWriter writer(temporary);
    while (true) {
      auto item = source.next();
      if (item.status == SourceStatus::End) break;
      if (item.status != SourceStatus::Ok) {
        result.error = std::string(to_string(item.status)) + ": " + item.error;
        break;
      }
      const auto encoded = encode_event(item.event);
      const std::uint64_t size = encoded.size();
      result.hash = hash_bytes(result.hash, &size, sizeof(size));
      result.hash = hash_bytes(result.hash, encoded.data(), encoded.size());
      if (!writer.append(item.event)) {
        result.error = writer.error();
        break;
      }
      ++result.count;
    }
    const bool closed = writer.close();
    success = result.error.empty() && closed;
    if (!closed && result.error.empty()) result.error = writer.error();
  }
  if (!success) {
    std::error_code ignored;
    std::filesystem::remove(temporary, ignored);
    return result;
  }
  std::error_code error;
  std::filesystem::rename(temporary, output, error);
  if (error) {
    std::filesystem::remove(temporary);
    result.error = "atomic output rename failed: " + error.message();
    return result;
  }
  result.ok = true;
  return result;
}

}  // namespace sim

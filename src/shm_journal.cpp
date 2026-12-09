#include "sim/event_source.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <new>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace sim {
namespace {

constexpr std::array<std::byte, 8> kShmMagic = {std::byte{'P'}, std::byte{'3'}, std::byte{'S'},
  std::byte{'H'}, std::byte{'M'}, std::byte{'J'}, std::byte{'0'}, std::byte{'1'}};
constexpr std::uint32_t kShmVersion = 1;
constexpr std::size_t kSlotBytes = 2048;

struct alignas(64) ShmHeader {
  std::array<std::byte, 8> magic{};
  std::uint32_t version{0};
  std::uint32_t header_size{0};
  std::uint32_t slot_bytes{0};
  std::uint32_t state{0};
  std::uint64_t slots{0};
  std::atomic<std::uint64_t> committed{0};
  std::atomic<std::uint64_t> oldest{1};
  std::atomic<std::uint32_t> lifecycle{0};
  std::uint32_t reserved{0};
};

struct SlotHeader {
  std::atomic<std::uint64_t> sequence{0};
  std::atomic<std::int64_t> event_time_ns{0};
  std::atomic<std::uint32_t> length{0};
  std::atomic<std::uint32_t> crc{0};
};
constexpr std::size_t kPayloadBytes = kSlotBytes - sizeof(SlotHeader);
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(std::atomic<unsigned char>::is_always_lock_free);
static_assert(sizeof(std::atomic<unsigned char>) == 1);

std::string normalize_name(const std::string& name) {
  if (name.empty() || name == "/" || name.find('/', 1) != std::string::npos ||
      name.find_first_not_of('/') == std::string::npos) {
    return {};
  }
  return name.front() == '/' ? name : "/" + name;
}

std::byte* slot_at(std::byte* base, std::uint64_t slots, std::uint64_t sequence) {
  const auto index = static_cast<std::size_t>((sequence - 1) % slots);
  return base + sizeof(ShmHeader) + index * kSlotBytes;
}

std::size_t mapping_size(std::uint64_t slots) {
  return sizeof(ShmHeader) + static_cast<std::size_t>(slots) * kSlotBytes;
}

bool valid_header(const ShmHeader& header, std::size_t size) {
  return std::equal(kShmMagic.begin(), kShmMagic.end(), header.magic.begin()) &&
         header.version == kShmVersion && header.header_size == sizeof(ShmHeader) &&
         header.slot_bytes == kSlotBytes && header.slots >= 2 && header.slots <= 1000000 &&
         mapping_size(header.slots) == size;
}

}  // namespace

struct ShmJournalWriter::Impl {
  int fd{-1};
  std::byte* base{nullptr};
  std::size_t size{0};
  ShmHeader* header{nullptr};
  std::string name;

  ~Impl() {
    if (base != nullptr) ::munmap(base, size);
    if (fd >= 0) ::close(fd);
  }
};

ShmJournalWriter::ShmJournalWriter(const std::string& name, std::uint64_t slots)
    : impl_(std::make_unique<Impl>()) {
  impl_->name = normalize_name(name);
  if (impl_->name.empty() || slots < 2 || slots > 1000000) {
    error_ = "invalid shared memory name or slot count";
    return;
  }
  impl_->size = mapping_size(slots);
  impl_->fd = ::shm_open(impl_->name.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
  if (impl_->fd < 0) {
    error_ = "shm_open create failed: " + std::string(std::strerror(errno));
    return;
  }
  bool complete = false;
  if (::ftruncate(impl_->fd, static_cast<off_t>(impl_->size)) == 0) {
    void* mapped = ::mmap(nullptr, impl_->size, PROT_READ | PROT_WRITE, MAP_SHARED, impl_->fd, 0);
    if (mapped != MAP_FAILED) {
      impl_->base = static_cast<std::byte*>(mapped);
      impl_->header = new (impl_->base) ShmHeader;
      std::copy(kShmMagic.begin(), kShmMagic.end(), impl_->header->magic.begin());
      impl_->header->version = kShmVersion;
      impl_->header->header_size = sizeof(ShmHeader);
      impl_->header->slot_bytes = kSlotBytes;
      impl_->header->slots = slots;
      impl_->header->state = 1;
      impl_->header->lifecycle.store(1, std::memory_order_release);
      for (std::uint64_t index = 0; index < slots; ++index) {
        auto* slot = impl_->base + sizeof(ShmHeader) + static_cast<std::size_t>(index) * kSlotBytes;
        new (slot) SlotHeader;
        for (std::size_t byte = 0; byte < kPayloadBytes; ++byte) {
          new (slot + sizeof(SlotHeader) + byte) std::atomic<unsigned char>{0};
        }
      }
      complete = true;
    } else {
      error_ = "mmap writer failed";
    }
  } else {
    error_ = "ftruncate shared memory failed";
  }
  if (!complete) {
    if (error_.empty()) error_ = "shared memory initialization failed";
    unlink(impl_->name);
  }
}

ShmJournalWriter::~ShmJournalWriter() { close(); }

bool ShmJournalWriter::publish(const InputEvent& event) {
  if (impl_->header == nullptr || !error_.empty() ||
      impl_->header->lifecycle.load(std::memory_order_acquire) != 1) {
    if (error_.empty()) error_ = "shared memory writer is closed";
    return false;
  }
  const std::uint64_t sequence = impl_->header->committed.load(std::memory_order_relaxed) + 1;
  InputEvent committed = event;
  committed.local_sequence = sequence;
  const auto encoded = encode_event(committed);
  if (encoded.size() > kPayloadBytes || encoded.size() > std::numeric_limits<std::uint32_t>::max()) {
    error_ = "event exceeds shared memory slot";
    return false;
  }
  auto* raw = slot_at(impl_->base, impl_->header->slots, sequence);
  auto* slot = reinterpret_cast<SlotHeader*>(raw);
  slot->sequence.store(0, std::memory_order_release);
  slot->event_time_ns.store(committed.event_time_ns, std::memory_order_relaxed);
  slot->length.store(static_cast<std::uint32_t>(encoded.size()), std::memory_order_relaxed);
  slot->crc.store(event_crc32(encoded), std::memory_order_relaxed);
  for (std::size_t index = 0; index < encoded.size(); ++index) {
    reinterpret_cast<std::atomic<unsigned char>*>(raw + sizeof(SlotHeader) + index)
        ->store(static_cast<unsigned char>(std::to_integer<unsigned>(encoded[index])),
                std::memory_order_relaxed);
  }
  slot->sequence.store(sequence, std::memory_order_release);
  const std::uint64_t oldest = sequence >= impl_->header->slots
                                   ? sequence - impl_->header->slots + 1
                                   : 1;
  impl_->header->oldest.store(oldest, std::memory_order_release);
  impl_->header->committed.store(sequence, std::memory_order_release);
  return true;
}

void ShmJournalWriter::close() {
  if (impl_->header != nullptr) {
    impl_->header->lifecycle.store(2, std::memory_order_release);
  }
}

std::uint64_t ShmJournalWriter::committed_sequence() const {
  return impl_->header == nullptr ? 0 : impl_->header->committed.load(std::memory_order_acquire);
}

std::uint64_t ShmJournalWriter::oldest_sequence() const {
  return impl_->header == nullptr ? 0 : impl_->header->oldest.load(std::memory_order_acquire);
}

bool ShmJournalWriter::unlink(const std::string& name) {
  const auto normalized = normalize_name(name);
  return !normalized.empty() && ::shm_unlink(normalized.c_str()) == 0;
}

struct ShmReplaySource::Impl {
  int fd{-1};
  std::byte* base{nullptr};
  std::size_t size{0};
  ShmHeader* header{nullptr};
  std::uint64_t from{1};
  std::uint64_t to{0};
  std::uint64_t next_sequence{1};
  SourceStatus initial_status{SourceStatus::Ok};
  std::string error;

  ~Impl() {
    if (base != nullptr) ::munmap(base, size);
    if (fd >= 0) ::close(fd);
  }
};

ShmReplaySource::ShmReplaySource(const std::string& name, std::uint64_t from, std::uint64_t to)
    : impl_(std::make_unique<Impl>()) {
  const auto normalized = normalize_name(name);
  if (normalized.empty()) {
    impl_->initial_status = SourceStatus::Invalid;
    impl_->error = "invalid shared memory name";
    return;
  }
  impl_->fd = ::shm_open(normalized.c_str(), O_RDONLY, 0);
  if (impl_->fd < 0) {
    impl_->initial_status = SourceStatus::Unavailable;
    impl_->error = "shared memory journal is unavailable";
    return;
  }
  struct stat status {};
  if (::fstat(impl_->fd, &status) != 0 || status.st_size < static_cast<off_t>(sizeof(ShmHeader))) {
    impl_->initial_status = SourceStatus::CorruptRecord;
    impl_->error = "invalid shared memory size";
    return;
  }
  impl_->size = static_cast<std::size_t>(status.st_size);
  void* mapped = ::mmap(nullptr, impl_->size, PROT_READ, MAP_SHARED, impl_->fd, 0);
  if (mapped == MAP_FAILED) {
    impl_->initial_status = SourceStatus::Unavailable;
    impl_->error = "cannot map shared memory journal";
    return;
  }
  impl_->base = static_cast<std::byte*>(mapped);
  impl_->header = reinterpret_cast<ShmHeader*>(impl_->base);
  if (impl_->header->version != kShmVersion) {
    impl_->initial_status = SourceStatus::VersionMismatch;
    impl_->error = "unsupported shared memory version";
    return;
  }
  if (!valid_header(*impl_->header, impl_->size)) {
    impl_->initial_status = SourceStatus::CorruptRecord;
    impl_->error = "invalid shared memory header";
    return;
  }
  const std::uint64_t high = impl_->header->committed.load(std::memory_order_acquire);
  const std::uint64_t oldest = impl_->header->oldest.load(std::memory_order_acquire);
  impl_->to = to == 0 ? high : to;
  impl_->from = from == 0 ? (high == 0 ? 1 : oldest) : from;
  impl_->next_sequence = impl_->from;
  if (impl_->from < oldest && impl_->from <= high) {
    impl_->initial_status = SourceStatus::Overrun;
    impl_->error = "requested sequence has been overwritten";
  } else if (high != 0 && (impl_->from > high || impl_->to > high || impl_->from > impl_->to)) {
    impl_->initial_status = SourceStatus::Gap;
    impl_->error = "requested range is not fully committed";
  }
}

ShmReplaySource::~ShmReplaySource() = default;
std::uint64_t ShmReplaySource::from_sequence() const { return impl_->from; }
std::uint64_t ShmReplaySource::to_sequence() const { return impl_->to; }

SourceResult ShmReplaySource::next() {
  SourceResult result;
  if (impl_->initial_status != SourceStatus::Ok) {
    result.status = impl_->initial_status;
    result.error = impl_->error;
    return result;
  }
  if (impl_->header->committed.load(std::memory_order_acquire) == 0 || impl_->next_sequence > impl_->to) {
    result.status = SourceStatus::End;
    return result;
  }
  const std::uint64_t sequence = impl_->next_sequence;
  if (sequence < impl_->header->oldest.load(std::memory_order_acquire)) {
    result.status = SourceStatus::Overrun;
    result.error = "reader was overrun before slot read";
    return result;
  }
  auto* raw = slot_at(impl_->base, impl_->header->slots, sequence);
  auto* slot = reinterpret_cast<SlotHeader*>(raw);
  if (slot->sequence.load(std::memory_order_acquire) != sequence) {
    result.status = SourceStatus::Overrun;
    result.error = "slot sequence mismatch before read";
    return result;
  }
  const std::uint32_t length = slot->length.load(std::memory_order_relaxed);
  const std::uint32_t crc = slot->crc.load(std::memory_order_relaxed);
  const std::int64_t event_time = slot->event_time_ns.load(std::memory_order_relaxed);
  if (length == 0 || length > kPayloadBytes) {
    result.status = SourceStatus::CorruptRecord;
    result.error = "invalid shared memory frame length";
    return result;
  }
  std::vector<std::byte> bytes(length);
  for (std::size_t index = 0; index < length; ++index) {
    bytes[index] = static_cast<std::byte>(
        reinterpret_cast<std::atomic<unsigned char>*>(raw + sizeof(SlotHeader) + index)
            ->load(std::memory_order_relaxed));
  }
  if (slot->sequence.load(std::memory_order_acquire) != sequence ||
      sequence < impl_->header->oldest.load(std::memory_order_acquire)) {
    result.status = SourceStatus::Overrun;
    result.error = "slot changed during read";
    return result;
  }
  if (event_crc32(bytes) != crc) {
    result.status = SourceStatus::CorruptRecord;
    result.error = "shared memory frame CRC mismatch";
    return result;
  }
  InputEvent event;
  if (!decode_event(bytes, event, &result.error)) {
    result.status = SourceStatus::CorruptRecord;
    return result;
  }
  if (event.local_sequence != sequence || event.event_time_ns != event_time) {
    result.status = SourceStatus::Gap;
    result.error = "frame identity mismatch";
    return result;
  }
  ++impl_->next_sequence;
  result.status = SourceStatus::Ok;
  result.event = std::move(event);
  return result;
}

}  // namespace sim

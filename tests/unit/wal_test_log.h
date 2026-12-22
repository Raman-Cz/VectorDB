// Helpers for the tests of the log. The bytes of headers and groups are written here a second
// time, from the format table and with the plain checksum, so that a change of the format by
// accident fails a test. The forged groups of the hostile tests come from here too.
#pragma once

#include <algorithm>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "base/checksum.h"
#include "base/plant.h"
#include "fs/sim_fs.h"
#include "test_util.h"
#include "wal/wal.h"

namespace vw::test {

inline constexpr uint64_t kBlock = 4096;

// The debug build with the memory checker is about 60 times slower. There, the tests that try
// everything take a sample, and the random tests take fewer seeds. The fast build does it all.
#if defined(NDEBUG)
inline constexpr bool kSample = false;
#else
inline constexpr bool kSample = true;
#endif
inline uint64_t seeds(uint64_t all) { return kSample ? all / 4 : all; }

inline wal::Identity sample_identity() {
  wal::Identity identity{};
  for (size_t i = 0; i < 16; ++i) {
    identity.database_id[i] = static_cast<uint8_t>(i + 1);
    identity.secret[i] = static_cast<uint8_t>(200 - i);
  }
  return identity;
}

// Bytes that differ from place to place, so that a wrong position is seen.
inline Bytes pattern(size_t size, uint64_t seed) {
  std::mt19937_64 random(seed);
  Bytes out(size);
  for (uint8_t& byte : out) byte = static_cast<uint8_t>(random());
  return out;
}

inline Bytes raw_header(uint64_t number, uint64_t epoch, uint64_t first_group,
                        const wal::Identity& identity = sample_identity()) {
  ByteWriter out;
  out.put_bytes(as_bytes("vecwellL"));
  out.put(uint32_t{1});
  out.put(uint32_t{0});
  out.put(uint32_t{0});
  out.put(uint32_t{0});
  out.put_bytes(identity.database_id);
  out.put(number);
  out.put(epoch);
  out.put(first_group);
  out.put_bytes(identity.secret);
  out.pad_to(kBlock);
  out.patch(kBlock - 4, crc32c_portable(out.span().first(kBlock - 4)));
  return out.take();
}
// Writes a correct checksum again after a test has changed a field of the file header.
inline void repair_header(Bytes& file) {
  const uint32_t checksum = crc32c_portable(ByteSpan(file).first(kBlock - 4));
  std::memcpy(file.data() + kBlock - 4, &checksum, sizeof checksum);
}

// Where a group stands: the proof covers it.
struct Spot {
  uint64_t file;
  uint64_t at;
};
// Writes a correct proof and checksum again after a test has changed a field of a group. `group`
// ends with its payload. The fields are at the bytes 8 to 55, the proof at 56, the checksum at 4.
inline void repair_group(const Spot& spot, std::span<uint8_t> group, const wal::Identity& identity = sample_identity()) {
  ByteWriter covered;
  covered.put_bytes(group.subspan(8, 48));
  covered.put(spot.file);
  covered.put(spot.at);
  const uint64_t proof = siphash(covered.span(), identity.secret);
  std::memcpy(group.data() + 56, &proof, sizeof proof);
  const uint32_t checksum = crc32c_portable(group.subspan(8));
  std::memcpy(group.data() + 4, &checksum, sizeof checksum);
}

// The group without the zeros behind it.
inline Bytes raw_group(const Spot& spot, const wal::GroupHeader& header, ByteSpan payload) {
  ByteWriter out;
  out.put_bytes(as_bytes("vwlg"));
  out.put(uint32_t{0});
  out.put(static_cast<uint32_t>(payload.size()));
  out.put(header.count);
  out.put(header.epoch);
  out.put(header.group);
  out.put(header.first_seq);
  out.put(header.durable_group);
  out.put(header.time_ms);
  out.put(uint64_t{0});
  out.put_bytes(payload);
  Bytes group = out.take();
  repair_group(spot, group);
  return group;
}

// Only the first 64 bytes of a group: any length, and a proof that is correct.
inline Bytes raw_claim(const Spot& spot, uint32_t length) {
  Bytes claim = raw_group(spot, {1, 3, 9, 9, 8, 1}, {});
  std::memcpy(claim.data() + 8, &length, sizeof length);
  repair_group(spot, claim);
  return claim;
}

// A log file that a test builds by hand, with any numbers it likes.
class Image {
 public:
  Image(uint64_t number, uint64_t epoch, uint64_t first_group)
      : number_(number), epoch_(epoch), bytes_(raw_header(number, epoch, first_group)) {}
  Image& group(uint64_t group, uint64_t durable, const Bytes& payload = bytes_of("payload")) {
    return group_of_epoch(epoch_, group, durable, payload);
  }
  Image& group_of_epoch(uint64_t epoch, uint64_t group, uint64_t durable, const Bytes& payload = bytes_of("payload")) {
    return add(raw_group(next(), {1, epoch, group, group * 10, durable, 5}, payload));
  }
  // Any bytes, and zeros up to the next block.
  Image& add(const Bytes& bytes) {
    starts_.push_back(bytes_.size());
    bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
    bytes_.resize((bytes_.size() + kBlock - 1) / kBlock * kBlock);
    return *this;
  }
  // Damages the first block of the group with this index.
  Image& damage(size_t index) {
    bytes_[starts_.at(index) + 20] ^= 1;
    return *this;
  }
  Image& damage_header() {
    bytes_[100] ^= 1;
    return *this;
  }
  Image& cut(uint64_t size) {
    bytes_.resize(size);
    return *this;
  }
  uint64_t number() const { return number_; }
  Spot next() const { return {number_, bytes_.size()}; }  // where the next group will stand
  uint64_t start(size_t index) const { return starts_.at(index); }
  const Bytes& bytes() const { return bytes_; }

 private:
  uint64_t number_;
  uint64_t epoch_;
  Bytes bytes_;
  std::vector<uint64_t> starts_;
};

struct Read {
  Status status;
  wal::LogReport report;
  std::vector<wal::GroupHeader> headers;
  std::vector<Bytes> payloads;
  std::vector<uint64_t> numbers() const {
    std::vector<uint64_t> out;
    for (const auto& h : headers) out.push_back(h.group);
    return out;
  }
  // The reason is part of the check. A test that only expects "damaged" can pass for a wrong reason.
  bool refused(const std::string& reason) const {
    return status.code() == Code::kDamaged && status.message().find(reason) != std::string::npos;
  }
};

inline Read read_folder(Fs& fs, uint64_t oldest, uint64_t first_group, uint64_t safe_group,
                        const std::string& folder = "db", const wal::Identity& identity = sample_identity()) {
  Read read;
  auto result = wal::read_logs(fs, folder, identity, oldest, first_group, safe_group,
                               [&](const wal::GroupHeader& header, ByteSpan payload) {
                                 read.headers.push_back(header);
                                 read.payloads.emplace_back(payload.begin(), payload.end());
                                 return Status();
                               });
  read.status = result.status();
  if (result.ok()) read.report = std::move(result).value();
  return read;
}

// Passes the result on if the log was read to its end.
inline Read nothing_dropped(const Read& read) {
  REQUIRE_OK(read.status);
  CHECK(read.report.dropped_file.empty());
  CHECK(read.report.dropped_bytes == 0);
  return read;
}

// A simulated disk with the folder "db".
class Disk {
 public:
  explicit Disk(uint64_t seed = 1) : fs(seed) {
    REQUIRE_OK(fs.create_folder("db"));
    REQUIRE_OK(fs.sync_folder("."));
  }
  void put(const std::string& name, const Bytes& bytes) {
    auto file = must(fs.create("db/" + name));
    REQUIRE_OK(file->write_at(0, bytes));
    REQUIRE_OK(file->sync(SyncKind::kData));
    REQUIRE_OK(fs.sync_folder("db"));
  }
  void put(const Image& image) { put(wal::log_name(image.number()), image.bytes()); }
  Read read(uint64_t oldest, uint64_t first_group = 1, uint64_t safe_group = 0) {
    return read_folder(fs, oldest, first_group, safe_group);
  }
  SimFs fs;
};

inline Read read_images(const std::vector<Image>& images, uint64_t first_group = 1, uint64_t safe_group = 0) {
  Disk disk;
  for (const Image& image : images) disk.put(image);
  return disk.read(images.front().number(), first_group, safe_group);
}

using Numbers = std::vector<uint64_t>;

// The rare paths in src/wal count how often they ran. A random test that never reached them proves
// nothing about them. Call hooks::reset_probes() at the start of the test.
inline void check_paths_ran([[maybe_unused]] const std::vector<std::string>& probes) {
#if defined(VW_TEST_HOOKS)
  for (const std::string& probe : probes) {
    CAPTURE(probe);
    CHECK(hooks::probe_count(probe) > 5);
  }
#endif
}

}  // namespace vw::test

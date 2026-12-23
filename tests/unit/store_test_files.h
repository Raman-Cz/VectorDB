// Helpers for the tests of container and segment files: a sample file, its layout, and a repair
// of all checksums after a test changed some bytes. The positions are written here a second time,
// from the format table, so that a change of the format by accident fails a test.
#pragma once

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "base/checksum.h"
#include "fs/sim_fs.h"
#include "store/container.h"
#include "test_util.h"

namespace vw::test {

using store::ContainerReader;
using store::ContainerWriter;
using store::FileIdentity;
using store::FileKind;

inline constexpr uint64_t kHeader = 4096;
inline constexpr uint64_t kTail = 28;
inline constexpr uint64_t kChunk = 65536;

inline store::Id16 id16(uint8_t first) {
  store::Id16 id{};
  for (size_t i = 0; i < id.size(); ++i) id[i] = static_cast<uint8_t>(first + i);
  return id;
}
inline FileIdentity sample_identity() { return {FileKind::kSegment, id16(1), 34}; }

// How many seeds a test runs. The optimized builds run all of them. The debug build checks each
// access to memory and is about ten times slower, so it runs every operation with fewer seeds.
inline uint64_t seeds(uint64_t all) {
#ifdef NDEBUG
  return all;
#else
  return all / 8 + 1;
#endif
}

using Sections = std::vector<std::pair<std::string, Bytes>>;

// Bytes that differ from place to place, so that a wrong position is seen.
inline Bytes pattern(size_t size, uint64_t seed = 1) {
  std::mt19937_64 random(seed);
  Bytes out(size);
  for (uint8_t& byte : out) byte = static_cast<uint8_t>(random());
  return out;
}

inline Status write_container(Fs& fs, const std::string& path, const FileIdentity& identity, const Sections& sections) {
  VW_ASSIGN(auto file, fs.create(path));
  ContainerWriter writer(std::move(file), identity);
  for (const auto& [name, bytes] : sections) VW_TRY(writer.add_section(name, bytes));
  return writer.finish();
}

// A disk that holds one file with the given bytes, so that a test can try any content.
class OneFile {
 public:
  explicit OneFile(ByteSpan bytes, const std::string& name = "00000034.seg") : path_("db/" + name) {
    REQUIRE_OK(fs_.create_folder("db"));
    auto file = must(fs_.create(path_));
    REQUIRE_OK(file->write_at(0, bytes));
  }
  Result<ContainerReader> open(const FileIdentity& expected = sample_identity()) {
    VW_ASSIGN(auto file, fs_.open_read(path_));
    return ContainerReader::open(std::move(file), expected);
  }
  SimFs& fs() { return fs_; }
  const std::string& path() const { return path_; }

 private:
  SimFs fs_{1};
  std::string path_;
};

// Flips one bit of the file, and flips it back at the end of the scope.
class OneFlip {
 public:
  OneFlip(OneFile& file, uint64_t bit) : file_(file), bit_(bit) { REQUIRE(file_.fs().flip_bit(file_.path(), bit_)); }
  ~OneFlip() { file_.fs().flip_bit(file_.path(), bit_); }
  OneFlip(const OneFlip&) = delete;
  OneFlip& operator=(const OneFlip&) = delete;

 private:
  OneFile& file_;
  uint64_t bit_;
};

inline Bytes container_bytes(const Sections& sections, const FileIdentity& identity = sample_identity()) {
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  REQUIRE_OK(write_container(fs, "db/file", identity, sections));
  return *fs.content("db/file");
}

template <class T>
T number_at(const Bytes& file, uint64_t at) {
  ByteReader in(ByteSpan(file).subspan(at));
  return in.get<T>();
}
template <class T>
void put_at(Bytes& file, uint64_t at, T value) {
  ByteWriter out;
  out.put(value);
  std::copy(out.span().begin(), out.span().end(), file.begin() + static_cast<std::ptrdiff_t>(at));
}

struct Layout {
  uint64_t footer_at;
  uint64_t footer_length;
  uint64_t tail_at;
  uint64_t chunks;
  uint64_t checksums_at;  // the list of chunk checksums is the end of the footer
};
inline Layout layout_of(const Bytes& file) {
  Layout l{};
  l.tail_at = file.size() - kTail;
  l.footer_at = number_at<uint64_t>(file, l.tail_at);
  l.footer_length = number_at<uint64_t>(file, l.tail_at + 8);
  l.chunks = (l.footer_at - kHeader + kChunk - 1) / kChunk;
  l.checksums_at = l.tail_at - 4 * l.chunks;
  return l;
}

// Computes every checksum of a file again, as an attacker would. The body and the footer must
// still be where they were.
inline void repair(Bytes& file, const Layout& l) {
  put_at(file, kHeader - 4, crc32c(ByteSpan(file).first(kHeader - 4)));
  for (uint64_t i = 0; i < l.chunks; ++i) {
    const uint64_t begin = kHeader + i * kChunk;
    const uint64_t length = std::min(kChunk, l.footer_at - begin);
    put_at(file, l.checksums_at + 4 * i, crc32c(ByteSpan(file).subspan(begin, length)));
  }
  put_at(file, l.tail_at + 16, crc32c(ByteSpan(file).subspan(l.footer_at, l.tail_at - l.footer_at)));
}

// For files after `repair`: a rule refused them and not a checksum. Otherwise `repair` is broken, and
// a test about hostile numbers would pass without testing its rule.
inline void check_refused_by_a_rule(const Status& status) {
  CHECK_CODE(status, Code::kDamaged);
  const bool checksum = status.message().find("fails its checksum") != std::string::npos ||
                        status.message().find("fail their checksum") != std::string::npos;
  CHECK_MESSAGE(!checksum, status.message());
}

}  // namespace vw::test

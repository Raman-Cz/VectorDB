// How the scan stays linear. The proof of a group rejects everything that was not written for its
// place by somebody with the secret. But a file can come from somebody who knows the secret. There,
// every block can hold a correct proof and claim 65 MiB. Reading each claimed group to test its
// checksum would read 256 MiB of log 16,000 times.
//
// CRC32C is a linear function of the bytes. Let P(x) be the register after the bytes from the
// start of the scan to x, starting from 0. For the bytes a..b and the start value s of CRC32C, which
// is all ones, the register is
//     P(b) xor skip_zeros(P(a) xor s, b - a).
// One pass computes P at every position that matters, so each candidate costs one small
// calculation and no second read.
#include "wal/scan.h"

#include <algorithm>
#include <queue>
#include <vector>

#include "base/checksum.h"
#include "wal/layout.h"

namespace vw::wal {
namespace {

constexpr uint64_t kPiece = uint64_t{1} << 20;  // read at once; a multiple of the block size
constexpr uint32_t kPolynomial = 0x82F63B78U;   // CRC32C, lowest bit first
constexpr uint32_t kOne = 0x80000000U;          // the polynomial "1" in this bit order
constexpr uint32_t kStart = 0xFFFFFFFFU;        // the register of CRC32C before the first byte

// a * b modulo the CRC polynomial.
uint32_t multiply(uint32_t a, uint32_t b) {
  uint32_t product = 0;
  for (uint32_t bit = kOne; bit != 0; bit >>= 1) {
    if ((a & bit) != 0) product ^= b;
    b = (b >> 1) ^ ((b & 1) != 0 ? kPolynomial : 0U);
  }
  return product;
}

struct Candidate {
  FoundGroup group;
  uint64_t end = 0;       // position after the payload
  uint32_t checksum = 0;  // the stored one
  uint32_t before = 0;    // P(start of the checksummed bytes)
};
struct EndsLater {
  bool operator()(const Candidate& a, const Candidate& b) const { return a.end > b.end; }
};

class Scan {
 public:
  Scan(uint64_t number, const Identity& identity, uint64_t from, uint64_t size,
       const std::function<Status(const FoundGroup&)>& found)
      : number_(number), identity_(identity), position_(from), size_(size), used_end_(from), found_(found) {}

  // Takes the next piece of the file. Pieces follow each other and start on a block boundary.
  Status take(ByteSpan piece) {
    piece_ = piece;
    piece_at_ = position_;
    const uint64_t end = piece_at_ + piece.size();
    for (uint64_t block = piece_at_; block < end; block += kBlockSize) {
      const auto parsed = parse_group_header(piece.subspan(block - piece_at_), size_ - block, identity_, {number_, block});
      if (!parsed.has_value()) continue;
      VW_TRY(pass(block + kGroupChecksumFrom));
      open_.push({{block, parsed->header, kGroupHeaderSize + parsed->length}, block + kGroupHeaderSize + parsed->length, parsed->checksum, ~run_});
    }
    VW_TRY(pass(end));
    if (const uint64_t used = used_bytes(piece); used > 0) used_end_ = piece_at_ + used;
    return {};
  }
  uint64_t used_end() const { return used_end_; }

 private:
  // Moves the running checksum to `position` and decides each candidate that ends before it.
  Status pass(uint64_t position) {
    while (!open_.empty() && open_.top().end <= position) {
      const Candidate c = open_.top();
      open_.pop();
      add_bytes(c.end);
      const uint64_t length = c.end - (c.group.at + kGroupChecksumFrom);
      if (~(~run_ ^ skip_zeros(c.before ^ kStart, length)) == c.checksum) VW_TRY(found_(c.group));
    }
    add_bytes(position);
    return {};
  }
  void add_bytes(uint64_t position) {
    run_ = crc32c(piece_.subspan(position_ - piece_at_, position - position_), run_);
    position_ = position;
  }

  const uint64_t number_;
  const Identity& identity_;
  ByteSpan piece_;
  uint64_t piece_at_ = 0;
  uint64_t position_;           // the running checksum covers everything before it
  uint32_t run_ = ~0U;          // crc32c() inverts at both ends, so ~run_ is P(position_)
  const uint64_t size_;
  uint64_t used_end_;
  // Candidates whose end the scan has not reached: at most one for each block of the largest group.
  std::priority_queue<Candidate, std::vector<Candidate>, EndsLater> open_;
  const std::function<Status(const FoundGroup&)>& found_;
};

}  // namespace

uint32_t skip_zeros(uint32_t state, uint64_t count) {
  // One zero byte multiplies the register by x^8. Squaring gives x^16, x^32 and so on.
  uint32_t power = kOne >> 8;
  for (; count != 0; count >>= 1) {
    if ((count & 1) != 0) state = multiply(state, power);
    power = multiply(power, power);
  }
  return state;
}

uint64_t used_bytes(ByteSpan bytes) {
  const auto last = std::find_if(bytes.rbegin(), bytes.rend(), [](uint8_t byte) { return byte != 0; });
  return static_cast<uint64_t>(bytes.rend() - last);
}

Status read_fully(File& file, const std::string& name, uint64_t offset, std::span<uint8_t> out) {
  const Result<size_t> count = file.read_at(offset, out);
  const std::string where = "read " + name + " at byte " + std::to_string(offset);
  if (!count.ok()) return {Code::kIoError, where + ": " + count.status().message()};
  if (count.value() != out.size()) {
    return {Code::kIoError, where + ": got " + std::to_string(count.value()) + " of " + std::to_string(out.size()) +
                                " bytes, although the file is long enough"};
  }
  return {};
}

Result<uint64_t> scan_groups(File& file, uint64_t number, const Identity& identity, uint64_t from, uint64_t size,
                             const std::function<Status(const FoundGroup&)>& found) {
  Scan scan(number, identity, from, size, found);
  Bytes buffer(from < size ? std::min(kPiece, size - from) : 0);
  for (uint64_t at = from; at < size; at += kPiece) {
    const std::span<uint8_t> piece = std::span(buffer).first(std::min(kPiece, size - at));
    VW_TRY(read_fully(file, log_name(number), at, piece));
    VW_TRY(scan.take(piece));
  }
  return scan.used_end();
}

}  // namespace vw::wal

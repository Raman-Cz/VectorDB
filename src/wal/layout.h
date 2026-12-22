// The bytes of a log file: one header block, then groups. The tables are in layout.cpp.
// Promise: every function here takes any bytes. A stored length is returned only after it was
// compared with the limit and with the bytes that the file really has.
// Design: docs/DESIGN.md section 5.
#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "base/bytes.h"
#include "fs/fs.h"
#include "wal/wal.h"

namespace vw::wal {

inline constexpr uint64_t kGroupHeaderSize = 64;
// The group checksum covers the secret and then everything from this position on.
inline constexpr uint64_t kGroupChecksumFrom = 8;
// The last group number. One more must still fit, because "the next group" is stored in 64 bits.
inline constexpr uint64_t kLastGroup = UINT64_MAX - 1;

struct FileHeader {
  uint64_t number = 0;
  uint64_t epoch = 0;
  uint64_t first_group = 0;
};

struct ParsedFileHeader {
  enum class State {
    kValid,
    kBroken,   // incomplete or damaged: a crash can leave this behind
    kForeign,  // complete, but written for another file or database. After a power cut, a new file
               // can show it: the block belonged to a removed log
    kRefused,  // written for this file, but this program cannot read it
  };
  State state = State::kBroken;
  FileHeader header;    // only for kValid
  std::string problem;  // for all others
};

// Where a group stands. The checksum covers this, but no field stores it. A copy of a group in
// another file or at another position is therefore never valid.
struct Place {
  uint64_t file_number = 0;
  uint64_t at = 0;  // position in the file
};

struct ParsedGroupHeader {
  GroupHeader header;
  uint32_t checksum = 0;
  uint64_t length = 0;  // payload bytes
};

Bytes make_file_header(const Identity& identity, const FileHeader& header);
// `block` is the start of the file. It is shorter than one block if the file is.
ParsedFileHeader parse_file_header(ByteSpan block, const Identity& identity, uint64_t expected_number);

// The whole group: header, payload and zeros up to the next block.
Bytes make_group(const Identity& identity, const Place& place, const GroupHeader& header, ByteSpan payload);
// `available` is the number of bytes from the start of this group to the end of the file.
// Nothing: these bytes cannot be a group. Otherwise only the checksum is still to be compared.
std::optional<ParsedGroupHeader> parse_group_header(ByteSpan block, uint64_t available);

// The checksum of the secret and the place. The checksum of the group continues from here.
uint32_t checksum_start(const Identity& identity, const Place& place);

// The next multiple of the block size. Callers pass sizes of files and groups, far below the overflow.
inline uint64_t round_up_to_block(uint64_t bytes) { return (bytes + kBlockSize - 1) / kBlockSize * kBlockSize; }

}  // namespace vw::wal

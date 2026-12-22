// Finds every valid group in a part of a log file, although the bytes before it are damaged.
// Promise: the time grows with the size of the file only, also if every block looks like the start
// of a huge group with a correct proof. The memory stays below 4 MiB.
// Design: docs/DESIGN.md section 5, "Reading at open", rule 5.
#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "base/status.h"
#include "fs/fs.h"
#include "wal/wal.h"

namespace vw::wal {

struct FoundGroup {
  uint64_t at = 0;     // position in the file
  GroupHeader header;
  uint64_t bytes = 0;  // header and payload, without the zeros behind them
};

// Reads the file from `from`, a multiple of the block size, to `size`. Calls `found` for each group
// with a correct proof and checksum, in the order in which the groups end. The proof covers the
// place, so a copy of a group in the data of a user is not found. An error from `found` ends the scan.
// `number` is the number in the name of the file.
// Returns the position after the last byte that is not zero, or `from` if all bytes are zero.
Result<uint64_t> scan_groups(File& file, uint64_t number, const Identity& identity, uint64_t from, uint64_t size,
                             const std::function<Status(const FoundGroup&)>& found);

// The number of bytes without the zeros at the end.
uint64_t used_bytes(ByteSpan bytes);

// Fills `out` from the file. Any error, and a file that is shorter than its own size, is kIoError.
Status read_fully(File& file, const std::string& name, uint64_t offset, std::span<uint8_t> out);

// The CRC32C register after `count` zero bytes, when it was `state` before them.
uint32_t skip_zeros(uint32_t state, uint64_t count);

}  // namespace vw::wal

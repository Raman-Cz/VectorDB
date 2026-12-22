// CRC32C finds damage from accidents. SipHash spreads ids over a table, and nobody who does not
// know the key can choose ids that all collide. Neither one protects against a changed file.
// Design: docs/DESIGN.md sections 5 and 6.
#pragma once

#include <array>
#include <cstdint>

#include "base/bytes.h"

namespace vw {

// Continues a checksum: crc32c(b, crc32c(a)) equals the checksum of a followed by b.
uint32_t crc32c(ByteSpan bytes, uint32_t previous = 0);

// The plain version. It exists so that a test can compare it with the fast one.
uint32_t crc32c_portable(ByteSpan bytes, uint32_t previous = 0);

using HashKey = std::array<uint8_t, 16>;

// SipHash-2-4.
uint64_t siphash(ByteSpan bytes, const HashKey& key);

}  // namespace vw

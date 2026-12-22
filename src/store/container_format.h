// What the parts of the container code share: sizes, limits and the check of a header. The byte
// layout is the table at the top of container.cpp.
// Promise: the normal reader and the reader for damaged files use the same numbers and rules.
// Design: docs/DESIGN.md section 6.
#pragma once

#include <cstdint>
#include <string_view>

#include "store/container.h"

namespace vw::store {

inline constexpr std::string_view kTailMagic = "vecwellE";
inline constexpr uint64_t kHeaderSize = 4096;
inline constexpr uint64_t kDatabaseIdAt = 24;
inline constexpr uint64_t kTailSize = 28;
inline constexpr uint64_t kAlignment = 64;
inline constexpr uint64_t kMaxSectionList = 4 + kMaxSections * (4 + 8 + 8 + kMaxSectionName);

inline uint64_t max_file_size(FileKind kind) { return kind == FileKind::kManifest ? kMaxManifestSize : kMaxFileSize; }
inline uint64_t chunk_count(uint64_t body_size) { return body_size / kChunkSize + (body_size % kChunkSize != 0 ? 1 : 0); }

// The header is complete and exactly as somebody wrote it. `header` has kHeaderSize bytes.
bool header_is_whole(ByteSpan header);
// kDamaged: the header is not whole, or this program or this place needs another file.
Status check_header(ByteSpan header, const FileIdentity& expected);

}  // namespace vw::store

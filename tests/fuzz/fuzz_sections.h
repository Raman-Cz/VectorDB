// The named sections of a container file, and the file that they make.
// Promise: container_bytes() writes every checksum correctly, whatever the sections hold. So a
// change of a section reaches the code behind the checksums.
//
// It is written from the table at the top of src/store/container.cpp and uses no code of the store.
#pragma once

#include <algorithm>
#include <string>
#include <vector>

#include "base/bytes.h"
#include "base/check.h"
#include "base/checksum.h"
#include "store/container.h"

namespace vw::fuzz {

inline constexpr size_t kHeaderBytes = 4096;
inline constexpr size_t kUsedHeader = 52;  // the rest are zeros and the checksum
inline constexpr size_t kTailBytes = 28;
inline constexpr size_t kChunk = 65536;
inline constexpr store::Id16 kDatabase = {7, 7, 7};

struct Section {
  std::string name;
  Bytes bytes;
};
using Sections = std::vector<Section>;

inline Section* find(Sections& sections, const std::string& name) {
  const auto it = std::ranges::find(sections, name, &Section::name);
  return it == sections.end() ? nullptr : &*it;
}

// --- The input of a target: for each section its name (length in 1 byte) and bytes (length in 4). ---
inline Bytes pack(const Sections& sections) {
  ByteWriter out;
  for (const Section& section : sections) {
    const std::string name = section.name.substr(0, 255);
    out.put(static_cast<uint8_t>(name.size()));
    out.put_bytes(as_bytes(name));
    out.put(static_cast<uint32_t>(section.bytes.size()));
    out.put_bytes(section.bytes);
  }
  return out.take();
}
// Takes any bytes. A length above the bytes that are there means: up to the end.
inline Sections unpack(ByteSpan bytes) {
  Sections sections;
  ByteReader in(bytes);
  while (in.remaining() > 0) {
    Section section;
    section.name = as_text(in.get_bytes(std::min<uint64_t>(in.get<uint8_t>(), in.remaining())));
    const uint64_t length = in.remaining() < 4 ? 0 : in.get<uint32_t>();
    const ByteSpan content = in.get_bytes(std::min(length, in.remaining()));
    section.bytes.assign(content.begin(), content.end());
    sections.push_back(std::move(section));
  }
  return sections;
}

// --- The file. ---
struct Entry {
  std::string name;
  uint64_t offset;
  uint64_t length;
};

inline Bytes chunk_checksums(ByteSpan body) {
  ByteWriter out;
  for (size_t at = 0; at < body.size(); at += kChunk) out.put(crc32c(body.subspan(at, std::min(kChunk, body.size() - at))));
  return out.take();
}
inline Bytes header_bytes(const store::FileIdentity& identity) {
  ByteWriter out;
  out.put_bytes(as_bytes("vecwellF"));
  for (const uint32_t number : {1U, 0U, 0U, static_cast<uint32_t>(identity.kind)}) out.put(number);
  out.put_bytes(identity.database_id);
  out.put(identity.number);
  out.pad_to(kHeaderBytes);
  out.patch(kHeaderBytes - 4, crc32c(out.span().first(kHeaderBytes - 4)));
  return out.take();
}
// Footer and tail behind the bytes that are there: a header and a body.
inline void add_end(Bytes& file, ByteSpan footer) {
  ByteWriter tail;
  tail.put_bytes(footer);
  tail.put(uint64_t{file.size()});
  tail.put(uint64_t{footer.size()});
  tail.put(crc32c(footer));
  tail.put_bytes(as_bytes("vecwellE"));
  file.insert(file.end(), tail.span().begin(), tail.span().end());
}
inline Bytes container_bytes(const Sections& sections, const store::FileIdentity& identity) {
  Bytes file = header_bytes(identity);
  ByteWriter footer;
  footer.put(static_cast<uint32_t>(sections.size()));
  for (const Section& section : sections) {
    footer.put_string(section.name);
    footer.put(uint64_t{file.size()});
    footer.put(uint64_t{section.bytes.size()});
    file.insert(file.end(), section.bytes.begin(), section.bytes.end());
    file.resize((file.size() + 63) / 64 * 64);
  }
  footer.put_bytes(chunk_checksums(ByteSpan(file).subspan(kHeaderBytes)));
  add_end(file, footer.span());
  return file;
}

// For the seeds: the sections of a correct file.
inline Sections sections_of(std::unique_ptr<File> file, const store::FileIdentity& identity) {
  const auto reader = store::ContainerReader::open(std::move(file), identity);
  VW_CHECK(reader.ok());
  Sections sections;
  for (const std::string& name : reader->names()) {
    auto bytes = reader->read(name);
    VW_CHECK(bytes.ok());
    sections.push_back({name, std::move(bytes).value()});
  }
  return sections;
}

}  // namespace vw::fuzz

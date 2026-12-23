// A second writer of container files, made from the layout table at the top of container.cpp by the
// reviewer. It uses no code of the store, so a wrong layout cannot agree with itself. A test can
// change each part before the file is built, and all checksums are still right.
#pragma once

#include <algorithm>

#include "store_test_files.h"

namespace vw::test {

struct Entry {
  std::string name;
  uint64_t offset;
  uint64_t length;
};
struct Raw {
  Bytes body;
  std::vector<Entry> entries;
};

inline Raw place(const Sections& sections) {
  Raw raw;
  for (const auto& [name, bytes] : sections) {
    raw.entries.push_back({name, 4096 + raw.body.size(), bytes.size()});
    raw.body.insert(raw.body.end(), bytes.begin(), bytes.end());
    while (raw.body.size() % 64 != 0) raw.body.push_back(0);
  }
  return raw;
}

inline Bytes raw_file(const Raw& raw, const FileIdentity& identity = sample_identity()) {
  ByteWriter out;
  out.put_bytes(as_bytes("vecwellF"));
  for (const uint32_t number : {1U, 0U, 0U, static_cast<uint32_t>(identity.kind)}) out.put(number);
  out.put_bytes(identity.database_id);
  out.put(identity.number);
  while (out.size() < 4092) out.put(uint8_t{0});
  out.put(crc32c_portable(out.span()));
  out.put_bytes(raw.body);
  ByteWriter footer;
  footer.put(static_cast<uint32_t>(raw.entries.size()));
  for (const Entry& entry : raw.entries) {
    footer.put_string(entry.name);
    footer.put(entry.offset);
    footer.put(entry.length);
  }
  for (size_t at = 0; at < raw.body.size(); at += 65536) {
    footer.put(crc32c_portable(ByteSpan(raw.body).subspan(at, std::min<size_t>(65536, raw.body.size() - at))));
  }
  const uint64_t footer_at = out.size();
  out.put_bytes(footer.span());
  out.put(footer_at);
  out.put(uint64_t{footer.size()});
  out.put(crc32c_portable(footer.span()));
  out.put_bytes(as_bytes("vecwellE"));
  return out.take();
}

// A whole file as fixed bytes: pairs of a position and bytes in hexadecimal. The rest is zero.
struct FixedBytes {
  uint64_t size;
  std::vector<std::pair<uint64_t, std::string>> parts;
};

inline Bytes unpack(const FixedBytes& fixed) {
  Bytes out(fixed.size, 0);
  for (const auto& [at, hex] : fixed.parts) {
    REQUIRE(at + hex.size() / 2 <= out.size());
    for (size_t i = 0; i < hex.size(); i += 2) {
      out[at + i / 2] = static_cast<uint8_t>(std::stoul(hex.substr(i, 2), nullptr, 16));
    }
  }
  return out;
}

// The position of the first different byte, so that a failed test says where the form changed.
inline uint64_t first_difference(const Bytes& a, const Bytes& b) {
  uint64_t at = 0;
  while (at < std::min(a.size(), b.size()) && a[at] == b[at]) ++at;
  return at;
}

}  // namespace vw::test

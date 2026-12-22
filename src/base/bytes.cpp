#include "base/bytes.h"

namespace vw {

void ByteWriter::put_string(std::string_view text) {
  put(static_cast<uint32_t>(text.size()));
  put_bytes(as_bytes(text));
}

void ByteWriter::put_varint(uint64_t value) {
  while (value >= 0x80) {
    out_.push_back(static_cast<uint8_t>(value | 0x80));
    value >>= 7;
  }
  out_.push_back(static_cast<uint8_t>(value));
}

void ByteWriter::pad_to(size_t alignment) {
  const size_t extra = out_.size() % alignment;
  if (extra != 0) out_.resize(out_.size() + alignment - extra);
}

ByteSpan ByteReader::get_bytes(uint64_t count) {
  if (!has(count)) return {};
  ByteSpan result = bytes_.subspan(at_, static_cast<size_t>(count));
  at_ += static_cast<size_t>(count);
  return result;
}

std::string_view ByteReader::get_string(uint64_t max_length) {
  const uint32_t length = get<uint32_t>();
  if (length > max_length) fail();
  return as_text(get_bytes(length));
}

uint64_t ByteReader::get_varint() {
  uint64_t value = 0;
  for (unsigned shift = 0; shift < 64; shift += 7) {
    const uint8_t byte = get<uint8_t>();
    if (!ok_) return 0;
    if (shift == 63 && byte > 1) break;  // the tenth byte may only hold the last bit
    value |= static_cast<uint64_t>(byte & 0x7F) << shift;
    if ((byte & 0x80) == 0) return value;
  }
  fail();
  return 0;
}

uint64_t ByteReader::get_count(uint64_t min_item_size) {
  const uint64_t count = get<uint64_t>();
  if (min_item_size == 0) min_item_size = 1;
  if (count > remaining() / min_item_size) {
    fail();
    return 0;
  }
  return count;
}

}  // namespace vw

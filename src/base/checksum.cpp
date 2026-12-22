#include "base/checksum.h"

#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

namespace vw {
namespace {

constexpr std::array<std::array<uint32_t, 256>, 8> make_tables() {
  std::array<std::array<uint32_t, 256>, 8> tables{};
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t crc = i;
    for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ ((crc & 1) != 0 ? 0x82F63B78U : 0U);
    tables[0][i] = crc;
  }
  for (size_t t = 1; t < 8; ++t) {
    for (size_t i = 0; i < 256; ++i) {
      tables[t][i] = (tables[t - 1][i] >> 8) ^ tables[0][tables[t - 1][i] & 0xFF];
    }
  }
  return tables;
}
constexpr auto kTables = make_tables();

uint64_t load64(const uint8_t* p) {
  uint64_t value;
  std::memcpy(&value, p, sizeof value);
  return value;
}

uint64_t rotate(uint64_t x, int by) { return std::rotl(x, by); }

struct SipState {
  uint64_t a, b, c, d;
  void round() {
    a += b; b = rotate(b, 13); b ^= a; a = rotate(a, 32);
    c += d; d = rotate(d, 16); d ^= c;
    a += d; d = rotate(d, 21); d ^= a;
    c += b; b = rotate(b, 17); b ^= c; c = rotate(c, 32);
  }
};

}  // namespace

uint32_t crc32c_portable(ByteSpan bytes, uint32_t previous) {
  uint32_t crc = ~previous;
  const uint8_t* p = bytes.data();
  size_t left = bytes.size();
  for (; left >= 8; p += 8, left -= 8) {
    const uint64_t x = load64(p) ^ crc;
    crc = kTables[7][x & 0xFF] ^ kTables[6][(x >> 8) & 0xFF] ^ kTables[5][(x >> 16) & 0xFF] ^
          kTables[4][(x >> 24) & 0xFF] ^ kTables[3][(x >> 32) & 0xFF] ^ kTables[2][(x >> 40) & 0xFF] ^
          kTables[1][(x >> 48) & 0xFF] ^ kTables[0][(x >> 56) & 0xFF];
  }
  for (; left > 0; ++p, --left) crc = (crc >> 8) ^ kTables[0][(crc ^ *p) & 0xFF];
  return ~crc;
}

uint32_t crc32c(ByteSpan bytes, uint32_t previous) {
#if defined(__ARM_FEATURE_CRC32)
  uint32_t crc = ~previous;
  const uint8_t* p = bytes.data();
  size_t left = bytes.size();
  for (; left >= 8; p += 8, left -= 8) crc = __crc32cd(crc, load64(p));
  for (; left > 0; ++p, --left) crc = __crc32cb(crc, *p);
  return ~crc;
#else
  return crc32c_portable(bytes, previous);
#endif
}

uint64_t siphash(ByteSpan bytes, const HashKey& key) {
  const uint64_t k0 = load64(key.data());
  const uint64_t k1 = load64(key.data() + 8);
  SipState s{k0 ^ 0x736f6d6570736575ULL, k1 ^ 0x646f72616e646f6dULL, k0 ^ 0x6c7967656e657261ULL,
             k1 ^ 0x7465646279746573ULL};
  const uint8_t* p = bytes.data();
  size_t left = bytes.size();
  for (; left >= 8; p += 8, left -= 8) {
    const uint64_t m = load64(p);
    s.d ^= m;
    s.round();
    s.round();
    s.a ^= m;
  }
  uint64_t last = static_cast<uint64_t>(bytes.size()) << 56;
  for (size_t i = 0; i < left; ++i) last |= static_cast<uint64_t>(p[i]) << (8 * i);
  s.d ^= last;
  s.round();
  s.round();
  s.a ^= last;
  s.c ^= 0xFF;
  for (int i = 0; i < 4; ++i) s.round();
  return s.a ^ s.b ^ s.c ^ s.d;
}

}  // namespace vw

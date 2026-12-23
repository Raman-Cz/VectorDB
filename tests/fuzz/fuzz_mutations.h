// Changes of a list of sections. The random changes of libFuzzer alone almost never find a length
// and its content together, so these know where a section begins and ends.
#pragma once

#include <array>
#include <cstring>
#include <random>

#include "fuzz_sections.h"

// libFuzzer: changes some bytes in place, and returns the new size.
extern "C" size_t LLVMFuzzerMutate(uint8_t* data, size_t size, size_t max_size);

namespace vw::fuzz {

using Rng = std::minstd_rand;
inline size_t pick(Rng& random, size_t bound) { return bound <= 1 ? 0 : random() % bound; }

inline void mutate_bytes(Bytes& bytes, size_t room) {
  const size_t old_size = bytes.size();
  bytes.resize(old_size + room);
  if (bytes.empty()) return;
  bytes.resize(LLVMFuzzerMutate(bytes.data(), old_size, bytes.size()));
}

// Numbers at the limits, where a check is easily wrong by one.
inline uint64_t hostile_number(Rng& random, uint64_t old) {
  constexpr std::array<uint64_t, 12> kLimits = {
      0, 1, 2, 63, 64, 65535, 65536, INT32_MAX, UINT32_MAX - 1, UINT32_MAX, uint64_t{1} << 63, UINT64_MAX};
  switch (pick(random, 4)) {
    case 0: return old + 1;
    case 1: return old - 1;
    case 2: return old ^ (uint64_t{1} << pick(random, 64));
    default: return kLimits[pick(random, kLimits.size())];
  }
}

// Changes one number of 4 or 8 bytes, or copies one over another.
inline void change_number(Bytes& bytes, Rng& random) {
  const size_t width = pick(random, 2) == 0 ? 4 : 8;
  if (bytes.size() < width) return;
  const auto place = [&] {
    const size_t last = bytes.size() - width;
    return pick(random, 2) == 0 ? pick(random, last + 1) : pick(random, last / width + 1) * width;
  };
  const size_t from = place();
  uint64_t number = 0;
  std::memcpy(&number, bytes.data() + from, width);
  const bool copies = pick(random, 4) == 0;
  if (!copies) number = hostile_number(random, number);
  std::memcpy(bytes.data() + (copies ? place() : from), &number, width);
}

inline void change_list(Sections& sections, size_t at, Rng& random) {
  Section& section = sections[at];
  switch (pick(random, 5)) {
    case 0: sections.erase(sections.begin() + static_cast<std::ptrdiff_t>(at)); return;
    case 1: section.bytes = sections[pick(random, sections.size())].bytes; return;
    case 2: std::swap(section.name, sections[pick(random, sections.size())].name); return;
    case 3: {
      Bytes name(section.name.begin(), section.name.end());
      mutate_bytes(name, 4);
      section.name = as_text(name);
      return;
    }
    default: sections.push_back({section.name + "x", section.bytes}); return;
  }
}

// `room` is how many bytes the sections may grow.
inline void change_sections(Sections& sections, Rng& random, size_t room) {
  if (sections.empty()) sections.push_back({"rows", {}});
  const size_t at = pick(random, sections.size());
  Bytes& bytes = sections[at].bytes;
  switch (pick(random, 16)) {
    case 0: change_list(sections, at, random); return;
    case 1:
    case 2:
    case 3:
    case 4:
    case 5:
    case 6: change_number(bytes, random); return;
    default: mutate_bytes(bytes, std::min<size_t>(room, 64)); return;
  }
}

// Takes some sections from another input.
inline void cross_sections(Sections& sections, const Sections& other, Rng& random) {
  for (const Section& section : other) {
    if (pick(random, 4) != 0) continue;
    if (Section* same = find(sections, section.name)) {
      same->bytes = section.bytes;
    } else {
      sections.push_back(section);
    }
  }
}

// Copies the result to libFuzzer. Without room for it, the old input stays.
inline size_t give_back(const Bytes& result, uint8_t* data, size_t size, size_t max_size) {
  if (result.empty() || result.size() > max_size) return size;
  std::memcpy(data, result.data(), result.size());
  return result.size();
}

}  // namespace vw::fuzz

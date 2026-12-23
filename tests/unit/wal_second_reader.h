// A second writer and reader of the log. A reviewer made them from the table in layout.cpp and from
// docs/DESIGN.md section 5 only. Slow and simple on purpose: they share no code with src/wal, also
// not the checksum and the proof. Keep it so: change them only from the text of the design.
//
// Two rules here are not in that text:
// - the first group of the oldest log must be the one in the manifest;
// - an old header with the right number in a file of at most 4096 bytes is ignored, if its first
//   group was read before. Without this rule, a pure crash can cause a refusal.
#pragma once

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "fs/sim_fs.h"
#include "test_util.h"
#include "wal/wal.h"

namespace vw::second {

inline uint32_t plain_crc(const uint8_t* data, size_t size, uint32_t before = 0) {
  static const std::vector<uint32_t> table = [] {
    std::vector<uint32_t> t(256);
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = (c & 1U) != 0 ? 0x82F63B78U ^ (c >> 1U) : c >> 1U;
      t[i] = c;
    }
    return t;
  }();
  uint32_t c = ~before;
  for (size_t i = 0; i < size; ++i) c = table[(c ^ data[i]) & 0xFFU] ^ (c >> 8U);
  return ~c;
}

template <class T>
void poke(Bytes& b, size_t at, T v) {
  std::memcpy(b.data() + at, &v, sizeof(T));
}
template <class T>
T peek(const Bytes& b, size_t at) {
  T v{};
  std::memcpy(&v, b.data() + at, sizeof(T));
  return v;
}

// SipHash-2-4 from the text of its paper, for whole words of 8 bytes only.
inline uint64_t plain_siphash(const wal::Id16& key, const std::vector<uint64_t>& words) {
  uint64_t k[2];
  std::memcpy(k, key.data(), 16);
  uint64_t v[4] = {k[0] ^ 0x736f6d6570736575U, k[1] ^ 0x646f72616e646f6dU, k[0] ^ 0x6c7967656e657261U, k[1] ^ 0x7465646279746573U};
  const auto turn = [&](int i, int bits) { v[i] = v[i] << bits | v[i] >> (64 - bits); };
  const auto rounds = [&](int count) {
    for (; count > 0; --count) {
      v[0] += v[1], turn(1, 13), v[1] ^= v[0], turn(0, 32);
      v[2] += v[3], turn(3, 16), v[3] ^= v[2];
      v[0] += v[3], turn(3, 21), v[3] ^= v[0];
      v[2] += v[1], turn(1, 17), v[1] ^= v[2], turn(2, 32);
    }
  };
  for (const uint64_t word : words) {
    v[3] ^= word;
    rounds(2);
    v[0] ^= word;
  }
  const uint64_t last = uint64_t{words.size() * 8 % 256} << 56U;  // no bytes are left, only the length
  v[3] ^= last;
  rounds(2);
  v[0] ^= last;
  v[2] ^= 0xFF;
  rounds(4);
  return v[0] ^ v[1] ^ v[2] ^ v[3];
}

struct Group {
  wal::GroupHeader h;
  Bytes payload;
  bool operator==(const Group& o) const {
    return h.count == o.h.count && h.epoch == o.h.epoch && h.group == o.h.group && h.first_seq == o.h.first_seq &&
           h.durable_group == o.h.durable_group && h.time_ms == o.h.time_ms && payload == o.payload;
  }
};

inline Bytes file_header(const wal::Identity& id, uint64_t number, uint64_t epoch, uint64_t first, uint32_t version = 1,
                         uint32_t reader_flags = 0) {
  Bytes b(4096, 0);
  std::memcpy(b.data(), "vecwellL", 8);
  poke<uint32_t>(b, 8, version);
  poke<uint32_t>(b, 12, reader_flags);
  std::memcpy(b.data() + 24, id.database_id.data(), 16);
  poke<uint64_t>(b, 40, number);
  poke<uint64_t>(b, 48, epoch);
  poke<uint64_t>(b, 56, first);
  std::memcpy(b.data() + 64, id.secret.data(), 16);
  poke<uint32_t>(b, 4092, plain_crc(b.data(), 4092));
  return b;
}

// The proof of the group at `at` in `f`: the bytes 8 to 55, the file number and the position.
inline uint64_t proof_of(const Bytes& f, size_t at, const wal::Identity& id, uint64_t number, uint64_t position) {
  std::vector<uint64_t> words;
  for (size_t i = 8; i < 56; i += 8) words.push_back(peek<uint64_t>(f, at + i));
  words.push_back(number);
  words.push_back(position);
  return plain_siphash(id.secret, words);
}
// Makes the proof and the checksum fit the other bytes of a group without padding.
inline void finish_group(Bytes& b, const wal::Identity& id, uint64_t number, uint64_t position) {
  poke<uint64_t>(b, 56, proof_of(b, 0, id, number, position));
  poke<uint32_t>(b, 4, plain_crc(b.data() + 8, b.size() - 8));
}

// Not padded.
inline Bytes make_group(const wal::Identity& id, uint64_t number, uint64_t at, const wal::GroupHeader& h, ByteSpan payload) {
  Bytes b(64 + payload.size(), 0);
  std::memcpy(b.data(), "vwlg", 4);
  poke<uint32_t>(b, 8, static_cast<uint32_t>(payload.size()));
  poke<uint32_t>(b, 12, h.count);
  poke<uint64_t>(b, 16, h.epoch);
  poke<uint64_t>(b, 24, h.group);
  poke<uint64_t>(b, 32, h.first_seq);
  poke<uint64_t>(b, 40, h.durable_group);
  poke<uint64_t>(b, 48, h.time_ms);
  std::copy(payload.begin(), payload.end(), b.begin() + 64);
  finish_group(b, id, number, at);
  return b;
}

inline uint64_t round_up(uint64_t n) { return (n + 4095) / 4096 * 4096; }

inline std::optional<Group> parse_group(const Bytes& f, uint64_t at, const wal::Identity& id, uint64_t number) {
  if (at + 64 > f.size() || std::memcmp(f.data() + at, "vwlg", 4) != 0) return std::nullopt;
  const uint64_t length = peek<uint32_t>(f, at + 8);
  if (length > 68157440 || at + 64 + length > f.size()) return std::nullopt;
  if (proof_of(f, at, id, number, at) != peek<uint64_t>(f, at + 56)) return std::nullopt;
  if (plain_crc(f.data() + at + 8, 56 + length) != peek<uint32_t>(f, at + 4)) return std::nullopt;
  Group g;
  g.h.count = peek<uint32_t>(f, at + 12);
  g.h.epoch = peek<uint64_t>(f, at + 16);
  g.h.group = peek<uint64_t>(f, at + 24);
  g.h.first_seq = peek<uint64_t>(f, at + 32);
  g.h.durable_group = peek<uint64_t>(f, at + 40);
  g.h.time_ms = peek<uint64_t>(f, at + 48);
  if (g.h.group > UINT64_MAX - 1) return std::nullopt;
  g.payload.assign(f.begin() + static_cast<std::ptrdiff_t>(at + 64), f.begin() + static_cast<std::ptrdiff_t>(at + 64 + length));
  return g;
}

struct Header {
  bool valid = false;       // complete, and written for this file
  bool unreadable = false;  // complete, but of another version, with an unknown flag, or with an impossible first group
  uint64_t epoch = 0;
  uint64_t first = 0;
};

inline Header parse_header(const Bytes& f, const wal::Identity& id, uint64_t number) {
  Header r;
  if (f.size() < 4096 || std::memcmp(f.data(), "vecwellL", 8) != 0) return r;
  if (plain_crc(f.data(), 4092) != peek<uint32_t>(f, 4092)) return r;
  r.epoch = peek<uint64_t>(f, 48);
  r.first = peek<uint64_t>(f, 56);
  const bool own = std::memcmp(f.data() + 24, id.database_id.data(), 16) == 0 &&
                   std::memcmp(f.data() + 64, id.secret.data(), 16) == 0 && peek<uint64_t>(f, 40) == number;
  r.unreadable = peek<uint32_t>(f, 8) != 1 || peek<uint32_t>(f, 12) != 0 || (own && (r.first == 0 || r.first == UINT64_MAX));
  r.valid = own && !r.unreadable;
  return r;
}

using Logs = std::map<uint64_t, Bytes>;

struct Answer {
  bool ok = false;
  std::string why;  // for a refusal
  std::vector<Group> groups;
  uint64_t next = 0;
  uint64_t bad_file = 0;  // where the reading stopped at bytes that are not the next group; 0 = the logs simply end
  uint64_t bad_at = 0;
};

inline std::vector<std::pair<uint64_t, Group>> valid_groups(const Bytes& f, uint64_t from, const wal::Identity& id, uint64_t number) {
  std::vector<std::pair<uint64_t, Group>> out;
  for (uint64_t at = from; at + 64 <= f.size(); at += 4096) {
    if (auto g = parse_group(f, at, id, number)) out.emplace_back(at, std::move(*g));
  }
  return out;
}

inline Answer refuse(std::string why) { return {false, std::move(why), {}, 0, 0, 0}; }

class Reader {
 public:
  Reader(Logs logs, const wal::Identity& id, uint64_t oldest) : logs_(std::move(logs)), id_(id), oldest_(oldest) {
    logs_.erase(logs_.begin(), logs_.lower_bound(oldest));
  }

  Answer read(uint64_t first, uint64_t safe) {
    if (!logs_.contains(oldest_)) return refuse("oldest log missing");
    for (const auto& [n, f] : logs_) {
      headers_[n] = parse_header(f, id_, n);
      if (headers_[n].unreadable) return refuse("unreadable header");
      if (!headers_[n].valid && n == oldest_) return refuse("oldest log has a bad header");
      if (!headers_[n].valid && f.size() > 4096) return refuse("bad header in a file that had a good one");
    }
    if (headers_[oldest_].first != first) return refuse("manifest and header disagree");
    r_.next = first;
    if (const std::string why = read_in_order(); !why.empty()) return refuse(why);
    if (safe >= r_.next) return refuse("manifest proves it");
    if (r_.bad_file != 0) {
      if (const std::string why = find_proof(); !why.empty()) return refuse(why);
    }
    r_.ok = true;
    return std::move(r_);
  }

 private:
  // The file holds no group: its header is bad, or it is an old one with the same number.
  bool skipped(uint64_t n) const {
    const Header& h = headers_.at(n);
    return !h.valid || (n != oldest_ && logs_.at(n).size() <= 4096 && h.first < r_.next);
  }

  std::string read_in_order() {
    epoch_ = headers_.at(oldest_).epoch;
    uint64_t last = oldest_;
    uint64_t last_end = 4096;
    for (const auto& [n, f] : logs_) {
      if (skipped(n)) continue;
      const Header& h = headers_.at(n);
      if (n != oldest_ && h.epoch == epoch_ && h.first > r_.next) return "header proves a gap";
      if (h.first < r_.next) return "a group number is used twice";
      if (h.first > r_.next) {  // group B is missing between two files, and a newer epoch proves nothing
        r_.bad_file = last;
        r_.bad_at = last_end;
        return "";
      }
      epoch_ = h.epoch;
      uint64_t at = 4096;
      while (at < f.size()) {
        auto g = parse_group(f, at, id_, n);
        if (!g || g->h.epoch != h.epoch) break;
        if (g->h.group > r_.next) return "a complete group with a number that is too high";
        if (g->h.group < r_.next) break;
        at += round_up(64 + g->payload.size());
        ++r_.next;
        r_.groups.push_back(std::move(*g));
      }
      if (at < f.size()) {
        r_.bad_file = n;
        r_.bad_at = at;
        return "";
      }
      last = n;
      last_end = at;
    }
    return "";
  }

  std::string find_proof() const {
    for (const auto& [n, f] : logs_) {
      if (n < r_.bad_file || skipped(n)) continue;
      const Header& h = headers_.at(n);
      if (n > r_.bad_file && h.epoch == epoch_ && h.first > r_.next) return "later header proves it";
      if (n > r_.bad_file && h.epoch == epoch_ && h.first == r_.next) return "bytes after the end of a complete file";
      if (n > r_.bad_file && h.first < r_.next) return "a group number is used twice";
      const uint64_t from = n == r_.bad_file ? r_.bad_at : 4096;  // the block of B too: stricter than the text
      for (const auto& [at, g] : valid_groups(f, from, id_, n)) {
        if (g.h.durable_group >= r_.next && g.h.epoch == h.epoch) return "later group proves it";
      }
    }
    return "";
  }

  Logs logs_;
  const wal::Identity& id_;
  const uint64_t oldest_;
  std::map<uint64_t, Header> headers_;
  Answer r_;
  uint64_t epoch_ = 0;  // of the file of B
};

inline Answer read_logs(const Logs& logs, const wal::Identity& id, uint64_t oldest, uint64_t first, uint64_t safe) {
  return Reader(logs, id, oldest).read(first, safe);
}

inline Logs logs_of(SimFs& fs, const std::string& folder) {
  Logs logs;
  for (const std::string& name : test::must(fs.list(folder))) {
    if (name.size() < 12 || !name.ends_with(".wal")) continue;
    logs[std::stoull(name.substr(0, name.size() - 4))] = *fs.content(folder + "/" + name);
  }
  return logs;
}

// What src/wal answers, in the same form.
struct CodeAnswer {
  Status status;
  std::vector<Group> groups;
  wal::LogReport report;
};

inline CodeAnswer read_with_code(Fs& fs, const std::string& folder, const wal::Identity& id, uint64_t oldest, uint64_t first, uint64_t safe) {
  CodeAnswer out;
  auto result = wal::read_logs(fs, folder, id, oldest, first, safe, [&](const wal::GroupHeader& h, ByteSpan p) {
    out.groups.push_back({h, Bytes(p.begin(), p.end())});
    return Status();
  });
  out.status = result.status();
  if (result.ok()) out.report = result.value();
  return out;
}

// The same for logs that are only in memory, on a disk without faults.
inline CodeAnswer read_with_code(const Logs& logs, const wal::Identity& id, uint64_t oldest, uint64_t first, uint64_t safe) {
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  for (const auto& [n, f] : logs) {
    const auto file = test::must(fs.create("db/" + wal::log_name(n)));
    REQUIRE_OK(file->write_at(0, f));
  }
  return read_with_code(fs, "db", id, oldest, first, safe);
}

// "" or how the two answers differ.
inline std::string difference(const CodeAnswer& code, const Answer& expected) {
  if (code.status.ok() != expected.ok) return "one reader refuses: '" + code.status.to_string() + "', '" + expected.why + "'";
  if (!code.status.ok()) return code.status.code() == Code::kDamaged ? "" : "refused with another code: " + code.status.to_string();
  if (code.groups != expected.groups || code.report.next_group != expected.next) return "other groups than the second reader";
  if (code.report.groups != code.groups.size()) return "wrong count in the report";
  const std::string bad_file = expected.bad_file == 0 ? "" : wal::log_name(expected.bad_file);
  if (code.report.dropped_file != bad_file || code.report.dropped_at != expected.bad_at) return "wrong place of the torn end";
  return "";
}

}  // namespace vw::second

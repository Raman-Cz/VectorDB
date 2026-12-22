// Damaged logs. The small ones try every bit, every length and every combination, and the test
// lists the allowed result from the rules. The random ones compare with the simple reference.
#include "wal_test_engine.h"

using namespace vw;
using namespace vw::test;

namespace {

// Two files. Each group was synced before the next one was written.
//   10.wal: groups 1, 2 (two blocks), 3        11.wal: groups 4, 5, and a seal if asked for
struct SmallLog {
  explicit SmallLog(bool sealed) {
    const auto add = [&](wal::LogWriter& log, size_t bytes) {
      const uint64_t at = log.size();
      REQUIRE(log.append(1, 1, 1, pattern(bytes, bytes)).ok());
      REQUIRE_OK(log.sync());
      ends.push_back({log.number(), at, at + 64 + bytes});
    };
    auto first = must(wal::LogWriter::create(disk.fs, "db", sample_identity(), 10, 3, 1));
    add(first, 40);
    add(first, 4100);
    add(first, 30);
    auto second = must(wal::LogWriter::create(disk.fs, "db", sample_identity(), 11, 3, 4));
    add(second, 50);
    add(second, 60);
    if (sealed) {
      ends.push_back({11, second.size(), second.size() + 64});
      REQUIRE_OK(second.seal(1, 1));
    }
  }
  struct Place {
    uint64_t file;
    uint64_t begin;
    uint64_t end;  // without the zeros behind the payload
  };
  // The group that covers this byte; 0 means the zeros behind a group.
  uint64_t group_at(uint64_t file, uint64_t byte) const {
    for (size_t i = 0; i < ends.size(); ++i) {
      if (ends[i].file == file && byte >= ends[i].begin && byte < ends[i].end) return i + 1;
    }
    return 0;
  }
  Bytes content(uint64_t file) const { return *disk.fs.content("db/" + wal::log_name(file)); }
  Disk disk;
  std::vector<Place> ends;
};

// The fast build tries really every bit. The slow build with the memory checker takes one bit in
// each 64 bytes of the zeros behind a group, and every bit of everything else.
#if defined(NDEBUG)
constexpr bool kSampleZeros = false;
#else
constexpr bool kSampleZeros = true;
#endif

void flip_every_bit(bool sealed, uint64_t safe_group) {
  SmallLog log(sealed);
  const uint64_t groups = log.ends.size();
  uint64_t dropped = 0;
  for (const uint64_t file : Numbers{10, 11}) {
    const std::string path = "db/" + wal::log_name(file);
    const uint64_t bits = log.content(file).size() * 8;
    for (uint64_t bit = 0; bit < bits; ++bit) {
      const uint64_t byte = bit / 8;
      const uint64_t group = log.group_at(file, byte);
      if (kSampleZeros && byte >= kBlock && group == 0 && bit % 512 != 77) continue;
      REQUIRE(log.disk.fs.flip_bit(path, bit));
      const Read read = log.disk.read(10, 1, safe_group);
      REQUIRE(log.disk.fs.flip_bit(path, bit));
      bool right = false;
      if (byte < kBlock) {
        // The oldest header is refused by itself, the newer one because groups are behind it.
        right = read.refused(file == 10 ? "the header of the oldest live log" : "It was complete once");
      } else if (group == 0) {
        right = read.status.ok() && read.headers.size() == groups && read.report.dropped_file.empty();
      } else if (group < groups || safe_group >= group) {
        right = read.refused("group " + std::to_string(group) + " is damaged or missing in " + wal::log_name(file) + " at byte ");
      } else {
        // The last group: nothing proves it. This is the limit that the design names.
        right = read.status.ok() && read.headers.size() == groups - 1 && read.report.dropped_file == wal::log_name(file) &&
                read.report.dropped_at == log.ends.back().begin;
        ++dropped;
      }
      if (!right) {
        FAIL_CHECK("file " << file << " bit " << bit << ", group " << group << ": " << read.status.to_string() << ", "
                           << read.headers.size() << " groups");
        return;
      }
    }
  }
  CHECK(dropped == (safe_group >= groups ? 0 : (log.ends.back().end - log.ends.back().begin) * 8));
}

}  // namespace

TEST_CASE("every flipped bit of a busy log is refused, harmless, or in the last group") { flip_every_bit(false, 0); }

TEST_CASE("after a seal, no flipped bit can remove a request") { flip_every_bit(true, 0); }

TEST_CASE("with the durable group of the manifest, no flipped bit can remove any group") { flip_every_bit(false, 5); }

TEST_CASE("a log that is cut at any length gives a prefix or a refusal") {
  const SmallLog log(false);
  const Bytes older = log.content(10);
  const Bytes newer = log.content(11);
  const auto read_cut = [&](uint64_t file, uint64_t size, uint64_t safe_group) {
    Disk disk;
    disk.put("00000010.wal", file == 10 ? Bytes(older.begin(), older.begin() + static_cast<std::ptrdiff_t>(size)) : older);
    disk.put("00000011.wal", file == 11 ? Bytes(newer.begin(), newer.begin() + static_cast<std::ptrdiff_t>(size)) : newer);
    return disk.read(10, 1, safe_group);
  };
  const auto complete_groups = [&](uint64_t file, uint64_t size) {
    return static_cast<uint64_t>(std::ranges::count_if(
        log.ends, [&](const SmallLog::Place& p) { return p.file < file || (p.file == file && p.end <= size); }));
  };
  for (uint64_t size = 0; size <= older.size(); ++size) {
    const Read read = read_cut(10, size, 0);
    // The newer file proves that all three groups were safe. Only zeros can be missing.
    const bool right = size < kBlock                     ? read.refused("the header of the oldest live log")
                       : complete_groups(10, size) == 3 ? read.status.ok() && read.headers.size() == 5
                                                         : read.refused("is damaged or missing in 00000010.wal");
    if (!right) FAIL("size " << size << ": " << read.status.to_string());
  }
  for (uint64_t size = 0; size <= newer.size(); ++size) {
    // A file without its header and without a group is what an unfinished rotation leaves.
    const uint64_t complete = size < kBlock ? 3 : complete_groups(11, size);
    const Read read = read_cut(11, size, 0);
    if (!read.status.ok() || read.headers.size() != complete) FAIL("size " << size << ": " << read.status.to_string());
    const Read known = read_cut(11, size, 4);
    const bool right = complete >= 4 ? known.status.ok() : known.refused("the manifest says that every group up to 4");
    if (!right) FAIL("size " << size << " with safe_group: " << known.status.to_string());
  }
}

TEST_CASE("every combination of lost and kept unsynced groups gives the groups before the first lost one") {
  // Groups 1 and 2 are synced. Groups 3 to 8 are on their way when the power goes.
  constexpr uint64_t kSynced = 2;
  constexpr uint64_t kUnsynced = 6;
  for (const bool garbage : {false, true}) {
    for (uint64_t kept = 0; kept < (uint64_t{1} << kUnsynced); ++kept) {
      CAPTURE(kept);
      CAPTURE(garbage);
      Disk disk;
      auto log = must(wal::LogWriter::create(disk.fs, "db", sample_identity(), 10, 3, 1));
      std::vector<std::pair<uint64_t, uint64_t>> places;
      for (uint64_t i = 1; i <= kSynced + kUnsynced; ++i) {
        const uint64_t at = log.size();
        REQUIRE(log.append(1, 1, 1, pattern(i % 2 == 0 ? 6000 : 100, i)).ok());
        places.emplace_back(at, log.size() - at);
        if (i <= kSynced) REQUIRE_OK(log.sync());
      }
      uint64_t expected = kSynced + kUnsynced;
      for (uint64_t i = kUnsynced; i > 0; --i) {
        if (((kept >> (i - 1)) & 1) != 0) continue;
        expected = kSynced + i - 1;
        const auto [at, size] = places[kSynced + i - 1];
        // Half of the time only the first or only the last block of a group is lost.
        const uint64_t offset = garbage && size > kBlock ? kBlock : 0;
        disk.fs.overwrite("db/00000010.wal", at + offset, garbage ? pattern(size - offset, i) : Bytes(size));
      }
      const Read read = disk.read(10, 1, kSynced);
      REQUIRE_OK(read.status);
      CHECK(read.headers.size() == expected);
      CHECK(read.report.dropped_file.empty() == (expected == kSynced + kUnsynced));
    }
  }
}

TEST_CASE("hostile files with correct checksums give an answer, not a crash or a large allocation") {
  // The attacker knows the secret. Every number of a header or a group can have any value.
  const uint64_t base = seed_or(1);
  std::map<std::string, int> seen;
  for (uint64_t seed = base; seed < base + 3000; ++seed) {
    CAPTURE(seed);
    std::mt19937_64 random(seed);
    const std::vector<uint64_t> values{0, 1, 2, 3, 4, 5, 63, 64, 4096, UINT32_MAX, uint64_t{1} << 63, UINT64_MAX - 1, UINT64_MAX};
    const auto value = [&](uint64_t usual) { return random() % 6 == 0 ? values[random() % values.size()] : usual; };
    Disk disk;
    uint64_t group = value(1);
    for (uint64_t file = 10; file < 10 + 1 + random() % 3; ++file) {
      Image image(file, value(3), value(group));
      for (uint64_t i = random() % 4; i > 0; --i) {
        const uint64_t number = value(group++);
        Bytes bytes = raw_group({static_cast<uint32_t>(value(1)), value(3), number, value(1), value(number - 1), value(1)},
                                pattern(random() % 9000, seed));
        if (random() % 8 == 0) {
          // A length that does not fit the bytes, with a checksum over the bytes that are there.
          const uint32_t length = static_cast<uint32_t>(value(random() % 100000));
          std::memcpy(bytes.data() + 8, &length, sizeof length);
          const uint32_t checksum = crc32c(ByteSpan(bytes).subspan(8), crc32c(sample_identity().secret));
          std::memcpy(bytes.data() + 4, &checksum, sizeof checksum);
        }
        image.add(bytes);
      }
      disk.put(image);
    }
    const uint64_t first = value(1);
    const Read read = disk.read(10, first, value(0));
    CHECK((read.status.ok() || read.status.code() == Code::kDamaged || (first == 0 && read.status.code() == Code::kInvalidArgument)));
    for (size_t i = 0; i < read.headers.size(); ++i) CHECK(read.headers[i].group == first + i);
    if (read.status.ok()) CHECK(read.report.next_group == first + read.headers.size());
    ++seen[code_name(read.status.code())];
  }
  CHECK(seen["ok"] > 200);
  CHECK(seen["damaged"] > 200);
}

namespace {

// Damages the live files at random. Returns the kind.
std::string damage(LogEngine& engine) {
  const std::vector<std::string> names = must(engine.fs.list("db"));
  std::vector<std::string> live;
  for (const std::string& name : names) {
    if (wal::log_number(name) >= engine.manifest.oldest) live.push_back("db/" + name);
  }
  if (live.empty()) return "nothing";
  const std::string path = live[engine.pick(live.size())];
  Bytes bytes = *engine.fs.content(path);
  if (bytes.empty()) return "nothing";
  const uint64_t block = engine.pick((bytes.size() + kBlock - 1) / kBlock) * kBlock;
  switch (engine.pick(6)) {
    case 0:
    case 1: {
      // Near the start of a block, where the headers are.
      const uint64_t byte = std::min<uint64_t>(block + engine.pick(engine.pick(2) == 0 ? 64 : kBlock), bytes.size() - 1);
      REQUIRE(engine.fs.flip_bit(path, byte * 8 + engine.pick(8)));
      return "bit";
    }
    case 2:
      engine.fs.overwrite(path, block, Bytes(std::min<uint64_t>(kBlock * (1 + engine.pick(3)), bytes.size() - block)));
      return "zeros";
    case 3:
      engine.fs.overwrite(path, block, pattern(std::min<uint64_t>(512, bytes.size() - block), block));
      return "garbage";
    default: break;
  }
  REQUIRE_OK(engine.fs.remove(path));
  if (engine.pick(2) == 0) return "missing file";
  bytes.resize(engine.pick(bytes.size()));
  auto file = must(engine.fs.create(path));
  REQUIRE_OK(file->write_at(0, bytes));
  return "cut";
}

}  // namespace

TEST_CASE("random damage gives a refusal exactly when something proves that a lost group was safe") {
  const uint64_t base = seed_or(1);
  std::map<std::string, int> seen;
  for (uint64_t seed = base; seed < base + 4000; ++seed) {
    CAPTURE(seed);
    Disk disk(seed);
    LogEngine engine(disk.fs, seed);
    engine.open(0, 0, true);
    for (uint64_t step = 3 + engine.pick(14); step > 0; --step) {
      const uint64_t kind = engine.pick(12);
      if (kind < 6) engine.append();
      if (kind >= 6 && kind < 9) engine.sync();
      if (kind == 9) engine.seal();
      if (kind == 10) engine.rotate();
      if (kind == 11) engine.publish_without_flush();
    }
    if (engine.pick(3) == 0) disk.fs.power_cut();
    // Before the damage nothing may be refused, and every confirmed group is there.
    const Read before = engine.read();
    REQUIRE_OK(before.status);
    REQUIRE(before.report.next_group > engine.confirmed);

    for (uint64_t count = 1 + engine.pick(2); count > 0; --count) ++seen["damage: " + damage(engine)];
    const Read read = engine.read();
    const std::string problem = compare(engine, read);
    REQUIRE_MESSAGE(problem.empty(), problem);
    const Expected expected = expect(engine);
    for (const std::string& reason : expected.reasons) ++seen["refused: " + reason];
    if (!expected.reasons.empty()) continue;
    ++seen[read.headers.size() == before.headers.size() ? "harmless" : "shorter"];
  }
  for (const char* event :
       {"damage: bit", "damage: zeros", "damage: garbage", "damage: missing file", "damage: cut", "harmless", "shorter",
        "refused: the header of the oldest live log", "refused: the oldest live log", "refused: It was complete once",
        "refused: the manifest says", "refused: says that every group before", "refused: was written when every group up to"}) {
    CAPTURE(event);
    CAPTURE(seen[event]);
    CHECK(seen[event] > 30);
  }
}

TEST_CASE("a block that a disk wrote to the wrong place never changes a group silently") {
  // The copy can also be a file header at a wrong place, or a group with a wrong number where
  // another one must be. A refusal is therefore always allowed. An answer must still be right.
  const uint64_t base = seed_or(1);
  int refused = 0;
  int answered = 0;
  for (uint64_t seed = base; seed < base + 1000; ++seed) {
    CAPTURE(seed);
    Disk disk(seed);
    LogEngine engine(disk.fs, seed);
    engine.open(0, 0, true);
    for (int step = 0; step < 12; ++step) {
      engine.append();
      if (engine.pick(3) == 0) engine.sync();
      if (engine.pick(8) == 0) engine.rotate();
    }
    const auto any_block = [&] {
      const uint64_t number = engine.manifest.oldest + engine.pick(engine.next_file - engine.manifest.oldest);
      const std::string path = "db/" + wal::log_name(number);
      return std::pair(path, engine.pick(engine.fs.content(path)->size() / kBlock) * kBlock);
    };
    const auto [from, from_at] = any_block();
    const auto [to, to_at] = any_block();
    const Bytes source = *engine.fs.content(from);
    engine.fs.overwrite(to, to_at, ByteSpan(source).subspan(from_at, kBlock));
    const Read read = engine.read();
    if (read.status.code() == Code::kDamaged) {
      ++refused;
      continue;
    }
    ++answered;
    const std::string problem = compare(engine, read);
    REQUIRE_MESSAGE(problem.empty(), problem);
  }
  CHECK(refused > 100);
  CHECK(answered > 50);
}

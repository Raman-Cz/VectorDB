// salvage() of folders with random damage: nothing is invented, and nothing is lost in silence.
// SalvageMachine::salvage_all() checks every row against the history.
#include <algorithm>
#include <chrono>

#include "engine_test_salvage.h"

namespace vw::test {
namespace {

#if defined(NDEBUG)
constexpr uint64_t kSeeds = 400;
#else
constexpr uint64_t kSeeds = 40;
#endif

// Without a problem line, every row must be there with all its parts, and a normal open must work.
void check_nothing_silent(SalvageMachine& m, const SalvageReport& report) {
  if (!report.problems.empty()) return;
  CHECK(m.numbers() == m.expected());
  CHECK(m.parts_missing == 0);
  REQUIRE_OK(open_copy(m.disk()));
}

std::string random_file(SalvageMachine& m, std::mt19937_64& random) {
  std::vector<std::string> names = m.files();
  std::erase(names, "LOCK");
  return names.at(random() % names.size());
}

// The part of a file that has a meaning. A flipped bit in the zeros at the end of a log group is no
// damage: no checksum covers it, and a reader ignores it.
bool is_damage(SalvageMachine& m, const std::string& file, uint64_t byte) {
  return !file.ends_with(".wal") || (*m.fs.content("db/" + file))[byte] != 0;
}

}  // namespace

TEST_CASE("one flipped bit anywhere: only values that existed, and a line in the report") {
  SalvageMachine m;
  m.fill();
  m.add_dropped_collection();
  m.close();
  const uint64_t seed = seed_or(1);
  CAPTURE(seed);
  std::mt19937_64 random(seed);
  uint64_t reported = 0;
  for (uint64_t run = 0; run < kSeeds; ++run) {
    const std::string file = random_file(m, random);
    const uint64_t bit = random() % (m.fs.content("db/" + file)->size() * 8);
    CAPTURE(file);
    CAPTURE(bit);
    const bool must_be_seen = is_damage(m, file, bit / 8);
    REQUIRE(m.fs.flip_bit("db/" + file, bit));
    const std::string target = "new" + std::to_string(run);
    const SalvageReport report = m.salvage_all(target);
    check_nothing_silent(m, report);
    if (must_be_seen) CHECK_FALSE(report.problems.empty());
    reported += report.problems.empty() ? 0 : 1;
    REQUIRE(m.fs.flip_bit("db/" + file, bit));
    m.saved.reset();
  }
  CHECK(reported > kSeeds / 2);
}

TEST_CASE("many kinds of damage at once") {
  const uint64_t first = seed_or(1);
  uint64_t rows = 0;
  for (uint64_t seed = first; seed < first + kSeeds / 2; ++seed) {
    CAPTURE(seed);
    std::mt19937_64 random(seed);
    SalvageMachine m(seed);
    m.fill(20 + static_cast<int>(random() % 200));
    if (random() % 2 == 0) m.add_dropped_collection();
    m.close();
    for (uint64_t faults = 1 + random() % 5; faults > 0; --faults) {
      const std::string path = "db/" + random_file(m, random);
      const uint64_t size = m.fs.content(path)->size();
      const uint64_t kind = random() % 5;
      if (size == 0) continue;
      if (kind == 0) REQUIRE(m.fs.flip_bit(path, random() % (size * 8)));
      if (kind == 1) m.fs.overwrite(path, random() % size / 512 * 512, Bytes(uint64_t{512} << (random() % 5)));
      if (kind == 2) {
        Bytes noise(1 + random() % 5000);
        for (uint8_t& byte : noise) byte = static_cast<uint8_t>(random());
        m.fs.overwrite(path, random() % size, noise);
      }
      if (kind == 3 && m.files().size() > 3) REQUIRE_OK(m.fs.remove(path));
      if (kind == 4) {  // a block of another file
        const Bytes other = *m.fs.content("db/" + random_file(m, random));
        const uint64_t blocks = std::max<uint64_t>(1, other.size() / 4096);
        const uint64_t from = random() % blocks * 4096;
        const uint64_t length = std::min<uint64_t>(4096, other.size() - std::min<uint64_t>(from, other.size()));
        m.fs.overwrite(path, random() % (size / 4096 + 1) * 4096, ByteSpan(other).subspan(std::min<uint64_t>(from, other.size()), length));
      }
    }
    const auto before = m.disk();
    const auto direct = salvage(m.env, "db", "first");
    CHECK(m.disk() == before);
    if (!direct.ok()) {  // nothing of the database is left
      CHECK_CODE(direct.status(), Code::kNotFound);
      continue;
    }
    const SalvageReport report = m.salvage_all();
    CHECK(report.problems == direct->problems);
    check_nothing_silent(m, report);
    rows += report.rows;
  }
  CHECK(rows > kSeeds * 10);
}

TEST_CASE("a folder full of nonsense costs little time and gives no row") {
  const auto start = std::chrono::steady_clock::now();
  Machine m;
  REQUIRE_OK(m.fs.create_folder("db"));
  std::mt19937_64 random(1);
  for (const std::string name : {"MANIFEST", "00000001.wal", "00000002.wal", "00000003.seg", "00000004.seg", "00000005.graph"}) {
    Bytes noise(200'000 + random() % 100'000);
    for (uint8_t& byte : noise) byte = static_cast<uint8_t>(random());
    // The start of each file is as it should be.
    const std::string_view magic = name.ends_with(".wal") ? "vecwellL" : "vecwellC";
    std::ranges::copy(as_bytes(magic), noise.begin());
    REQUIRE_OK(must(m.fs.create("db/" + name))->write_at(0, noise));
  }
  REQUIRE_OK(must(m.fs.create("db/18446744073709551615.wal"))->write_at(0, Bytes(100)));
  REQUIRE_OK(must(m.fs.create("db/00000006.seg"))->write_at(0, {}));
  const SalvageReport report = must(salvage(m.env, "db", "new"));
  CHECK(report.rows == 0);
  CHECK(report.problems.size() >= 6);
  CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(20));
}

}  // namespace vw::test

// Two readers, one answer: src/wal is compared with the second reader, which shares no code with
// it, and with what was really sent. VW_SEED is the first seed, VW_RUNS the number of runs.
#include <algorithm>

#include "wal_second_engine.h"
#include "wal_test_log.h"

using namespace vw;
using namespace vw::second;

namespace {

uint64_t runs_or(uint64_t in_fast_build) {
  const char* text = std::getenv("VW_RUNS");
  if (text != nullptr) return std::strtoull(text, nullptr, 10);
  return test::kSample ? in_fast_build / 20 : in_fast_build;
}

// One random damage. Returns a text that describes it.
std::string damage(Logs& logs, std::mt19937_64& rng) {
  const auto pick = [&](uint64_t n) { return n <= 1 ? 0 : rng() % n; };
  auto it = logs.begin();
  std::advance(it, static_cast<std::ptrdiff_t>(pick(logs.size())));
  Bytes& f = it->second;
  const std::string name = std::to_string(it->first);
  const uint64_t blocks = f.size() / 4096;
  const auto block = [&](uint64_t n) { return f.begin() + static_cast<std::ptrdiff_t>(n * 4096); };
  switch (pick(11)) {
    case 0:
    case 1: {
      if (f.empty()) return "";
      const uint64_t bit = pick(f.size() * 8);
      f[bit / 8] ^= static_cast<uint8_t>(1U << (bit % 8));
      return "flip bit " + std::to_string(bit) + " of " + name;
    }
    case 2: {  // in the first bytes of a block, where the headers are
      if (blocks == 0) return "";
      const uint64_t at = pick(blocks) * 4096 + pick(64);
      f[at] ^= static_cast<uint8_t>(1U << pick(8));
      return "flip a bit in the header byte " + std::to_string(at) + " of " + name;
    }
    case 3:
    case 4: {
      if (blocks == 0) return "";
      const uint64_t from = pick(blocks);
      const uint64_t count = 1 + pick(std::min<uint64_t>(blocks - from, 8));
      const bool zero = pick(2) == 0;
      std::for_each(block(from), block(from + count), [&](uint8_t& b) { b = zero ? 0 : static_cast<uint8_t>(rng()); });
      return std::string(zero ? "zeros in " : "garbage in ") + std::to_string(count) + " blocks from " + std::to_string(from) + " of " + name;
    }
    case 5: f.resize(pick(f.size() + 1)); return "cut " + name + " to " + std::to_string(f.size());
    case 6: f.resize(blocks == 0 ? 0 : pick(blocks) * 4096); return "cut " + name + " at a block to " + std::to_string(f.size());
    case 7: logs.erase(it); return "delete " + name;
    case 8: {
      if (blocks < 2) return "";
      const uint64_t a = pick(blocks);
      const uint64_t b = pick(blocks);
      std::swap_ranges(block(a), block(a + 1), block(b));
      return "swap the blocks " + std::to_string(a) + " and " + std::to_string(b) + " of " + name;
    }
    case 9: {
      const uint64_t to = it->first + pick(3);
      const Bytes copy = f;
      logs[to] = copy;
      return "copy " + name + " to " + std::to_string(to);
    }
    default: {
      const uint64_t more = 1 + pick(9000);
      for (uint64_t i = 0; i < more; ++i) f.push_back(static_cast<uint8_t>(rng()));
      return "append " + std::to_string(more) + " bytes to " + name;
    }
  }
}

}  // namespace

TEST_CASE("after any crash, both readers return the same groups, and all confirmed ones are there") {
  Counters c;
  const uint64_t first = test::seed_or(1);
  const uint64_t runs = runs_or(3000);
  int shown = 0;
  for (uint64_t seed = first; seed < first + runs; ++seed) {
    Engine engine(seed, c);
    const std::string error = engine.run(2 + seed % 9);
    if (error.empty()) continue;
    std::string text = "seed " + std::to_string(seed) + ": " + error;
    if (++shown == 1) {
      for (const std::string& line : engine.fs.trace()) text += "\n  " + line;
    }
    FAIL_CHECK(text);
    if (shown == 5) break;
  }
  MESSAGE(runs << " runs, " << c.opens << " opens, " << c.reads << " reads, " << c.reads_with_several_logs << " with several logs, "
               << c.crashes_in_open << " crashes in an open, " << c.torn_ends << " torn ends, " << c.rotations << " rotations, "
               << c.went_on_with_old_log << " full disks, " << c.flushes << " flushes, " << c.changed_while_reading
               << " reads of a disk that changed");
  for (const uint64_t count : {c.reads, c.reads_with_several_logs, c.crashes_in_open, c.torn_ends, c.rotations, c.went_on_with_old_log,
                               c.flushes, c.kills, c.power_cuts, c.reads_after_a_kill}) {
    CHECK(count > 0);
  }
}

TEST_CASE("after a crash and damage, both readers refuse the same logs or return the same groups") {
  Counters c;
  std::map<std::string, uint64_t> seen;
  const uint64_t first = test::seed_or(1);
  const uint64_t runs = runs_or(600);
  int shown = 0;
  for (uint64_t seed = first; seed < first + runs && shown < 5; ++seed) {
    Engine engine(seed, c);
    REQUIRE_MESSAGE(engine.run(1 + seed % 5).empty(), "seed ", seed);
    const auto m = engine.load();
    if (!m || m->oldest == 0) continue;
    const Logs intact = logs_of(engine.fs, "db");
    for (int i = 0; i < 40; ++i) {
      Logs logs = intact;
      std::string what = damage(logs, engine.rng);
      if (engine.chance(20) && !logs.empty()) what += " + " + damage(logs, engine.rng);
      const Answer expected = read_logs(logs, engine.id, m->oldest, m->first, m->durable);
      const CodeAnswer code = read_with_code(logs, engine.id, m->oldest, m->first, m->durable);
      std::string error = difference(code, expected);
      if (code.status.ok() && expected.ok) {
        // More groups than before are possible: the payloads hold copies of blocks, and a swap can put one back.
        for (size_t g = 0; g < code.groups.size() && error.empty(); ++g) {
          const auto sent = engine.truth.find(m->first + g);
          if (sent == engine.truth.end() || !(code.groups[g] == sent->second)) error = "a group that nobody sent";
        }
        if (code.report.next_group <= engine.confirmed && code.report.dropped_file.empty()) ++seen["confirmed groups lost at the end of a file"];
      }
      ++seen[expected.ok ? "read" : expected.why];
      if (error.empty()) continue;
      ++shown;
      FAIL_CHECK("seed " << seed << " case " << i << " (" << what << "): " << error);
    }
  }
  std::string text;
  for (const auto& [why, count] : seen) text += "\n  " + std::to_string(count) + "  " + why;
  MESSAGE(runs << " runs" << text);
  for (const std::string why : {"read", "bad header in a file that had a good one", "oldest log has a bad header", "oldest log missing",
                                "header proves a gap", "later header proves it", "later group proves it", "manifest proves it"}) {
    CAPTURE(why);
    CHECK(seen[why] > 0);
  }
}

TEST_CASE("after a failed sync, the disk can go back to old bytes during a read, and no confirmed group is lost") {
  const wal::Identity id = test::sample_identity();
  uint64_t changed = 0;
  uint64_t groups_gone = 0;
  const uint64_t first = test::seed_or(1);
  for (uint64_t seed = first; seed < first + 200; ++seed) {
    CAPTURE(seed);
    SimFs fs(seed);
    REQUIRE_OK(fs.create_folder("db"));
    auto log = test::must(wal::LogWriter::create(fs, "db", id, 10, 3, 1));
    std::vector<Group> sent;
    const auto append = [&](uint64_t count) {
      for (; count > 0; --count) {
        const uint64_t n = log.next_group();
        sent.push_back({{1, 3, n, 100 + n, log.durable_group(), n}, test::pattern(seed * n % 9000, n)});
        REQUIRE(log.append(1, 100 + n, n, sent.back().payload).ok());
      }
    };
    append(1 + seed % 3);
    REQUIRE_OK(log.sync());
    const uint64_t confirmed = log.durable_group();
    append(1 + seed % 4);
    fs.fail_sync_at(fs.operations() + 1);
    CHECK_CODE(log.sync(), Code::kIoError);
    fs.process_kill();
    // The disk changes at most once, up to 7 reads of the file later.
    for (int i = 0; i < 8; ++i) {
      const Logs before = logs_of(fs, "db");
      const CodeAnswer code = read_with_code(fs, "db", id, 10, 1, confirmed);
      const Logs after = logs_of(fs, "db");
      REQUIRE_OK(code.status);
      CHECK(code.groups.size() >= confirmed);
      REQUIRE(code.groups.size() <= sent.size());
      CHECK(std::equal(code.groups.begin(), code.groups.end(), sent.begin()));
      CHECK(difference(read_with_code(before, id, 10, 1, confirmed), read_logs(before, id, 10, 1, confirmed)) == "");
      if (before == after) {
        CHECK(difference(code, read_logs(before, id, 10, 1, confirmed)) == "");
        continue;
      }
      ++changed;
      if (read_logs(after, id, 10, 1, confirmed).next < read_logs(before, id, 10, 1, confirmed).next) ++groups_gone;
    }
  }
  CHECK(changed > 5);
  CHECK(groups_gone > 5);
}

TEST_CASE("a crash never leaves a wrong header in a file with more than 4096 bytes") {
  // This is why such a file is a proof of damage.
  Counters c;
  uint64_t wrong = 0;
  for (uint64_t seed = 1; seed <= runs_or(3000); ++seed) {
    CAPTURE(seed);
    Engine engine(seed, c);
    REQUIRE(engine.run(1 + seed % 6).empty());
    for (const auto& [n, f] : logs_of(engine.fs, "db")) {
      if (parse_header(f, engine.id, n).valid) continue;
      ++wrong;
      CHECK(f.size() <= 4096);
    }
  }
  CHECK(wrong > 0);
}

TEST_CASE("a newest log whose whole content is lost is refused") {
  const wal::Identity id = test::sample_identity();
  for (const bool zeros : {true, false}) {
    test::Disk disk;
    auto log = test::must(wal::LogWriter::create(disk.fs, "db", id, 10, 3, 1));
    REQUIRE(log.append(1, 1, 1, Bytes(10, 1)).ok());
    REQUIRE(log.sync().ok());
    log = test::must(log.rotate(disk.fs, "db", 11));
    for (uint64_t i = 0; i < 5; ++i) {
      REQUIRE(log.append(1, 2 + i, 1, Bytes(10, 1)).ok());
      REQUIRE(log.sync().ok());
    }
    disk.fs.overwrite("db/00000011.wal", 0, zeros ? Bytes(log.size()) : test::pattern(log.size(), 3));
    const CodeAnswer code = read_with_code(disk.fs, "db", id, 10, 1, 1);
    CHECK_CODE(code.status, Code::kDamaged);
    CHECK(code.status.message().find("the header of 00000011.wal is wrong") != std::string::npos);
    CHECK_FALSE(read_logs(logs_of(disk.fs, "db"), id, 10, 1, 1).ok);
  }
}

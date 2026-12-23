// Crashes without damage: a power cut or a killed process at each disk operation, failed writes
// and failed syncs. The rule: every confirmed group comes back, and the log is never refused.
#include <algorithm>

#include "wal_test_engine.h"

using namespace vw;
using namespace vw::test;

namespace {

// Reads the log after a crash and compares it with the reference and with the promises.
std::string check_after_crash(const LogEngine& engine, const Read& read) {
  if (!read.status.ok()) return "a crash caused a refusal: " + read.status.to_string();
  const std::string problem = compare(engine, read);
  if (!problem.empty()) return problem;
  if (read.report.next_group <= engine.confirmed) {
    return "confirmed group " + std::to_string(engine.confirmed) + " is lost, the log ends before " +
           std::to_string(read.report.next_group);
  }
  return "";
}

// Opens the database again. Returns what is wrong. Before the first publish there is no log to read.
std::string reopen(LogEngine& engine, bool finish) {
  if (engine.manifest.oldest == 0) {
    engine.open(0, finish);
    return "";
  }
  const Read read = engine.read();
  const std::string problem = check_after_crash(engine, read);
  if (problem.empty()) engine.open(read.report.next_group - 1, finish);
  return problem;
}

void random_step(LogEngine& engine) {
  switch (engine.pick(16)) {
    case 0: case 1: case 2: case 3: case 4: case 5: case 6: engine.append(); break;
    case 7: case 8: case 9: engine.sync(); break;
    case 10: engine.seal(); break;
    case 11: case 12: case 13: engine.rotate(); break;
    case 14: engine.publish_without_flush(); break;
    default: engine.flush(); break;
  }
}

// Runs `work` once to count its operations. Then runs it again for each operation with the fault
// that `arm` sets there, loses the power or the process, and checks.
template <class Work, class Arm>
void at_each_operation(uint64_t count, Work work, Arm arm) {
  const uint64_t base = seed_or(1);
  uint64_t runs = 0;
  for (uint64_t seed = base; seed < base + seeds(count); ++seed) {
    uint64_t first = 0;
    uint64_t last = 0;
    {
      Disk disk(seed);
      LogEngine engine(disk.fs, seed);
      engine.open(0, true);
      first = disk.fs.operations() + 1;
      work(engine);
      last = disk.fs.operations() + 1;  // one more: the crash comes after all of it
    }
    for (uint64_t operation = first; operation <= last; ++operation) {
      for (const bool power : {true, false}) {
        CAPTURE(seed);
        CAPTURE(operation);
        CAPTURE(power);
        Disk disk(seed);
        LogEngine engine(disk.fs, seed);
        engine.open(0, true);
        arm(disk.fs, operation);
        work(engine);
        power ? disk.fs.power_cut() : disk.fs.process_kill();
        std::string problem = reopen(engine, true);
        REQUIRE_MESSAGE(problem.empty(), problem);
        engine.append();
        engine.sync();
        disk.fs.power_cut();
        problem = reopen(engine, true);
        REQUIRE_MESSAGE(problem.empty(), problem);
        ++runs;
      }
    }
  }
  MESSAGE(runs << " runs");
}

void rotation(LogEngine& engine) {
  engine.append();
  engine.sync();
  engine.append();
  engine.append();
  engine.rotate();
  engine.append();
  engine.append();
  engine.sync();
  engine.append();
}

}  // namespace

TEST_CASE("a crash at each operation of a rotation loses no confirmed group") {
  at_each_operation(60, rotation, [](SimFs& fs, uint64_t operation) { fs.crash_at(operation); });
}

TEST_CASE("a failed operation at each point of a rotation loses no confirmed group") {
  at_each_operation(30, rotation, [](SimFs& fs, uint64_t operation) { fs.fail_sync_at(operation); });
}

TEST_CASE("a crash at each operation of two flushes and a seal loses no confirmed group") {
  at_each_operation(
      20,
      [](LogEngine& engine) {
        rotation(engine);
        engine.flush();
        engine.append();
        engine.seal();
        engine.flush();
        engine.append();
        engine.append();
      },
      [](SimFs& fs, uint64_t operation) { fs.crash_at(operation); });
}

TEST_CASE("a sync that reports success after a failed sync confirms nothing") {
  // The caller ignores the error and goes on, as a careless engine would do.
  int lost = 0;
  for (uint64_t seed = 1; seed <= 200; ++seed) {
    CAPTURE(seed);
    Disk disk(seed);
    auto log = must(wal::LogWriter::create(disk.fs, "db", sample_identity(), 1, 1, 1));
    REQUIRE(log.append(1, 1, 1, pattern(9000, seed)).ok());
    disk.fs.fail_sync_at(disk.fs.operations() + 1);
    CHECK_CODE(log.sync(), Code::kIoError);
    uint64_t confirmed = 0;
    if (log.sync().ok()) confirmed = 1;
    const auto more = log.append(1, 2, 1, bytes_of("more"));
    if (more.ok() && log.sync().ok()) confirmed = more.value();
    disk.fs.power_cut();
    const Read read = disk.read(1);
    REQUIRE_OK(read.status);
    CHECK(read.report.groups >= confirmed);
    if (read.report.groups == 0) ++lost;
  }
  CHECK(lost > 20);  // the disk really loses the group, so the test can fail
}

TEST_CASE("groups after a failed write are never confirmed, because the next open drops them") {
  int partial = 0;
  for (uint64_t seed = 1; seed <= 200; ++seed) {
    CAPTURE(seed);
    Disk disk(seed);
    auto log = must(wal::LogWriter::create(disk.fs, "db", sample_identity(), 1, 1, 1));
    disk.fs.fail_write_at(disk.fs.operations() + 1);
    CHECK_CODE(log.append(1, 1, 1, pattern(9000, seed)).status(), Code::kIoError);
    uint64_t confirmed = 0;
    for (int i = 0; i < 3; ++i) {
      const auto more = log.append(1, 2, 1, bytes_of("more"));
      if (more.ok() && log.sync().ok()) confirmed = more.value();
    }
    disk.fs.process_kill();
    const Read read = disk.read(1);
    REQUIRE_OK(read.status);
    CHECK(read.report.groups >= confirmed);
    if (!read.report.dropped_file.empty()) ++partial;
  }
  CHECK(partial > 100);
}

TEST_CASE("random work with crashes, faults and unfinished opens never loses a confirmed group") {
  hooks::reset_probes();
  const uint64_t base = seed_or(1);
  std::map<std::string, int> seen;
  for (uint64_t seed = base; seed < base + seeds(1500); ++seed) {
    CAPTURE(seed);
    Disk disk(seed);
    LogEngine engine(disk.fs, seed);
    for (uint64_t life = 0; life < 6; ++life) {
      CAPTURE(life);
      // An open can crash too, or stop before it publishes.
      if (engine.pick(3) == 0) disk.fs.crash_at(disk.fs.operations() + 1 + engine.pick(8));
      const std::string problem = reopen(engine, engine.pick(3) != 0);
      REQUIRE_MESSAGE(problem.empty(), problem);
      const uint64_t later = disk.fs.operations() + 1 + engine.pick(25);
      switch (engine.pick(6)) {
        case 0: disk.fs.crash_at(later); ++seen["crash"]; break;
        case 1: disk.fs.fail_sync_at(later); ++seen["failed operation"]; break;
        case 2: disk.fs.set_capacity(engine.pick(100'000)); ++seen["small disk"]; break;
        default: break;
      }
      for (uint64_t step = engine.pick(25); step > 0; --step) random_step(engine);
      if (engine.stopped) ++seen["stopped"];
      disk.fs.set_capacity(UINT64_MAX);
      if (engine.pick(3) != 0) {
        disk.fs.power_cut();
        ++seen["power cut"];
        if (engine.pick(2) == 0) ++seen[engine.show_old_header(engine.pick(2) == 0)];
      } else {
        disk.fs.process_kill();
        ++seen["kill"];
      }
      if (engine.manifest.oldest == 0) continue;
      const Read read = engine.read();
      if (!read.report.dropped_file.empty()) ++seen["torn end"];
      if (read.report.next_group > engine.confirmed + 1) ++seen["unconfirmed groups came back"];
    }
  }
  for (const std::string event : {"crash", "failed operation", "small disk", "stopped", "power cut", "kill", "torn end",
                                  "unconfirmed groups came back", "header of another number"}) {
    CAPTURE(event);
    CHECK(seen[event] > 20);
  }
  check_paths_ran({"wal.torn_end", "wal.wrong_header_ignored"});
}

TEST_CASE("a file number that a power cut set free is used again, and an old header under it does no harm") {
  hooks::reset_probes();
  const uint64_t base = seed_or(1);
  std::map<std::string, int> seen;
  for (uint64_t seed = base; seed < base + seeds(3000); ++seed) {
    CAPTURE(seed);
    Disk disk(seed);
    LogEngine engine(disk.fs, seed);
    const auto write = [&] {
      for (uint64_t step = engine.pick(4); step > 0; --step) engine.pick(2) == 0 ? engine.append() : engine.sync();
    };
    const auto must_open = [&](bool finish) {
      const std::string problem = reopen(engine, finish);
      REQUIRE_MESSAGE(problem.empty(), problem);
    };
    must_open(true);
    write();
    for (uint64_t more = engine.pick(5); more > 0; --more) engine.append();
    disk.fs.process_kill();  // the next open also sees the groups that were not synced
    // An open that ends before the name of its new log is safe, and a power cut.
    disk.fs.crash_at(disk.fs.operations() + 2 + engine.pick(3));
    must_open(false);
    disk.fs.power_cut();
    must_open(true);
    // Work until a rotation comes to a number that has an old header. The power goes there.
    for (int rotation = 0; rotation < 4; ++rotation) {
      write();
      engine.sync();
      const auto used = [&](const WrittenHeader& old) { return old.number == engine.next_file; };
      const bool again = std::ranges::any_of(engine.headers, used);
      if (again) disk.fs.crash_at(disk.fs.operations() + 1 + engine.pick(3));
      engine.rotate();
      if (again) break;
    }
    disk.fs.power_cut();
    ++seen[engine.show_old_header(true)];
    must_open(engine.pick(2) == 0);
    write();
    disk.fs.power_cut();
    must_open(true);
  }
  for (const std::string event : {"same number, lower group", "same number, same group", "same number, higher group"}) {
    CAPTURE(event);
    CHECK(seen[event] > 2);
    MESSAGE(event << ": " << seen[event]);
  }
  check_paths_ran({"wal.old_header_with_the_same_number"});
}

// Containers on a disk that fails, fills up or loses power, and readers in many threads.
#include <atomic>
#include <thread>

#include "store_test_files.h"

using namespace vw;
using namespace vw::store;
using namespace vw::test;

namespace {

const Sections kSections = {{"small", pattern(300)}, {"large", pattern(70000, 2)}, {"last", pattern(900, 3)}};

SimFs& prepared(SimFs& fs) {
  REQUIRE_OK(fs.create_folder("db"));
  REQUIRE_OK(fs.sync_folder("."));
  return fs;
}

// Number of disk operations before the first one of write_container, and after the last one.
std::pair<uint64_t, uint64_t> operations_of_write() {
  SimFs fs(1);
  prepared(fs);
  const uint64_t before = fs.operations();
  REQUIRE_OK(write_container(fs, "db/f", sample_identity(), kSections));
  return {before, fs.operations()};
}

enum class Seen { kNothing, kRefused, kComplete };

// The rule for every fault: a file that opens is complete and holds the right bytes.
Seen look(SimFs& fs) {
  auto file = fs.open_read("db/f");
  if (!file.ok()) return Seen::kNothing;
  const auto reader = ContainerReader::open(std::move(file).value(), sample_identity());
  if (!reader.ok()) {
    CHECK_CODE(reader.status(), Code::kDamaged);
    return Seen::kRefused;
  }
  REQUIRE_OK(reader->check_all());
  for (const auto& [name, bytes] : kSections) REQUIRE(must(reader->read(name)) == bytes);
  return Seen::kComplete;
}

}  // namespace

TEST_CASE("after a power cut at any operation, a file that opens is complete") {
  const auto [before, after] = operations_of_write();
  int refused = 0;
  int complete = 0;
  for (uint64_t op = before + 1; op <= after; ++op) {
    for (uint64_t seed = 1; seed <= 400; ++seed) {
      CAPTURE(op);
      CAPTURE(seed);
      SimFs fs(seed);
      prepared(fs);
      fs.crash_at(op);
      CHECK_CODE(write_container(fs, "db/f", sample_identity(), kSections), Code::kIoError);
      if (seed % 4 == 0) {
        fs.process_kill();
      } else {
        fs.power_cut();
      }
      const Seen seen = look(fs);
      refused += seen == Seen::kRefused;
      complete += seen == Seen::kComplete;
    }
  }
  CHECK(refused > 100);
  CHECK(complete > 10);
}

TEST_CASE("a finished container in a synced folder survives every power cut") {
  for (uint64_t seed = 1; seed <= 200; ++seed) {
    CAPTURE(seed);
    SimFs fs(seed);
    prepared(fs);
    REQUIRE_OK(write_container(fs, "db/f", sample_identity(), kSections));
    REQUIRE_OK(fs.sync_folder("db"));
    fs.power_cut();
    CHECK(look(fs) == Seen::kComplete);
  }
}

TEST_CASE("after a failed write or sync at any operation, the file does not open") {
  const auto [before, after] = operations_of_write();
  for (uint64_t op = before + 2; op <= after; ++op) {  // the first operation creates the file
    for (uint64_t seed = 1; seed <= 100; ++seed) {
      CAPTURE(op);
      CAPTURE(seed);
      SimFs fs(seed);
      prepared(fs);
      if (seed % 2 == 0) {
        fs.fail_write_at(op);
      } else {
        fs.fail_sync_at(op);
      }
      CHECK_CODE(write_container(fs, "db/f", sample_identity(), kSections), Code::kIoError);
      CHECK(look(fs) == Seen::kRefused);
      fs.power_cut();
      look(fs);
    }
  }
}

TEST_CASE("a failed sync is the last sync of the file") {
  const auto [before, after] = operations_of_write();
  for (uint64_t op = before + 2; op <= after; ++op) {
    SimFs fs(op);
    prepared(fs);
    fs.fail_sync_at(op);
    CHECK_FALSE(write_container(fs, "db/f", sample_identity(), kSections).ok());
    const auto trace = fs.trace();
    if (trace[op - 1].find(" sync ") == std::string::npos) continue;
    for (size_t i = op; i < trace.size(); ++i) CHECK(trace[i].find(" sync ") == std::string::npos);
  }
}

TEST_CASE("a full disk gives resource_exhausted and no complete file") {
  const uint64_t size = container_bytes(kSections).size();
  for (uint64_t capacity = 0; capacity < size; capacity += 1 + capacity / 40) {
    CAPTURE(capacity);
    SimFs fs(capacity + 1);
    prepared(fs);
    fs.set_capacity(capacity);
    CHECK_CODE(write_container(fs, "db/f", sample_identity(), kSections), Code::kResourceExhausted);
    CHECK(look(fs) == Seen::kRefused);
  }
  SimFs fs(1);
  prepared(fs);
  fs.set_capacity(size);
  REQUIRE_OK(write_container(fs, "db/f", sample_identity(), kSections));
}

TEST_CASE("a read error stays a read error and is not called damage") {
  OneFile file(container_bytes(kSections));
  const auto reader = must(file.open());
  file.fs().set_unreadable(file.path(), true);
  CHECK_CODE(file.open().status(), Code::kIoError);
  CHECK_CODE(reader.read("large").status(), Code::kIoError);
  CHECK_CODE(reader.read_part("small", 1, 5).status(), Code::kIoError);
  Bytes mine(300);
  CHECK_CODE(reader.read_into("small", mine), Code::kIoError);
  CHECK_CODE(reader.check_all(), Code::kIoError);
  file.fs().set_unreadable(file.path(), false);
  REQUIRE_OK(reader.check_all());
}

TEST_CASE("many threads read one container at the same time") {
  TempFolder folder;  // the real disk, because the lock of the simulated one could hide a race
  Fs& fs = real_env().fs;
  const std::string path = join_path(folder.path(), "f");
  REQUIRE_OK(write_container(fs, path, sample_identity(), kSections));
  const auto reader = must(ContainerReader::open(must(fs.open_read(path)), sample_identity()));
  std::atomic<int> wrong{0};
  std::vector<std::thread> threads;
  for (uint64_t t = 0; t < 8; ++t) {
    threads.emplace_back([&, t] {
      std::mt19937_64 random(t);
      for (int i = 0; i < 200; ++i) {
        const auto& [name, bytes] = kSections[random() % kSections.size()];
        const uint64_t offset = random() % bytes.size();
        const uint64_t length = random() % (bytes.size() - offset);
        const auto part = reader.read_part(name, offset, length);
        const auto begin = bytes.begin() + static_cast<std::ptrdiff_t>(offset);
        if (!part.ok() || !std::equal(part->begin(), part->end(), begin, begin + static_cast<std::ptrdiff_t>(length))) ++wrong;
        if (i % 20 == 0 && !reader.check_all().ok()) ++wrong;
        if (i % 20 == 1 && reader.names().size() != kSections.size()) ++wrong;
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  CHECK(wrong.load() == 0);
}

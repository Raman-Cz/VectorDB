// Publishing twice with a crash in each publish, a full disk at each single call, and a crash inside
// of the only sync. Written by the reviewer.
#include <algorithm>
#include <set>

#include "store_test_disks.h"
#include "store_test_manifests.h"

using namespace vw;
using namespace vw::store;
using namespace vw::test;

namespace {

void prepare(SimFs& fs) {
  REQUIRE_OK(fs.create_folder("db"));
  REQUIRE_OK(fs.sync_folder("."));
  REQUIRE_OK(publish_manifest(fs, "db", sample_manifest(5)));
}

uint64_t generation_on(SimFs& fs) {
  const Manifest seen = must(read_manifest(fs, "db"));
  REQUIRE(seen == sample_manifest(seen.generation));
  return seen.generation;
}

}  // namespace

TEST_CASE("two publishes, each with a crash at any operation, leave one complete manifest") {
  SimFs plain(1);
  prepare(plain);
  const uint64_t before = plain.operations();
  REQUIRE_OK(publish_manifest(plain, "db", sample_manifest(6)));
  const uint64_t steps = plain.operations() - before;
  std::set<uint64_t> results;
  int finished = 0;
  for (uint64_t first = 1; first <= steps; ++first) {
    // A left-over MANIFEST.tmp can cost one operation more, so the crash is late enough at steps + 2.
    for (uint64_t second = 1; second <= steps + 2; ++second) {
      for (uint64_t seed = 1; seed <= std::max<uint64_t>(6, seeds(24)); ++seed) {
        CAPTURE(first);
        CAPTURE(second);
        CAPTURE(seed);
        SimFs fs(seed * 1000 + first * 50 + second);
        prepare(fs);
        if (seed % 3 == 0) fs.fail_sync_at(fs.operations() + first);
        else fs.crash_at(fs.operations() + first);
        CHECK_CODE(publish_manifest(fs, "db", sample_manifest(6)), Code::kIoError);
        if (seed % 2 == 0) fs.process_kill();  // the next process sees names that are not safe yet
        else fs.power_cut();
        const uint64_t seen = generation_on(fs);
        REQUIRE((seen == 5 || seen == 6));
        const uint64_t crash = fs.operations() + second;
        fs.crash_at(crash);
        const Status status = publish_manifest(fs, "db", sample_manifest(7));
        CHECK(status.ok() == (fs.operations() < crash));
        finished += status.ok();
        fs.power_cut();
        const uint64_t last = generation_on(fs);
        results.insert(last);
        if (status.ok()) REQUIRE(last == 7);
        else REQUIRE((last == 5 || last == 6 || last == 7));
        REQUIRE_OK(publish_manifest(fs, "db", sample_manifest(8)));
        fs.power_cut();
        REQUIRE(generation_on(fs) == 8);
      }
    }
  }
  CHECK(results == std::set<uint64_t>{5, 6, 7});
  CHECK(finished > 0);
}

TEST_CASE("a full disk at any single call gives the right code, and a second publish works") {
  uint64_t call = 1;
  int exhausted = 0;
  for (;; ++call) {
    CAPTURE(call);
    SimFs disk(call);
    prepare(disk);
    FaultFs fs(disk, FaultFs::Fault::kFull, call);
    const Status status = publish_manifest(fs, "db", sample_manifest(6));
    if (!fs.reached()) break;
    REQUIRE_FALSE(status.ok());
    REQUIRE(generation_on(disk) == 5);
    if (status.code() == Code::kResourceExhausted) {
      ++exhausted;
      CHECK(must(disk.list("db")) == std::vector<std::string>{"MANIFEST"});
      REQUIRE_OK(publish_manifest(fs, "db", sample_manifest(7)));
      disk.power_cut();
      CHECK(generation_on(disk) == 7);
    } else {
      CHECK_CODE(status, Code::kIoError);
    }
  }
  CHECK(exhausted == 5);  // create, body, header, footer, rename
}

TEST_CASE("one sync for each file is enough: the manifest is complete, and no wrong byte is given out") {
  const Sections sections = {{"small", pattern(300)}, {"large", pattern(9000, 2)}};
  int valid_end = 0;
  int torn = 0;
  for (uint64_t op = 1; op <= 12; ++op) {
    for (uint64_t seed = 1; seed <= seeds(300); ++seed) {
      SimFs fs(seed);
      prepare(fs);
      fs.crash_at(fs.operations() + op);
      static_cast<void>(publish_manifest(fs, "db", sample_manifest(6)));
      fs.power_cut();
      const uint64_t seen = generation_on(fs);
      REQUIRE((seen == 5 || seen == 6));
      fs.crash_at(fs.operations() + op);
      static_cast<void>(write_container(fs, "db/00000034.seg", sample_identity(), sections));
      fs.power_cut();
      auto file = fs.open_read("db/00000034.seg");
      if (!file.ok()) continue;
      const auto reader = ContainerReader::open(std::move(file).value(), sample_identity());
      if (!reader.ok()) continue;
      ++valid_end;
      if (!reader->check_all().ok()) ++torn;
      for (const auto& [name, bytes] : sections) {
        const auto read = reader->read(name);
        if (read.ok()) REQUIRE(read.value() == bytes);
        else CHECK_CODE(read.status(), Code::kDamaged);
      }
    }
  }
  CAPTURE(valid_end);
  CHECK(valid_end > 0);
  // The price of one sync: the end can arrive without the body. That is rare, so the few seeds of the
  // debug build do not show it. The container test about the only sync shows it in every build.
  if (seeds(300) == 300) CHECK(torn > 0);
}

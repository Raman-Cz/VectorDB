// Publishing on a disk that fails, fills up or loses power: the reader sees the old manifest or
// the new one, complete, and never anything else.
#include <algorithm>
#include <map>
#include <set>

#include "store_test_disks.h"
#include "store_test_manifests.h"

using namespace vw;
using namespace vw::store;
using namespace vw::test;

namespace {

Manifest larger_manifest() {
  Manifest m = sample_manifest(6);
  m.segments[0].row_count = 700000;  // more than one chunk of marks, so there are several writes
  m.segments[0].marks.clear();
  for (uint32_t row = 0; row < 700000; row += 40) m.segments[0].marks.push_back(row);
  return m;
}

// A disk on which the old manifest is safe.
void prepare(SimFs& fs, const Manifest& old_manifest) {
  REQUIRE_OK(fs.create_folder("db"));
  REQUIRE_OK(fs.sync_folder("."));
  REQUIRE_OK(publish_manifest(fs, "db", old_manifest));
}

// The disk operations of one publish: the number before the first one, and the number of the last.
std::pair<uint64_t, uint64_t> operations_of_publish(const Manifest& manifest) {
  SimFs fs(1);
  prepare(fs, sample_manifest());
  const uint64_t before = fs.operations();
  REQUIRE_OK(publish_manifest(fs, "db", manifest));
  return {before, fs.operations()};
}

// The chosen calls always fail with the chosen error. SimFs decides by chance which calls a full disk
// refuses.
class FailAt final : public ForwardFs {
 public:
  enum class Call { kCreate, kRename, kRemove, kSyncFolder };
  FailAt(Fs& fs, std::map<Call, Code> errors) : ForwardFs(fs), errors_(std::move(errors)) {}
  Result<std::unique_ptr<File>> create_or_replace(const std::string& path) override {
    VW_TRY(error(Call::kCreate));
    return fs_.create_or_replace(path);
  }
  Status rename(const std::string& from, const std::string& to) override {
    VW_TRY(error(Call::kRename));
    return fs_.rename(from, to);
  }
  Status remove(const std::string& path) override {
    VW_TRY(error(Call::kRemove));
    return fs_.remove(path);
  }
  Status sync_folder(const std::string& folder) override {
    VW_TRY(error(Call::kSyncFolder));
    return fs_.sync_folder(folder);
  }

 private:
  Status error(Call call) const {
    const auto it = errors_.find(call);
    return it == errors_.end() ? Status() : Status(it->second, "this call always fails");
  }
  std::map<Call, Code> errors_;
};
using Call = FailAt::Call;

}  // namespace

TEST_CASE("after a crash at any operation of a publish, the reader gets the old or the new manifest") {
  for (const Manifest& next : {sample_manifest(6), larger_manifest()}) {
    const Manifest old_manifest = sample_manifest(5);
    const auto [before, last] = operations_of_publish(next);
    const uint64_t last_seed = std::max<uint64_t>(10, seeds(next.segments[0].row_count > 1000 ? 30 : 400));
    uint64_t old_seen = 0;
    uint64_t new_seen = 0;
    for (uint64_t op = before + 1; op <= last; ++op) {
      for (uint64_t seed = 1; seed <= last_seed; ++seed) {
        CAPTURE(op);
        CAPTURE(seed);
        SimFs fs(seed);
        prepare(fs, old_manifest);
        REQUIRE(fs.operations() == before);
        fs.crash_at(op);
        CHECK_CODE(publish_manifest(fs, "db", next), Code::kIoError);
        if (seed % 5 == 0) fs.process_kill();
        fs.power_cut();
        const Manifest seen = must(read_manifest(fs, "db"));
        REQUIRE((seen == old_manifest || seen == next));
        ++(seen == next ? new_seen : old_seen);
        // The open that follows must be able to publish again, also over a left-over MANIFEST.tmp.
        if (seed % 10 == 0) {
          REQUIRE_OK(publish_manifest(fs, "db", sample_manifest(7)));
          CHECK(must(read_manifest(fs, "db")) == sample_manifest(7));
        }
      }
    }
    CHECK(old_seen >= last_seed);  // always, if the crash is in the first operation
    CHECK(new_seen > 0);
  }
}

TEST_CASE("a published manifest survives every power cut") {
  for (uint64_t seed = 1; seed <= seeds(300); ++seed) {
    CAPTURE(seed);
    SimFs fs(seed);
    prepare(fs, sample_manifest(5));
    REQUIRE_OK(publish_manifest(fs, "db", sample_manifest(6)));
    fs.power_cut();
    CHECK(must(read_manifest(fs, "db")) == sample_manifest(6));
  }
}

TEST_CASE("the first manifest of a folder is there completely or not at all") {
  SimFs plain(1);
  REQUIRE_OK(plain.create_folder("db"));
  REQUIRE_OK(plain.sync_folder("."));
  const uint64_t before = plain.operations();
  REQUIRE_OK(publish_manifest(plain, "db", sample_manifest()));
  int missing = 0;
  int complete = 0;
  for (uint64_t op = before + 1; op <= plain.operations(); ++op) {
    for (uint64_t seed = 1; seed <= seeds(200); ++seed) {
      CAPTURE(op);
      CAPTURE(seed);
      SimFs fs(seed);
      REQUIRE_OK(fs.create_folder("db"));
      REQUIRE_OK(fs.sync_folder("."));
      fs.crash_at(op);
      CHECK_CODE(publish_manifest(fs, "db", sample_manifest()), Code::kIoError);
      fs.power_cut();
      const auto seen = read_manifest(fs, "db");
      if (seen.ok()) {
        CHECK(seen.value() == sample_manifest());
        ++complete;
      } else {
        CHECK_CODE(seen.status(), Code::kNotFound);
        ++missing;
      }
    }
  }
  CHECK(missing > 50);
  CHECK(complete > 5);
}

TEST_CASE("a full disk at any write keeps the old manifest, and a later publish works") {
  const Manifest old_manifest = sample_manifest(5);
  const Manifest next = larger_manifest();
  const uint64_t old_size = manifest_bytes(old_manifest).size();
  const uint64_t new_size = manifest_bytes(next).size();
  int removed = 0;
  int left_over = 0;
  for (uint64_t room = 0; room < new_size; room += 1 + new_size / seeds(50)) {
    CAPTURE(room);
    SimFs fs(room + 1);
    prepare(fs, old_manifest);
    fs.set_capacity(old_size + room);
    CHECK_CODE(publish_manifest(fs, "db", next), Code::kResourceExhausted);
    // A full disk can also refuse the removal of MANIFEST.tmp.
    const auto files = must(fs.list("db"));
    const bool clean = files == std::vector<std::string>{"MANIFEST"};
    if (!clean) CHECK(files == std::vector<std::string>{"MANIFEST", "MANIFEST.tmp"});
    ++(clean ? removed : left_over);
    CHECK(must(read_manifest(fs, "db")) == old_manifest);
    fs.set_capacity(1 << 30);
    if (room % 2 == 0) fs.power_cut();
    CHECK(must(read_manifest(fs, "db")) == old_manifest);
    REQUIRE_OK(publish_manifest(fs, "db", next));
    CHECK(must(read_manifest(fs, "db")) == next);
    CHECK(must(fs.list("db")) == std::vector<std::string>{"MANIFEST"});
  }
  CHECK(removed > 0);
  CHECK(left_over > 0);
}

TEST_CASE("a failed write, sync, rename or folder sync is not reported as a full disk, and removes nothing") {
  const Manifest old_manifest = sample_manifest(5);
  const Manifest next = sample_manifest(6);
  const auto [before, last] = operations_of_publish(next);
  std::set<std::string> kinds;
  for (uint64_t op = before + 1; op <= last; ++op) {
    for (uint64_t seed = 1; seed <= seeds(60); ++seed) {
      CAPTURE(op);
      CAPTURE(seed);
      SimFs fs(seed);
      prepare(fs, old_manifest);
      fs.fail_write_at(op);  // the operation with this number fails, of any kind
      CHECK_CODE(publish_manifest(fs, "db", next), Code::kIoError);
      const auto trace = fs.trace();
      const auto files = must(fs.list("db"));
      const bool temporary_exists = std::ranges::find(files, "MANIFEST.tmp") != files.end();
      for (const std::string kind : {" write ", " sync db/", " rename ", " sync folder "}) {
        if (trace[op - 1].find(kind) == std::string::npos) continue;
        kinds.insert(kind);
        // After a failed sync nobody knows what is on the disk, so nothing may be deleted.
        CHECK(temporary_exists == (kind != " sync folder "));  // there it already has its new name
      }
      // After a failed sync no other sync may follow: it could report a false success.
      if (trace[op - 1].find(" sync ") != std::string::npos) {
        for (size_t i = op; i < trace.size(); ++i) CHECK(trace[i].find(" sync ") == std::string::npos);
      }
      const Manifest cached = must(read_manifest(fs, "db"));
      CHECK((cached == old_manifest || cached == next));
      fs.power_cut();
      const Manifest seen = must(read_manifest(fs, "db"));
      CHECK((seen == old_manifest || seen == next));
    }
  }
  CHECK(kinds.size() == 4);
}

TEST_CASE("a folder sync that reports a full disk is not a full disk for the caller") {
  SimFs fs(1);
  prepare(fs, sample_manifest(5));
  const Code full = Code::kResourceExhausted;
  FailAt create(fs, {{Call::kCreate, full}});
  CHECK_CODE(publish_manifest(create, "db", sample_manifest(6)), full);
  FailAt rename(fs, {{Call::kRename, full}});
  CHECK_CODE(publish_manifest(rename, "db", sample_manifest(6)), full);
  CHECK(must(fs.list("db")) == std::vector<std::string>{"MANIFEST"});
  CHECK(must(read_manifest(fs, "db")) == sample_manifest(5));
  FailAt sync_folder(fs, {{Call::kSyncFolder, full}});
  CHECK_CODE(publish_manifest(sync_folder, "db", sample_manifest(6)), Code::kIoError);
}

TEST_CASE("a full disk that also keeps MANIFEST.tmp is a full disk, but any other failed removal is an I/O error") {
  const Manifest old_manifest = sample_manifest(5);
  SimFs disk(1);
  prepare(disk, old_manifest);
  const uint64_t used = 4096 * ((manifest_bytes(old_manifest).size() + 4095) / 4096);
  const auto publish_with = [&](Code of_remove) {
    disk.set_capacity(used + 4096);  // room for the new name and one block, and not for the manifest
    FailAt fs(disk, {{Call::kRemove, of_remove}});
    const Status status = publish_manifest(fs, "db", sample_manifest(6));
    CHECK(must(disk.list("db")) == std::vector<std::string>{"MANIFEST", "MANIFEST.tmp"});
    CHECK(must(read_manifest(disk, "db")) == old_manifest);
    disk.set_capacity(1 << 30);
    return status;
  };
  CHECK_CODE(publish_with(Code::kIoError), Code::kIoError);
  CHECK_CODE(publish_with(Code::kInternal), Code::kIoError);
  CHECK_CODE(publish_with(Code::kResourceExhausted), Code::kResourceExhausted);
  // The left-over file does no harm.
  disk.power_cut();
  CHECK(must(read_manifest(disk, "db")) == old_manifest);
  REQUIRE_OK(publish_manifest(disk, "db", sample_manifest(6)));
  CHECK(must(read_manifest(disk, "db")) == sample_manifest(6));
  CHECK(must(disk.list("db")) == std::vector<std::string>{"MANIFEST"});
}

TEST_CASE("a publish writes the file, syncs all of it once, renames it, and then syncs the folder") {
  SimFs disk(1);
  prepare(disk, sample_manifest(5));
  RecordingFs fs(disk);
  REQUIRE_OK(publish_manifest(fs, "db", sample_manifest(6)));
  std::vector<std::string>& calls = fs.calls;
  CHECK(std::ranges::count(calls, "write") >= 2);
  calls.erase(std::ranges::unique(calls).begin(), calls.end());  // several writes become one word
  CHECK(calls == std::vector<std::string>{"create", "write", "sync full", "rename", "sync folder"});
}

TEST_CASE("a left-over MANIFEST.tmp is ignored by the reader and replaced by the next publish") {
  SimFs fs(1);
  prepare(fs, sample_manifest(5));
  auto left_over = must(fs.create("db/MANIFEST.tmp"));
  REQUIRE_OK(left_over->write_at(0, pattern(100000)));
  CHECK(must(read_manifest(fs, "db")) == sample_manifest(5));
  REQUIRE_OK(publish_manifest(fs, "db", sample_manifest(6)));
  CHECK(must(read_manifest(fs, "db")) == sample_manifest(6));
  CHECK(must(fs.list("db")) == std::vector<std::string>{"MANIFEST"});
}

TEST_CASE("publish and read work on the real disk") {
  TempFolder folder;
  Fs& fs = real_env().fs;
  CHECK_CODE(read_manifest(fs, folder.path()).status(), Code::kNotFound);
  for (uint64_t generation = 1; generation <= 3; ++generation) {
    REQUIRE_OK(publish_manifest(fs, folder.path(), sample_manifest(generation)));
    CHECK(must(read_manifest(fs, folder.path())) == sample_manifest(generation));
  }
  CHECK(must(fs.list(folder.path())) == std::vector<std::string>{"MANIFEST"});
}

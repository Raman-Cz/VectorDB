// Publishing on a disk that fails, fills up or loses power: the reader sees the old manifest or
// the new one, complete, and never anything else.
#include "store_test_manifests.h"

using namespace vw;
using namespace vw::store;
using namespace vw::test;

namespace {

Manifest larger_manifest() {
  Manifest m = sample_manifest(6);
  m.segments[0].row_count = 700000;  // more than one chunk of marks, so there are several writes
  m.segments[0].marks.clear();
  for (uint32_t row = 0; row < 700000; row += 3) m.segments[0].marks.push_back(row);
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

// "Disk full" can also come from other calls than a write. SimFs reports it only for writes.
class FullAt final : public Fs {
 public:
  enum class Call { kCreate, kRename, kSyncFolder };
  FullAt(Fs& fs, Call call) : fs_(fs), call_(call) {}
  Result<std::unique_ptr<File>> create(const std::string& path) override { return fs_.create(path); }
  Result<std::unique_ptr<File>> create_or_replace(const std::string& path) override {
    if (call_ == Call::kCreate) return full();
    return fs_.create_or_replace(path);
  }
  Result<std::unique_ptr<File>> open_read(const std::string& path) override { return fs_.open_read(path); }
  Status rename(const std::string& from, const std::string& to) override {
    return call_ == Call::kRename ? full() : fs_.rename(from, to);
  }
  Status remove(const std::string& path) override { return fs_.remove(path); }
  Result<std::vector<std::string>> list(const std::string& folder) override { return fs_.list(folder); }
  Status create_folder(const std::string& folder) override { return fs_.create_folder(folder); }
  Status sync_folder(const std::string& folder) override {
    return call_ == Call::kSyncFolder ? full() : fs_.sync_folder(folder);
  }
  Result<uint64_t> free_space(const std::string& folder) override { return fs_.free_space(folder); }
  Result<std::unique_ptr<FolderLock>> lock(const std::string& folder, const std::string& note) override {
    return fs_.lock(folder, note);
  }

 private:
  static Status full() { return {Code::kResourceExhausted, "the disk is full"}; }
  Fs& fs_;
  Call call_;
};

}  // namespace

TEST_CASE("after a crash at any operation of a publish, the reader gets the old or the new manifest") {
  for (const Manifest& next : {sample_manifest(6), larger_manifest()}) {
    const Manifest old_manifest = sample_manifest(5);
    const auto [before, last] = operations_of_publish(next);
    const uint64_t seeds = next.segments[0].row_count > 1000 ? 30 : 400;
    int old_seen = 0;
    int new_seen = 0;
    for (uint64_t op = before + 1; op <= last; ++op) {
      for (uint64_t seed = 1; seed <= seeds; ++seed) {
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
    CHECK(old_seen > 50);
    CHECK(new_seen > 5);
  }
}

TEST_CASE("a published manifest survives every power cut") {
  for (uint64_t seed = 1; seed <= 300; ++seed) {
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
    for (uint64_t seed = 1; seed <= 200; ++seed) {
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
  for (uint64_t room = 0; room < new_size; room += 1 + new_size / 50) {
    CAPTURE(room);
    SimFs fs(room + 1);
    prepare(fs, old_manifest);
    fs.set_capacity(old_size + room);
    CHECK_CODE(publish_manifest(fs, "db", next), Code::kResourceExhausted);
    CHECK(must(fs.list("db")) == std::vector<std::string>{"MANIFEST"});
    CHECK(must(read_manifest(fs, "db")) == old_manifest);
    fs.set_capacity(1 << 30);
    if (room % 2 == 0) fs.power_cut();
    CHECK(must(read_manifest(fs, "db")) == old_manifest);
    REQUIRE_OK(publish_manifest(fs, "db", next));
    CHECK(must(read_manifest(fs, "db")) == next);
  }
}

TEST_CASE("a failed write, sync, rename or folder sync is never reported as a full disk") {
  const Manifest old_manifest = sample_manifest(5);
  const Manifest next = sample_manifest(6);
  const auto [before, last] = operations_of_publish(next);
  std::set<std::string> kinds;
  for (uint64_t op = before + 1; op <= last; ++op) {
    for (uint64_t seed = 1; seed <= 60; ++seed) {
      CAPTURE(op);
      CAPTURE(seed);
      SimFs fs(seed);
      prepare(fs, old_manifest);
      fs.fail_write_at(op);  // the operation with this number fails, of any kind
      CHECK_CODE(publish_manifest(fs, "db", next), Code::kIoError);
      const auto trace = fs.trace();
      for (const char* kind : {" write ", " sync db/", " rename ", " sync folder "}) {
        if (trace[op - 1].find(kind) != std::string::npos) kinds.insert(kind);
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

TEST_CASE("a rename or folder sync that reports a full disk is not a full disk for the caller") {
  SimFs fs(1);
  prepare(fs, sample_manifest(5));
  FullAt create(fs, FullAt::Call::kCreate);
  CHECK_CODE(publish_manifest(create, "db", sample_manifest(6)), Code::kResourceExhausted);
  FullAt rename(fs, FullAt::Call::kRename);
  CHECK_CODE(publish_manifest(rename, "db", sample_manifest(6)), Code::kIoError);
  FullAt sync_folder(fs, FullAt::Call::kSyncFolder);
  CHECK_CODE(publish_manifest(sync_folder, "db", sample_manifest(6)), Code::kIoError);
}

TEST_CASE("a full disk where MANIFEST.tmp cannot be removed is not a clean full disk") {
  const Manifest old_manifest = sample_manifest(5);
  SimFs fs(1);
  prepare(fs, old_manifest);
  fs.set_capacity(manifest_bytes(old_manifest).size() + 100);
  fs.fail_write_at(fs.operations() + 3);  // create, write (the disk is full), remove
  CHECK_CODE(publish_manifest(fs, "db", sample_manifest(6)), Code::kIoError);
  CHECK(fs.trace().back().find("remove") != std::string::npos);
  CHECK(must(read_manifest(fs, "db")) == old_manifest);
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

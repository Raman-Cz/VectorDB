// Segments on a disk that fails or loses power, readers in many threads, and the memory that a
// hostile file can ask for.
#include <algorithm>
#include <atomic>
#include <limits>
#include <map>
#include <thread>

#include "store_test_disks.h"
#include "store_test_memory.h"
#include "store_test_segments.h"

using namespace vw;
using namespace vw::store;
using namespace vw::test;

namespace {

enum class Seen { kNothing, kRefused, kTorn, kComplete };

// The rule for every fault: a segment that opens gives right content or kDamaged. Only the texts and
// the index bytes can be torn, because open reads everything else.
Seen look(SimFs& fs, const SegmentContent& content) {
  const auto opened = open_sample(fs);
  if (!opened.ok()) {
    CHECK((opened.status().code() == Code::kDamaged || opened.status().code() == Code::kNotFound));
    return opened.status().code() == Code::kNotFound ? Seen::kNothing : Seen::kRefused;
  }
  const SegmentReader& reader = *opened.value();
  const Status all = reader.check_all();
  if (all.ok()) {
    check_same_content(reader, content);
    return Seen::kComplete;
  }
  CHECK_CODE(all, Code::kDamaged);
  for (uint32_t row = 0; row < reader.row_count(); ++row) {
    const auto text = reader.text(2, row);
    if (text.ok()) REQUIRE(text.value() == content.texts.at(2)[row]);
    if (!text.ok()) CHECK_CODE(text.status(), Code::kDamaged);
  }
  for (const auto& [name, bytes] : content.extra) {
    const auto read = reader.extra(name);
    if (read.ok()) REQUIRE(read.value() == bytes);
    if (!read.ok()) CHECK_CODE(read.status(), Code::kDamaged);
  }
  check_same_memory(reader, content);
  return Seen::kTorn;
}

SegmentContent content_for_faults() {
  SegmentContent content = sample_content(12);
  content.texts[2][0] = std::string(70000, 'z');  // more than one chunk, so there are several writes
  return content;
}

}  // namespace

TEST_CASE("after a power cut at any operation of write_segment, a segment gives right content or damage") {
  const SegmentContent content = content_for_faults();
  SimFs plain(1);
  REQUIRE_OK(plain.create_folder("db"));
  const uint64_t before = plain.operations();
  must(write_sample(plain, content));
  const auto lines = plain.trace();
  CHECK(std::ranges::count_if(lines, [](const std::string& line) { return line.find(" write ") != std::string::npos; }) >= 4);
  std::map<Seen, uint64_t> count;
  for (uint64_t op = before + 1; op <= plain.operations(); ++op) {
    for (uint64_t seed = 1; seed <= seeds(200); ++seed) {
      CAPTURE(op);
      CAPTURE(seed);
      SimFs fs(seed);
      REQUIRE_OK(fs.create_folder("db"));
      fs.crash_at(op);
      CHECK_CODE(write_sample(fs, content).status(), Code::kIoError);
      const bool killed = seed % 4 == 0;
      if (killed) {
        fs.process_kill();
      } else {
        fs.power_cut();
      }
      const Seen seen = look(fs, content);
      if (killed) CHECK(seen != Seen::kTorn);  // all writes before the last one are there
      ++count[seen];
    }
  }
  CHECK(count[Seen::kRefused] > seeds(200));
  CHECK(count[Seen::kComplete] > seeds(200) / 20);
}

TEST_CASE("a segment with a right end and a torn text opens, and only the torn text is damage") {
  SegmentContent content = sample_content(12);
  content.texts[2][0] = std::string(3 * kChunk, 'z');  // at least one chunk holds nothing else
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  must(write_sample(fs, content));
  // The disk lost one block of the second chunk. A power cut before the end of the sync can do that.
  fs.overwrite("db/00000034.seg", kHeader + kChunk + 8192, Bytes(4096, 0));
  CHECK(look(fs, content) == Seen::kTorn);
  const auto reader = must(open_sample(fs));
  CHECK_CODE(reader->text(2, 0).status(), Code::kDamaged);
  CHECK(must(reader->text(2, 1)) == content.texts[2][1]);
  CHECK(must(reader->extra("codes.1")) == content.extra["codes.1"]);
}

TEST_CASE("after a failed write or sync nothing more is written, and a full disk leaves no complete segment") {
  const SegmentContent content = content_for_faults();
  SimFs plain(1);
  REQUIRE_OK(plain.create_folder("db"));
  const uint64_t before = plain.operations();
  const uint64_t size = must(write_sample(plain, content));
  for (uint64_t op = before + 1; op <= plain.operations(); ++op) {
    for (uint64_t seed = 1; seed <= seeds(40); ++seed) {
      CAPTURE(op);
      CAPTURE(seed);
      SimFs fs(seed);
      REQUIRE_OK(fs.create_folder("db"));
      fs.fail_write_at(op);  // the same number also fails if the operation is a sync
      CHECK_CODE(write_sample(fs, content).status(), Code::kIoError);
      CHECK(fs.operations() == op);
      look(fs, content);  // it may look complete, but it never shows wrong bytes
      fs.power_cut();
      look(fs, content);
    }
  }
  for (uint64_t capacity = 0; capacity < size; capacity += 1 + size / seeds(80)) {
    CAPTURE(capacity);
    SimFs fs(capacity + 1);
    REQUIRE_OK(fs.create_folder("db"));
    fs.set_capacity(capacity);
    CHECK_CODE(write_sample(fs, content).status(), Code::kResourceExhausted);
    const Seen seen = look(fs, content);
    CHECK((seen == Seen::kNothing || seen == Seen::kRefused));
  }
}

TEST_CASE("a segment is synced once, completely, and after its last write") {
  SimFs disk(1);
  REQUIRE_OK(disk.create_folder("db"));
  RecordingFs fs(disk);
  must(write_sample(fs, content_for_faults()));
  std::vector<std::string>& calls = fs.calls;
  calls.erase(std::ranges::unique(calls).begin(), calls.end());  // several writes become one word
  CHECK(calls == std::vector<std::string>{"create", "write", "sync full"});
}

TEST_CASE("an unreadable segment is a read error and not damage") {
  OneFile disk(segment_bytes(sample_content(5)));
  const auto reader = must(open_sample(disk.fs()));
  disk.fs().set_unreadable(disk.path(), true);
  CHECK_CODE(open_sample(disk.fs()).status(), Code::kIoError);
  CHECK_CODE(reader->text(2, 0).status(), Code::kIoError);
  CHECK_CODE(reader->extra("codes.1").status(), Code::kIoError);
  CHECK_CODE(reader->check_all(), Code::kIoError);
  CHECK(reader->find(reader->id(4)) == 4U);  // what is in memory still works
}

TEST_CASE("many threads read one segment at the same time") {
  TempFolder folder;  // the real disk, because the lock of the simulated one could hide a race
  Fs& fs = real_env().fs;
  const SegmentContent content = content_for_faults();
  must(write_segment(fs, folder.path(), id16(1), 34, kKey, content));
  const auto reader = must(SegmentReader::open(fs, folder.path(), id16(1), 34, kKey, std::nullopt));
  SUBCASE("through one open file") {}
  SUBCASE("each call opens the file") { reader->close_file(); }
  std::atomic<int> wrong{0};
  std::vector<std::thread> threads;
  for (uint32_t t = 0; t < 8; ++t) {
    threads.emplace_back([&, t] {
      for (uint32_t i = 0; i < 150; ++i) {
        const uint32_t row = (i * 5 + t) % reader->row_count();
        const auto text = reader->text(2, row);
        if (!text.ok() || text.value() != content.texts.at(2)[row]) ++wrong;
        if (reader->find(content.ids[row]) != row || reader->find("missing").has_value()) ++wrong;
        if (reader->slot_of(*reader->vectors(4), row).has_value() != (row % 2 == 1)) ++wrong;
        if (i % 25 == 0 && (!reader->check_all().ok() || !reader->extra("codes.1").ok())) ++wrong;
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  CHECK(wrong.load() == 0);
}

TEST_CASE("a hostile file cannot ask for more memory than its size") {
  const Watchdog watchdog(60);  // a length that is believed can also cost any amount of time
  const Bytes good = segment_bytes(sample_content(5));
  std::vector<Bytes> files = {good};
  const auto add = [&](const std::string& name, uint64_t at, auto value) {
    files.push_back(with_section(good, name, [&](Bytes& bytes) { put_at(bytes, at, value); }));
  };
  const uint64_t max = std::numeric_limits<uint64_t>::max();
  for (const uint32_t rows : {1U << 20, 0x3FFFFFFFU, 0xFFFFFFFEU, 0xFFFFFFFFU}) add("rows", 0, rows);
  for (const uint64_t count : {uint64_t{1} << 30, uint64_t{1} << 40, max / 8, max}) {
    add("rows", 4, count);   // text fields
    add("rows", 20, count);  // vector fields
    add("ids.starts", 40, count);
    add("metadata.starts", 40, count);
    add("text.2.starts", 40, count);
    add("text.2.starts", 8, count);
  }
  for (const uint32_t dim : {1U << 28, 0xFFFFFFFFU}) add("rows", 32, dim);
  // The same in the numbers of the container itself.
  const Layout l = layout_of(good);
  for (const uint64_t huge : {uint64_t{1} << 30, uint64_t{1} << 50, max}) {
    for (const uint64_t at : {l.footer_at + 4 + 4 + 4 + 8, l.tail_at, l.tail_at + 8}) {
      Bytes bad = good;
      put_at(bad, at, huge);
      if (at < l.tail_at) repair(bad, l);
      files.push_back(bad);
    }
  }
  for (size_t i = 0; i < files.size(); ++i) {
    CAPTURE(i);
    OneFile disk(files[i]);
    forget_largest_request();
    const auto reader = open_sample(disk.fs());
    const uint64_t largest = largest_request();
    CHECK(reader.ok() == (i == 0));
    CHECK(largest > 0);
    CHECK(largest <= files[i].size());
  }
}

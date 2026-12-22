// Segments on a disk that fails or loses power, readers in many threads, and the memory that a
// hostile file can ask for.
#include <atomic>
#include <cstdlib>
#include <limits>
#include <new>
#include <thread>

#include "store_test_segments.h"

namespace {
std::atomic<uint64_t> g_largest{0};  // the largest piece of memory that was asked for
}

// The whole test program uses these. They only add the measurement.
void* operator new(size_t size) {
  uint64_t seen = g_largest.load(std::memory_order_relaxed);
  while (size > seen && !g_largest.compare_exchange_weak(seen, size, std::memory_order_relaxed)) {
  }
  void* memory = std::malloc(size == 0 ? 1 : size);
  if (memory == nullptr) throw std::bad_alloc();
  return memory;
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, size_t) noexcept { std::free(memory); }

using namespace vw;
using namespace vw::store;
using namespace vw::test;

namespace {

enum class Seen { kNothing, kRefused, kComplete };

// The rule for every fault: a segment that opens is complete, and all of it is right.
Seen look(SimFs& fs, const SegmentContent& content) {
  const auto reader = open_sample(fs);
  if (!reader.ok()) {
    CHECK((reader.status().code() == Code::kDamaged || reader.status().code() == Code::kNotFound));
    return reader.status().code() == Code::kNotFound ? Seen::kNothing : Seen::kRefused;
  }
  REQUIRE_OK(reader.value()->check_all());
  check_same_content(*reader.value(), content);
  return Seen::kComplete;
}

SegmentContent content_for_faults() {
  SegmentContent content = sample_content(12);
  content.texts[2][0] = std::string(70000, 'z');  // more than one chunk, so there are several writes
  return content;
}

}  // namespace

TEST_CASE("after a power cut at any operation of write_segment, a segment that opens is complete") {
  const SegmentContent content = content_for_faults();
  SimFs plain(1);
  REQUIRE_OK(plain.create_folder("db"));
  must(write_sample(plain, content));
  const uint64_t last = plain.operations();
  CHECK(last >= 7);  // folder, file, two or more pieces of the body, header, sync, footer, sync
  int complete = 0;
  int refused = 0;
  for (uint64_t op = 2; op <= last; ++op) {
    for (uint64_t seed = 1; seed <= 200; ++seed) {
      CAPTURE(op);
      CAPTURE(seed);
      SimFs fs(seed);
      REQUIRE_OK(fs.create_folder("db"));
      fs.crash_at(op);
      CHECK_CODE(write_sample(fs, content).status(), Code::kIoError);
      if (seed % 4 == 0) {
        fs.process_kill();
      } else {
        fs.power_cut();
      }
      const Seen seen = look(fs, content);
      complete += seen == Seen::kComplete;
      refused += seen == Seen::kRefused;
    }
  }
  CHECK(complete > 10);
  CHECK(refused > 100);
}

TEST_CASE("after a failed write, a failed sync or a full disk, the segment does not open") {
  const SegmentContent content = content_for_faults();
  SimFs plain(1);
  REQUIRE_OK(plain.create_folder("db"));
  const uint64_t size = must(write_sample(plain, content));
  for (uint64_t op = 2; op <= plain.operations(); ++op) {
    for (uint64_t seed = 1; seed <= 40; ++seed) {
      CAPTURE(op);
      CAPTURE(seed);
      SimFs fs(seed);
      REQUIRE_OK(fs.create_folder("db"));
      fs.fail_write_at(op);  // the same number also fails if the operation is a sync
      CHECK_CODE(write_sample(fs, content).status(), Code::kIoError);
      CHECK(look(fs, content) != Seen::kComplete);
      fs.power_cut();
      look(fs, content);
    }
  }
  for (uint64_t capacity = 0; capacity < size; capacity += 997) {
    CAPTURE(capacity);
    SimFs fs(capacity + 1);
    REQUIRE_OK(fs.create_folder("db"));
    fs.set_capacity(capacity);
    CHECK_CODE(write_sample(fs, content).status(), Code::kResourceExhausted);
    CHECK(look(fs, content) == Seen::kRefused);
  }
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
  const auto reader = must(SegmentReader::open(fs, folder.path(), id16(1), 34, kKey));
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
    g_largest = 0;
    const auto reader = open_sample(disk.fs());
    const uint64_t largest = g_largest;
    CHECK(reader.ok() == (i == 0));
    CHECK(largest > 0);
    CHECK(largest <= files[i].size());
  }
}

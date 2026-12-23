// The largest size of a file: the writer never makes more, and the reader refuses a file that claims
// more before it takes memory.
#include <algorithm>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <functional>
#include <limits>
#include <new>

#include "store_test_disks.h"
#include "store_test_layout.h"
#include "store_test_manifests.h"
#include "store_test_memory.h"
#include "store_test_segments.h"

namespace {
std::atomic<uint64_t> g_largest{0};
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

void vw::test::forget_largest_request() { g_largest = 0; }
uint64_t vw::test::largest_request() { return g_largest; }

using namespace vw;
using namespace vw::store;
using namespace vw::test;

namespace {

constexpr uint64_t kMiB = 1024 * 1024;
// The numbers of DESIGN section 6, written here a second time.
constexpr uint64_t kLargestFile = 16 * 1024 * kMiB;
constexpr uint64_t kLargestManifest = 64 * kMiB;

// Runs `body` in a child process. True if the child reached the end of `body` within the time.
bool ends_normally(const std::function<void()>& body, unsigned seconds) {
  const pid_t child = ::fork();
  REQUIRE(child >= 0);
  if (child == 0) {
    static_cast<void>(::freopen("/dev/null", "w", stderr));
    std::signal(SIGALRM, SIG_DFL);
    std::signal(SIGABRT, SIG_DFL);
    ::alarm(seconds);
    try {
      body();
    } catch (...) {
      ::_exit(9);  // core code has no catch, so the real process would stop here
    }
    ::_exit(0);
  }
  int state = 0;
  REQUIRE(::waitpid(child, &state, 0) == child);
  return WIFEXITED(state) && WEXITSTATUS(state) == 0;
}

Result<ContainerReader> open_as(FileKind kind, std::unique_ptr<File> file) {
  if (kind == FileKind::kManifest) return ContainerReader::open_manifest(std::move(file));
  return ContainerReader::open(std::move(file), {kind, id16(1), 34});
}

Bytes header_of(FileKind kind) {
  Bytes file = raw_file({}, {kind, id16(1), kind == FileKind::kManifest ? 0U : 34U});
  file.resize(kHeader);
  return file;
}

// A file with one section "x" of so many zeros and right checksums, without its body.
struct ZeroFile {
  std::unique_ptr<File> file;
  uint64_t size;
};
ZeroFile zero_file(FileKind kind, uint64_t length) {
  const uint64_t body = (length + 63) / 64 * 64;
  const Bytes chunk(kChunk, 0);
  const uint32_t whole = crc32c_portable(chunk);
  ByteWriter footer;
  footer.put(uint32_t{1});
  footer.put_string("x");
  footer.put(kHeader);
  footer.put(length);
  for (uint64_t i = 0; i < body / kChunk; ++i) footer.put(whole);
  if (body % kChunk != 0) footer.put(crc32c_portable(ByteSpan(chunk).first(body % kChunk)));
  const uint64_t footer_length = footer.size();
  const uint32_t checksum = crc32c_portable(footer.span());
  footer.put(kHeader + body);
  footer.put(footer_length);
  footer.put(checksum);
  footer.put_bytes(as_bytes("vecwellE"));
  const uint64_t size = kHeader + body + footer.size();
  return {std::make_unique<SparseFile>(header_of(kind), footer.take(), size), size};
}

// The longest section, in whole steps of 64 bytes, with which a file of one section "x" still fits.
uint64_t longest_section(uint64_t largest) {
  const auto size = [](uint64_t body) { return kHeader + body + 4 + 21 + 4 * ((body + kChunk - 1) / kChunk) + kTail; };
  uint64_t body = largest - kHeader;
  while (size(body) > largest) body -= 64;
  return body;
}

// Memory from the system. A vector of this size costs seconds in the debug build, because that build
// makes and destroys each byte with a function call.
class Pages {
 public:
  Pages(uint64_t size, int access) : size_(size), memory_(::mmap(nullptr, size, access, MAP_PRIVATE | MAP_ANON, -1, 0)) {
    REQUIRE(memory_ != MAP_FAILED);
  }
  ~Pages() { ::munmap(memory_, size_); }
  Pages(const Pages&) = delete;
  Pages& operator=(const Pages&) = delete;
  std::span<uint8_t> bytes() const { return {static_cast<uint8_t*>(memory_), size_}; }

 private:
  uint64_t size_;
  void* memory_;
};

// A file in such memory.
class PagesFile final : public File {
 public:
  PagesFile(const Pages& pages, uint64_t& written) : pages_(pages), written_(written) {}
  Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override {
    if (offset >= written_) return size_t{0};
    const size_t count = std::min<uint64_t>(out.size(), written_ - offset);
    std::memcpy(out.data(), pages_.bytes().data() + offset, count);
    return count;
  }
  Status write_at(uint64_t offset, ByteSpan bytes) override {
    REQUIRE(offset + bytes.size() <= pages_.bytes().size());
    if (!bytes.empty()) std::memcpy(pages_.bytes().data() + offset, bytes.data(), bytes.size());
    written_ = std::max<uint64_t>(written_, offset + bytes.size());
    return {};
  }
  Status sync(SyncKind) override { return {}; }
  Result<uint64_t> size() override { return written_; }

 private:
  const Pages& pages_;
  uint64_t& written_;  // the end of the last byte that was written
};

}  // namespace

TEST_CASE("a sparse file of two blocks does not stop the process") {  // written by the reviewer
  const uint64_t size = uint64_t{1} << 62;
  const Bytes header = raw_file({}, sample_identity());
  const uint64_t footer_length = uint64_t{3} << 46;  // below the limit for a body of that size
  ByteWriter tail;
  tail.put(size - 28 - footer_length - (size - 28 - footer_length) % 64);
  tail.put(footer_length + (size - 28 - footer_length) % 64);
  tail.put(uint32_t{0});
  tail.put_bytes(as_bytes("vecwellE"));
  const Bytes last = tail.take();
  CHECK(ends_normally([&] {
    auto file = std::make_unique<SparseFile>(Bytes(header.begin(), header.begin() + 4096), last, size);
    static_cast<void>(ContainerReader::open(std::move(file), sample_identity()).ok());
  }, 20));
}

TEST_CASE("a file that claims more than the largest size is refused before memory is taken") {
  const uint64_t max = std::numeric_limits<uint64_t>::max();
  for (const FileKind kind : {FileKind::kManifest, FileKind::kSegment, FileKind::kGraph}) {
    const uint64_t limit = kind == FileKind::kManifest ? kLargestManifest : kLargestFile;
    for (const uint64_t size : {limit + 1, limit + 64, 2 * limit, uint64_t{1} << 44, uint64_t{1} << 55, uint64_t{1} << 62, max}) {
      CAPTURE(size);
      auto file = std::make_unique<SparseFile>(header_of(kind), Bytes(kTail, 0), size);
      forget_largest_request();
      const auto reader = open_as(kind, std::move(file));
      const uint64_t largest = largest_request();
      REQUIRE_FALSE(reader.ok());
      CHECK_CODE(reader.status(), Code::kDamaged);
      CHECK_MESSAGE(reader.status().message().find("at most " + std::to_string(limit)) != std::string::npos, reader.status().message());
      CHECK(largest < kHeader);  // not even the header was read
    }
  }
}

TEST_CASE("a file of the largest size opens, with memory for its footer only") {
  for (const FileKind kind : {FileKind::kManifest, FileKind::kSegment}) {
    const uint64_t limit = kind == FileKind::kManifest ? kLargestManifest : kLargestFile;
    const uint64_t length = longest_section(limit);
    ZeroFile zero = zero_file(kind, length);
    REQUIRE(zero.size <= limit);
    REQUIRE(zero.size + 64 > limit);
    forget_largest_request();
    const auto reader = must(open_as(kind, std::move(zero.file)));
    CHECK(largest_request() <= limit / kChunk * 4 + 4096);  // the checksums, 4 bytes for 64 KiB
    CHECK(must(reader.length("x")) == length);
    CHECK(must(reader.read_part("x", length - 100, 100)) == Bytes(100, 0));
    ZeroFile larger = zero_file(kind, length + 64);
    REQUIRE(larger.size > limit);
    CHECK_CODE(open_as(kind, std::move(larger.file)).status(), Code::kDamaged);
  }
}

TEST_CASE("the writer fills a file up to the largest size, and not further") {
  const uint64_t length = longest_section(kLargestManifest);
  const Pages content(length, PROT_READ | PROT_WRITE);
  content.bytes()[length - 1] = 7;
  const Pages disk(kLargestManifest + 4096, PROT_READ | PROT_WRITE);
  uint64_t written = 0;
  {
    ContainerWriter writer(std::make_unique<PagesFile>(disk, written), kManifestIdentity);
    REQUIRE_OK(writer.add_section("x", content.bytes()));
    REQUIRE_OK(writer.finish());
    CHECK(writer.size() == written);
    CHECK(written <= kLargestManifest);
    CHECK(written + 64 > kLargestManifest);
  }
  const auto reader = must(ContainerReader::open_manifest(std::make_unique<PagesFile>(disk, written)));
  CHECK(must(reader.read_part("x", length - 2, 2)) == Bytes{0, 7});

  written = 0;
  ContainerWriter writer(std::make_unique<PagesFile>(disk, written), kManifestIdentity);
  REQUIRE_OK(writer.add_section("x", content.bytes()));
  const uint64_t before = written;
  CHECK_CODE(writer.begin_section("the footer has no room for this name"), Code::kTooLarge);
  CHECK_CODE(writer.finish(), Code::kTooLarge);
  CHECK(written == before);
}

TEST_CASE("the writer refuses one byte too many before it looks at the bytes") {
  const Pages nothing(kLargestFile, PROT_NONE);  // a read of one byte stops the test
  for (const FileIdentity& identity : {kManifestIdentity, sample_identity()}) {
    const uint64_t limit = identity.kind == FileKind::kManifest ? kLargestManifest : kLargestFile;
    for (const uint64_t length : {longest_section(limit) + 1, limit}) {
      CAPTURE(length);
      uint64_t written = 0;
      ContainerWriter writer(std::make_unique<PagesFile>(nothing, written), identity);
      REQUIRE_OK(writer.add_section("x", pattern(100)));
      CHECK_CODE(writer.append(nothing.bytes().first(length - 100)), Code::kTooLarge);
      CHECK_CODE(writer.append({}), Code::kTooLarge);  // the error stays
      CHECK_CODE(writer.finish(), Code::kTooLarge);
      CHECK(written == 0);
    }
  }
}

TEST_CASE("a manifest above 64 MiB is refused, and the old one still counts") {
  Manifest large = sample_manifest(6);
  large.segments.clear();
  large.schemas.clear();
  large.next_collection = 1000;
  Schema schema;
  schema.next_field_id = 1000;
  for (uint32_t i = 0; i < kMaxOtherFields; ++i) {
    const std::string name = std::string(kMaxNameBytes - 3, 'n') + std::to_string(100 + i);
    schema.texts.push_back({1 + i, name});
    schema.fields.push_back({1 + kMaxOtherFields + i, name, 1});
  }
  for (uint64_t i = 0; i < 260; ++i) {
    schema.collection = 1 + i;
    schema.name = std::to_string(i);
    large.schemas.push_back(schema);
  }
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  REQUIRE_OK(publish_manifest(fs, "db", sample_manifest(5)));
  // Nothing is written before the size is known, so the second call after the create is the removal.
  FaultFs full(fs, FaultFs::Fault::kFull, 2);
  CHECK_CODE(publish_manifest(full, "db", large), Code::kTooLarge);
  CHECK(must(fs.list("db")) == std::vector<std::string>{"MANIFEST", "MANIFEST.tmp"});
  CHECK_CODE(publish_manifest(fs, "db", large), Code::kTooLarge);
  CHECK(must(fs.list("db")) == std::vector<std::string>{"MANIFEST"});
  CHECK(must(read_manifest(fs, "db")) == sample_manifest(5));
  large.schemas.resize(2);
  REQUIRE_OK(publish_manifest(fs, "db", large));
  CHECK(must(read_manifest(fs, "db")) == large);
}

TEST_CASE("marks take at most 32 times their size in the file") {  // written by the reviewer
  Manifest m = sample_manifest();
  m.segments.resize(1);
  m.segments[0].graphs.clear();
  m.segments[0].row_count = 1024 * 1024;
  m.segments[0].marks.resize(m.segments[0].row_count);
  for (uint32_t row = 0; row < m.segments[0].row_count; ++row) m.segments[0].marks[row] = row;
  const Bytes file = manifest_bytes(m);
  const Manifest back = must(read_bytes(file));
  // The decision: the form stays, and the limit of 64 MiB bounds the memory. manifest.h gives this number.
  CHECK(back.segments[0].marks.capacity() * sizeof(uint32_t) <= 32 * file.size());
  CHECK(32 * kLargestManifest == 2 * 1024 * kMiB);
}

TEST_CASE("a segment with another size than the manifest says is refused before it is read") {
  OneFile disk(segment_bytes(sample_content(5)));
  const uint64_t size = disk.fs().content(disk.path())->size();
  REQUIRE_OK(open_sample(disk.fs(), kKey, size).status());
  REQUIRE_OK(open_sample(disk.fs(), kKey, std::nullopt).status());
  FaultFs unreadable(disk.fs(), FaultFs::Fault::kReadError, 1);  // the first read would be an I/O error
  for (const uint64_t expected : {uint64_t{0}, size - 1, size + 1, std::numeric_limits<uint64_t>::max()}) {
    const Status status = open_sample(unreadable, kKey, expected).status();
    CHECK_CODE(status, Code::kDamaged);
    CHECK_MESSAGE(status.message().find("the manifest says " + std::to_string(expected)) != std::string::npos, status.message());
  }
  CHECK_FALSE(unreadable.reached());
}

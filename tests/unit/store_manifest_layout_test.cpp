// The stored form of the manifest, byte by byte: a change by accident is noticed here.
#include <limits>

#include "store_test_layout.h"
#include "store_test_manifests.h"

using namespace vw;
using namespace vw::store;
using namespace vw::test;

namespace {

constexpr uint64_t kMax64 = std::numeric_limits<uint64_t>::max();

// Made by a separate program from the tables in container.cpp, manifest.cpp and schema.h, and not by the code under
// test. If a test here fails, the stored form changed, and files of older versions are read wrongly.
// Then the format version must go up. Do not replace these bytes.
// 4788 bytes. What is not listed is zero.
const FixedBytes kManifestBytes = {4788, {
    {0, "76656377656c6c46010000000000000000000000010000000102030405060708090a0b0c0d0e0f10"},
    {4092, "f26a55dd6465666768696a6b6c6d6e6f7071727305000000000000000400000000000000320000000000000009"},
    {4144, "e80300000000000028000000000000003c000000000000003d0000000000000084030000000000002003"},
    {4224, "0100000000000000070000000000000004000000646f63732100000000000000060000000100000001"},
    {4272, "010000000200000076318001000002050000006d6f64656c01000000000000000200000004000000626f647901"},
    {4324, "040000000600000074656e616e7403"},
    {4352, "04000000000000000a000000000000000700000000000000e803000040e2010000000000020000000000000001"},
    {4400, "14000000000000000300000015000000000000000068e5cf8b01000003000000000000000000000007000000e703"},
    {4448, "0b000000000000000700000000000000140000008813"},
    {4484, "0168e5cf8b01000007000000000000002e21080c000000000000000700000000000000200000007017"},
    {4539, "0268e5cf8b01000001000000000000001f0000000d0000000000000007000000000000000900000064"},
    {4587, "01000000000000000100000016"},
    {4672, "030000000500000073746174650010000000000000600000000000000007000000736368656d61738010"},
    {4720, "7300000000000000080000007365676d656e747300110000000000000f0100000000000031ba05e84012"},
    {4768, "5800000000000000233d17b676656377656c6c45"},
}};

// The content of these bytes. Each number is different, so two that change places are seen. The third
// segment has marks that cost 4 bytes in both forms. The rule says: then the numbers are stored.
Manifest fixed_manifest() {
  Manifest m;
  m.database_id = id16(1);
  m.secret = id16(100);
  m.generation = 5;
  m.epoch = 4;
  m.next_file_number = 50;
  m.next_collection = 9;
  m.flushed_seq = 1000;
  m.oldest_log = 40;
  m.first_group = 60;
  m.durable_group = 61;
  m.purge_started = 900;
  m.purge_completed = 800;
  Schema docs;
  docs.collection = 7;
  docs.name = "docs";
  docs.version = 33;
  docs.next_field_id = 6;
  docs.default_vector = 1;
  docs.vectors = {{1, "v1", 384, 2, "model"}};
  docs.texts = {{2, "body"}};
  docs.fields = {{4, "tenant", 3}};
  m.schemas = {docs};
  m.segments = {{10, 7, 1000, 123456, {{1, 20}, {3, 21}}, {0, 7, 999}, 1'700'000'000'000},
                {11, 7, 20, 5000, {}, {1, 2, 3, 5, 8, 13, 19}, 1'700'000'000'001},
                {12, 7, 32, 6000, {}, {31}, 1'700'000'000'002},
                {13, 7, 9, 100, {{1, 22}}, {}, 0}};
  return m;
}

}  // namespace

TEST_CASE("the stored form of a manifest is exactly the one of format version 1") {
  const Bytes fixed = unpack(kManifestBytes);
  const Bytes written = manifest_bytes(fixed_manifest());
  CHECK(first_difference(written, fixed) == fixed.size());
  CHECK(written.size() == fixed.size());
  CHECK(must(read_bytes(fixed)) == fixed_manifest());
}

TEST_CASE("marks that fall, repeat or are too high are refused in a file with right checksums") {  // written by the reviewer
  const auto file_with = [](uint32_t rows, uint64_t count, const Bytes& marks) {
    ByteWriter state;
    state.put_bytes(id16(100));
    for (const uint64_t n : {5U, 4U, 50U, 9U, 1000U, 40U, 60U, 61U, 0U, 0U}) state.put(n);
    ByteWriter schemas;
    schemas.put(uint64_t{1});
    schemas.put(uint64_t{7});
    schemas.put_string("docs");
    schemas.put(uint64_t{33});
    schemas.put(uint32_t{1});
    schemas.put(uint32_t{0});
    for (int kind = 0; kind < 3; ++kind) schemas.put(uint64_t{0});
    ByteWriter segments;
    segments.put(uint64_t{1});
    segments.put(uint64_t{10});
    segments.put(uint64_t{7});
    segments.put(rows);
    segments.put(uint64_t{999});
    segments.put(uint64_t{0});
    segments.put(uint64_t{1});
    segments.put(count);
    segments.put_bytes(marks);
    return raw_file(place({{"state", state.take()}, {"schemas", schemas.take()}, {"segments", segments.take()}}), kManifestIdentity);
  };
  const auto numbers = [](const std::vector<uint32_t>& marks) {
    ByteWriter out;
    for (const uint32_t mark : marks) out.put(mark);
    return out.take();
  };
  const Manifest good = must(read_bytes(file_with(1000, 3, numbers({1, 2, 999}))));
  CHECK(good.segments[0].marks == std::vector<uint32_t>{1, 2, 999});
  // The order of the numbers, written here by hand from the table in manifest.cpp.
  CHECK(std::vector<uint64_t>{good.generation, good.epoch, good.next_file_number, good.next_collection, good.flushed_seq, good.oldest_log,
                              good.first_group, good.durable_group} == std::vector<uint64_t>{5, 4, 50, 9, 1000, 40, 60, 61});
  // One mark of 32 rows costs 4 bytes in both forms. The table says: then the numbers are stored.
  CHECK(must(read_bytes(file_with(32, 1, numbers({31})))).segments[0].marks == std::vector<uint32_t>{31});
  CHECK(must(read_bytes(file_with(12, 2, {0x01, 0x08}))).segments[0].marks == std::vector<uint32_t>{0, 11});
  const std::vector<std::vector<uint32_t>> bad = {{2, 1, 999}, {1, 1, 2}, {5, 5, 5}, {1, 2, 1000}, {1, 0xFFFFFFFFU, 3}};
  for (const auto& marks : bad) {
    CHECK_CODE(read_bytes(file_with(1000, 3, numbers(marks))).status(), Code::kDamaged);
  }
  CHECK_CODE(read_bytes(file_with(12, 2, {0x01, 0x10})).status(), Code::kDamaged);  // row 12 of 12
  CHECK_CODE(read_bytes(file_with(1000, kMax64, numbers({1, 2, 3}))).status(), Code::kDamaged);
}

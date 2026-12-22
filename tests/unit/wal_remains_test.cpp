// What salvage can read from a damaged log.
#include "base/plant.h"
#include "wal/remains.h"
#include "wal_test_log.h"

using namespace vw;
using namespace vw::test;

namespace {

struct Found {
  Status status;
  wal::LogRemains remains;
  std::vector<Bytes> payloads;
  Numbers numbers() const {
    Numbers out;
    for (const wal::FoundGroup& group : remains.groups) out.push_back(group.header.group);
    return out;
  }
};

wal::Identity without_secret() {
  wal::Identity identity = sample_identity();
  identity.secret = {};
  identity.knows_secret = false;
  return identity;
}

Found find(const Bytes& bytes, uint64_t number, const wal::Identity& identity = sample_identity()) {
  Disk disk;
  disk.put("log", bytes);
  const auto file = must(disk.fs.open_read("db/log"));
  Found out;
  auto remains = wal::find_remains(*file, number, identity);
  out.status = remains.status();
  if (!remains.ok()) return out;
  out.remains = std::move(remains).value();
  for (const wal::FoundGroup& group : out.remains.groups) {
    out.payloads.push_back(must(wal::read_group(*file, number, identity, group)));
  }
  return out;
}

Image sample_image() {
  Image image(7, 3, 5);
  for (uint64_t group = 5; group < 12; ++group) image.group(group, group - 1, pattern(group * 1000, group));
  return image;
}

}  // namespace

TEST_CASE("a good log gives all groups, with and without the secret") {
  for (const wal::Identity& identity : {sample_identity(), without_secret()}) {
    const Found found = find(sample_image().bytes(), 7, identity);
    REQUIRE_OK(found.status);
    CHECK(found.remains.has_header);
    CHECK(found.remains.epoch == 3);
    CHECK(found.remains.first_group == 5);
    CHECK(found.numbers() == Numbers{5, 6, 7, 8, 9, 10, 11});
    for (size_t i = 0; i < found.payloads.size(); ++i) CHECK(found.payloads[i] == pattern((i + 5) * 1000, i + 5));
  }
  CHECK(find(Image(7, 3, 5).bytes(), 7).numbers().empty());
}

TEST_CASE("groups behind a damaged one, and in a file with a damaged header, are still there") {
  CHECK(find(sample_image().damage(2).bytes(), 7).numbers() == Numbers{5, 6, 8, 9, 10, 11});
  CHECK(find(sample_image().damage(0).damage(6).bytes(), 7).numbers() == Numbers{6, 7, 8, 9, 10});
  for (const wal::Identity& identity : {sample_identity(), without_secret()}) {
    const Found found = find(sample_image().damage_header().bytes(), 7, identity);
    CHECK_FALSE(found.remains.has_header);
    CHECK_FALSE(found.remains.header_problem.empty());
    CHECK(found.numbers() == Numbers{5, 6, 7, 8, 9, 10, 11});
  }
  const Image image = sample_image();
  const uint64_t size = image.start(3) + 100;
  for (const uint64_t cut : {uint64_t{0}, uint64_t{50}, kBlock, size}) {
    CAPTURE(cut);
    CHECK(find(sample_image().cut(cut).bytes(), 7).numbers() == (cut == size ? Numbers{5, 6, 7} : Numbers{}));
  }
  CHECK(find(sample_image().cut(size).bytes(), 7).remains.used > image.start(3));
}

TEST_CASE("without the secret, a copy of a group inside of a row is no group") {
  Image other(9, 3, 1);
  other.group(40, 39, bytes_of("a copy"));
  Bytes payload(kBlock - 64, 0);  // the copy starts on a block boundary, as a real group does
  payload.insert(payload.end(), other.bytes().begin() + static_cast<std::ptrdiff_t>(kBlock), other.bytes().end());
  Image image(7, 3, 5);
  image.group(5, 4).group(6, 5, payload).group(7, 6);
  CHECK(find(image.bytes(), 7, without_secret()).numbers() == Numbers{5, 6, 7});
  CHECK(find(image.bytes(), 7).numbers() == Numbers{5, 6, 7});
}

TEST_CASE("a group with another secret counts only if nobody knows the secret") {
  wal::Identity other = sample_identity();
  other.secret[3] ^= 1;
  Image image(7, 3, 5);
  image.group(5, 4);
  Bytes forged = raw_group(image.next(), {1, 3, 6, 60, 5, 5}, bytes_of("forged"));
  repair_group(image.next(), forged, other);
  image.add(forged).group(7, 6);
  CHECK(find(image.bytes(), 7).numbers() == Numbers{5, 7});
  CHECK(find(image.bytes(), 7, without_secret()).numbers() == Numbers{5, 6, 7});
}

TEST_CASE("a group of an older epoch was there before the file got its header") {
  Image image(7, 3, 5);
  image.group(5, 4).group_of_epoch(2, 6, 5).group(6, 5);
  const Found found = find(image.bytes(), 7);
  CHECK(found.numbers() == Numbers{5, 6});
  CHECK(found.remains.groups.at(1).header.epoch == 3);
}

TEST_CASE("a whole header of another file refuses the file") {
  wal::Identity other = sample_identity();
  other.database_id[0] ^= 1;
  CHECK_CODE(find(sample_image().bytes(), 7, other).status, Code::kDamaged);
  CHECK_CODE(find(sample_image().bytes(), 8).status, Code::kDamaged);
  Disk disk;
  disk.put(sample_image());
  disk.put("damaged", Image(sample_image()).damage_header().bytes());
  CHECK(wal::database_id_of_log(*must(disk.fs.open_read("db/00000007.wal"))) == sample_identity().database_id);
  CHECK_FALSE(wal::database_id_of_log(*must(disk.fs.open_read("db/damaged"))).has_value());
}

TEST_CASE("a group that changes after the search is refused") {
  Disk disk;
  const Image image = sample_image();
  disk.put(image);
  const auto file = must(disk.fs.open_read("db/00000007.wal"));
  const wal::LogRemains remains = must(wal::find_remains(*file, 7, sample_identity()));
  REQUIRE(disk.fs.flip_bit("db/00000007.wal", (image.start(1) + 100) * 8));
  CHECK_CODE(wal::read_group(*file, 7, sample_identity(), remains.groups.at(1)).status(), Code::kDamaged);
  REQUIRE_OK(wal::read_group(*file, 7, sample_identity(), remains.groups.at(2)).status());
}

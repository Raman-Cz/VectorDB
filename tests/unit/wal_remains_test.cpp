// What salvage can read from damaged logs. A client can store bytes that look like a log group, also
// a copy of a real one. These bytes must never become a request, whatever happens around them.
#include <algorithm>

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

wal::Identity other_secret() {
  wal::Identity identity = sample_identity();
  identity.secret[3] ^= 1;
  return identity;
}

// A client does not know the secret, but it may know every other number.
Bytes forged(const Spot& spot, uint64_t group, uint64_t epoch = 3) {
  Bytes bytes = raw_group(spot, {1, epoch, group, group, group - 1, 5}, bytes_of("forged"));
  repair_group(spot, bytes, other_secret());
  return bytes;
}
// It can also have a copy of a real group, for example from a backup.
Bytes copy_of_real(uint64_t group) { return raw_group({7, kBlock}, {1, 3, group, group, group - 1, 5}, bytes_of("copy")); }

enum class Harm { kPayload, kHeader, kFirstBlock, kAll };
constexpr Harm kHarms[] = {Harm::kPayload, Harm::kHeader, Harm::kFirstBlock, Harm::kAll};

// Damages one group. The last two leave zeros.
void harm(Bytes& file, uint64_t at, uint64_t end, Harm kind) {
  if (kind == Harm::kPayload) file[at + 64 + 5] ^= 1;
  if (kind == Harm::kHeader) file[at + 1] ^= 1;
  if (kind == Harm::kFirstBlock) end = at + kBlock;
  if (kind == Harm::kFirstBlock || kind == Harm::kAll) std::fill_n(file.begin() + static_cast<std::ptrdiff_t>(at), end - at, uint8_t{0});
}

// Adds bytes to a payload, so that they start at a multiple of the block size in the file.
void add_on_a_block(Bytes& payload, const Bytes& bytes) {
  payload.resize((payload.size() + 64 + kBlock - 1) / kBlock * kBlock - 64);
  payload.insert(payload.end(), bytes.begin(), bytes.end());
}

Bytes real_payload(uint64_t group) { return bytes_of("real payload " + std::to_string(group)); }

// Every group that was found is a real one: its payload starts like that.
bool all_real(const Found& found) {
  return std::ranges::all_of(found.payloads, [](const Bytes& payload) { return as_text(ByteSpan(payload).first(4)) == "real"; });
}

}  // namespace

TEST_CASE("a good log gives all groups") {
  const Found found = find(sample_image().bytes(), 7);
  REQUIRE_OK(found.status);
  CHECK(found.remains.has_header);
  CHECK(found.remains.first_group == 5);
  CHECK(found.remains.used > sample_image().start(6));
  CHECK(found.numbers() == Numbers{5, 6, 7, 8, 9, 10, 11});
  for (size_t i = 0; i < found.payloads.size(); ++i) CHECK(found.payloads[i] == pattern((i + 5) * 1000, i + 5));
  CHECK(find(Image(7, 3, 5).bytes(), 7).numbers().empty());
}

TEST_CASE("groups behind a damaged one, and in a file with a damaged header, are still there") {
  CHECK(find(sample_image().damage(2).bytes(), 7).numbers() == Numbers{5, 6, 8, 9, 10, 11});
  CHECK(find(sample_image().damage(0).damage(6).bytes(), 7).numbers() == Numbers{6, 7, 8, 9, 10});
  const Found found = find(sample_image().damage_header().bytes(), 7);
  CHECK_FALSE(found.remains.has_header);
  CHECK_FALSE(found.remains.header_problem.empty());
  CHECK(found.numbers() == Numbers{5, 6, 7, 8, 9, 10, 11});
  const uint64_t size = sample_image().start(3) + 100;
  for (const uint64_t cut : {uint64_t{0}, uint64_t{50}, kBlock, size}) {
    CAPTURE(cut);
    CHECK(find(sample_image().cut(cut).bytes(), 7).numbers() == (cut == size ? Numbers{5, 6, 7} : Numbers{}));
  }
  CHECK(find(sample_image().cut(size).bytes(), 7).remains.used > sample_image().start(3));
}

TEST_CASE("a copy or a forged group inside of a damaged group is no group") {
  const std::vector<std::pair<uint64_t, std::vector<Bytes>>> insides = {
      {1, {copy_of_real(5)}}, {2, {copy_of_real(6), copy_of_real(8)}}, {3, {forged({7, 4 * kBlock}, 8)}},
      {4, {forged({7, 4 * kBlock}, 8), forged({7, 5 * kBlock}, 9), forged({7, 6 * kBlock}, 10)}},
      {5, {forged({7, 4 * kBlock}, 7), copy_of_real(5), forged({7, 6 * kBlock}, 100, 4)}},
  };
  for (const auto& [name, groups] : insides) {
    for (const Harm kind : kHarms) {
      CAPTURE(name);
      CAPTURE(static_cast<int>(kind));
      Image image(7, 3, 5);
      image.group(5, 4, real_payload(5)).group(6, 5, real_payload(6));
      Bytes payload = real_payload(7);
      for (const Bytes& group : groups) add_on_a_block(payload, group);
      image.group(7, 6, payload).group(8, 7, real_payload(8));
      Bytes file = image.bytes();
      harm(file, image.start(2), image.start(3), kind);
      const Found found = find(file, 7);
      CHECK(found.numbers() == Numbers{5, 6, 8});
      CHECK(all_real(found));
      // Also if nothing is left that says where the log starts.
      harm(file, image.start(0), image.start(1), kind);
      file[100] ^= 1;
      CHECK(find(file, 7).numbers() == Numbers{6, 8});
      CHECK(all_real(find(file, 7)));
    }
  }
}

TEST_CASE("destroyed groups anywhere: all others come back, and nothing that a client has stored") {
  const uint64_t first_seed = seed_or(1);
  for (uint64_t seed = first_seed; seed < first_seed + seeds(400); ++seed) {
    CAPTURE(seed);
    std::mt19937_64 random(seed);
    Image image(7, 3, 5);
    const uint64_t last = 5 + random() % 12;
    for (uint64_t group = 5; group <= last; ++group) {
      Bytes payload = real_payload(group);
      for (uint64_t copies = random() % 5; copies > 0; --copies) {
        const uint64_t number = random() % (last + 3) + 1;
        const Spot spot{7, image.next().at + kBlock * (1 + random() % 4)};
        add_on_a_block(payload, random() % 2 == 0 ? copy_of_real(number) : forged(spot, number));
      }
      payload.resize(payload.size() + random() % 5000);
      image.group(group, group - 1, payload);
    }
    Bytes file = image.bytes();
    Numbers expected;
    for (uint64_t group = 5; group <= last; ++group) {
      const uint64_t end = group == last ? file.size() : image.start(group - 4);
      if (random() % 3 == 0) harm(file, image.start(group - 5), end, kHarms[random() % 4]);
      else expected.push_back(group);
    }
    if (random() % 2 == 0) file[100] ^= 1;
    const Found found = find(file, 7);
    CHECK(found.numbers() == expected);
    CHECK(all_real(found));
  }
}

TEST_CASE("a group inside of another one, with a right proof, costs no extra work") {
  // Only somebody who can write to the folder can make this file.
  Image image(7, 3, 5);
  Bytes payload = real_payload(5);
  add_on_a_block(payload, raw_group({7, 2 * kBlock}, {1, 3, 6, 6, 5, 5}, bytes_of("inside")));
  image.group(5, 4, payload).group(6, 5, real_payload(6));
  const Found found = find(image.bytes(), 7);
  CHECK(found.numbers() == Numbers{5, 6});
  CHECK(all_real(found));
}

TEST_CASE("a group of an older epoch was there before the file got its header") {
  Image image(7, 3, 5);
  image.group(5, 4).group_of_epoch(2, 6, 5).group(6, 5);
  const Found found = find(image.bytes(), 7);
  CHECK(found.numbers() == Numbers{5, 6});
  CHECK(found.remains.groups.at(1).header.epoch == 3);
}

TEST_CASE("groups that an earlier open had dropped do not come back") {
  // The log 7 was torn at the group 8. The next open started the log 8 with this number.
  const auto remains = [](const Bytes& bytes, uint64_t number) { return find(bytes, number).remains; };
  std::vector<wal::LogRemains> logs = {remains(sample_image().damage(3).bytes(), 7), remains(Image(8, 90, 8).group(8, 7).bytes(), 8)};
  wal::remove_dropped_groups(logs);
  REQUIRE(logs[0].groups.size() == 3);
  CHECK(logs[0].groups.back().header.group == 7);
  CHECK(logs[1].groups.size() == 1);
  // Without the header, the groups say it.
  logs = {remains(sample_image().bytes(), 7), remains(Image(8, 90, 8).group(8, 7).damage_header().bytes(), 8)};
  wal::remove_dropped_groups(logs);
  CHECK(logs[0].groups.size() == 3);
  // An empty log can show the old header of a removed log with the same number.
  logs = {remains(sample_image().bytes(), 7), remains(Image(8, 90, 2).bytes(), 8)};
  wal::remove_dropped_groups(logs);
  CHECK(logs[0].groups.size() == 7);
}

TEST_CASE("a whole header of another file refuses the file, and it says which database it is") {
  wal::Identity other = sample_identity();
  other.database_id[0] ^= 1;
  CHECK_CODE(find(sample_image().bytes(), 7, other).status, Code::kDamaged);
  CHECK_CODE(find(sample_image().bytes(), 7, other_secret()).status, Code::kDamaged);
  CHECK_CODE(find(sample_image().bytes(), 8).status, Code::kDamaged);
  Disk disk;
  disk.put(sample_image());
  disk.put("damaged", Image(sample_image()).damage_header().bytes());
  disk.put("short", Bytes(100));
  CHECK(wal::identity_of_log(*must(disk.fs.open_read("db/00000007.wal"))) == sample_identity());
  CHECK_FALSE(wal::identity_of_log(*must(disk.fs.open_read("db/damaged"))).has_value());
  CHECK_FALSE(wal::identity_of_log(*must(disk.fs.open_read("db/short"))).has_value());
  CHECK(must(wal::count_possible_groups(*must(disk.fs.open_read("db/damaged")))) == 7);
  CHECK(must(wal::count_possible_groups(*must(disk.fs.open_read("db/short")))) == 0);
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

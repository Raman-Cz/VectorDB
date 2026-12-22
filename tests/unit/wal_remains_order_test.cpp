// Which groups salvage accepts if nobody knows the secret. A client can store bytes that look like a
// log group. These bytes must never become a request, whatever happens to the real group around them.
#include "wal/remains.h"
#include "wal_test_log.h"

using namespace vw;
using namespace vw::test;

namespace {

// Not explicit: most tests give an Image.
struct LogFile {
  LogFile(const Image& image) : number(image.number()), bytes(image.bytes()) {}
  uint64_t number;
  Bytes bytes;
};

wal::Identity identity_of(bool knows_secret) {
  wal::Identity identity = sample_identity();
  if (!knows_secret) identity.secret = {};
  identity.knows_secret = knows_secret;
  return identity;
}

// Each group holds one request, and its seq is the number of the group.
Bytes group_bytes(const Spot& spot, uint64_t epoch, uint64_t group, const Bytes& payload) {
  return raw_group(spot, {1, epoch, group, group, group - 1, 5}, payload);
}
Bytes real_payload(uint64_t group) { return bytes_of("real " + std::to_string(group)); }

Image& add_real(Image& image, uint64_t epoch, uint64_t group) {
  return image.add(group_bytes(image.next(), epoch, group, real_payload(group)));
}
Image log_of(uint64_t number, uint64_t epoch, uint64_t first, uint64_t last) {
  Image image(number, epoch, first);
  for (uint64_t group = first; group <= last; ++group) add_real(image, epoch, group);
  return image;
}

struct Chosen {
  Numbers numbers;
  uint64_t left_out = 0;
  bool all_real = true;
};

Chosen choose(const std::vector<LogFile>& files, bool knows_secret = false) {
  Disk disk;
  std::vector<wal::LogRemains> logs;
  const wal::Identity identity = identity_of(knows_secret);
  for (const LogFile& log : files) {
    disk.put(wal::log_name(log.number), log.bytes);
    const auto file = must(disk.fs.open_read("db/" + wal::log_name(log.number)));
    logs.push_back(must(wal::find_remains(*file, log.number, identity)));
  }
  wal::choose_groups(logs, knows_secret);
  Chosen out;
  for (const wal::LogRemains& log : logs) {
    out.left_out += log.left_out.size();
    const auto file = must(disk.fs.open_read("db/" + wal::log_name(log.number)));
    for (const wal::FoundGroup& group : log.groups) {
      out.numbers.push_back(group.header.group);
      const Bytes payload = must(wal::read_group(*file, log.number, identity, group));
      const std::string start(payload.begin(), payload.begin() + std::min<std::ptrdiff_t>(5, std::ssize(payload)));
      out.all_real = out.all_real && start == "real ";
    }
  }
  return out;
}

enum class Harm { kPayload, kHeader, kFirstBlock, kAll };

// Damages one group. The last two leave zeros.
void harm(Bytes& file, uint64_t at, uint64_t bytes, Harm kind) {
  if (kind == Harm::kPayload) file[at + 64 + 5] ^= 1;
  if (kind == Harm::kHeader) file[at + 1] ^= 1;
  if (kind == Harm::kFirstBlock) bytes = kBlock;
  if (kind == Harm::kFirstBlock || kind == Harm::kAll) std::fill_n(file.begin() + static_cast<std::ptrdiff_t>(at), bytes, uint8_t{0});
}

// The group 7 of 5 to 10. Its payload holds these groups, each on its own blocks, as a real group.
struct Outer {
  Image image{7, 3, 5};
  uint64_t bytes = 0;

  explicit Outer(const std::vector<Bytes>& inner, uint64_t last = 10) {
    add_real(add_real(image, 3, 5), 3, 6);
    Bytes payload = real_payload(7);
    payload.resize(kBlock - 64);
    for (const Bytes& group : inner) {
      payload.insert(payload.end(), group.begin(), group.end());
      payload.resize((payload.size() + 64 + kBlock - 1) / kBlock * kBlock - 64);
    }
    const Bytes outer = group_bytes(image.next(), 3, 7, payload);
    bytes = outer.size();
    image.add(outer);
    for (uint64_t group = 8; group <= last; ++group) add_real(image, 3, group);
  }
  LogFile damaged(Harm kind) const {
    LogFile out(image);
    harm(out.bytes, image.start(2), bytes, kind);
    return out;
  }
};

Bytes forged(uint64_t group, uint64_t epoch = 3) { return group_bytes({1, 1}, epoch, group, bytes_of("forged")); }
Bytes copy_of_real(uint64_t group) { return group_bytes({7, kBlock}, 3, group, bytes_of("old copy")); }

}  // namespace

TEST_CASE("good logs keep all groups, over files and epochs") {
  const std::vector<LogFile> images = {log_of(7, 3, 5, 9), log_of(8, 3, 10, 12), log_of(9, 70, 13, 13), log_of(10, 71, 14, 13)};
  for (const bool knows_secret : {true, false}) {
    const Chosen chosen = choose(images, knows_secret);
    CHECK(chosen.numbers == Numbers{5, 6, 7, 8, 9, 10, 11, 12, 13});
    CHECK(chosen.left_out == 0);
  }
}

TEST_CASE("groups behind a damaged one still count if they continue the log") {
  CHECK(choose({log_of(7, 3, 5, 10).damage(2)}).numbers == Numbers{5, 6, 8, 9, 10});
  CHECK(choose({log_of(7, 3, 5, 10).damage(0)}).numbers == Numbers{6, 7, 8, 9, 10});
  CHECK(choose({log_of(7, 3, 5, 10).damage(1).damage(2).damage(4)}).numbers == Numbers{5, 8, 10});
  CHECK(choose({log_of(7, 3, 5, 6).damage(1), log_of(8, 3, 7, 8)}).numbers == Numbers{5, 7, 8});
  CHECK(choose({log_of(7, 3, 5, 6).damage(1), log_of(8, 3, 7, 8).damage_header()}).numbers == Numbers{5, 7, 8});
  CHECK(choose({log_of(7, 3, 5, 6), log_of(8, 3, 7, 9).damage_header().damage(0)}).numbers == Numbers{5, 6, 8, 9});
}

TEST_CASE("a copy inside of a damaged group is no request") {
  const std::vector<std::vector<Bytes>> insides = {
      {copy_of_real(5)}, {copy_of_real(6), copy_of_real(7)}, {forged(7)}, {forged(8)}, {forged(8), forged(9)},
      {forged(7), forged(8), forged(9)}, {copy_of_real(5), forged(8), forged(8), forged(9, 4)}, {forged(100)},
  };
  for (const Harm kind : {Harm::kPayload, Harm::kHeader, Harm::kFirstBlock, Harm::kAll}) {
    for (size_t i = 0; i < insides.size(); ++i) {
      CAPTURE(static_cast<int>(kind));
      CAPTURE(i);
      for (const uint64_t last : {uint64_t{9}, uint64_t{10}}) {
        const LogFile file = Outer(insides[i], last).damaged(kind);
        const Numbers real = last == 9 ? Numbers{5, 6, 8, 9} : Numbers{5, 6, 8, 9, 10};
        const Chosen chosen = choose({file});
        CHECK(chosen.numbers == real);
        CHECK(chosen.all_real);
        CHECK(chosen.left_out == (kind == Harm::kAll ? 0 : insides[i].size()));  // each one is reported
        const Chosen with_secret = choose({file}, true);
        CHECK(with_secret.numbers == real);
        CHECK(with_secret.all_real);
      }
    }
  }
}

TEST_CASE("inside of the range of a damaged group nothing counts, also if nothing comes after it") {
  // The numbers continue the log exactly. Only the claim of the damaged group tells the truth.
  const Outer outer({forged(8), forged(9)}, 7);
  const Chosen chosen = choose({outer.damaged(Harm::kPayload)});
  CHECK(chosen.numbers == Numbers{5, 6});
  CHECK(chosen.left_out == 2);
}

TEST_CASE("a group that does not continue the log exactly is left out") {
  const auto after_damage = [](uint64_t epoch, uint64_t group, uint64_t seq, bool header_is_good = true) {
    Image image = log_of(7, 3, 5, 7);
    image.damage(2).add(raw_group(image.next(), {1, epoch, group, seq, 5, 5}, real_payload(group)));
    if (!header_is_good) image.damage_header();
    const Chosen chosen = choose({image});
    CHECK(chosen.numbers.size() + chosen.left_out == 3);
    return chosen.numbers.size() == 3;
  };
  CHECK(after_damage(3, 8, 8));
  CHECK(after_damage(3, 8, 100));      // the lost group can have had many requests
  CHECK_FALSE(after_damage(3, 7, 8));  // one group is missing, so its number is
  CHECK_FALSE(after_damage(3, 9, 9));  // two groups do not fit into one block
  CHECK_FALSE(after_damage(3, 8, 6));  // the seq falls
  CHECK_FALSE(after_damage(3, 8, 7 + kBlock + 1));  // more requests than bytes
  CHECK(after_damage(3, 8, 8, false));
  CHECK_FALSE(after_damage(4, 8, 8, false));  // two epochs in a file
}

TEST_CASE("without a header and a first group, nobody can tell where the log starts") {
  const Chosen chosen = choose({log_of(7, 3, 5, 9).damage_header().damage(0)});
  CHECK(chosen.numbers.empty());
  CHECK(chosen.left_out == 4);
  CHECK(choose({log_of(7, 3, 5, 9).damage_header()}).numbers == Numbers{5, 6, 7, 8, 9});
  CHECK(choose({log_of(7, 3, 5, 9).damage_header().damage(0)}, true).numbers == Numbers{6, 7, 8, 9});
}

TEST_CASE("groups that an earlier open had dropped do not come back") {
  // The log 7 was torn at the group 8. The next open started the log 8 with the number 8.
  for (const bool knows_secret : {true, false}) {
    const Chosen chosen = choose({log_of(7, 3, 5, 11).damage(3), log_of(8, 90, 8, 9)}, knows_secret);
    CHECK(chosen.numbers == Numbers{5, 6, 7, 8, 9});
    CHECK(chosen.left_out == 3);
    // An empty log says it too.
    CHECK(choose({log_of(7, 3, 5, 9), log_of(8, 90, 8, 7)}, knows_secret).numbers == Numbers{5, 6, 7});
  }
}

TEST_CASE("one destroyed group anywhere: all others come back, and no copy does") {
  const uint64_t first_seed = seed_or(1);
  for (uint64_t seed = first_seed; seed < first_seed + seeds(400); ++seed) {
    CAPTURE(seed);
    std::mt19937_64 random(seed);
    const uint64_t last = 5 + random() % 12;
    const uint64_t victim = 5 + random() % (last - 4);
    Image image(7, 3, 5);
    Numbers expected;
    for (uint64_t group = 5; group <= last; ++group) {
      Bytes payload = real_payload(group);
      // The writer of the copies knows the epoch and all numbers. A run of them is never longer than
      // what really follows.
      const uint64_t copies = random() % (last - group + 1);
      const uint64_t start = random() % (last + 2);
      for (uint64_t i = 0; i < copies; ++i) {
        payload.resize((payload.size() + 64 + random() % 2 * kBlock + kBlock - 1) / kBlock * kBlock - 64);
        const Bytes copy = forged(start + i, random() % 8 == 0 ? 4 : 3);
        payload.insert(payload.end(), copy.begin(), copy.end());
      }
      payload.resize(payload.size() + random() % 5000);
      image.add(group_bytes(image.next(), 3, group, payload));
      if (group != victim) expected.push_back(group);
    }
    LogFile file(image);
    const uint64_t at = image.start(victim - 5);
    const uint64_t end = victim == last ? file.bytes.size() : image.start(victim - 4);
    harm(file.bytes, at, end - at, static_cast<Harm>(random() % 4));
    const Chosen chosen = choose({file});
    CHECK(chosen.numbers == expected);
    CHECK(chosen.all_real);
  }
}

TEST_CASE("many blocks that look like groups cost time like the size of the file") {
  Image image(7, 3, 5);
  std::mt19937_64 random(1);
  for (uint64_t i = 0; i < 4'000; ++i) image.add(group_bytes(image.next(), 3, 5 + i / 2 + random() % 3, bytes_of("real x")));
  const uint64_t start = real_env().clock.steady_ms();
  const Chosen chosen = choose({image});
  CHECK(chosen.numbers.size() + chosen.left_out == 4'000);
  CHECK(real_env().clock.steady_ms() - start < 20'000);
}

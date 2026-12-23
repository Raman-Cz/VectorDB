// Files and payloads that somebody made on purpose. A client does not know the secret, and must not
// cause a refusal. Somebody who writes files may know it, and must not cause a crash or a long run.
#include <sys/stat.h>

#include <algorithm>

#include "wal/scan.h"
#include "wal_second_reader.h"
#include "wal_test_log.h"

using namespace vw;
using namespace vw::second;
using test::pattern;

namespace {

constexpr uint64_t kPiece = 1 << 20;  // the search reads the file in pieces of this size

wal::Identity some_identity(uint64_t seed) {
  std::mt19937_64 rng(seed);
  wal::Identity id{};
  for (uint8_t& b : id.database_id) b = static_cast<uint8_t>(rng());
  for (uint8_t& b : id.secret) b = static_cast<uint8_t>(rng());
  return id;
}

void copy_to(Bytes& target, uint64_t at, const Bytes& part) {
  std::copy(part.begin(), part.end(), target.begin() + static_cast<std::ptrdiff_t>(at));
}

void put(Fs& fs, const std::string& folder, uint64_t number, const Bytes& bytes) {
  const auto file = test::must(fs.create(join_path(folder, wal::log_name(number))));
  REQUIRE_OK(file->write_at(0, bytes));
}

// The numbers at the edges of 64 bits, once in `one_in` calls, and else the usual one.
class OddNumbers {
 public:
  explicit OddNumbers(uint64_t seed) : rng(seed) {}
  uint64_t pick(uint64_t n) { return rng() % n; }
  uint64_t odd(uint64_t usual, uint64_t one_in) {
    constexpr uint64_t kSpecial[] = {0, 1, 2, 3, INT64_MAX, uint64_t{1} << 63, UINT64_MAX - 2, UINT64_MAX - 1, UINT64_MAX};
    return pick(one_in) == 0 ? kSpecial[pick(std::size(kSpecial))] : usual;
  }
  std::mt19937_64 rng;
};

// One log with up to 4 groups. The proofs and checksums are correct, and the other fields can be odd.
Bytes hostile_log(OddNumbers& numbers, const wal::Identity& id, uint64_t number, uint64_t epoch, uint64_t& next) {
  const auto odd = [&](uint64_t usual, uint64_t one_in) { return numbers.odd(usual, one_in); };
  const auto pick = [&](uint64_t n) { return numbers.pick(n); };
  Bytes f = file_header(id, odd(number, 40), epoch, odd(next, 15), static_cast<uint32_t>(odd(1, 60)), static_cast<uint32_t>(odd(0, 60)));
  if (pick(12) == 0) f[pick(4096)] ^= 0x10;
  for (uint64_t left = pick(5); left > 0; --left) {
    const uint64_t at = f.size();
    const wal::GroupHeader h{static_cast<uint32_t>(odd(1, 6)), odd(epoch, 15), odd(next, 15), odd(7, 6), odd(next - 1, 6), odd(9, 6)};
    Bytes group = make_group(id, number, at, h, pattern(pick(3) == 0 ? pick(12000) : pick(100), numbers.rng()));
    const uint64_t kind = pick(14);
    if (kind == 0) group[pick(group.size())] ^= 4;
    if (kind == 1) {  // another length, and a correct proof and checksum over what is there
      const auto length = static_cast<uint32_t>(odd(pick(20000), 2));
      poke<uint32_t>(group, 8, length);
      if (length <= wal::kMaxPayload) group.resize(64 + length);
      finish_group(group, id, number, at);
    }
    f.insert(f.end(), group.begin(), group.end());
    const bool cut = left == 1 && pick(3) == 0;
    f.resize(cut ? f.size() + pick(5000) : round_up(f.size()));
    if (f.size() % 4096 != 0) break;
    ++next;
  }
  if (pick(12) == 0) f.resize(pick(f.size() + 1));
  return f;
}

// A torn request of 64 MiB with a made-up group at each block. The one at `right_one` has the
// correct proof. An engine never writes that: here it shows that the others were tried.
Status open_after_torn_request(uint64_t right_one) {
  const wal::Identity id = some_identity(100);
  std::mt19937_64 rng(1);
  Bytes payload(uint64_t{64} << 20);
  for (uint64_t k = 0; 4096 - 64 + k * 4096 + 64 <= payload.size(); ++k) {
    const uint64_t in_payload = 4096 - 64 + k * 4096;
    Bytes fake = make_group(id, 10, 4096 + 64 + in_payload, {1, 3, 900, 1, 899, 1}, {});
    if (k != right_one) {
      poke<uint64_t>(fake, 56, rng());
      poke<uint32_t>(fake, 4, plain_crc(fake.data() + 8, fake.size() - 8));
    }
    copy_to(payload, in_payload, fake);
  }
  test::Disk disk;
  auto log = test::must(wal::LogWriter::create(disk.fs, "db", id, 10, 3, 1));
  REQUIRE(log.append(1, 1, 1, payload).ok());
  disk.fs.overwrite("db/00000010.wal", 4096, Bytes(512));
  return read_with_code(disk.fs, "db", id, 10, 1, 0).status;
}

}  // namespace

TEST_CASE("a client that guesses proofs in every block of a torn request causes no refusal") {
  CHECK_CODE(open_after_torn_request(UINT64_MAX), Code::kOk);
  // The test can fail: with one right guess, first or last, the log is refused.
  for (const uint64_t k : {uint64_t{0}, (uint64_t{64} << 20) / 4096 - 1}) {
    CAPTURE(k);
    CHECK_CODE(open_after_torn_request(k), Code::kDamaged);
  }
}

TEST_CASE("both readers give the same answer for files from somebody who knows the secret") {
  const uint64_t first = test::seed_or(1);
  const uint64_t runs = test::seeds(3000);
  int shown = 0;
  std::map<std::string, uint64_t> seen;
  for (uint64_t seed = first; seed < first + runs && shown < 5; ++seed) {
    OddNumbers numbers(seed);
    const wal::Identity id = some_identity(seed);
    uint64_t next = numbers.pick(5) == 0 ? UINT64_MAX - 1 - numbers.pick(4) : 1 + numbers.pick(5);
    const uint64_t manifest_first = numbers.odd(next, 25);
    const uint64_t oldest = numbers.pick(8) == 0 ? UINT64_MAX - 20 : 99999997;
    uint64_t epoch = numbers.odd(3, 10);
    test::Disk disk;
    Logs logs;
    for (uint64_t number = oldest, left = 1 + numbers.pick(4); left > 0; --left, number += 1 + numbers.pick(2)) {
      if (numbers.pick(5) == 0) ++epoch;
      logs[number] = hostile_log(numbers, id, number, epoch, next);
      put(disk.fs, "db", number, logs[number]);
    }
    const uint64_t safe = numbers.odd(0, 8);
    const CodeAnswer code = read_with_code(disk.fs, "db", id, oldest, manifest_first, safe);
    ++seen[code_name(code.status.code())];
    if (manifest_first == 0) {
      CHECK_CODE(code.status, Code::kInvalidArgument);
      continue;
    }
    const Answer expected = read_logs(logs, id, oldest, manifest_first, safe);
    std::string error;
    if (code.status.code() != (expected.ok ? Code::kOk : Code::kDamaged)) error = "'" + code.status.to_string() + "', '" + expected.why + "'";
    if (error.empty() && expected.ok && (code.groups != expected.groups || code.report.next_group != expected.next)) error = "other groups";
    if (error.empty()) continue;
    ++shown;
    FAIL_CHECK("seed " << seed << ": " << error);
  }
  CHECK(seen["ok"] > runs / 10);
  CHECK(seen["damaged"] > runs / 10);
}

TEST_CASE("the search finds nested and overlapping groups, also across the pieces that it reads") {
  const uint64_t first = test::seed_or(1);
  uint64_t total = 0;
  uint64_t across = 0;
  for (uint64_t seed = first; seed < first + test::seeds(16); ++seed) {
    CAPTURE(seed);
    std::mt19937_64 rng(seed);
    const auto pick = [&](uint64_t n) { return rng() % n; };
    const wal::Identity id = some_identity(seed);
    const uint64_t number = 1 + pick(1000);
    Bytes f = pattern((1 + pick(3)) * kPiece + pick(3) * 4096 + pick(4096), seed);
    if (pick(3) == 0) f.resize((1 + pick(2)) * kPiece);
    const uint64_t density = 1 + pick(8);
    // From the back to the front, so that an outer group covers the final bytes of the inner ones.
    for (uint64_t at = f.size() / 4096 * 4096;; at -= 4096) {
      if (at + 64 <= f.size() && pick(density) == 0) {
        const uint64_t room = f.size() - at - 64;
        const uint64_t lengths[] = {pick(room + 1), room, pick(200), pick(6) * 4096 + 4096 - 64 + pick(3) - 1};
        const uint64_t length = std::min(room, lengths[pick(4)]);
        const wal::GroupHeader h{static_cast<uint32_t>(rng()), rng(), rng() >> 1U, rng(), rng(), rng()};
        Bytes group = make_group(id, number, at, h, ByteSpan(f).subspan(at + 64, length));
        if (pick(4) == 0) group[pick(2) == 0 ? 4 : 56] ^= 1;  // a wrong checksum or a wrong proof
        group.resize(64);
        copy_to(f, at, group);
        if (at / kPiece != (at + 64 + length) / kPiece) ++across;
      }
      if (at == 0) break;
    }
    if (pick(3) == 0) std::fill(f.end() - static_cast<std::ptrdiff_t>(pick(9000)), f.end(), uint8_t{0});
    const uint64_t from = pick(2) * pick(f.size() / 4096) * 4096;
    std::vector<uint64_t> expected;
    for (const auto& [at, group] : valid_groups(f, from, id, number)) expected.push_back(at);
    test::Disk disk;
    put(disk.fs, "db", number, f);
    const auto file = test::must(disk.fs.open_read("db/" + wal::log_name(number)));
    std::vector<uint64_t> found;
    const auto end = wal::scan_groups(*file, number, id, from, f.size(), [&](const wal::FoundGroup& g) {
      found.push_back(g.at);
      return Status();
    });
    REQUIRE_OK(end.status());
    uint64_t used = f.size();
    while (used > from && f[used - 1] == 0) --used;
    CHECK(end.value() == used);
    std::ranges::sort(found);
    CHECK(found == expected);
    total += found.size();
  }
  CHECK(total > 100);
  CHECK(across > 10);
}

TEST_CASE("skipping zeros in the checksum is right for random registers and for any count") {
  std::mt19937_64 rng(test::seed_or(5));
  const Bytes zeros(kPiece);
  for (uint64_t i = 0; i < test::seeds(2000); ++i) {
    const auto state = static_cast<uint32_t>(rng());
    const uint64_t count = rng() % (uint64_t{1} << (1 + rng() % 20));
    CHECK(wal::skip_zeros(state, count) == ~plain_crc(zeros.data(), count, ~state));
    // Large counts: one step is the same as two.
    const uint64_t a = rng() % (uint64_t{1} << 40);
    const uint64_t b = rng() % (uint64_t{1} << 40);
    CHECK(wal::skip_zeros(wal::skip_zeros(state, a), b) == wal::skip_zeros(state, a + b));
  }
}

TEST_CASE("a named pipe with the name of a log is an error, and the open does not wait for it") {
  const wal::Identity id = some_identity(7);
  const test::TempFolder folder;
  Fs& fs = real_env().fs;
  put(fs, folder.path(), 1, file_header(id, 1, 1, 1));
  REQUIRE(::mkfifo(join_path(folder.path(), wal::log_name(2)).c_str(), 0600) == 0);
  const CodeAnswer code = read_with_code(fs, folder.path(), id, 1, 1, 0);
  CHECK_CODE(code.status, Code::kIoError);
  CHECK(code.status.message().find("00000002.wal is not a normal file") != std::string::npos);
}

// Measurements on the real disk. They are skipped by default, because they prove nothing about
// correctness and other programs change the numbers. Run them in the fast build:
//   build/fast/tests/test_wal --no-skip --test-case="measure*"
#include "wal_test_log.h"

using namespace vw;
using namespace vw::test;

namespace {

double seconds_since(uint64_t start) { return static_cast<double>(real_env().clock.steady_ms() - start) / 1000.0; }

void measure_synced_groups(uint64_t payload_size, uint64_t count) {
  const TempFolder folder;
  auto log = must(wal::LogWriter::create(real_env().fs, folder.path(), sample_identity(), 1, 1, 1));
  const Bytes payload = pattern(payload_size, 1);
  const uint64_t start = real_env().clock.steady_ms();
  for (uint64_t i = 1; i <= count; ++i) {
    REQUIRE(log.append(1, i, 1, payload).ok());
    REQUIRE_OK(log.sync());
  }
  const double seconds = seconds_since(start);
  MESSAGE(payload_size << " bytes: " << count << " synced groups in " << seconds << " s, "
                       << static_cast<double>(count) / seconds << " per second");
}

void measure_reading(uint64_t payload_size, bool torn) {
  const TempFolder folder;
  Fs& fs = real_env().fs;
  auto log = must(wal::LogWriter::create(fs, folder.path(), sample_identity(), 1, 1, 1));
  const Bytes payload = pattern(payload_size, 1);
  if (torn) {
    // The first group is bad, so the whole file is searched for proofs.
    const std::string path = join_path(folder.path(), wal::log_name(2));
    auto file = must(fs.create(path));
    Bytes image = Image(2, 1, 1).group(1, 0).damage(0).bytes();
    REQUIRE_OK(file->write_at(0, image));
    uint64_t at = image.size();
    while (at < (uint64_t{256} << 20)) {
      const Bytes group = raw_group({2, at}, {1, 1, 2, 1, 0, 1}, payload);
      REQUIRE_OK(file->write_at(at, group));
      at += (group.size() + kBlock - 1) / kBlock * kBlock;
    }
    REQUIRE_OK(file->sync(SyncKind::kData));
  } else {
    while (log.size() < (uint64_t{256} << 20)) REQUIRE(log.append(1, 1, 1, payload).ok());
    REQUIRE_OK(log.sync());
  }
  for (int run = 1; run <= 2; ++run) {
    uint64_t bytes = 0;
    const uint64_t start = real_env().clock.steady_ms();
    const auto report = wal::read_logs(fs, folder.path(), sample_identity(), torn ? 2 : 1, 1, 0,
                                       [&](const wal::GroupHeader&, ByteSpan data) {
                                         bytes += data.size();
                                         return Status();
                                       });
    const double seconds = seconds_since(start);
    REQUIRE_OK(report.status());
    CHECK((bytes == 0) == torn);
    const std::string kind = torn ? "first group torn" : "all groups good";
    MESSAGE("256 MiB log in the OS cache, payloads of " << payload_size << " bytes, " << kind << ", run " << run << ": "
                                                        << seconds << " s, " << report.value().groups << " groups");
  }
}

// The worst file for the search: each block claims to be the start of a group with 65 MiB.
void measure_claims() {
  const TempFolder folder;
  Fs& fs = real_env().fs;
  Bytes image = raw_header(2, 1, 1);
  Bytes claim = raw_group({2, 0}, {1, 1, 2, 1, 1, 1}, {});
  const auto length = static_cast<uint32_t>(wal::kMaxPayload);
  std::memcpy(claim.data() + 8, &length, sizeof length);
  claim.resize(kBlock);
  while (image.size() < (uint64_t{256} << 20)) image.insert(image.end(), claim.begin(), claim.end());
  auto file = must(fs.create(join_path(folder.path(), wal::log_name(2))));
  REQUIRE_OK(file->write_at(0, image));
  const uint64_t start = real_env().clock.steady_ms();
  const Read read = read_folder(fs, 2, 1, 0, folder.path());
  const double seconds = seconds_since(start);
  REQUIRE_OK(read.status);
  CHECK(read.report.dropped_bytes > 0);
  MESSAGE("256 MiB log in the OS cache, every block claims 65 MiB: " << seconds << " s");
}

}  // namespace

TEST_CASE("measure groups per second with a sync after each group" * doctest::skip()) {
  measure_synced_groups(1000, 1000);
  measure_synced_groups(1'000'000, 300);
}

TEST_CASE("measure reading a log of 256 MiB" * doctest::skip()) {
  measure_reading(1000, false);
  measure_reading(1'000'000, false);
  measure_reading(1000, true);
  measure_claims();
}

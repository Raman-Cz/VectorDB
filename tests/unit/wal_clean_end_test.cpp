// LogReport::clean_end: only a seal at the end of the newest log shows that nothing is missing.
#include "fs/sim_fs.h"
#include "test_util.h"
#include "wal/wal.h"

using namespace vw;
using namespace vw::test;

namespace {

const wal::Identity kIdentity{{1, 2, 3}, {4, 5, 6}};

bool clean_end(SimFs& fs) {
  const auto ignore = [](const wal::GroupHeader&, ByteSpan) { return Status(); };
  return must(wal::read_logs(fs, "db", kIdentity, 1, 1, 0, ignore)).clean_end;
}

}  // namespace

TEST_CASE("a log has a clean end only directly after a seal") {
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  auto log = must(wal::LogWriter::create(fs, "db", kIdentity, 1, 1, 1));
  CHECK_FALSE(clean_end(fs));  // only a header
  must(log.append(1, 1, 1, bytes_of("a")));
  CHECK_FALSE(clean_end(fs));
  REQUIRE_OK(log.sync());
  CHECK_FALSE(clean_end(fs));
  REQUIRE_OK(log.seal(2, 1));
  CHECK(clean_end(fs));
  must(log.append(1, 2, 1, bytes_of("b")));
  CHECK_FALSE(clean_end(fs));
  REQUIRE_OK(log.seal(3, 1));
  CHECK(clean_end(fs));
  SUBCASE("a newer log without a group") {
    auto next = must(log.rotate(fs, "db", 2));
    CHECK_FALSE(clean_end(fs));
    REQUIRE_OK(next.seal(3, 1));
    CHECK(clean_end(fs));
  }
  SUBCASE("a newer log that is ignored, because its header is not complete") {
    REQUIRE_OK(must(fs.create("db/" + wal::log_name(2)))->write_at(0, Bytes(100, 1)));
    CHECK_FALSE(clean_end(fs));
  }
  SUBCASE("a torn group behind the seal") {
    const std::string path = "db/" + wal::log_name(1);
    Bytes torn = *fs.content(path);
    torn.resize(torn.size() + kBlockSize, 9);
    REQUIRE_OK(fs.remove(path));
    REQUIRE_OK(must(fs.create(path))->write_at(0, torn));
    CHECK_FALSE(clean_end(fs));
  }
}

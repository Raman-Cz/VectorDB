// A fault at each single read of a manifest and a segment. A disk that cannot read is an I/O error,
// a file that is too short is damage, and the two are never mixed up. Written by the reviewer.
#include <functional>

#include "store_test_disks.h"
#include "store_test_manifests.h"
#include "store_test_segments.h"

using namespace vw;
using namespace vw::store;
using namespace vw::test;

TEST_CASE("a read error at any single read is a read error, and a short read is damage") {
  SegmentContent content = sample_content(12);
  content.texts[2][0] = std::string(200000, 'z');
  SimFs disk(1);
  REQUIRE_OK(disk.create_folder("db"));
  must(write_sample(disk, content));
  REQUIRE_OK(publish_manifest(disk, "db", sample_manifest()));
  const std::vector<std::function<Status(Fs&)>> readers = {
      [](Fs& fs) { return read_manifest(fs, "db").status(); },
      [](Fs& fs) -> Status {
        VW_ASSIGN(const auto reader, open_sample(fs));
        VW_TRY(reader->text(2, 0).status());
        VW_TRY(reader->extra("codes.1").status());
        return reader->check_all();
      }};
  for (const auto& read : readers) {
    for (const FaultFs::Fault fault : {FaultFs::Fault::kReadError, FaultFs::Fault::kShortRead}) {
      uint64_t call = 1;
      for (;; ++call) {
        CAPTURE(call);
        FaultFs fs(disk, fault, call);
        const Status status = read(fs);
        if (!fs.reached()) break;
        CHECK_CODE(status, fault == FaultFs::Fault::kReadError ? Code::kIoError : Code::kDamaged);
      }
      CHECK(call > 5);
    }
  }
}

// Target "manifest": the sections of MANIFEST, behind correct checksums.
// A manifest that is read keeps every rule in fuzz_manifest_rules.h. Written and read again, it is equal.
#include "fs/sim_fs.h"
#include "fuzz_files.h"
#include "fuzz_manifest_rules.h"
#include "fuzz_sections.h"
#include "store/manifest.h"

using namespace vw;
using namespace vw::fuzz;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  BytesFolder folder;
  folder.add("MANIFEST", container_bytes(unpack({data, size}), {store::FileKind::kManifest, kDatabase, 0}));
  const auto manifest = store::read_manifest(folder, "db");
  if (!manifest.ok()) {
    VW_CHECK(manifest.status().code() == Code::kDamaged);
    return 0;
  }
  VW_CHECK(manifest->database_id == kDatabase);
  VW_CHECK(is_right(manifest.value()));
  // At most 1 bit in the file for each mark, and 4 bytes in memory.
  for (const store::SegmentEntry& segment : manifest->segments) VW_CHECK(segment.marks.size() <= size * 8);

  SimFs disk(1);
  VW_CHECK(disk.create_folder("db").ok());
  VW_CHECK(store::publish_manifest(disk, "db", manifest.value()).ok());
  const auto again = store::read_manifest(disk, "db");
  VW_CHECK(again.ok() && again.value() == manifest.value());
  return 0;
}

// A sample manifest for the tests of the manifest.
#pragma once

#include "store/manifest.h"
#include "store_test_files.h"

namespace vw::test {

using store::Manifest;
using store::Schema;
using store::SegmentEntry;

// Two collections and three segments: one with few marks (stored as numbers), one with many
// (stored as bits), one without. Field 3 of collection 7 was dropped, and a segment still has its graph.
inline Manifest sample_manifest(uint64_t generation = 5) {
  Manifest m;
  m.database_id = id16(1);
  m.secret = id16(100);
  m.generation = generation;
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
  docs.vectors = {{1, "v1", 384, 1, "model"}};
  docs.texts = {{2, "body"}};
  docs.fields = {{4, "tenant", 1}};
  Schema empty;
  empty.collection = 2;
  empty.name = "empty";
  m.schemas = {docs, empty};
  m.segments = {{10, 7, 1000, 123456, {{1, 20}, {3, 21}}, {0, 7, 999}, 1'700'000'000'000},
                {11, 7, 20, 5000, {}, {1, 2, 3, 5, 8, 13, 19}, 1'700'000'000'001},
                {12, 7, 9, 100, {{1, 22}}, {}, 0}};
  return m;
}

inline const FileIdentity kManifestIdentity = {FileKind::kManifest, id16(1), 0};

inline Bytes manifest_bytes(const Manifest& manifest) {
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  REQUIRE_OK(store::publish_manifest(fs, "db", manifest));
  return *fs.content("db/MANIFEST");
}

inline Result<Manifest> read_bytes(const Bytes& bytes) {
  OneFile disk(bytes, "MANIFEST");
  return store::read_manifest(disk.fs(), "db");
}

}  // namespace vw::test

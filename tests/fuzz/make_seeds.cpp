// Writes the first inputs of each target: make_seeds <folder>. It creates <folder>/<target>/<number>.
// They are correct files and requests, so that libFuzzer starts behind the first checks.
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <random>

#include "fs/sim_fs.h"
#include "fuzz_schema.h"
#include "store/manifest.h"

using namespace vw;
using namespace vw::fuzz;

namespace {

std::map<std::string, std::vector<Bytes>> seeds;

void add(const std::string& target, Bytes bytes) { seeds[target].push_back(std::move(bytes)); }

template <class T>
T must(Result<T> result) {
  if (!result.ok()) std::cerr << result.status().to_string() << "\n";
  VW_CHECK(result.ok());
  return std::move(result).value();
}

void container_seeds() {
  const store::FileIdentity segment{store::FileKind::kSegment, kDatabase, 34};
  const Bytes text(1000, 'a');
  add("container", container_bytes({}, segment));
  add("container", container_bytes({{"one", text}}, segment));
  add("container", container_bytes({{"one", {}}, {"two", Bytes(64, 1)}, {"three", Bytes(65, 2)}}, segment));
  add("container", container_bytes({{"large", Bytes(70000, 3)}, {"small", {1}}}, segment));
  add("container", container_bytes({{"state", text}, {"schemas", text}}, {store::FileKind::kManifest, kDatabase, 0}));
  Sections many;
  for (int i = 0; i < 100; ++i) many.push_back({"s" + std::to_string(i), Bytes(static_cast<size_t>(i))});
  add("container", container_bytes(many, segment));
}

store::Manifest seed_manifest(uint32_t segments) {
  store::Manifest manifest;
  manifest.database_id = kDatabase;
  manifest.secret.fill(9);
  manifest.generation = 3;
  manifest.epoch = 77;
  manifest.next_file_number = 100;
  manifest.next_collection = 5;
  manifest.flushed_seq = 50;
  manifest.oldest_log = 99;
  manifest.first_group = 4;
  manifest.durable_group = 6;
  manifest.purge_started = 20;
  manifest.purge_completed = 10;
  manifest.schemas = {fuzz_schema()};
  for (uint32_t i = 0; i < segments; ++i) {
    store::SegmentEntry entry{1 + 2 * uint64_t{i}, 1, 40, 9000, {}, {}, 0};
    if (i % 2 == 0) entry.graphs[1] = 2 + 2 * uint64_t{i};
    for (uint32_t row = 0; row < i; ++row) entry.marks.push_back(row * 3);  // both stored forms occur
    if (i > 0) entry.oldest_mark_ms = 5;
    manifest.segments.push_back(entry);
  }
  return manifest;
}

void manifest_seeds() {
  store::Manifest empty;
  empty.database_id = kDatabase;
  for (const store::Manifest& manifest : {empty, seed_manifest(0), seed_manifest(1), seed_manifest(8)}) {
    SimFs disk(1);
    VW_CHECK(disk.create_folder("db").ok() && store::publish_manifest(disk, "db", manifest).ok());
    auto file = must(disk.open_read("db/MANIFEST"));
    add("manifest", pack(sections_of(std::move(file), {store::FileKind::kManifest, kDatabase, 0})));
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::cerr << "usage: make_seeds <folder>\n";
    return 2;
  }
  container_seeds();
  manifest_seeds();
  for (const auto& [target, inputs] : seeds) {
    const std::filesystem::path folder = std::filesystem::path(argv[1]) / target;
    std::filesystem::create_directories(folder);
    for (size_t i = 0; i < inputs.size(); ++i) {
      std::ofstream out(folder / std::to_string(i), std::ios::binary);
      out << as_text(inputs[i]);
      if (!out.flush()) return 1;
    }
    std::cout << target << ": " << inputs.size() << " seeds\n";
  }
  return 0;
}

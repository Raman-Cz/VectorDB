// Writes the new database of a salvage.
// Promise: it uses only the normal calls of Database, so the new database has no way to be different
// from one that a user has filled. What the database refuses is left out and reported.
// Design: docs/DESIGN.md section 12.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "engine/database.h"
#include "engine/salvage_report.h"
#include "store/schema.h"

namespace vw {

// Every error is an error of the new folder, and the salvage ends with it.
class SalvageWriter {
 public:
  explicit SalvageWriter(Problems& problems) : problems_(problems) {}

  Status open(Env& env, const std::string& folder, uint64_t memory_budget, const std::map<uint64_t, store::Schema>& collections);
  // `file` is where the row comes from. A later call for the same id replaces the row.
  Status put(uint64_t collection, const std::string& file, Row row);
  Status remove(uint64_t collection, const std::string& id);
  // Writes the rest, checks every file and closes the database. Returns the number of rows.
  Result<uint64_t> finish();
  // For the case that a call has failed.
  void close();

 private:
  // Rows, or ids to remove, for one collection.
  struct Batch {
    uint64_t collection = 0;
    std::string file;
    std::vector<Row> rows;
    std::vector<std::string> removed;
    std::set<std::string> ids;  // of the rows, or those to remove
    uint64_t bytes = 0;
  };

  Status create(const store::Schema& schema);
  Status add_metadata_fields(const store::Schema& schema);
  Status write_batch();
  // For a row that the database refuses: writes the parts of it that are accepted.
  Status put_parts(const std::string& collection, const std::string& file, Row row);
  Status with_space(const std::function<Status()>& call);

  Problems& problems_;
  std::shared_ptr<Database> database_;
  std::map<uint64_t, store::Schema> collections_;  // those that were created
  Batch batch_;
  uint64_t batch_bytes_ = 0;  // a batch with more is written
};

}  // namespace vw

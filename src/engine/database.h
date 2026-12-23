// The database.
// Promise: a call with Durability::kDisk that returned ok survives a killed process and a power
// cut. A request is visible completely or not at all. After a crash, open() returns the state of
// the first k requests for some k that covers every confirmed one.
// Design: docs/DESIGN.md. The meaning of every call: docs/API.md.
//
// Every call may come from many threads at once, except close() and the destructor.
// No call throws. Without memory, the answer is kResourceExhausted. Only stats() has no such answer:
// it is then empty, and job_error says "out of memory".
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "base/status.h"
#include "engine/types.h"
#include "fs/fs.h"

namespace vw {

class Database {
 public:
  // Creates the folder if it does not exist. Opening the same folder twice in one process gives
  // the same database. Another owner is kLocked. Proven damage is kDamaged, and nothing changes.
  static Result<std::shared_ptr<Database>> open(Env& env, const std::string& folder, const Options& options = {});
  ~Database();
  Database(const Database&) = delete;
  Database& operator=(const Database&) = delete;

  // Seals the log and stops the threads. Later calls fail. The destructor does the same.
  Status close();

  Result<uint64_t> create_collection(const CollectionSpec& spec);  // returns the seq
  Result<uint64_t> drop_collection(const std::string& name);
  Result<uint64_t> change_schema(const std::string& collection, const SchemaChange& change);

  Result<WriteResult> put(const std::string& collection, std::vector<Row> rows,
                          Durability durability = Durability::kDisk);
  Result<WriteResult> set(const std::string& collection, std::vector<RowChange> changes,
                          Durability durability = Durability::kDisk);
  Result<WriteResult> remove(const std::string& collection, const std::vector<std::string>& ids,
                             Durability durability = Durability::kDisk);
  Result<WriteResult> remove_where(const std::string& collection, const filter::Filter& filter,
                                   Durability durability = Durability::kDisk);
  // For a dry run of remove_where. It has the same rules for the filter.
  Result<uint64_t> count_where(const std::string& collection, const filter::Filter& filter) const;

  Result<GetResult> get(const std::string& collection, const std::vector<std::string>& ids, Include include) const;
  Result<ListResult> list(const std::string& collection, const ListRequest& request) const;
  Result<SearchResponse> search(const std::string& collection, const SearchRequest& request) const;
  // The rows of one answer take at most 64 MiB of memory. Above that, get and search give kTooLarge.
  // A list ends its page, with at least one row, and `next` says where to go on.
  //
  // The same three calls, but the rows go to `take` and not into the result. 10,000 rows can need
  // 50 GB, so whoever sends them on takes them one by one and stops at its limit.
  Result<GetResult> get(const std::string& collection, const std::vector<std::string>& ids, Include include,
                        const TakeRow& take) const;
  Result<ListResult> list(const std::string& collection, const ListRequest& request, const TakeRow& take) const;
  Result<SearchResponse> search(const std::string& collection, const SearchRequest& request, const TakeHit& take) const;
  Stats stats() const;
  // kIoError with a reason if the folder of this database is not at its place any more. The database
  // itself finds it out at its next write or when it opens a file, and then it is read-only.
  Status folder_status() const;

  // Returns when every request up to the returned seq is in sealed files.
  Result<uint64_t> flush();
  // Starts the merges that the rules ask for. It also ends the waits after errors.
  Status merge();
  // Starts a purge and returns its target. It is done when stats().purged_seq reaches it.
  Result<uint64_t> purge();
  // Reads and checks every live file. Then it looks for ids that are visible twice. Never writes.
  // kResourceExhausted: the files are good, but the memory budget has no room for this search.
  Status check() const;
  // Copies a consistent state to a new folder.
  Status backup(const std::string& target_folder);

  // --- Manual mode only ---
  std::vector<Step> possible_steps() const;
  Status run_step(Step step);  // kInvalidArgument if the step is not possible now

 private:
  class Impl;
  explicit Database(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

// Reads what is valid in a damaged folder and writes it to a new database. The source never changes,
// and nobody can open it during that time. `target` is a new or an empty folder.
// Another owner has the source open: kLocked. After any error, the new files are deleted. Only a
// returned report means that the new database is complete: if the process is stopped before, the
// target can hold a part of the rows. The new database must fit into `memory_budget`, else
// kResourceExhausted.
struct SalvageReport {
  uint64_t rows = 0;
  std::vector<std::string> problems;  // one line for each thing that could not be read
  std::vector<std::string> notes;     // what a crash leaves too, but it can also mean that requests are lost
};
Result<SalvageReport> salvage(Env& env, const std::string& source, const std::string& target,
                              uint64_t memory_budget = Options().memory_budget);

// Checks the files of a folder that nobody has open. Database::check() is for a database that is
// open. This one lists every fault, not only the first, and it changes nothing on the disk.
// Another owner has the folder open: kLocked. No such folder: kNotFound. Damage is no error: it is
// in the report. If `memory_budget` has no room for a part of the check, a note says so.
struct CheckReport {
  std::string open_error;             // why Database::open() refuses the folder. Empty: it does not
  std::vector<std::string> problems;  // one line for each fault, also for those that an open does not see
  std::vector<std::string> notes;     // no faults: what an open would write, cut off or delete
  bool ok() const { return problems.empty(); }
};
Result<CheckReport> check_folder(Env& env, const std::string& folder, uint64_t memory_budget = Options().memory_budget);

}  // namespace vw

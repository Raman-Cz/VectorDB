// Everything that another program can do with a database, as one function on JSON.
// Promise: HTTP, C and the command line use only this part, so all of them follow the same rules.
// It turns JSON into calls of the engine and back. It keeps no data of its own.
// Design: docs/API.md, docs/DESIGN.md section 14.
//
// Every function may come from many threads at once.
#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "engine/database.h"
#include "service/memory_limit.h"

namespace vw::service {

// The code of docs/API.md section 1 for HTTP. `locked` has none, because no server ever sends it: 500.
int http_status(Code code);
// {"error": {"code": ..., "message": ..., "row": ...}}. `row` counts from 0.
std::string error_json(std::string_view code, std::string_view message, std::optional<uint64_t> row = {});

struct Answer {
  int http_status = 200;
  std::string json;
  MemoryShare memory = {};  // the part of the common limit that `json` holds, until this answer ends
  bool ok() const { return http_status == 200; }
};

// Vectors for "rows/put" that a C program passes as numbers and not as text. Row i of the request
// gets the numbers from i * dim. This is about 20 times faster than JSON. A search has only one
// vector, so there it would save 7% and does not exist.
struct RawVectors {
  std::string field;  // empty: the default vector field
  std::span<const float> numbers;
  size_t dim = 0;
};

// How many calls of one kind may run at once. Each of them keeps a thread of the server or the
// processors busy for long.
class Places {
 public:
  explicit Places(int count) : count_(count), free_(count) {}
  int count() const { return count_; }
  // False means that all places are taken. After true, the caller gives the place back.
  bool take();
  void give_back() { ++free_; }

 private:
  const int count_;
  std::atomic<int> free_;
};

// A place until the end of the scope.
class Place {
 public:
  explicit Place(Places& places) : places_(places.take() ? &places : nullptr) {}
  ~Place() {
    if (places_ != nullptr) places_->give_back();
  }
  Place(const Place&) = delete;
  Place& operator=(const Place&) = delete;
  bool taken() const { return places_ != nullptr; }

 private:
  Places* const places_;
};

// Lets a long call end early when the program wants to stop, and limits how many run at once.
class Stopper {
 public:
  void stop();
  bool stopped() const;
  // Waits, and returns true at once when somebody calls stop().
  bool wait_ms(uint32_t ms);

  Places waiting_purges{4};
  Places quality_reports{2};  // each one can use all processors

 private:
  mutable std::mutex mutex_;  // protects stopped_
  std::condition_variable changed_;
  bool stopped_ = false;
};

// All answers with rows or collections that exist at the same time use at most this much memory.
inline constexpr uint64_t kAllAnswers = uint64_t{512} << 20;

// The full path of the folder for backups, for a Service that lives longer than the working folder of the
// program. The folder must exist: an error now is better than one at the first backup. "" stays "".
Result<std::string> find_backup_folder(Env& env, const std::string& folder);

// check_folder() of the engine, for a user. A folder without any database is kNotFound: for the engine
// that is only a note, but after a typing mistake nobody may read that there is no fault.
Result<CheckReport> check_database(Env& env, const std::string& folder);
// The same as JSON. A fault that was found is no error of the call.
Result<std::string> check_database_json(Env& env, const std::string& folder);

class Service {
 public:
  // Backups go into new folders below `backup_folder`. If it is empty, backups are refused.
  Service(Env& env, std::shared_ptr<Database> database, std::string backup_folder = {}, uint64_t all_answers = kAllAnswers)
      : env_(env), database_(std::move(database)), backup_folder_(std::move(backup_folder)), answers_(std::make_shared<MemoryLimit>(all_answers)) {}

  // `name` is the path of docs/API.md without the collection, for example "rows/put". An empty
  // text means {}. The collection is in the text ("collection": "docs"), or in `collection` if
  // the caller knows it from somewhere else. Then the text must not name one.
  Answer call(std::string_view name, std::string_view json, const std::optional<std::string>& collection = {},
              const std::optional<RawVectors>& vectors = {});
  static std::vector<std::string> call_names();

  // Ends the waits of purge and quality. Later ones end at once. The caller closes the database.
  void stop() { stopper_.stop(); }

  // --- For export and import: one row of JSON on each line ---

  // The first line of an export: {"collection": "docs", "schema": ...}. The schema is a correct body
  // for collections/create.
  Result<std::string> schema_line(const std::string& collection) const;
  // Creates the collection if there is none. If there is one, it must have the same schema. The name
  // in the line does not matter, so an import can go to a collection with another name.
  // False means that the line is no schema line, and nothing happened.
  Result<bool> use_schema_line(const std::string& collection, std::string_view line);

  // Puts all rows in one request. Each text must hold exactly one row. If a row is wrong, nothing
  // changes, and `wrong_line` is its position in `lines`.
  Status put_lines(const std::string& collection, const std::vector<std::string_view>& lines, std::optional<uint64_t>& wrong_line);
  struct Page {
    std::string lines;  // complete rows, each with a line end; about 16 MiB at most
    uint64_t rows = 0;
    std::optional<std::string> next;  // the `after` for the next page
  };
  Result<Page> list_lines(const std::string& collection, const std::string& after) const;

 private:
  Env& env_;
  const std::shared_ptr<Database> database_;
  const std::string backup_folder_;
  const std::shared_ptr<MemoryLimit> answers_;
  Stopper stopper_;
};

}  // namespace vw::service

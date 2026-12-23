// The C interface of include/vecwell.h.
// Promise: no exception leaves it, and a wrong pointer or a closed database is an error where we can
// see it.
// Design: docs/API.md section 1.
#include <cstring>
#include <map>
#include <mutex>
#include <new>

#include "base/plant.h"
#include "service/fields.h"
#include "service/service.h"
#include "vecwell.h"

namespace vw::capi {
namespace {

struct OpenDatabase {
  OpenDatabase(std::shared_ptr<Database> the_database, std::string backup_folder)
      : database(the_database), service(real_env(), std::move(the_database), std::move(backup_folder)) {}
  std::shared_ptr<Database> database;
  service::Service service;
};

// All open databases by their number. A number is never used twice.
class Registry {
 public:
  uint64_t add(std::shared_ptr<OpenDatabase> database) {
    std::lock_guard lock(mutex_);
    open_[++last_] = std::move(database);
    return last_;
  }
  // The caller shares the object, so it lives until the last running call ends.
  std::shared_ptr<OpenDatabase> find(uint64_t number) {
    std::lock_guard lock(mutex_);
    const auto found = open_.find(number);
    return found == open_.end() ? nullptr : found->second;
  }
  // Returns the database, and whether another number still has the same one.
  std::shared_ptr<OpenDatabase> remove(uint64_t number, bool& shared) {
    std::lock_guard lock(mutex_);
    const auto found = open_.find(number);
    if (found == open_.end()) return nullptr;
    std::shared_ptr<OpenDatabase> removed = std::move(found->second);
    open_.erase(found);
    shared = false;
    for (const auto& [other, database] : open_) shared = shared || database->database == removed->database;
    return removed;
  }

 private:
  std::mutex mutex_;  // protects the two below
  uint64_t last_ = 0;
  std::map<uint64_t, std::shared_ptr<OpenDatabase>> open_;
};

// It is never destroyed: at the end of a program, other threads can still be inside a call.
Registry& registry() {
  static Registry* const kRegistry = std::make_unique<Registry>().release();
  return *kRegistry;
}

// One open or close at a time. Else a thread could close the database of a folder after another one
// has opened it and before it has a number: the second one would get a closed database.
// Running calls do not need this lock, so a long open delays only other opens and closes.
std::unique_lock<std::mutex> lock_open_and_close() {
  static std::mutex* const kMutex = std::make_unique<std::mutex>().release();
  return VW_PLANT("capi.open_and_close_overlap") ? std::unique_lock<std::mutex>() : std::unique_lock(*kMutex);
}

service::Answer failed(const Status& status) {
  return {service::http_status(status.code()), service::error_json(code_name(status.code()), status.message())};
}
Status not_open() { return invalid("this database is not open"); }

// Hands a text to C. The caller gives it back to vecwell_free().
void give(std::string_view text, char** answer, size_t* answer_length) noexcept {
  if (answer_length != nullptr && !VW_PLANT("capi_memory.old_length_stays")) *answer_length = 0;
  if (answer != nullptr) {
    *answer = static_cast<char*>(::operator new(text.size() + 1, std::nothrow));
    if (*answer == nullptr) return;
    std::memcpy(*answer, text.data(), text.size());
    (*answer)[text.size()] = '\0';
  }
  if (answer_length != nullptr) *answer_length = text.size();
}

// Runs the function and turns everything that it throws into an error.
template <class Function>
int guarded(char** answer, size_t* answer_length, const Function& function) noexcept {
  try {
    const service::Answer result = function();
    give(result.json, answer, answer_length);
    return result.ok() ? VECWELL_OK : VECWELL_ERROR;
  } catch (...) {  // almost certainly no memory, so this path needs none except for the answer
    give(R"({"error":{"code":"internal","message":"the library failed. If this was a write, nobody knows its outcome"}})", answer,
         answer_length);
    return VW_PLANT("capi_memory.exception_is_a_success") ? VECWELL_OK : VECWELL_ERROR;
  }
}

Result<std::string_view> text_of(const char* json, size_t length) {
  if (json == nullptr && length > 0) return invalid("the text is NULL, but its length is not 0");
  return std::string_view(json == nullptr ? "" : json, length);
}

Result<uint64_t> open(const char* folder, const char* options, size_t options_length) {
  if (folder == nullptr || *folder == '\0') return invalid("a database needs a folder");
  VW_ASSIGN(const std::string_view text, text_of(options, options_length));
  std::optional<uint64_t> row;
  VW_ASSIGN(service::Json json, service::parse_json(text.empty() ? "{}" : text, row));
  VW_ASSIGN(service::Fields fields, service::Fields::of(std::move(json), "the options"));
  std::string backup_folder;
  VW_TRY(fields.read("backup_dir", backup_folder));
  VW_TRY(fields.finish());
  VW_ASSIGN(backup_folder, service::find_backup_folder(real_env(), backup_folder));
  const std::unique_lock<std::mutex> lock = lock_open_and_close();
  VW_ASSIGN(std::shared_ptr<Database> database, Database::open(real_env(), folder));
  return registry().add(std::make_shared<OpenDatabase>(std::move(database), std::move(backup_folder)));
}

service::Answer call(vecwell_db db, const char* name, const char* json, size_t length, const std::optional<service::RawVectors>& vectors) {
  const std::shared_ptr<OpenDatabase> open = registry().find(db);
  if (open == nullptr) return failed(not_open());
  if (name == nullptr) return failed(invalid("the name of the call is NULL"));
  const Result<std::string_view> text = text_of(json, length);
  if (!text.ok()) return failed(text.status());
  return open->service.call(name, text.value(), {}, vectors);
}

// `name` is a call that takes raw numbers.
service::Answer call_with_vectors(vecwell_db db, const char* name, const char* json, size_t length, const char* field, const float* numbers,
                                  size_t rows, size_t dim) {
  if (dim == 0 || (numbers == nullptr && rows > 0)) return failed(invalid("there are no numbers"));
  // A product that wraps around would let us read behind the end.
  if (rows > SIZE_MAX / sizeof(float) / dim && !VW_PLANT("capi.size_wraps")) return failed(Status(Code::kTooLarge, "rows * dim is too large"));
  return call(db, name, json, length, service::RawVectors{field == nullptr ? "" : field, {numbers, rows * dim}, dim});
}

}  // namespace
}  // namespace vw::capi

int vecwell_open(const char* folder, const char* options, size_t options_length, vecwell_db* db, char** answer, size_t* answer_length) {
  if (db != nullptr) *db = 0;
  return vw::capi::guarded(answer, answer_length, [&]() -> vw::service::Answer {
    if (db == nullptr) return vw::capi::failed(vw::invalid("'db' is NULL"));
    const vw::Result<uint64_t> number = vw::capi::open(folder, options, options_length);
    if (!number.ok()) return vw::capi::failed(number.status());
    *db = number.value();
    return {200, "{}"};
  });
}

int vecwell_call(vecwell_db db, const char* name, const char* json, size_t json_length, char** answer, size_t* answer_length) {
  return vw::capi::guarded(answer, answer_length, [&] { return vw::capi::call(db, name, json, json_length, {}); });
}

int vecwell_put_vectors(vecwell_db db, const char* json, size_t json_length, const char* field, const float* numbers, size_t rows, size_t dim,
                        char** answer, size_t* answer_length) {
  return vw::capi::guarded(answer, answer_length, [&] { return vw::capi::call_with_vectors(db, "rows/put", json, json_length, field, numbers, rows, dim); });
}

int vecwell_set_vectors(vecwell_db db, const char* json, size_t json_length, const char* field, const float* numbers, size_t rows, size_t dim,
                        char** answer, size_t* answer_length) {
  return vw::capi::guarded(answer, answer_length, [&] { return vw::capi::call_with_vectors(db, "rows/set", json, json_length, field, numbers, rows, dim); });
}

int vecwell_check_folder(const char* folder, char** answer, size_t* answer_length) {
  return vw::capi::guarded(answer, answer_length, [&]() -> vw::service::Answer {
    vw::Result<std::string> report = vw::service::check_database_json(vw::real_env(), folder == nullptr ? "" : folder);
    if (!report.ok()) return vw::capi::failed(report.status());
    return {200, std::move(report.value())};
  });
}

int vecwell_close(vecwell_db db, char** answer, size_t* answer_length) {
  return vw::capi::guarded(answer, answer_length, [&]() -> vw::service::Answer {
    const std::unique_lock<std::mutex> lock = vw::capi::lock_open_and_close();
    bool shared = false;
    const std::shared_ptr<vw::capi::OpenDatabase> closing = vw::capi::registry().remove(db, shared);
    if (closing == nullptr) return vw::capi::failed(vw::capi::not_open());
    if (!VW_PLANT("capi.close_waits_for_a_purge")) closing->service.stop();
    const vw::Status status = shared ? vw::Status() : closing->database->close();
    return status.ok() ? vw::service::Answer{200, "{}"} : vw::capi::failed(status);
  });
}

void vecwell_free(char* answer) { ::operator delete(answer); }

const char* vecwell_version(void) { return VW_VERSION; }

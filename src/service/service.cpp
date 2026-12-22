#include "service/service.h"

#include <algorithm>
#include <chrono>

#include "service/calls.h"
#include "service/json_writer.h"
#include "service/rows_json.h"

namespace vw::service {
namespace {

struct Entry {
  std::string_view name;
  bool has_collection;
  CallResult (*run)(Call&);
};
constexpr Entry kCalls[] = {
    {"collections/create", false, create_collection},
    {"collections/list", false, list_collections},
    {"collections/show", true, show_collection},
    {"collections/drop", true, drop_collection},
    {"collections/fields", true, change_fields},
    {"rows/put", true, put_rows},
    {"rows/set", true, set_rows},
    {"rows/delete", true, delete_rows},
    {"rows/get", true, get_rows},
    {"rows/list", true, list_rows},
    {"search", true, search},
    {"quality", true, quality},
    {"stats", false, show_stats},
    {"health", false, show_health},
    {"admin/flush", false, flush},
    {"admin/merge", false, merge},
    {"admin/purge", false, purge},
    {"admin/check", false, check},
    {"admin/backup", false, backup},
};

Answer to_answer(const CallResult& result, std::optional<uint64_t> row) {
  if (result.ok()) return {200, result.value()};
  const Status& status = result.status();
  return {http_status(status.code()), error_json(code_name(status.code()), status.message(), row)};
}

}  // namespace

int http_status(Code code) {
  switch (code) {
    case Code::kOk: return 200;
    case Code::kInvalidArgument: return 400;
    case Code::kNotFound: return 404;
    case Code::kAlreadyExists: return 409;
    case Code::kTooLarge: return 413;
    case Code::kResourceExhausted: return 429;
    case Code::kReadOnly: return 503;
    case Code::kOutcomeUnknown:
    case Code::kDamaged:
    case Code::kLocked:
    case Code::kIoError:
    case Code::kInternal: return 500;
  }
  return 500;
}

std::string error_json(std::string_view code, std::string_view message, std::optional<uint64_t> row) {
  JsonWriter out;
  out.begin_object();
  out.key("error");
  out.begin_object();
  out.member("code", code);
  out.member("message", message);
  if (row) out.member("row", *row);
  out.end_object();
  out.end_object();
  return out.take();
}

void Stopper::stop() {
  {
    std::lock_guard lock(mutex_);
    stopped_ = true;
  }
  changed_.notify_all();
}
bool Stopper::stopped() const {
  std::lock_guard lock(mutex_);
  return stopped_;
}
bool Stopper::wait_ms(uint32_t ms) {
  std::unique_lock lock(mutex_);
  return changed_.wait_for(lock, std::chrono::milliseconds(ms), [&] { return stopped_; });
}

std::vector<std::string> Service::call_names() {
  std::vector<std::string> names;
  for (const Entry& entry : kCalls) names.emplace_back(entry.name);
  return names;
}

Answer Service::call(std::string_view name, std::string_view json, const std::optional<std::string>& collection,
                     const std::optional<RawVectors>& vectors) {
  std::optional<uint64_t> row;
  const auto run = [&]() -> CallResult {
    const auto* const entry = std::ranges::find(kCalls, name, &Entry::name);
    if (entry == std::end(kCalls)) return Status(Code::kNotFound, "there is no call " + in_quotes(name));
    VW_ASSIGN(Json body, parse_json(json.empty() ? "{}" : json, row));
    VW_ASSIGN(Fields fields, Fields::of(std::move(body), "the request"));
    Call call{*database_, stopper_, backup_folder_, std::move(fields), collection.value_or(""), vectors};
    if (vectors && entry->run != put_rows && entry->run != search) return invalid("this call takes no raw vectors");
    if (entry->has_collection && !collection) VW_TRY(call.fields.require("collection", call.collection));
    CallResult result = entry->run(call);
    row = call.row;
    return result;
  };
  const CallResult result = run();
  return to_answer(result, row);
}

Answer Service::put_lines(const std::string& collection, const std::vector<std::string_view>& lines) {
  std::optional<uint64_t> row;
  const auto run = [&]() -> CallResult {
    RowReader reader(*database_, collection);
    std::vector<Row> rows;
    for (const std::string_view line : lines) {
      row = rows.size();
      std::optional<uint64_t> unused;  // a line is one row, so it has no list "rows"
      VW_ASSIGN(Json json, parse_json(line, unused));
      VW_ASSIGN(Row content, reader.read_row(std::move(json)));
      rows.push_back(std::move(content));
    }
    row.reset();
    return put_all(*database_, collection, std::move(rows), Durability::kDisk, row);
  };
  const CallResult result = run();
  return to_answer(result, row);
}

Result<Service::Page> Service::list_lines(const std::string& collection, const std::string& after, uint32_t limit) const {
  ListRequest request;
  request.after = after;
  request.limit = limit;
  request.include = {true, true, true};
  VW_ASSIGN(ListResult result, database_->list(collection, request));
  Page page;
  page.rows = result.rows.size();
  page.next = std::move(result.next);
  for (const Row& row : result.rows) {
    JsonWriter out;
    out.begin_object();
    write_row(out, row, request.include);
    out.end_object();
    page.lines += out.take();
    page.lines += '\n';
  }
  return page;
}

}  // namespace vw::service

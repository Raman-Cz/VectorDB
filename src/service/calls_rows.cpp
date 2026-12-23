// The calls that write and read rows (docs/API.md sections 3 and 4).
#include "base/plant.h"
#include "service/calls.h"
#include "service/json_writer.h"
#include "service/rows_json.h"

namespace vw::service {
namespace {

Status read_durability(Fields& fields, Durability& out) {
  std::string level = "disk";
  VW_TRY(fields.read("durability", level));
  if (level != "disk" && level != "os") return invalid("'durability' must be disk or os, not " + in_quotes(level));
  out = level == "disk" ? Durability::kDisk : Durability::kOs;
  return {};
}

// "row <id>: ..." is how the engine names the wrong row. If the id is in the request twice, we
// cannot know which one it means, and we do not guess.
std::optional<uint64_t> row_in_message(const std::string& message, const std::vector<std::string>& ids) {
  std::optional<uint64_t> found;
  size_t length = 0;
  bool twice = false;
  for (size_t i = 0; i < ids.size(); ++i) {
    if (ids[i].size() < length || !message.starts_with("row " + ids[i] + ": ")) continue;
    twice = found && ids[i].size() == length;
    found = i;
    length = ids[i].size();
  }
  return twice ? std::nullopt : found;
}

template <class AnyRow>
std::vector<std::string> ids_of(const std::vector<AnyRow>& rows) {
  std::vector<std::string> ids;
  ids.reserve(rows.size());
  for (const AnyRow& row : rows) ids.push_back(row.id);
  return ids;
}

// The start of every write answer. The caller adds its counts and closes the object.
JsonWriter write_answer(const WriteResult& result) {
  JsonWriter out;
  out.begin_object();
  out.member("seq", result.seq);
  out.member("epoch", result.epoch);
  out.member("durability", result.durability == Durability::kDisk ? "disk" : "os");
  return out;
}

Status check_raw_size(const Call& call, size_t rows) {
  if (!call.vectors) return {};
  const RawVectors& vectors = *call.vectors;
  if (vectors.dim == 0 || vectors.numbers.size() / vectors.dim != rows || vectors.numbers.size() % vectors.dim != 0) {
    return invalid("the call has " + std::to_string(vectors.numbers.size()) + " raw numbers for " + std::to_string(rows) +
                   " rows of " + std::to_string(vectors.dim) + " numbers");
  }
  return {};
}

// Gives the row, or its change, the vector from the raw numbers of a C program.
template <class AnyRow>
Status add_raw_vector(const RawVectors& vectors, size_t position, const std::string& field, AnyRow& row) {
  const std::span<const float> numbers = vectors.numbers.subspan(position * vectors.dim, vectors.dim);
  const auto [place, is_new] = row.vectors.try_emplace(field, std::vector<float>(numbers.begin(), numbers.end()));
  return is_new ? Status() : invalid("the row has the vector " + in_quotes(field) + " twice, as JSON and as raw numbers");
}

// The field of the raw numbers. Without raw numbers, nobody uses it.
Result<std::string> raw_field(const Call& call, RowReader& reader) {
  if (!call.vectors || !call.vectors->field.empty()) return call.vectors ? call.vectors->field : std::string();
  return reader.default_vector();
}

}  // namespace

CallResult put_all(Database& database, const std::string& collection, std::vector<Row> rows, Durability durability,
                   std::optional<uint64_t>& row) {
  const std::vector<std::string> ids = ids_of(rows);
  const Result<WriteResult> result = database.put(collection, std::move(rows), durability);
  if (!result.ok()) {
    row = row_in_message(result.status().message(), ids);
    return result.status();
  }
  JsonWriter out = write_answer(result.value());
  out.member("inserted", result->inserted);
  out.member("replaced", result->replaced);
  out.end_object();
  return out.take();
}

CallResult put_rows(Call& call) {
  JsonList list;
  Durability durability;
  VW_TRY(call.fields.require("rows", list));
  VW_TRY(read_durability(call.fields, durability));
  VW_TRY(call.fields.finish());
  VW_TRY(check_raw_size(call, list.size()));
  RowReader reader(call.database, call.collection);
  VW_ASSIGN(const std::string field, raw_field(call, reader));
  std::vector<Row> rows;
  rows.reserve(list.size());
  for (Json& json : list) {
    call.row = rows.size();
    VW_ASSIGN(Row row, reader.read_row(std::move(json)));
    if (call.vectors) VW_TRY(add_raw_vector(*call.vectors, rows.size(), field, row));
    rows.push_back(std::move(row));
  }
  call.row.reset();
  return put_all(call.database, call.collection, std::move(rows), durability, call.row);
}

CallResult set_rows(Call& call) {
  JsonList list;
  Durability durability;
  VW_TRY(call.fields.require("rows", list));
  VW_TRY(read_durability(call.fields, durability));
  VW_TRY(call.fields.finish());
  VW_TRY(check_raw_size(call, list.size()));
  RowReader reader(call.database, call.collection);
  VW_ASSIGN(const std::string field, raw_field(call, reader));
  std::vector<RowChange> changes;
  changes.reserve(list.size());
  for (Json& json : list) {
    call.row = changes.size();
    VW_ASSIGN(RowChange change, reader.read_change(std::move(json)));
    if (call.vectors) VW_TRY(add_raw_vector(*call.vectors, changes.size(), field, change));
    changes.push_back(std::move(change));
  }
  call.row.reset();
  const std::vector<std::string> ids = ids_of(changes);
  const Result<WriteResult> result = call.database.set(call.collection, std::move(changes), durability);
  if (!result.ok()) {
    call.row = row_in_message(result.status().message(), ids);
    return result.status();
  }
  JsonWriter out = write_answer(result.value());
  out.member("changed", result->changed);
  out.member("missing", result->missing);
  out.end_object();
  return out.take();
}

CallResult delete_rows(Call& call) {
  std::optional<std::vector<std::string>> ids;
  std::optional<Json> filter_json;
  bool dry_run = false;
  Durability durability;
  VW_TRY(call.fields.read("ids", ids));
  VW_TRY(call.fields.read("filter", filter_json));
  VW_TRY(call.fields.read("dry_run", dry_run));
  VW_TRY(read_durability(call.fields, durability));
  VW_TRY(call.fields.finish());
  if (ids.has_value() == filter_json.has_value()) return invalid("a delete needs either 'ids' or 'filter'");
  // A dry run by ids is not in the contract. Deleting the rows would be the worst answer to it.
  if (dry_run && ids && !VW_PLANT("service.dry_run_deletes")) return invalid("'dry_run' works with 'filter' only");
  filter::Filter filter;
  if (filter_json) {
    VW_ASSIGN(filter, to_filter(std::move(*filter_json)));
  }
  if (dry_run && !ids) {
    VW_ASSIGN(const uint64_t matching, call.database.count_where(call.collection, filter));
    JsonWriter out;
    out.begin_object();
    out.member("matching", matching);
    out.end_object();
    return out.take();
  }
  VW_ASSIGN(const WriteResult result, ids ? call.database.remove(call.collection, *ids, durability)
                                          : call.database.remove_where(call.collection, filter, VW_PLANT("service.filter_delete_only_on_disk") ? Durability::kDisk : durability));
  JsonWriter out = write_answer(result);
  out.member("deleted", result.deleted);
  out.end_object();
  return out.take();
}

CallResult finish(JsonWriter& out, const char* fewer) {
  switch (out.stopped_by()) {
    case JsonWriter::Limit::kNone: return out.take();
    case JsonWriter::Limit::kTooLarge: return Status(Code::kTooLarge, std::string("the answer would have more than 64 MiB. ") + fewer);
    case JsonWriter::Limit::kNoMemory: break;
  }
  return Status(Code::kResourceExhausted, std::string("the answers that wait to be sent use all of their memory. Ask again later. ") + fewer);
}

CallResult get_rows(Call& call) {
  std::vector<std::string> ids;
  Include include{true, true, true};  // a get without "include" gives the complete row
  VW_TRY(call.fields.require("ids", ids));
  VW_TRY(read_include(call.fields, include));
  VW_TRY(call.fields.finish());
  JsonWriter out(call.memory);
  out.begin_object();
  out.key("rows");
  out.begin_list();
  const TakeRow take = [&](const Row& row) {
    write_row(out, row, include);
    return out.stopped_by() == JsonWriter::Limit::kNone;
  };
  VW_ASSIGN(const GetResult result, call.database.get(call.collection, ids, include, take));
  out.end_list();
  out.member("missing", result.missing);
  out.member("seq", result.seq);
  out.end_object();
  return finish(out, "Ask for fewer ids, or leave out vectors or text with 'include'");
}

CallResult list_rows(Call& call) {
  ListRequest request;
  std::optional<std::string> missing_vector;
  VW_TRY(call.fields.read("missing_vector", missing_vector));
  VW_TRY(call.fields.read("limit", request.limit));
  VW_TRY(call.fields.read("after", request.after));
  VW_TRY(read_include(call.fields, request.include));
  if (std::optional<Json> json = call.fields.take("filter")) {
    VW_ASSIGN(request.filter, to_filter(std::move(*json)));
  }
  VW_TRY(call.fields.finish());
  // For the engine, an empty name means all rows. The user asked for a field.
  if (missing_vector && missing_vector->empty() && !VW_PLANT("service.empty_name_means_all")) {
    return Status(Code::kNotFound, "there is no vector field ''");
  }
  request.missing_vector = missing_vector.value_or("");
  JsonWriter out(call.memory);
  out.begin_object();
  out.key("rows");
  out.begin_list();
  const TakeRow take = [&](const Row& row) {
    write_row(out, row, request.include);
    if (out.stopped_by() != JsonWriter::Limit::kNone) return false;
    return out.size() < kFullPage || VW_PLANT("service.page_without_limit");
  };
  VW_ASSIGN(const ListResult result, call.database.list(call.collection, request, take));
  out.end_list();
  out.key("next");
  if (result.next) {
    out.value(*result.next);
  } else {
    out.null();
  }
  out.member("total", result.total);
  out.member("unknown_fields", result.unknown_fields);
  out.member("seq", result.seq);
  out.end_object();
  return finish(out, "Use a smaller 'limit', or leave out vectors or text with 'include'");
}

}  // namespace vw::service

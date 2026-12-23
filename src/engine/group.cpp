#include "engine/group.h"

#include <algorithm>
#include <map>
#include <set>

#include "base/plant.h"
#include "engine/catalog.h"

namespace vw {
namespace {

constexpr uint64_t kGroupOverhead = 2 * kBlockSize;  // the header of a group and the last block

Status too_large(uint64_t bytes, const std::string& what) {
  return {Code::kTooLarge, "the request needs " + std::to_string(bytes) + " bytes in the log, the limit is 64 MiB" + what};
}

Bytes store_request(const Request& request) {
  ByteWriter out;
  write_request(out, request);
  return out.take();
}

Status check_count(size_t rows) {
  if (rows <= kMaxRowsPerRequest) return {};
  return {Code::kTooLarge, "a request has " + std::to_string(rows) + " rows, the limit is " + std::to_string(kMaxRowsPerRequest)};
}

// Moves the parts of a prepared row to the places where a put needs them.
void append_row(PreparedRow row, PutRows& request, std::vector<Words>& words, uint64_t& memory) {
  memory += Memtable::memory_needed(row);
  request.rows.push_back(std::move(row.stored));
  words.push_back(std::move(row.words));
}

bool changes_nothing(const Request& request) {
  if (const auto* put = std::get_if<PutRows>(&request)) return put->rows.empty();
  const auto* remove = std::get_if<DeleteRows>(&request);
  return remove != nullptr && remove->ids.empty();
}

bool changes_schema(const Call& call) {
  return std::holds_alternative<CreateCall>(call) || std::holds_alternative<DropCall>(call) ||
         std::holds_alternative<ChangeCall>(call);
}

}  // namespace

// --- On the caller's thread ---

Result<PutCall> make_put(const store::Schema& schema, std::vector<Row> rows) {
  VW_TRY(check_count(rows.size()));
  // If an id occurs twice, the last row wins.
  std::map<std::string_view, size_t> last;
  for (size_t i = 0; i < rows.size(); ++i) last[rows[i].id] = i;
  std::vector<bool> wins(rows.size());
  for (const auto& [id, i] : last) wins[i] = true;
  last.clear();
  PutCall call;
  call.collection = schema.name;
  call.version = schema.version;
  call.request.collection = schema.collection;
  for (size_t i = 0; i < rows.size(); ++i) {
    VW_ASSIGN(PreparedRow row, prepare_row(schema, std::move(rows[i])));
    if (wins[i]) append_row(std::move(row), call.request, call.words, call.memory);
  }
  ByteWriter out;
  Request request = std::move(call.request);
  write_request(out, request);
  call.request = std::move(std::get<PutRows>(request));
  call.stored = out.take();
  if (call.stored.size() > kMaxRequestBytes) return too_large(call.stored.size(), "");
  return call;
}

Result<SetCall> make_set(const store::Schema& schema, std::vector<RowChange> changes) {
  VW_TRY(check_count(changes.size()));
  SetCall call{schema.name, schema.collection, schema.version, {}};
  // If an id occurs twice, the last change wins, and the others have no effect.
  std::set<std::string> later;
  for (auto change = changes.rbegin(); change != changes.rend(); ++change) {
    VW_ASSIGN(PreparedChange prepared, prepare_change(schema, std::move(*change)));
    if (later.insert(prepared.id).second) call.changes.push_back(std::move(prepared));
  }
  std::ranges::reverse(call.changes);
  return call;
}

Result<RemoveCall> make_remove(const std::string& collection, std::vector<std::string> ids) {
  VW_TRY(check_count(ids.size()));
  for (const std::string& id : ids) VW_TRY(check_id(id));
  std::ranges::sort(ids);
  const auto repeated = std::ranges::unique(ids);
  ids.erase(repeated.begin(), repeated.end());
  return RemoveCall{collection, std::move(ids)};
}

uint64_t waiting_bytes(const Call& call) {
  constexpr uint64_t kSmall = 256;
  if (const auto* put = std::get_if<PutCall>(&call)) return kSmall + 2 * put->stored.size();
  if (const auto* set = std::get_if<SetCall>(&call)) {
    uint64_t bytes = kSmall;
    for (const PreparedChange& change : set->changes) {
      bytes += kSmall;
      for (const auto& [field, values] : change.vectors) bytes += values.has_value() ? values->size() * sizeof(float) : 0;
      for (const auto& [field, text] : change.texts) bytes += text.has_value() ? 2 * text->size() : 0;
    }
    return bytes;
  }
  if (const auto* remove = std::get_if<RemoveCall>(&call)) return kSmall + remove->ids.size() * (sizeof(std::string) + 32);
  return kSmall;
}

uint64_t stored_bytes(const StoredRow& row) {
  uint64_t bytes = row.id.size() + row.metadata.size();
  for (const StoredVector& vector : row.vectors) bytes += vector.values.size() * sizeof(float);
  for (const StoredText& text : row.texts) bytes += text.text.size();
  return bytes;
}

bool is_delete(const Call& call) {
  return std::holds_alternative<RemoveCall>(call) || std::holds_alternative<RemoveWhereCall>(call) ||
         std::holds_alternative<DropCall>(call);
}

// --- On the committer ---

// What a call reads must not change between the read and the log write. A set reads its rows, a
// delete by filter reads the whole collection, and a change of a schema reads all of it too.
bool Group::must_wait(const Call& call) {
  if (entries_.empty()) return false;
  if (closed_ || changes_schema(call) || std::holds_alternative<RemoveWhereCall>(call)) return true;
  if (const auto* put = std::get_if<PutCall>(&call)) return payload_.size() + put->stored.size() > kGroupBytes;
  const auto* set = std::get_if<SetCall>(&call);
  if (set == nullptr || VW_PLANT("engine.set_reads_old_state")) return payload_.size() >= kGroupBytes;
  return std::ranges::any_of(set->changes, [&](const PreparedChange& change) {
    return touched(set->number, change.id).has_value();
  });
}

Status Group::check_disk(const Call& call, uint64_t bytes) const {
  const uint64_t must_stay = is_delete(call) ? shared_.options.min_free_for_deletes : shared_.options.min_free_disk;
  const uint64_t needed = payload_.size() + bytes + kGroupOverhead;
  if (free_disk_ >= must_stay && free_disk_ - must_stay >= needed) return {};
  if (VW_PLANT("engine.free_disk_not_checked")) return {};
  return {Code::kResourceExhausted, "the disk has " + std::to_string(free_disk_) + " free bytes. The write needs " +
                                        std::to_string(needed) + ", and " + std::to_string(must_stay) + " must stay free"};
}

Result<bool> Group::offer(Call& call) {
  if (must_wait(call)) return false;
  auto evaluated = std::visit([&](auto& one) { return evaluate(one); }, call);
  if (!evaluated.ok()) return evaluated.status();
  if (changes_nothing(evaluated->change.request)) {
    entries_.push_back({std::move(evaluated->change), {}, std::move(evaluated->result), false});
    return true;
  }
  if (evaluated->stored.empty()) evaluated->stored = store_request(evaluated->change.request);
  const uint64_t bytes = evaluated->stored.size();
  if (bytes > kMaxRequestBytes && !VW_PLANT("engine.too_large_result_logged")) {
    return too_large(bytes, ". Split it into smaller requests");
  }
  // The size of a set is known only now. Its evaluation has not changed the call.
  if (std::holds_alternative<SetCall>(call) && !entries_.empty() && payload_.size() + bytes > kGroupBytes) return false;
  VW_TRY(check_disk(call, bytes));
  Entry entry;
  if (evaluated->memory > 0) {
    auto memory = shared_.budget->reserve(evaluated->memory, shared_.kept_free());
    memory_is_short_ = memory_is_short_ || !memory.ok();
    VW_ASSIGN(entry.memory, std::move(memory));
  }
  entry.change = std::move(evaluated->change);
  entry.result = std::move(evaluated->result);
  entries_.push_back(std::move(entry));
  if (payload_.empty()) {
    payload_ = std::move(evaluated->stored);
  } else {
    payload_.insert(payload_.end(), evaluated->stored.begin(), evaluated->stored.end());
  }
  closed_ = changes_schema(call);
  return true;
}

uint32_t Group::logged() const {
  return static_cast<uint32_t>(std::ranges::count_if(entries_, [](const Entry& entry) { return entry.logged; }));
}

Result<const Collection*> Group::collection(const std::string& name) const {
  const Collection* found = state_.find(name);
  if (found == nullptr) return Status(Code::kNotFound, "there is no collection " + name);
  return found;
}

std::optional<bool> Group::touched(uint64_t collection, const std::string& id) {
  for (; noted_ < entries_.size(); ++noted_) {
    const Request& request = entries_[noted_].change.request;
    if (const auto* put = std::get_if<PutRows>(&request)) {
      for (const StoredRow& row : put->rows) rows_[put->collection][row.id] = true;
    } else if (const auto* remove = std::get_if<DeleteRows>(&request)) {
      for (const std::string& removed : remove->ids) rows_[remove->collection][removed] = false;
    }
  }
  const auto rows = rows_.find(collection);
  if (rows == rows_.end()) return std::nullopt;
  const auto row = rows->second.find(id);
  return row == rows->second.end() ? std::nullopt : std::optional(row->second);
}

// The rows were prepared for a schema that the caller saw. The state may have another one now.
Result<Group::Evaluated> Group::evaluate(PutCall& call) {
  VW_ASSIGN(const Collection* found, collection(call.collection));
  if (!VW_PLANT("engine.second_check_left_out")) {
    if (found->schema->collection != call.request.collection) {
      return Status(Code::kNotFound, "the collection " + call.collection + " was dropped while the request waited");
    }
    if (found->schema->version != call.version) {
      for (const StoredRow& row : call.request.rows) VW_TRY(check_row(*found->schema, row));
    }
  }
  Evaluated out;
  out.change = {std::move(call.request), std::move(call.words)};
  out.stored = std::move(call.stored);
  out.memory = call.memory;
  return out;
}

Result<Group::Evaluated> Group::evaluate(SetCall& call) {
  VW_ASSIGN(const Collection* found, collection(call.collection));
  const store::Schema& schema = *found->schema;
  if (schema.collection != call.number) {
    return Status(Code::kNotFound, "the collection " + call.collection + " was dropped while the request waited");
  }
  Evaluated out;
  PutRows request{call.number, {}};
  uint64_t bytes = 0;
  for (const PreparedChange& change : call.changes) {
    const auto place = State::locate(*found, change.id);
    if (!place.has_value()) {
      out.result.missing.push_back(change.id);
      continue;
    }
    VW_ASSIGN(ChangedRow row, ChangedRow::load(schema, *place->source, place->row));
    row.apply(change);
    VW_ASSIGN(PreparedRow complete, std::move(row).finish(schema));
    if (schema.version != call.version) VW_TRY(check_row(schema, complete.stored));
    // A small set can name 40 GB of texts, and every other writer waits while this loop runs.
    bytes += stored_bytes(complete.stored);
    if (bytes > kMaxRequestBytes && !VW_PLANT("engine.large_set_is_read_completely")) {
      return too_large(bytes, ", and " + std::to_string(request.rows.size() + 1) + " of its " + std::to_string(call.changes.size()) +
                                  " rows pass it. Split it into smaller requests");
    }
    append_row(std::move(complete), request, out.change.words, out.memory);
  }
  out.result.changed = request.rows.size();
  out.change.request = std::move(request);
  return out;
}

Result<Group::Evaluated> Group::evaluate(RemoveCall& call) {
  VW_ASSIGN(const Collection* found, collection(call.collection));
  DeleteRows request{found->schema->collection, {}};
  for (std::string& id : call.ids) {
    const bool exists = touched(request.collection, id).value_or(State::locate(*found, id).has_value());
    if (exists) request.ids.push_back(std::move(id));
  }
  Evaluated out;
  out.change.request = std::move(request);
  return out;
}

Result<Group::Evaluated> Group::evaluate(RemoveWhereCall& call) {
  VW_ASSIGN(const Collection* found, collection(call.collection));
  const CollectionView& view = *view_.snapshot.collections.at(call.collection);
  VW_ASSIGN(const std::vector<RowPlace> places, rows_that_match(view, view_.snapshot.seq, call.filter));
  DeleteRows request{found->schema->collection, {}};
  uint64_t bytes = 0;
  for (const RowPlace& place : places) {
    request.ids.emplace_back(view.sources[place.source]->id(place.row));
    bytes += sizeof(uint32_t) + request.ids.back().size();
    if (bytes > kMaxRequestBytes && !VW_PLANT("engine.too_large_result_logged")) {
      return too_large(bytes, ". The filter matches " + std::to_string(places.size()) + " rows. Use a narrower one");
    }
  }
  Evaluated out;
  out.change.request = std::move(request);
  return out;
}

Result<Group::Evaluated> Group::evaluate(CreateCall& call) {
  if (state_.find(call.spec.name) != nullptr) {
    return Status(Code::kAlreadyExists, "there is already a collection " + call.spec.name);
  }
  if (state_.collection_count() >= kMaxCollections) {
    return Status(Code::kTooLarge, "a database has at most " + std::to_string(kMaxCollections) + " collections");
  }
  Evaluated out;
  VW_ASSIGN(store::Schema schema, make_schema(call.spec, state_.next_collection(), state_.seq() + 1));
  out.change.request = SetSchema{std::move(schema)};
  return out;
}

Result<Group::Evaluated> Group::evaluate(DropCall& call) {
  VW_ASSIGN(const Collection* found, collection(call.name));
  Evaluated out;
  out.change.request = DropCollection{found->schema->collection};
  return out;
}

Result<Group::Evaluated> Group::evaluate(ChangeCall& call) {
  VW_ASSIGN(const Collection* found, collection(call.collection));
  VW_ASSIGN(store::Schema schema, change_schema(*found->schema, call.change, found->totals, state_.seq() + 1));
  if (call.change.add_field.has_value()) {
    for (const RowSource* source : State::sources(*found)) {
      VW_TRY(check_values(*call.change.add_field, *source, kNeverDeleted - 1));
    }
  }
  Evaluated out;
  out.change.request = SetSchema{std::move(schema)};
  return out;
}

}  // namespace vw

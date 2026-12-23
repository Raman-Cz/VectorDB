#include "engine/salvage_writer.h"

#include <algorithm>
#include <utility>

#include "base/plant.h"
#include "engine/no_throw.h"
#include "engine/catalog.h"

namespace vw {
namespace {

constexpr size_t kBatchRows = 1000;
constexpr uint64_t kBatchBytes = uint64_t{8} << 20;

// The database refuses the content of a call, and nothing is wrong with the disk.
bool is_refused(const Status& status) {
  return status.code() == Code::kInvalidArgument || status.code() == Code::kTooLarge;
}

uint64_t size_of(const Row& row) {
  uint64_t bytes = row.id.size();
  for (const auto& [name, values] : row.vectors) bytes += values.size() * sizeof(float);
  for (const auto& [name, text] : row.texts) bytes += text.size();
  return bytes;
}

}  // namespace

Status SalvageWriter::open(Env& env, const std::string& folder, uint64_t memory_budget, const std::map<uint64_t, store::Schema>& collections) {
  Options options;
  options.manual = true;  // no threads: with_space() asks for the flushes
  options.lock_note = "salvage";
  options.memory_budget = memory_budget;
  // Before a put, the engine reserves 48 times the bytes of its texts (request_memory.h).
  batch_bytes_ = std::min(kBatchBytes, memory_budget / 256);
  VW_ASSIGN(database_, Database::open(env, folder, options));
  for (const auto& [number, schema] : collections) VW_TRY(create(schema));
  return {};
}

// Without its metadata fields: an older version of a row can have a value that a field does not
// accept. finish() adds them.
Status SalvageWriter::create(const store::Schema& schema) {
  CollectionSpec spec = spec_of(schema);
  spec.fields.clear();
  const Status created = database_->create_collection(spec).status();
  if (created.ok()) collections_.emplace(schema.collection, schema);
  if (!is_refused(created)) return created;
  problems_.add("collection " + schema.name, "it cannot be created: " + created.message() + ". Lost: all rows in it");
  return {};
}

Status SalvageWriter::put(uint64_t collection, const std::string& file, Row row) {
  if (!collections_.contains(collection)) return {};  // create() has reported it
  const bool full = batch_.rows.size() >= kBatchRows || batch_.bytes >= batch_bytes_;
  if (full || batch_.collection != collection || batch_.file != file || !batch_.removed.empty() || batch_.ids.contains(row.id)) {
    VW_TRY(write_batch());
  }
  batch_.collection = collection;
  batch_.file = file;
  batch_.ids.insert(row.id);
  batch_.bytes += size_of(row);
  batch_.rows.push_back(std::move(row));
  return {};
}

Status SalvageWriter::remove(uint64_t collection, const std::string& id) {
  if (!collections_.contains(collection)) return {};
  if (batch_.removed.size() >= kBatchRows || batch_.collection != collection || !batch_.rows.empty() || batch_.ids.contains(id)) {
    VW_TRY(write_batch());
  }
  batch_.collection = collection;
  batch_.ids.insert(id);
  batch_.removed.push_back(id);
  return {};
}

Status SalvageWriter::write_batch() {
  const Batch batch = std::exchange(batch_, {});
  if (batch.rows.empty() && batch.removed.empty()) return {};
  const std::string& name = collections_.at(batch.collection).name;
  if (!batch.removed.empty()) {
    const Status removed = with_space([&] { return database_->remove(name, batch.removed, Durability::kOs).status(); });
    return is_refused(removed) ? Status() : removed;  // no row can have an id that the database refuses
  }
  const Status written = with_space([&] { return database_->put(name, batch.rows, Durability::kOs).status(); });
  if (!is_refused(written)) return written;
  for (const Row& row : batch.rows) {
    const Status alone = with_space([&] { return database_->put(name, {row}, Durability::kOs).status(); });
    if (is_refused(alone) && !VW_PLANT("engine.refused_row_not_said")) VW_TRY(put_parts(name, batch.file, row));
    else if (is_refused(alone)) continue;
    else VW_TRY(alone);
  }
  return {};
}

Status SalvageWriter::put_parts(const std::string& collection, const std::string& file, Row row) {
  Row accepted;
  accepted.id = row.id;
  // False if the database refuses the row with its newest part.
  const auto try_it = [&](const std::string& part) -> Result<bool> {
    const Status status = with_space([&] { return database_->put(collection, {accepted}, Durability::kOs).status(); });
    if (status.ok()) return true;
    if (!is_refused(status)) return status;
    problems_.add(file, "the database refuses a value: " + status.message() + ". Lost: " + part + " of 1 row");
    return false;
  };
  VW_ASSIGN(const bool id_is_good, try_it("the id and all parts"));
  if (!id_is_good) return {};
  accepted.metadata = std::move(row.metadata);
  VW_ASSIGN(const bool metadata_is_good, try_it("the metadata"));
  if (!metadata_is_good) accepted.metadata.clear();
  for (auto& [name, text] : row.texts) {
    accepted.texts[name] = std::move(text);
    VW_ASSIGN(const bool good, try_it("the text " + name));
    if (!good) accepted.texts.erase(name);
  }
  for (auto& [name, values] : row.vectors) {
    accepted.vectors[name] = std::move(values);
    VW_ASSIGN(const bool good, try_it("the vector " + name));
    if (!good) accepted.vectors.erase(name);
  }
  return {};
}

// If two full memtables wait for their flush, or if the memory is used up, one flush helps.
Status SalvageWriter::with_space(const std::function<Status()>& call) {
  const Status first = call();
  if (first.code() != Code::kResourceExhausted) return first;
  if (!VW_PLANT("engine.salvage_without_flush")) VW_TRY(database_->flush().status());
  return call();
}

Status SalvageWriter::add_metadata_fields(const store::Schema& schema) {
  for (const IndexedFieldSpec& field : spec_of(schema).fields) {
    SchemaChange change;
    change.add_field = field;
    const Status added = with_space([&] { return database_->change_schema(schema.name, change).status(); });
    if (is_refused(added)) {
      problems_.add("collection " + schema.name, "the metadata field " + field.name + " is not declared any more: " + added.message());
    } else {
      VW_TRY(added);
    }
  }
  return {};
}

Result<uint64_t> SalvageWriter::finish() {
  VW_TRY(write_batch());
  for (const auto& [number, schema] : collections_) VW_TRY(add_metadata_fields(schema));
  VW_TRY(database_->flush().status());
  VW_TRY(database_->check());
  const Stats stats = database_->stats();
  VW_TRY(stats.error);
  uint64_t rows = 0;
  for (const auto& [name, collection] : stats.collections) rows += collection.rows;
  VW_TRY(database_->close());
  return rows;
}

void SalvageWriter::close() {
  if (database_ != nullptr) static_cast<void>(database_->close());
  database_.reset();
}

}  // namespace vw

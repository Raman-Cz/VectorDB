// Target "differential": random calls to the Database interface, also with hostile values, and
// between them flushes, closes, kills and power cuts. The model in fuzz_model.h says which error
// codes are allowed and what the database must hold.
#include <algorithm>

#include "fuzz_calls.h"
#include "fuzz_database.h"
#include "fuzz_model.h"
#include "fuzz_model_search.h"

using namespace vw;
using namespace vw::fuzz;

namespace {

constexpr Include kAll{true, true, true};

class Run {
 public:
  explicit Run(Chooser& choose) : choose_(choose), calls_(choose) {
    options_ = manual_options();
    options_.flush_bytes = 4096;
    options_.graph_min_rows = 8;
    open();
    create({"docs", {{"v1", 3, index::Metric::kCosine, "m"}, {"v2", 2, index::Metric::kL2, ""}}, "v1", {"body", "title"},
            {{"tenant", filter::FieldType::kString}, {"year", filter::FieldType::kInt}}});
  }

  void one_step() {
    switch (choose_.pick(20)) {
      case 0: create(calls_.spec()); break;
      case 1: drop(); break;
      case 2:
      case 3: change_schema(); break;
      case 4:
      case 5: set(); break;
      case 6: remove(); break;
      case 7: remove_where(); break;
      case 8: get(); break;
      case 9: list(); break;
      case 10:
      case 11:
      case 12: search(); break;
      case 13:
      case 14: background(); break;
      case 15: open_again(); break;
      default: put(); break;
    }
  }

  void compare_all() {
    const Stats stats = database_->stats();
    VW_CHECK(!stats.read_only && stats.seq == seq_ && stats.collections.size() == model_.collections.size());
    const Contents contents = read_everything(*database_, 1 + static_cast<uint32_t>(choose_.pick(30)));
    for (const auto& [name, collection] : model_.collections) {
      const Rows& rows = contents.at(name);
      VW_CHECK(rows.size() == collection.rows.size());
      for (const auto& [id, row] : collection.rows) compare_row(rows.at(id), row);
      compare_spec(stats.collections.at(name).spec, collection.spec);
    }
  }

 private:
  static void compare_row(const Row& row, const Row& expected) {
    VW_CHECK(row.id == expected.id && row.texts == expected.texts && same_vectors(row.vectors, expected.vectors));
    VW_CHECK(same_values(row.metadata, expected.metadata));
  }
  static void compare_spec(const CollectionSpec& spec, const CollectionSpec& expected) {
    VW_CHECK(spec.name == expected.name && spec.texts == expected.texts && spec.vectors.size() == expected.vectors.size());
    VW_CHECK(spec.fields.size() == expected.fields.size());
    const std::string only_one = expected.vectors.size() == 1 ? expected.vectors[0].name : "";
    VW_CHECK(spec.default_vector == (expected.default_vector.empty() ? only_one : expected.default_vector));
    for (size_t i = 0; i < spec.vectors.size(); ++i) {
      const VectorFieldSpec& a = spec.vectors[i];
      const VectorFieldSpec& b = expected.vectors[i];
      VW_CHECK(a.name == b.name && a.dim == b.dim && a.metric == b.metric && a.model == b.model);
    }
  }

  static void check(const char* call, const Mistakes& mistakes, const Status& status) {
    if (mistakes.allow(status)) return;
    std::fprintf(stderr, "%s: %s, but this code is not allowed (no mistake: %d)\n", call, status.to_string().c_str(), int{mistakes.none()});
    VW_CHECK(mistakes.allow(status));
  }

  // Where a call would wait for a flush, manual mode refuses it. After the flush it must work.
  // Deletes never wait, so they do not come here.
  template <class Call>
  auto with_flush(const Call& call) {
    auto result = call();
    if (result.status().code() == Code::kResourceExhausted) {
      expect(database_->flush().status(), Code::kOk);
      result = call();
    }
    return result;
  }

  // --- Collections ---
  void create(const CollectionSpec& spec) {
    const auto seq = with_flush([&] { return database_->create_collection(spec); });
    check("create", model_.check_create(spec), seq.status());
    if (!seq.ok()) return;
    model_.collections[spec.name].spec = spec;
    if (spec.vectors.size() == 1) model_.collections[spec.name].spec.default_vector = spec.vectors[0].name;
    note_seq(seq.value());
  }
  void drop() {
    if (!choose_.one_in(4)) return;
    const std::string name = calls_.collection();
    Mistakes mistakes;
    mistakes.add(model_.find(name) == nullptr, Code::kNotFound);
    const auto seq = database_->drop_collection(name);
    check("drop", mistakes, seq.status());
    if (!seq.ok()) return;
    model_.collections.erase(name);
    note_seq(seq.value());
  }
  void change_schema() {
    const std::string name = calls_.collection();
    const SchemaChange change = calls_.schema_change();
    Collection* collection = model_.find(name);
    Mistakes mistakes;
    mistakes.add(collection == nullptr, Code::kNotFound);
    if (collection != nullptr) mistakes.add(model_.check_change(*collection, change));
    const auto seq = with_flush([&] { return database_->change_schema(name, change); });
    check("change_schema", mistakes, seq.status());
    if (!seq.ok()) return;
    Model::change(*collection, change);
    note_seq(seq.value());
  }
  // These calls always reach the disk.
  void note_seq(uint64_t seq) {
    VW_CHECK(seq == seq_ + 1);
    seq_ = seq;
    all_on_disk_ = true;
  }

  // --- Rows ---
  Durability level() { return choose_.one_in(3) ? Durability::kOs : Durability::kDisk; }

  void note_write(const WriteResult& result, Durability level, bool changes) {
    VW_CHECK(result.seq == seq_ + (changes ? 1 : 0));
    VW_CHECK(level == Durability::kOs || result.durability == Durability::kDisk);
    seq_ = result.seq;
    all_on_disk_ = result.durability == Durability::kDisk || (all_on_disk_ && !changes);
  }
  std::vector<VectorFieldSpec> vectors_of(const Collection* collection) {
    return collection == nullptr ? std::vector<VectorFieldSpec>() : collection->spec.vectors;
  }

  static Mistakes check_row(const Collection& collection, const Row& row) {
    Mistakes out = id_mistakes(row.id);
    size_t text_bytes = 0;
    for (const auto& [name, vector] : row.vectors) {
      const VectorFieldSpec* field = named(collection.spec.vectors, name);
      out.add(field == nullptr, Code::kNotFound);
      if (field != nullptr) out.add(vector_mistakes(*field, vector));
    }
    for (const auto& [name, text] : row.texts) {
      out.add(!contains(collection.spec.texts, name), Code::kNotFound);
      out.add(!valid_utf8(text), Code::kInvalidArgument);
      text_bytes += text.size();
    }
    out.add(text_bytes > (size_t{4} << 20), Code::kTooLarge);
    out.add(metadata_mistakes(collection.spec.fields, row.metadata));
    return out;
  }

  void put() {
    const std::string name = calls_.collection();
    Collection* collection = model_.find(name);
    std::vector<Row> rows;
    for (size_t left = choose_.pick(6); left > 0; --left) rows.push_back(calls_.row(vectors_of(collection)));
    if (calls_.very_rarely()) rows.assign(10'001, Row{"same", {}, {}, {}});
    Mistakes mistakes;
    mistakes.add(collection == nullptr, Code::kNotFound);
    mistakes.add(rows.size() > 10'000, Code::kTooLarge);
    for (const Row& row : rows) mistakes.add(collection == nullptr ? id_mistakes(row.id) : check_row(*collection, row));
    const Durability wanted = level();
    const auto result = with_flush([&] { return database_->put(name, rows, wanted); });
    check("put", mistakes, result.status());
    if (!result.ok()) return;
    std::map<std::string, Row> last;
    for (Row& row : rows) {
      for (auto& [field, vector] : row.vectors) vector = stored_vector(*named(collection->spec.vectors, field), vector);
      last[row.id] = row;
    }
    uint64_t replaced = 0;
    for (const auto& [id, row] : last) {
      replaced += collection->rows.contains(id) ? 1 : 0;
      collection->rows[id] = row;
    }
    VW_CHECK(result->replaced == replaced && result->inserted == last.size() - replaced);
    note_write(result.value(), wanted, !last.empty());
  }

  // The parts that a change sets, as a row. The rules for them are the same.
  static Row set_parts(const RowChange& change) {
    Row out;
    out.id = change.id;
    for (const auto& [name, vector] : change.vectors) {
      if (vector) out.vectors[name] = *vector;
    }
    for (const auto& [name, text] : change.texts) {
      if (text) out.texts[name] = *text;
    }
    for (const auto& [name, value] : change.metadata) {
      if (value) out.metadata[name] = *value;
    }
    return out;
  }
  static Mistakes check_change(const Collection& collection, const RowChange& change) {
    Mistakes out = check_row(collection, set_parts(change));
    for (const auto& [name, vector] : change.vectors) out.add(named(collection.spec.vectors, name) == nullptr, Code::kNotFound);
    for (const auto& [name, text] : change.texts) out.add(!contains(collection.spec.texts, name), Code::kNotFound);
    for (const auto& [name, value] : change.metadata) out.add(!valid_utf8(name), Code::kInvalidArgument);
    return out;
  }
  static void apply(const Collection& collection, const RowChange& change, Row& row) {
    for (const auto& [name, vector] : change.vectors) {
      row.vectors.erase(name);
      if (vector) row.vectors[name] = stored_vector(*named(collection.spec.vectors, name), *vector);
    }
    for (const auto& [name, text] : change.texts) {
      row.texts.erase(name);
      if (text) row.texts[name] = *text;
    }
    for (const auto& [name, value] : change.metadata) {
      row.metadata.erase(name);
      if (value) row.metadata[name] = *value;
    }
  }

  void set() {
    const std::string name = calls_.collection();
    Collection* collection = model_.find(name);
    std::vector<RowChange> changes;
    for (size_t left = choose_.pick(5); left > 0; --left) changes.push_back(calls_.change(vectors_of(collection)));
    Mistakes mistakes;
    mistakes.add(collection == nullptr, Code::kNotFound);
    std::map<std::string, RowChange> last;
    for (const RowChange& change : changes) {
      mistakes.add(collection == nullptr ? id_mistakes(change.id) : check_change(*collection, change));
      last[change.id] = change;
    }
    // Two texts that fit alone can be too long together.
    for (const auto& [id, change] : last) {
      if (!mistakes.none() || !collection->rows.contains(id)) continue;
      Row row = collection->rows.at(id);
      apply(*collection, change, row);
      size_t bytes = 0;
      for (const auto& [field, text] : row.texts) bytes += text.size();
      mistakes.add(bytes > (size_t{4} << 20), Code::kTooLarge);
    }
    const Durability wanted = level();
    const auto result = with_flush([&] { return database_->set(name, changes, wanted); });
    check("set", mistakes, result.status());
    if (!result.ok()) return;
    std::vector<std::string> missing;
    for (const auto& [id, change] : last) {
      const auto row = collection->rows.find(id);
      if (row == collection->rows.end()) {
        missing.push_back(id);
      } else {
        apply(*collection, change, row->second);
      }
    }
    std::vector<std::string> answered = result->missing;
    std::ranges::sort(answered);
    VW_CHECK(answered == missing && result->changed == last.size() - missing.size());
    note_write(result.value(), wanted, last.size() > missing.size());
  }

  void remove() {
    const std::string name = calls_.collection();
    const std::vector<std::string> ids = calls_.ids();
    Collection* collection = model_.find(name);
    Mistakes mistakes;
    mistakes.add(collection == nullptr, Code::kNotFound);
    mistakes.add(ids.size() > 10'000, Code::kTooLarge);
    for (const std::string& id : ids) mistakes.add(id_mistakes(id));
    const Durability wanted = level();
    const auto result = database_->remove(name, ids, wanted);
    check("remove", mistakes, result.status());
    if (!result.ok()) return;
    uint64_t deleted = 0;
    for (const std::string& id : ids) deleted += collection->rows.erase(id);
    VW_CHECK(result->deleted == deleted);
    note_write(result.value(), wanted, deleted > 0);
  }

  void remove_where() {
    const std::string name = calls_.collection();
    const filter::Filter filter = choose_.filter();
    Collection* collection = model_.find(name);
    Mistakes mistakes = filter_mistakes(filter);
    mistakes.add(collection == nullptr, Code::kNotFound);
    if (collection != nullptr) {
      for (const std::string& field : filter_fields(filter)) mistakes.add(named(collection->spec.fields, field) == nullptr, Code::kNotFound);
    }
    const auto count = database_->count_where(name, filter);
    check("count_where", mistakes, count.status());
    const Durability wanted = level();
    const auto result = database_->remove_where(name, filter, wanted);
    check("remove_where", mistakes, result.status());
    if (!result.ok()) return;
    const uint64_t deleted = std::erase_if(collection->rows, [&](const auto& row) { return rules::passes(filter, row.second.metadata); });
    VW_CHECK(result->deleted == deleted && count.value() == deleted);
    note_write(result.value(), wanted, deleted > 0);
  }

  // --- Questions ---
  void get() {
    const std::string name = calls_.collection();
    const std::vector<std::string> ids = calls_.ids();
    const Collection* collection = model_.find(name);
    Mistakes mistakes;
    mistakes.add(collection == nullptr, Code::kNotFound);
    mistakes.add(ids.size() > 10'000, Code::kTooLarge);
    for (const std::string& id : ids) mistakes.add(id_mistakes(id));
    const auto result = database_->get(name, ids, kAll);
    check("get", mistakes, result.status());
    if (!result.ok()) return;
    size_t found = 0;
    size_t missing = 0;
    for (const std::string& id : ids) {
      const auto row = collection->rows.find(id);
      if (row == collection->rows.end()) {
        VW_CHECK(result->missing.at(missing++) == id);
      } else {
        compare_row(result->rows.at(found++), row->second);
      }
    }
    VW_CHECK(found == result->rows.size() && missing == result->missing.size() && result->seq == seq_);
  }

  void list() {
    const std::string name = calls_.collection();
    const Collection* collection = model_.find(name);
    ListRequest request;
    if (choose_.one_in(2)) request.filter = choose_.filter();
    if (choose_.one_in(4)) request.missing_vector = calls_.vector_field();
    if (choose_.one_in(3)) request.after = choose_.one_in(4) ? choose_.text() : calls_.id();
    request.limit = calls_.rarely() ? (choose_.one_in(2) ? 10'001 : 0) : 1 + static_cast<uint32_t>(choose_.pick(20));
    request.include = kAll;
    const auto result = database_->list(name, request);
    check("list", check_list(collection, request), result.status());
    if (!result.ok()) return;
    std::vector<const Row*> expected;
    uint64_t total = 0;
    for (const auto& [id, row] : collection->rows) {
      if (request.filter && !rules::passes(*request.filter, row.metadata)) continue;
      if (row.vectors.contains(request.missing_vector)) continue;
      ++total;
      if (id > request.after) expected.push_back(&row);
    }
    VW_CHECK(result->total == total && result->rows.size() == std::min<size_t>(request.limit, expected.size()));
    for (size_t i = 0; i < result->rows.size(); ++i) compare_row(result->rows[i], *expected[i]);
    VW_CHECK(result->next.has_value() == (expected.size() > request.limit));
  }

  void search() {
    const std::string name = calls_.collection();
    const Collection* collection = model_.find(name);
    const SearchRequest request = random_search(calls_, choose_, collection);
    const auto result = database_->search(name, request);
    check("search", check_search(collection, request), result.status());
    if (result.ok()) compare_search(*collection, request, result.value());
  }

  // --- Everything that is not a call of a user ---
  void background() {
    const std::vector<Step> steps = database_->possible_steps();
    if (!steps.empty() && !choose_.one_in(4)) {
      expect(database_->run_step(steps[choose_.pick(steps.size())]), Code::kOk);
      return;
    }
    const auto flushed = database_->flush();
    expect(flushed.status(), Code::kOk);
    VW_CHECK(flushed.value() == seq_ && database_->stats().flushed_seq >= seq_);
    all_on_disk_ = true;
  }

  void open() {
    auto database = Database::open(machine_.env, "db", options_);
    expect(database.status(), Code::kOk);
    database_ = std::move(database).value();
    const uint64_t epoch = database_->stats().epoch;
    VW_CHECK(epoch > epoch_);  // the log needs this to tell old groups from new ones
    epoch_ = epoch;
  }
  void open_again() {
    const size_t how = choose_.pick(3);
    if (how == 0) expect(database_->close(), Code::kOk);
    if (how == 1 && all_on_disk_) machine_.disk.power_cut();
    if (how == 2 || (how == 1 && !all_on_disk_)) machine_.disk.process_kill();
    database_.reset();
    open();
    all_on_disk_ = true;  // an open writes everything into segments
    compare_all();
  }

  Chooser& choose_;
  Calls calls_;
  Options options_;
  Machine machine_;
  std::shared_ptr<Database> database_;
  Model model_;
  uint64_t seq_ = 0;
  uint64_t epoch_ = 0;
  bool all_on_disk_ = true;
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  Chooser choose({data, size});
  Run run(choose);
  for (int step = 0; step < 100 && choose.more(); ++step) run.one_step();
  run.compare_all();
  return 0;
}

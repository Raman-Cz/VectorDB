// Makes a database for format_test.py. The clock and the random numbers are fixed, so each run gives
// the same bytes. docs/FORMAT.md shows the bytes of the database "small".
//
//   make_sample <new folder> small    3 rows, for a reader with a pencil
//   make_sample <new folder> large    every kind of file, section, value and request
//   make_sample <new folder> killed   the same, but the process ends without closing the database
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "engine/database.h"

using namespace vw;
using filter::List;
using filter::Object;
using filter::Value;
using index::Metric;

namespace {

class FixedClock : public Clock {
 public:
  uint64_t wall_ms() override { return 1'767'225'600'000; }  // 2026-01-01, 00:00 UTC
  uint64_t steady_ms() override { return ++now_; }

 private:
  uint64_t now_ = 0;
};

// 00 01 02 and so on. In the dump, the database id is then 00 to 0f, and the secret is 10 to 1f.
class CountingRandom : public Random {
 public:
  void fill(std::span<uint8_t> out) override {
    for (uint8_t& byte : out) byte = next_++;
  }

 private:
  uint8_t next_ = 0;
};

// A sample that is only half made would give a test that proves nothing.
void must(const Status& status) {
  if (status.ok()) return;
  static_cast<void>(std::fprintf(stderr, "make_sample: %s\n", status.to_string().c_str()));
  std::exit(1);
}
template <class T>
T must(Result<T> result) {
  must(result.status());
  return std::move(result).value();
}

Object year(int64_t number) { return {{"year", Value{number}}}; }

void make_small(Database& database) {
  CollectionSpec notes;
  notes.name = "notes";
  notes.vectors = {{"v", 2, Metric::kDot, ""}};
  notes.texts = {"body"};
  notes.fields = {{"year", filter::FieldType::kInt}};
  must(database.create_collection(notes));
  must(database.put("notes", {{"a", {{"v", {1.0F, 0.5F}}}, {{"body", "red fox"}}, year(2024)},
                              {"b", {{"v", {-2.0F, 0.25F}}}, {{"body", "red red hen"}}, year(1999)}}));
  must(database.flush());
  must(database.remove("notes", {"b"}));
  must(database.put("notes", {{"c", {}, {{"body", "owl"}}, {}}}));
}

// Every kind of value, also in lists and objects.
Object all_values(int i) {
  const Value nested{Object{{"empty list", Value{List{}}}, {"empty object", Value{Object{}}}, {"list", Value{List{Value{1.5}, Value{nullptr}, Value{List{Value{true}}}}}}}};
  return {{"tenant", Value{"team " + std::to_string(i % 7)}},
          {"year", i % 11 == 0 ? Value{nullptr} : Value{int64_t{1990 + i % 40}}},
          // The last one has no equal float, so the field index keeps it as an integer.
          {"score", i % 3 == 0 ? Value{i * 0.25 - 3} : i % 3 == 1 ? Value{int64_t{i}} : Value{(int64_t{1} << 53) + 1}},
          {"draft", Value{i % 2 == 0}},
          {"zero", Value{-0.0}},
          {"smallest", Value{INT64_MIN}},
          {"\xC3\xA9 \"\\\n", nested}};
}

std::vector<float> vector_of(int i, int dim) {
  std::vector<float> out;
  for (int k = 0; k < dim; ++k) out.push_back(static_cast<float>(std::sin(i * 1.7 + k * k)));
  return out;
}

// Some rows lack a vector, a text or both. Some share a vector, so they share a node in the graph.
Row row_of(int i) {
  Row row;
  row.id = "row \xE2\x82\xAC " + std::to_string(i);
  if (i % 5 != 0) row.vectors["v1"] = vector_of(i % 90, 8);
  if (i % 4 != 0) row.vectors["v2"] = vector_of(i, 3);
  if (i % 6 != 0) row.texts["title"] = i % 7 == 0 ? "" : "Title number " + std::to_string(i % 13);
  if (i % 3 != 0) row.texts["body"] = "the caf\xC3\xA9, the " + std::string(static_cast<size_t>(i % 5) + 1, 'x') + " and the end";
  if (i % 8 != 0) row.metadata = all_values(i);
  return row;
}
std::vector<Row> rows_from(int first, int end) {
  std::vector<Row> rows;
  for (int i = first; i < end; ++i) rows.push_back(row_of(i));
  return rows;
}

CollectionSpec large_spec(const std::string& name) {
  CollectionSpec spec;
  spec.name = name;
  spec.vectors = {{"v1", 8, Metric::kCosine, "model \xC3\xA9"}, {"v2", 3, Metric::kL2, ""}};
  spec.default_vector = "v1";
  spec.texts = {"title", "body"};
  spec.fields = {{"tenant", filter::FieldType::kString}, {"year", filter::FieldType::kInt},
                 {"score", filter::FieldType::kFloat}, {"draft", filter::FieldType::kBool}};
  return spec;
}

std::vector<std::string> ids_from(int first, int end, int step) {
  std::vector<std::string> ids;
  for (int i = first; i < end; i += step) ids.push_back(row_of(i).id);
  return ids;
}

// A change has one member for each action, and exactly one of them is set.
template <class T>
SchemaChange change(std::optional<T> SchemaChange::* action, T value) {
  SchemaChange change;
  change.*action = std::move(value);
  return change;
}

void make_large(Database& database) {
  must(database.create_collection(large_spec("many-marks")));
  must(database.create_collection(large_spec("few_marks")));
  must(database.create_collection(large_spec("gone")));
  must(database.create_collection({"plain", {}, "", {}, {}}));
  must(database.put("many-marks", rows_from(0, 200)));
  must(database.put("few_marks", rows_from(0, 101)));
  must(database.put("gone", rows_from(0, 10)));
  must(database.put("plain", {{"only an id", {}, {}, {}}}));
  must(database.flush());
  while (true) {  // builds the graphs
    const std::vector<Step> steps = database.possible_steps();
    if (steps.empty()) break;
    must(database.run_step(steps.front()));
  }
  must(database.remove("many-marks", ids_from(1, 200, 2)));
  must(database.remove("few_marks", {row_of(3).id, row_of(77).id}));
  must(database.flush());  // the manifest has the marks now

  // The rest stays in the log. It has two files, because the memtable is sealed in the middle.
  must(database.put("many-marks", rows_from(150, 220)));  // new rows, replaced rows and deleted rows
  must(database.remove("few_marks", ids_from(0, 20, 4)));
  must(database.change_schema("many-marks", change(&SchemaChange::add_vector, VectorFieldSpec{"v3", 2, Metric::kDot, "new"})));
  must(database.change_schema("many-marks", change(&SchemaChange::drop_vector, std::string("v2"))));
  must(database.purge());                       // asks for a flush
  must(database.run_step(Step::kFlushBuild));   // nobody publishes it, so its segment is an orphan
  Row row = row_of(5);
  row.vectors = {{"v3", {1e18F, 0.0F}}};
  must(database.put("many-marks", {row}));
  must(database.change_schema("few_marks", change(&SchemaChange::add_field, IndexedFieldSpec{"late", filter::FieldType::kString})));
  must(database.change_schema("few_marks", change(&SchemaChange::add_text, std::string("late"))));
  must(database.put("few_marks", {{"late", {}, {{"late", "word"}}, {{"late", Value{"value"}}}}}));
  must(database.drop_collection("gone"));
  must(database.create_collection(large_spec("gone")));  // the same name, but another number
  must(database.put("gone", rows_from(20, 25)));
}

}  // namespace

int main(int argc, char** argv) {
  const std::string size = argc == 3 ? argv[2] : "";
  if (size != "small" && size != "large" && size != "killed") {
    static_cast<void>(std::fprintf(stderr, "usage: make_sample <new folder> small|large|killed\n"));
    return 2;
  }
  FixedClock clock;
  CountingRandom random;
  Env env{real_env().fs, clock, random};
  Options options;
  options.manual = true;
  options.workers = 0;
  options.graph_min_rows = 60;
  const std::shared_ptr<Database> database = must(Database::open(env, argv[1], options));
  size == "small" ? make_small(*database) : make_large(*database);
  if (size == "killed") std::_Exit(0);  // no destructor runs, as after a kill
  must(database->close());
  return 0;
}

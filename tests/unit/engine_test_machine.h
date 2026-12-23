// A simulated machine with one database folder, for the tests of the write side.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "engine/database.h"
#include "engine_test_rows.h"
#include "fs/sim_fs.h"

namespace vw::test {

inline constexpr Include kAll{true, true, true};

// Small limits for the disk, so that a test can fill it. No threads.
inline Options manual_options() {
  Options options;
  options.manual = true;
  options.min_free_disk = 0;
  options.min_free_for_deletes = 0;
  return options;
}

inline CollectionSpec docs_spec(const std::string& name = "docs") {
  CollectionSpec spec;
  spec.name = name;
  spec.vectors = {{"v", 2, Metric::kDot, ""}};
  spec.texts = {"body"};
  spec.fields = {{"n", filter::FieldType::kInt}};
  return spec;
}

// A row that shows which write it came from: `n` is in every part of it.
inline Row numbered_row(const std::string& id, int n) {
  return {id, {{"v", {static_cast<float>(n), 1}}}, {{"body", "word" + std::to_string(n) + " all"}}, {{"n", value(n)}}};
}

// Rows with only an id and a vector of this dimension, for tests that fill the memory budget.
inline std::string large_id(int n) { return "row-" + std::to_string(n) + "-end"; }
inline std::vector<Row> large_rows(int first, int count, uint32_t dim) {
  std::vector<Row> rows;
  for (int n = first; n < first + count; ++n) {
    rows.push_back({large_id(n), {{"v", std::vector<float>(dim, static_cast<float>(n + 1))}}, {}, {}});
  }
  return rows;
}

inline filter::Filter equals(const std::string& field, filter::Value wanted) {
  filter::Filter filter;
  filter.op = filter::Op::kEq;
  filter.field = field;
  filter.values = {std::move(wanted)};
  return filter;
}

inline std::string describe(const Row& row) {
  std::ostringstream out;
  out << row.id << ":";
  for (const auto& [name, values] : row.vectors) {
    out << " " << name << "=";
    for (const float number : values) out << number << ",";
  }
  for (const auto& [name, text] : row.texts) out << " " << name << "='" << text << "'";
  ByteWriter stored;
  filter::write_object(stored, row.metadata);
  out << " metadata=" << crc32c(stored.span());
  return out.str();
}

inline std::string describe(const CollectionSpec& spec) {
  std::ostringstream out;
  out << "[" << spec.name << " default " << spec.default_vector;
  for (const auto& field : spec.vectors) out << " v:" << field.name << "/" << field.dim << "/" << static_cast<int>(field.metric) << field.model;
  for (const auto& name : spec.texts) out << " t:" << name;
  for (const auto& field : spec.fields) out << " f:" << field.name << "/" << static_cast<int>(field.type);
  return out.str() + "]";
}

// Everything that a user can see, as text. It also checks that the ways to look agree.
inline std::string contents(const Database& db) {
  std::string out;
  const Stats stats = db.stats();
  for (const auto& [name, collection] : stats.collections) {
    out += describe(collection.spec) + "\n";
    ListRequest request;
    request.include = kAll;
    request.limit = 1000;
    uint64_t rows = 0;
    uint64_t with_vector = 0;
    while (true) {
      const ListResult page = must(db.list(name, request));
      CHECK(page.seq == stats.seq);
      CHECK(page.total == collection.rows);
      std::vector<std::string> ids;
      for (const Row& row : page.rows) {
        out += "  " + describe(row) + "\n";
        ids.push_back(row.id);
        with_vector += row.vectors.contains("v") ? 1 : 0;
      }
      rows += page.rows.size();
      const GetResult got = must(db.get(name, ids, kAll));
      CHECK(got.missing.empty());
      REQUIRE(got.rows.size() == page.rows.size());
      for (size_t i = 0; i < ids.size(); ++i) CHECK(describe(got.rows[i]) == describe(page.rows[i]));
      if (!page.next.has_value()) break;
      request.after = *page.next;
    }
    CHECK(rows == collection.rows);
    if (collection.rows_with_vector.contains("v")) CHECK(collection.rows_with_vector.at("v") == with_vector);
  }
  return out;
}

struct Machine {
  explicit Machine(uint64_t seed = 1, const Options& the_options = manual_options())
      : fs(seed), random(seed), options(the_options) {}
  ~Machine() { db.reset(); }
  Machine(const Machine&) = delete;
  Machine& operator=(const Machine&) = delete;

  // An old object is always gone before a new one is opened.
  Status open() {
    db.reset();
    auto opened = Database::open(env, "db", options);
    if (opened.ok()) db = opened.value();
    return opened.status();
  }
  void power_cut() {
    fs.power_cut();
    db.reset();
  }
  void process_kill() {
    fs.process_kill();
    db.reset();
  }
  std::vector<std::string> files() { return must(fs.list("db")); }
  std::vector<std::string> files_like(const std::string& ending) {
    std::vector<std::string> out;
    for (const std::string& name : files()) {
      if (name.ends_with(ending)) out.push_back(name);
    }
    return out;
  }
  // The names and the bytes of all files.
  std::map<std::string, Bytes> disk() {
    std::map<std::string, Bytes> out;
    for (const std::string& name : files()) out[name] = fs.content("db/" + name).value_or(Bytes());
    return out;
  }

  SimFs fs;
  SimClock clock;
  SimRandom random;
  Env env{fs, clock, random};
  Options options;
  std::shared_ptr<Database> db;
};

// An open database with the collection "docs".
struct DocsMachine : Machine {
  explicit DocsMachine(uint64_t seed = 1, const Options& the_options = manual_options()) : Machine(seed, the_options) {
    REQUIRE_OK(open());
    REQUIRE_OK(db->create_collection(docs_spec()).status());
  }
  WriteResult put(const std::string& id, int n, Durability level = Durability::kDisk) {
    return must(db->put("docs", {numbered_row(id, n)}, level));
  }
  WriteResult remove(const std::string& id, Durability level = Durability::kDisk) { return must(db->remove("docs", {id}, level)); }
  // The number in the row, or -1 if the row does not exist.
  int number_of(const std::string& id, const std::string& collection = "docs") {
    const GetResult got = must(db->get(collection, {id}, kAll));
    if (got.rows.empty()) return -1;
    return static_cast<int>(std::get<int64_t>(got.rows[0].metadata.at("n").data));
  }
};

}  // namespace vw::test

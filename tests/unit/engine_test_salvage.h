// A database with a history, for the tests of salvage. The history knows every version of each row, so
// a test can prove that a value was not invented.
#pragma once

#include <algorithm>
#include <set>

#include "engine/salvage_report.h"
#include "engine_test_machine.h"
#include "store/manifest.h"
#include "wal/wal.h"

namespace vw::test {

struct SalvageMachine : DocsMachine {
  explicit SalvageMachine(uint64_t seed = 1) : DocsMachine(seed) {}

  // One request with these rows. The same id can come again later.
  void write(const std::vector<std::pair<std::string, int>>& rows) {
    std::vector<Row> request;
    for (const auto& [id, n] : rows) {
      request.push_back(numbered_row(id, n));
      versions[id].push_back(request.back());
      live.insert(id);
    }
    must(db->put("docs", request));
  }
  void erase(const std::vector<std::string>& ids) {
    must(db->remove("docs", ids));
    for (const std::string& id : ids) live.erase(id);
  }
  // Two segments with deleted rows, and a live log with six more requests.
  void fill(int rows = 60) {
    std::vector<std::pair<std::string, int>> first;
    for (int i = 0; i < rows; ++i) first.emplace_back(row_name(i), i);
    write(first);
    must(db->flush());
    write({{row_name(1), 1001}, {row_name(2), 1002}, {"second", 1003}});
    erase({row_name(3), row_name(4)});
    must(db->flush());
    write({{row_name(5), 2005}, {"logged 1", 2101}});
    erase({row_name(6), "second"});
    write({{"logged 2", 2102}});
    write({{row_name(1), 3001}, {"logged 3", 2103}});
    write({{"logged 4", 2104}});
    write({{row_name(5), 3005}});
  }
  // A segment with rows of a collection that is dropped, and the drop is only in the log.
  void add_dropped_collection() {
    must(db->create_collection(docs_spec("gone")));
    must(db->put("gone", {numbered_row("x", 1), numbered_row("y", 2)}));
    must(db->flush());
    must(db->drop_collection("gone"));
  }
  static std::string row_name(int i) { return "row " + std::to_string(i); }

  void close() {
    if (db == nullptr) return;
    REQUIRE_OK(db->close());
    db.reset();
  }

  // Salvages into a new folder and opens it. Checks what must always be true: the source is the same,
  // the number of rows is right, and every row is a version that once existed, perhaps without some
  // of its parts.
  SalvageReport salvage_all(const std::string& target = "new") {
    close();
    const auto before = disk();
    const SalvageReport report = must(salvage(env, "db", target));
    CHECK(disk() == before);
    saved = must(Database::open(env, target, manual_options()));
    REQUIRE_OK(saved->check());
    uint64_t rows = 0;
    for (const auto& [collection, stats] : saved->stats().collections) rows += stats.rows;
    CHECK(rows == report.rows);
    parts_missing = 0;
    check_rows();
    return report;
  }

  // The rows of the new database: the id and the number in it. -1 if the metadata is lost.
  std::map<std::string, int> numbers() const {
    std::map<std::string, int> out;
    for (const Row& row : rows()) out[row.id] = row.metadata.contains("n") ? static_cast<int>(std::get<int64_t>(row.metadata.at("n").data)) : -1;
    return out;
  }
  // What a user would see without any damage.
  std::map<std::string, int> expected() const {
    std::map<std::string, int> out;
    for (const std::string& id : live) out[id] = static_cast<int>(std::get<int64_t>(versions.at(id).back().metadata.at("n").data));
    return out;
  }
  std::vector<Row> rows() const {
    std::vector<Row> out;
    if (!saved->stats().collections.contains("docs")) return out;
    ListRequest request;
    request.include = kAll;
    request.limit = 1000;
    while (true) {
      const ListResult page = must(saved->list("docs", request));
      out.insert(out.end(), page.rows.begin(), page.rows.end());
      if (!page.next.has_value()) return out;
      request.after = *page.next;
    }
  }

  std::map<std::string, std::vector<Row>> versions;  // by id, the newest at the end
  std::set<std::string> live;
  std::shared_ptr<Database> saved;
  uint64_t parts_missing = 0;

 private:
  static std::string stored(const filter::Object& metadata) { return describe(Row{"", {}, {}, metadata}); }
  // All parts that a row still has must come from one version.
  void check_rows() {
    for (const Row& row : rows()) {
      const auto known = versions.find(row.id);
      bool good = false;
      if (known != versions.end()) {
        for (const Row& version : known->second) {
          good = good || ((row.metadata.empty() || stored(row.metadata) == stored(version.metadata)) && (row.texts.empty() || row.texts == version.texts) &&
                          (row.vectors.empty() || row.vectors == version.vectors));
        }
      }
      parts_missing += (row.metadata.empty() ? 1 : 0) + (row.texts.empty() ? 1 : 0) + (row.vectors.empty() ? 1 : 0);
      if (good) continue;
      CAPTURE(describe(row));
      REQUIRE(good);
    }
  }
};

// Would a normal open accept these files? It works on a copy, because an open writes.
inline Status open_copy(const std::map<std::string, Bytes>& files) {
  Machine copy;
  REQUIRE_OK(copy.fs.create_folder("db"));
  for (const auto& [name, bytes] : files) REQUIRE_OK(must(copy.fs.create("db/" + name))->write_at(0, bytes));
  return copy.open();
}

inline bool has_line_in(const std::vector<std::string>& lines, const std::string& start, const std::string& text = "") {
  return std::ranges::any_of(lines, [&](const std::string& line) { return line.starts_with(start) && line.find(text) != std::string::npos; });
}
inline bool has_line(const SalvageReport& report, const std::string& start, const std::string& text = "") {
  return has_line_in(report.problems, start, text);
}
inline std::string all_lines(const SalvageReport& report) {
  std::string out;
  for (const std::string& line : report.problems) out += line + "\n";
  for (const std::string& line : report.notes) out += "note: " + line + "\n";
  return out;
}

inline const std::string kOlderRows = "Because of these problems, a row can be older";

}  // namespace vw::test

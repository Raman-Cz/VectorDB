// The folder of a database is chosen once, at open. What the program does with its working folder
// after that changes nothing.
#include <filesystem>
#include <string>
#include <vector>

#include "doctest/doctest.h"
#include "engine/database.h"
#include "fs/fs.h"
#include "test_util.h"

using namespace vw;
using vw::test::must;

namespace {

class WorkingFolder {
 public:
  WorkingFolder() : before_(std::filesystem::current_path()) {}
  ~WorkingFolder() {
    std::error_code ignored;
    std::filesystem::current_path(before_, ignored);
  }
  WorkingFolder(const WorkingFolder&) = delete;
  WorkingFolder& operator=(const WorkingFolder&) = delete;
  void go_to(const std::string& folder) { std::filesystem::current_path(folder); }

 private:
  std::filesystem::path before_;
};

void put_row(Database& db, const std::string& id) {
  Row row;
  row.id = id;
  static_cast<void>(must(db.put("docs", {row}, Durability::kDisk)));
}

std::vector<std::string> ids_in(const std::string& folder) {
  const auto db = must(Database::open(real_env(), folder, {}));
  std::vector<std::string> ids;
  for (const Row& row : must(db->list("docs", {})).rows) ids.push_back(row.id);
  REQUIRE_OK(db->close());
  return ids;
}

CollectionSpec docs() {
  CollectionSpec spec;
  spec.name = "docs";
  return spec;
}

}  // namespace

TEST_CASE("a flush after a change of the working folder never writes into another database") {
  const test::TempFolder folder;
  const std::string here = folder.path() + "/here";
  const std::string there = folder.path() + "/there";
  std::filesystem::create_directory(here);
  std::filesystem::create_directory(there);
  {
    const auto other = must(Database::open(real_env(), there + "/db", {}));
    static_cast<void>(must(other->create_collection(docs())));
    put_row(*other, "of the other");
    REQUIRE_OK(other->close());
  }
  WorkingFolder working;
  working.go_to(here);
  const auto db = must(Database::open(real_env(), "db", {}));
  static_cast<void>(must(db->create_collection(docs())));
  put_row(*db, "before");
  working.go_to(there);
  put_row(*db, "after");
  static_cast<void>(must(db->flush()));
  put_row(*db, "after the flush");

  SUBCASE("the same name is another database now") {
    const auto other = must(Database::open(real_env(), "db", {}));
    CHECK(other.get() != db.get());
    REQUIRE_OK(other->close());
  }
  SUBCASE("another spelling of the folder is the same database") {
    CHECK(must(Database::open(real_env(), here + "/./db/", {})).get() == db.get());
    std::filesystem::create_directory_symlink(here, folder.path() + "/link");
    CHECK(must(Database::open(real_env(), "../link/db", {})).get() == db.get());
  }
  REQUIRE_OK(db->close());
  CHECK(ids_in(here + "/db") == std::vector<std::string>{"after", "after the flush", "before"});
  CHECK(ids_in(there + "/db") == std::vector<std::string>{"of the other"});
}

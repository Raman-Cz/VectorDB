// Folders in the C interface: names that stay right after chdir(), and the check of a closed folder.
#include <unistd.h>

#include <filesystem>
#include <fstream>

#include "unit/capi_test_handle.h"

using namespace vw::test;

namespace {

// Goes back at the end, because all tests share one process.
class WorkingFolder {
 public:
  explicit WorkingFolder(const std::string& folder) : before_(std::filesystem::current_path()) { go(folder); }
  ~WorkingFolder() { std::filesystem::current_path(before_); }
  WorkingFolder(const WorkingFolder&) = delete;
  WorkingFolder& operator=(const WorkingFolder&) = delete;
  void go(const std::string& folder) const { std::filesystem::current_path(folder); }

 private:
  const std::filesystem::path before_;
};

Outcome check(const char* folder) {
  char* answer = nullptr;
  size_t length = 0;
  const int result = vecwell_check_folder(folder, &answer, &length);
  return take(result, answer, length);
}

const json kText = {{"name", "docs"}, {"text", {"body"}}};

}  // namespace

TEST_CASE("relative folders stay the same folders after chdir()") {
  const TempFolder temp;
  for (const char* name : {"/here", "/here/backups", "/there", "/there/backups", "/there/db"}) std::filesystem::create_directory(temp.path() + name);
  const WorkingFolder working(temp.path() + "/here");
  const Handle db("db", R"({"backup_dir": "backups"})");
  REQUIRE(db.opened.result == VECWELL_OK);
  REQUIRE(db.call("collections/create", kText).result == VECWELL_OK);
  working.go(temp.path() + "/there");
  REQUIRE(db.call("rows/put", {{"collection", "docs"}, {"rows", {{{"id", "a"}, {"text", "hello"}}}}}).result == VECWELL_OK);
  CHECK(db.call("admin/flush", json::object()).result == VECWELL_OK);
  CHECK(db.call("health", json::object()).answer.at("state") == "ready");
  const Outcome copy = db.call("admin/backup", {{"name", "one"}});
  CHECK(copy.result == VECWELL_OK);
  CHECK(copy.answer.at("folder") == std::filesystem::canonical(temp.path() + "/here/backups").string() + "/one");
  CHECK(std::filesystem::exists(temp.path() + "/here/backups/one/MANIFEST"));
  CHECK(std::filesystem::is_empty(temp.path() + "/there/backups"));
  CHECK(std::filesystem::is_empty(temp.path() + "/there/db"));
}

TEST_CASE("a folder for backups that does not exist is an error of the open") {
  const TempFolder temp;
  const Handle db(temp.path() + "/db", json{{"backup_dir", temp.path() + "/nothing"}}.dump());
  CHECK(db.opened.result == VECWELL_ERROR);
  CHECK(db.opened.answer.at("error").at("message").get<std::string>().find("the folder for backups") != std::string::npos);
  CHECK_FALSE(std::filesystem::exists(temp.path() + "/db"));
}

TEST_CASE("the check of a folder that nobody has open") {
  const TempFolder temp;
  const std::string folder = temp.path() + "/db";
  CHECK(check(nullptr).code() == "invalid_argument");
  CHECK(check("").code() == "invalid_argument");
  CHECK(check(folder.c_str()).code() == "not_found");
  CHECK(check(temp.path().c_str()).code() == "not_found");  // a folder without a database
  {
    const Handle db(folder);
    REQUIRE(db.call("collections/create", kText).result == VECWELL_OK);
    CHECK(check(folder.c_str()).code() == "locked");
  }
  const Outcome good = check(folder.c_str());
  CHECK(good.result == VECWELL_OK);
  CHECK(good.answer.at("ok") == true);
  CHECK(good.answer.at("open_error") == nullptr);
  CHECK(good.answer.at("problems") == json::array());
  CHECK(good.answer.at("notes").is_array());
  std::filesystem::remove(folder + "/MANIFEST");
  const Outcome bad = check(folder.c_str());
  CHECK(bad.result == VECWELL_OK);  // the check has worked, and it has found a fault
  CHECK(bad.answer.at("ok") == false);
  CHECK(bad.answer.at("open_error").is_string());
  CHECK(bad.answer.at("problems").size() == 1);
}

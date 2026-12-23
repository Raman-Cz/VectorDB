// The folder of a running database disappears. A process keeps its open files, so without a look at the
// folder nobody would notice it.
#include <filesystem>

#include "json/json.hpp"
#include "service/service.h"
#include "test_util.h"

using namespace vw;
using namespace vw::test;
using nlohmann::json;

namespace {

struct RealWorld {
  RealWorld() {
    std::filesystem::create_directory(temp.path() + "/backups");
    service.emplace(real_env(), must(Database::open(real_env(), folder, {})), temp.path() + "/backups");
    REQUIRE(service->call("collections/create", R"({"name": "c", "vectors": {"v": {"dim": 2, "metric": "dot"}}})").ok());
    REQUIRE(put().ok());
  }
  service::Answer put() { return service->call("rows/put", R"({"collection": "c", "rows": [{"id": "a", "vector": [1, 2]}]})"); }
  std::string state(const char* call) { return json::parse(service->call(call, "").json).at("state"); }

  const TempFolder temp;
  const std::string folder = temp.path() + "/db";
  std::optional<service::Service> service;
};

}  // namespace

TEST_CASE("health and stats say that the folder is gone") {
  RealWorld world;
  CHECK(world.state("health") == "ready");
  CHECK(world.state("stats") == "ready");
  SUBCASE("deleted") { std::filesystem::remove_all(world.folder); }
  SUBCASE("moved") { std::filesystem::rename(world.folder, world.temp.path() + "/moved"); }
  SUBCASE("replaced by another folder") {
    std::filesystem::rename(world.folder, world.temp.path() + "/moved");
    std::filesystem::create_directory(world.folder);
  }
  SUBCASE("replaced by a copy of it") {
    std::filesystem::rename(world.folder, world.temp.path() + "/moved");
    std::filesystem::copy(world.temp.path() + "/moved", world.folder);
  }
  CHECK(world.state("health") == "folder_gone");
  const json stats = json::parse(world.service->call("stats", "").json);
  CHECK(stats.at("state") == "folder_gone");
  CHECK(stats.at("reason").get<std::string>().find(std::filesystem::canonical(world.temp.path()).string() + "/db") != std::string::npos);
  // Health needs no key, so it does not tell where the folder was.
  CHECK(json::parse(world.service->call("health", "").json).size() == 1);
  // No later open would find a row that we confirm now.
  const service::Answer refused = world.put();
  CHECK(refused.http_status == 503);
  CHECK(json::parse(refused.json).at("error").at("code") == "read_only");
  CHECK(world.state("health") == "folder_gone");
  CHECK(world.service->call("rows/get", R"({"collection": "c", "ids": ["a"]})").ok());
}

TEST_CASE("a missing file or folder of the disk is never 404") {
  RealWorld world;
  bool backup_folder_only = false;
  SUBCASE("the database") { std::filesystem::remove_all(world.folder); }
  SUBCASE("the folder for backups") {
    std::filesystem::remove_all(world.temp.path() + "/backups");
    backup_folder_only = true;
  }
  int errors = 0;
  for (const char* call : {"admin/flush", "admin/merge", "admin/purge", "admin/check", "admin/backup"}) {
    const service::Answer answer = world.service->call(call, call == std::string("admin/backup") ? R"({"name": "b"})" : "");
    CAPTURE(call);
    CHECK_MESSAGE(answer.http_status != 404, answer.json);
    if (!answer.ok()) ++errors;
  }
  CHECK(errors >= 1);
  if (backup_folder_only) CHECK(world.state("health") == "ready");
  // A wrong name is still 404.
  CHECK(world.service->call("rows/list", R"({"collection": "nope"})").http_status == 404);
}

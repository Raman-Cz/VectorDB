// What the stats tell about a purge: its target, its end, and the error that holds it up.
#include <algorithm>

#include "unit/engine_test_threaded.h"
#include "unit/service_test_world.h"

using namespace vw;
using namespace vw::test;

namespace {

// Two collections with one segment each. In "docs", one row waits for the purge.
struct PurgeWorld : World {
  PurgeWorld() {
    for (const char* name : {"docs", "other"}) {
      ask("collections/create", {{"name", name}, {"vectors", {{"v", {{"dim", 2}, {"metric", "dot"}}}}}});
      json rows = json::array();
      for (const char* id : {"a", "b", "c"}) rows.push_back({{"id", id}, {"vector", {1, 2}}});
      ask("rows/put", {{"collection", name}, {"rows", rows}});
    }
    ask("admin/flush");
    ask("rows/delete", {{"collection", "docs"}, {"ids", {"a"}}});
  }
  json purge_state() { return ask("stats").at("purge"); }
  void finish(uint64_t target) {
    for (int i = 0; i < 20 && ask("stats").at("purged_seq") < target; ++i) {
      for (const Step step : db->possible_steps()) static_cast<void>(db->run_step(step));
    }
    REQUIRE(ask("stats").at("purged_seq") >= target);
  }
};

// Changes one bit before a text in a segment.
bool damage(SimFs& fs, const std::string& text) {
  for (const std::string& name : must(fs.list("db"))) {
    const Bytes content = fs.content("db/" + name).value_or(Bytes());
    const auto found = std::ranges::search(content, as_bytes(text));
    if (name.ends_with(".seg") && !found.empty()) return fs.flip_bit("db/" + name, static_cast<uint64_t>(found.begin() - content.begin() - 1) * 8);
  }
  return false;
}

}  // namespace

TEST_CASE("the stats show the purge that runs, and its end") {
  PurgeWorld world;
  CHECK(world.purge_state() == nullptr);
  const uint64_t target = world.ask("admin/purge").at("target_seq");
  CHECK(world.purge_state() == json{{"target_seq", target}, {"done", false}, {"error", nullptr}, {"tries_again", false}});
  world.finish(target);
  CHECK(world.purge_state() == json{{"target_seq", target}, {"done", true}, {"error", nullptr}, {"tries_again", false}});
}

TEST_CASE("the stats show the error of a part of the purge, and of its last look") {
  PurgeWorld world;
  const uint64_t target = world.ask("admin/purge").at("target_seq");
  world.ask("admin/flush");
  const auto state = [&](const std::string& error) {
    const json purge = world.purge_state();
    CHECK(purge.at("target_seq") == target);
    CHECK(purge.at("done") == false);
    CHECK_MESSAGE(purge.at("error").get<std::string>().find(error) != std::string::npos, purge.dump());
    return purge;
  };
  world.fs.set_capacity(1);
  REQUIRE_FALSE(world.db->run_step(Step::kMergeBuild).ok());
  CHECK(state("resource_exhausted").at("tries_again") == true);
  world.fs.set_capacity(UINT64_MAX);
  // The part of the purge works now. Then the last look into the folder fails.
  REQUIRE_OK(world.db->run_step(Step::kMergeBuild));
  REQUIRE_OK(world.db->run_step(Step::kMergePublish));
  REQUIRE_OK(world.db->run_step(Step::kMergePublish));
  CHECK(world.purge_state().at("error") == nullptr);
  must(world.fs.create("db/00009999.seg"));
  REQUIRE_FALSE(world.db->run_step(Step::kMergePublish).ok());
  CHECK(state("00009999.seg").at("tries_again") == true);
  REQUIRE_OK(world.fs.remove("db/00009999.seg"));
  world.finish(target);
  CHECK(world.purge_state().at("error") == nullptr);
}

TEST_CASE("the success of other work does not hide that a purge is held up") {
  Threaded machine(threaded(uint64_t{1} << 30));
  service::Service service(machine.env, machine.db);
  const auto ask = [&](const char* call, const json& body = json::object()) {
    const service::Answer answer = service.call(call, body.dump());
    REQUIRE_MESSAGE(answer.ok(), answer.json);
    return json::parse(answer.json);
  };
  for (const char* name : {"held", "other"}) {
    ask("collections/create", {{"name", name}, {"text", {"body"}}});
    json rows = json::array();
    for (const char* id : {"a", "b", "c"}) rows.push_back({{"id", id}, {"text", std::string("needle of ") + name}});
    ask("rows/put", {{"collection", name}, {"rows", rows}});
  }
  ask("admin/flush");
  REQUIRE(damage(machine.fs, "of held"));
  ask("rows/delete", {{"collection", "held"}, {"ids", {"a"}}});
  ask("admin/purge");
  REQUIRE(becomes_true([&] { return ask("stats").at("purge").at("error").is_string(); }));
  ask("rows/delete", {{"collection", "other"}, {"ids", {"a", "b", "c"}}});
  REQUIRE(becomes_true([&] { return ask("stats").at("collections").at("other").at("deleted_rows") == 0; }));
  const json purge = ask("stats").at("purge");
  CHECK(purge.at("done") == false);
  CHECK(purge.at("error").is_string());
  CHECK(purge.at("tries_again") == true);
  // Nobody asks again, and it ends as soon as the file is good.
  REQUIRE(damage(machine.fs, "of held"));  // changes the same bit back
  CHECK(becomes_true([&] { return ask("stats").at("purge").at("done") == true; }));
}

TEST_CASE("a purge that waits for a failed flush says so") {
  PurgeWorld world;
  const uint64_t target = world.ask("admin/purge").at("target_seq");
  world.fs.set_capacity(1);
  world.error("admin/flush", json::object());
  CHECK(world.purge_state().at("error").get<std::string>().find("resource_exhausted") != std::string::npos);
  CHECK(world.purge_state().at("tries_again") == true);
  world.fs.set_capacity(UINT64_MAX);
  world.ask("admin/flush");
  CHECK(world.purge_state().at("error") == nullptr);
  world.finish(target);
}

TEST_CASE("a new purge does not show the error of the old one") {
  PurgeWorld world;
  world.ask("admin/purge");
  SUBCASE("a part of the purge failed") {
    world.ask("admin/flush");
    world.fs.set_capacity(1);
    REQUIRE_FALSE(world.db->run_step(Step::kMergeBuild).ok());
  }
  SUBCASE("its flush failed") {
    world.fs.set_capacity(1);
    world.error("admin/flush", json::object());
  }
  REQUIRE(world.purge_state().at("error").is_string());
  world.fs.set_capacity(UINT64_MAX);
  // Nothing has run since the repair. A client that waits must not take the old error for a new one.
  const uint64_t target = world.ask("admin/purge").at("target_seq");
  CHECK(world.purge_state() == json{{"target_seq", target}, {"done", false}, {"error", nullptr}, {"tries_again", false}});
  world.finish(target);
  CHECK(world.purge_state().at("done") == true);
}

TEST_CASE("a purge of a read-only database is not tried again") {
  PurgeWorld world;
  const uint64_t target = world.ask("admin/purge").at("target_seq");
  world.fs.fail_sync_at(world.fs.operations() + 2);  // the write of the group, and then its sync
  world.error("rows/delete", {{"collection", "docs"}, {"ids", {"b"}}});
  REQUIRE(world.ask("health").at("state") == "read_only");
  const json purge = world.purge_state();
  CHECK(purge.at("target_seq") == target);
  CHECK(purge.at("done") == false);
  CHECK(purge.at("tries_again") == false);
  CHECK(purge.at("error").is_string());
}

TEST_CASE("a purge that goes on after a crash is in the stats") {
  PurgeWorld world;
  const uint64_t target = world.ask("admin/purge").at("target_seq");
  world.ask("admin/flush");
  REQUIRE_OK(world.db->run_step(Step::kMergeBuild));
  REQUIRE_OK(world.db->run_step(Step::kMergePublish));
  REQUIRE_OK(world.db->run_step(Step::kMergePublish));  // it has started to delete
  world.kill_and_open();
  CHECK(world.purge_state().at("target_seq") == target);
  CHECK(world.purge_state().at("done") == false);
  world.finish(target);
  CHECK(world.purge_state().at("done") == true);
}

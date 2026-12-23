// The common limit for all answers that exist at the same time.
#include <future>
#include <thread>

#include "service/json_writer.h"
#include "service/memory_limit.h"
#include "unit/service_test_world.h"

using namespace vw;
using namespace vw::test;
using service::Answer;
using service::JsonWriter;
using service::MemoryLimit;
using service::MemoryShare;

namespace {

constexpr uint64_t kMiB = uint64_t{1} << 20;

// 60 rows with a text of 1 MiB. Together they give an answer of 60 MiB.
json ask_for_60_mib(World& world) {
  world.create_docs();
  json ids = json::array();
  const std::string text(kMiB, 'a');
  for (int i = 0; i < 60; ++i) {
    ids.push_back(std::to_string(i));
    world.ask("rows/put", {{"collection", "docs"}, {"rows", {{{"id", ids.back()}, {"text", text}}}}});
  }
  return {{"collection", "docs"}, {"ids", ids}, {"include", {"text"}}};
}

std::string code_of(const Answer& answer) { return json::parse(answer.json).at("error").at("code"); }

}  // namespace

TEST_CASE("the shares of one limit never hold more than the limit") {
  const auto limit = std::make_shared<MemoryLimit>(100);
  MemoryShare a(limit);
  {
    MemoryShare b(limit);
    CHECK(a.grow_to(60));
    CHECK(b.grow_to(40));
    CHECK_FALSE(b.grow_to(41));
    CHECK(b.bytes() == 40);  // a refused step changes nothing
    CHECK(a.grow_to(50));    // it has enough
    CHECK(limit->used() == 100);
    const MemoryShare moved(std::move(b));
    CHECK(limit->used() == 100);
  }
  CHECK(limit->used() == 60);
  CHECK_FALSE(a.grow_to(uint64_t(-1)));  // a sum that wraps around would pass
  a.clear();
  CHECK(limit->used() == 0);
  CHECK_FALSE(MemoryShare().grow_to(1));
}

TEST_CASE("many threads never pass a limit together, and all bytes come back") {
  const auto limit = std::make_shared<MemoryLimit>(1000);
  std::atomic<bool> passed = false;
  std::vector<std::thread> threads;
  for (uint64_t t = 1; t <= 8; ++t) {
    threads.emplace_back([&, t] {
      for (int round = 0; round < 2'000; ++round) {
        MemoryShare share(limit);
        for (uint64_t bytes = t; share.grow_to(bytes); bytes += 7 * t) {
          if (limit->used() > 1000) passed = true;
        }
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
  CHECK_FALSE(passed);
  CHECK(limit->used() == 0);
}

TEST_CASE("a writer that gets no memory gives back what it has and ignores the rest") {
  const auto limit = std::make_shared<MemoryLimit>(kMiB);
  MemoryShare share(limit);
  JsonWriter out(share);
  out.begin_list();
  const std::string text(100'000, 'a');
  for (int i = 0; i < 10; ++i) out.value(text);
  CHECK(out.stopped_by() == JsonWriter::Limit::kNone);
  CHECK(share.bytes() >= out.size());
  CHECK(share.bytes() < out.size() + 65'536);
  out.value(text);
  CHECK(out.stopped_by() == JsonWriter::Limit::kNoMemory);
  CHECK(limit->used() == 0);
  out.value("more");
  CHECK(out.size() == 0);
  CHECK(limit->used() == 0);
}

TEST_CASE("16 clients that ask for 60 MiB each: only 8 answers fit into 512 MiB, and the others are refused") {
  World world;
  const std::string request = ask_for_60_mib(world).dump();
  std::vector<std::future<Answer>> calls;
  for (int i = 0; i < 16; ++i) calls.push_back(std::async(std::launch::async, [&] { return world.service->call("rows/get", request); }));
  std::vector<Answer> served;  // they stay, as if their clients read slowly
  for (std::future<Answer>& call : calls) {
    Answer answer = call.get();
    if (answer.ok()) {
      CHECK(answer.json.size() > 60 * kMiB);
      served.push_back(std::move(answer));
      continue;
    }
    CHECK(answer.http_status == 429);
    CHECK(code_of(answer) == "resource_exhausted");
    CHECK(answer.json.size() < 1000);
  }
  CHECK(served.size() <= 8);
  // Two calls can refuse each other, because both still hold their part while they fail. One after the
  // other, the answers take every place that is left.
  while (true) {
    Answer next = world.service->call("rows/get", request);
    if (!next.ok()) break;
    REQUIRE(served.size() < 8);
    served.push_back(std::move(next));
  }
  CHECK(served.size() == 8);
  world.ask("health");
  world.ask("stats");
  CHECK(world.ask("rows/get", {{"collection", "docs"}, {"ids", {"nope"}}}).at("missing").size() == 1);  // a small one still fits
  served.pop_back();
  CHECK(world.service->call("rows/get", request).ok());
}

TEST_CASE("when the memory for answers is full, only answers with rows or collections are refused") {
  World world;
  world.create_docs();
  world.service.emplace(world.env, world.db, "", 0);
  for (const char* call : {"rows/get", "rows/list", "search", "collections/list", "collections/show"}) {
    CAPTURE(call);
    json body = {{"collection", "docs"}};
    if (call == std::string("rows/get")) body["ids"] = {"a"};
    if (call == std::string("search")) body["text"] = "a";
    if (call == std::string("collections/list")) body = json::object();
    CHECK(world.code(call, body) == "resource_exhausted");
  }
  world.ask("health");
  world.ask("stats");
  world.ask("admin/flush");
  CHECK(world.code("collections/show", {{"collection", "nope"}}) == "not_found");
  // A write has happened when its answer is made. An error would then be a lie, however long it is.
  CHECK(world.ask("rows/put", {{"collection", "docs"}, {"rows", {{{"id", "a"}}}}}).at("inserted") == 1);
  json rows = json::array();
  for (int i = 0; i < 5'000; ++i) rows.push_back({{"id", std::string(50, 'x') + std::to_string(i)}});
  rows.push_back({{"id", "a"}, {"metadata", {{"year", 1}}}});
  const json set = world.ask("rows/set", {{"collection", "docs"}, {"rows", rows}});
  CHECK(set.at("changed") == 1);
  CHECK(set.at("missing").size() == 5'000);
}

TEST_CASE("an answer may outlive its service") {
  std::optional<Answer> answer;
  {
    World world;
    world.create_docs();
    answer.emplace(world.service->call("collections/list", ""));
  }
  CHECK(answer->memory.bytes() > 0);
  CHECK(answer->ok());
  answer.reset();
}

// Two sealed memtables wait for their flush, and the third one is full. Puts wait then, and nothing else.
#include <atomic>
#include <future>

#include "engine_test_bench.h"
#include "engine_test_gate.h"
#include "engine_test_threaded.h"

using namespace vw;
using namespace vw::test;

namespace {

Options full_after_each_put() {
  Options options = manual_options();
  options.manual = false;  // the committer lets puts wait only if somebody else runs the flush
  options.flush_bytes = 1;
  return options;
}

// The rows "a", "b" and "c", one in each memtable.
void fill(Bench& b) {
  must(b.commit(b.put("a", 1)));
  b.seal();
  must(b.commit(b.put("b", 2)));
  b.seal();
  must(b.commit(b.put("c", 3)));
  REQUIRE(b.committer().puts_must_wait());
}

template <typename Answer>
bool is_there(std::future<Answer>& answer) {
  return answer.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

}  // namespace

TEST_CASE("deletes pass a put that waits for a flush, in their order") {
  Bench b(full_after_each_put());
  fill(b);
  auto put_d = b.wait(b.put("d", 4));
  auto removed = b.wait(b.remove({"a", "b"}));
  auto set_c = b.wait(b.set("c", "n", 5));
  auto again = b.wait(b.remove({"b", "c"}));
  auto put_a = b.wait(b.put("a", 6));
  CHECK(b.commit_once() == 3);
  REQUIRE(is_there(removed));
  REQUIRE(is_there(again));
  CHECK(must(removed.get()).deleted == 2);
  CHECK(must(again.get()).deleted == 1);  // "b" was gone, because the delete before it was first
  CHECK_FALSE(is_there(put_d));
  CHECK_FALSE(is_there(set_c));
  CHECK_FALSE(is_there(put_a));
  b.flush();
  b.commit_all();
  const uint64_t seq = must(put_d.get()).seq;
  CHECK(must(set_c.get()).missing == std::vector<std::string>{"c"});
  CHECK(must(put_a.get()).seq == seq + 1);
  CHECK(b.number_of("a") == 6);
  CHECK(b.number_of("c") == -1);
}

TEST_CASE("a drop passes a put that waits, and the put then finds no collection") {
  Bench b(full_after_each_put());
  fill(b);
  auto put = b.wait(b.put("d", 4));
  auto dropped = b.wait(DropCall{"docs"});
  CHECK(b.commit_once() == 1);
  REQUIRE(is_there(dropped));
  must(dropped.get());
  b.flush();
  b.commit_all();
  CHECK_CODE(put.get().status(), Code::kNotFound);
}

TEST_CASE("a delete does not wait for a flush, also not when waiting puts fill the queue") {
  Options options = threaded(6 << 20);
  GateMachine m(options);
  must(m.db->put("docs", {numbered_row("old", 1)}));
  std::promise<void> gate;
  const std::shared_future<void> opened = gate.get_future().share();
  m.fs.set([&](const std::string& what, const std::string& path) {
    if (what == "create" && path.ends_with(".seg")) opened.wait();
    return Status();
  });
  const std::string text((4 << 20) - 4096, ' ');
  const auto put = [&](const std::string& id) {
    return m.db->put("docs", {{id, {}, {{"body", text}}, {}}}, Durability::kOs).ok();
  };
  for (int i = 0; i < 6; ++i) CHECK(put("first " + std::to_string(i)));  // two of them fill a memtable
  CHECK(becomes_true([&] { return m.db->stats().waiting_memtables == 2; }));
  // Now two memtables wait, and the third one is full. No other put gets an answer before a flush.
  constexpr int kClients = 20;  // each put counts as almost 8 MiB, so 16 of them fill the queue of 128 MiB
  std::atomic<int> answered{0};
  std::vector<std::thread> clients;
  for (int i = 0; i < kClients; ++i) clients.emplace_back([&, i] { answered += put("r" + std::to_string(i)) ? 1 : 0; });
  std::this_thread::sleep_for(std::chrono::seconds(1));  // until they are in the queue or before it
  std::vector<std::string> ids = {"old"};  // with only a few ids, it would fit into the rest of the queue
  for (int i = 0; i < 9'999; ++i) ids.push_back("nobody " + std::to_string(i));
  auto removed = std::async(std::launch::async, [&] { return m.db->remove("docs", ids); });
  const bool in_time = removed.wait_for(std::chrono::seconds(20)) == std::future_status::ready;
  CHECK(in_time);
  CHECK(answered == 0);
  gate.set_value();
  CHECK(must(removed.get()).deleted == 1);
  for (std::thread& client : clients) client.join();
  CHECK(answered == kClients);
}

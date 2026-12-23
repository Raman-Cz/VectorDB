// The memory of requests that wait. All clients together stay below the budget plus one request
// (docs/DESIGN.md section 8, "Memory budget").
#include <algorithm>
#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "engine/request_memory.h"
#include "engine_test_gate.h"
#include "engine_test_heap.h"
#include "engine_test_threaded.h"

using namespace vw;
using namespace vw::test;

namespace {

constexpr uint64_t kMiB = uint64_t{1} << 20;

// Different short words: cut, they need about 14 times the bytes of the text.
std::string different_words(uint32_t first, uint64_t bytes) {
  static const char* const kLetters = "0123456789abcdefghijklmnopqrstuvwxyz";
  std::string text;
  text.reserve(bytes);
  for (uint32_t word = first; text.size() + 6 <= bytes; ++word) {
    for (uint32_t i = 0, rest = word; i < 5; ++i, rest /= 36) text += kLetters[rest % 36];
    text += ' ';
  }
  return text;
}

// The highest use of the heap, until it has not grown for half a second.
uint64_t highest_heap() {
  uint64_t highest = heap_in_use();
  for (int quiet = 0; quiet < 100; ++quiet) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const uint64_t now = heap_in_use();
    if (now > highest + highest / 100) quiet = 0;
    highest = std::max(highest, now);
  }
  return highest;
}

}  // namespace

TEST_CASE("the requests of many clients stay below the memory budget plus one request") {
  constexpr size_t kClients = 16;
  constexpr uint64_t kText = kMiB;
  // The estimate for one row is 48 MiB. So the small budget has room for no client, and one is alone.
  for (const auto& [is_set, budget] : {std::pair{false, 64 * kMiB}, std::pair{true, 64 * kMiB}, std::pair{false, 32 * kMiB}, std::pair{true, 32 * kMiB}}) {
    CAPTURE(is_set);
    CAPTURE(budget);
    Options options = threaded(64 * kMiB);
    options.memory_budget = budget;
    GateMachine m(options);
    for (size_t i = 0; i < kClients; ++i) must(m.db->put("docs", {numbered_row("r" + std::to_string(i), 1)}));
    std::vector<std::vector<Row>> rows(kClients);  // ready, so that the clients make no copies themselves
    std::vector<std::vector<RowChange>> changes(kClients);
    for (size_t i = 0; i < kClients; ++i) {
      std::string text = different_words(static_cast<uint32_t>(i) * 1'000'000, kText);
      if (is_set) {
        changes[i].emplace_back().id = "r" + std::to_string(i);
        changes[i][0].texts["body"] = std::move(text);
      } else {
        rows[i].emplace_back().id = "r" + std::to_string(i);
        rows[i][0].texts["body"] = std::move(text);
      }
    }

    // The committer stops in a write of the log. So all clients cut their words and then wait.
    std::atomic<bool> stopped{false};
    std::atomic<bool> go_on{false};
    m.fs.set([&](const std::string& what, const std::string& path) {
      if (what == "write" && path.ends_with(".wal") && !go_on) {
        stopped = true;
        while (!go_on) std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      return Status();
    });
    std::vector<std::thread> clients;
    clients.emplace_back([&] { static_cast<void>(m.db->put("docs", {numbered_row("first", 1)})); });
    CHECK(becomes_true([&] { return stopped.load(); }));
    const uint64_t before = heap_in_use();
    std::atomic<int> wrong_codes{0};
    for (size_t i = 0; i < kClients; ++i) {
      clients.emplace_back([&, i] {
        const Status status = is_set ? m.db->set("docs", std::move(changes[i])).status() : m.db->put("docs", std::move(rows[i])).status();
        if (!status.ok() && status.code() != Code::kResourceExhausted) ++wrong_codes;
      });
    }
    const uint64_t highest = highest_heap();
    go_on = true;
    for (std::thread& client : clients) client.join();
    MESSAGE((is_set ? "set" : "put") << ", budget " << budget / kMiB << " MiB: " << kClients << " clients take " << (highest - std::min(highest, before)) / kMiB << " MiB more");
    // One request needs up to 24 times its text for a moment.
    const uint64_t with_room = budget > kCutFactor * kText ? budget : 0;
    CHECK(highest <= before + with_room + 24 * kText);
    CHECK(wrong_codes == 0);
    must(m.db->flush());
    must(m.db->put("docs", {numbered_row("later", 1)}));
    CHECK(m.db->stats().memory_used < options.memory_budget / 2);
  }
}

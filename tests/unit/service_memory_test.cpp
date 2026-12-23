// How much memory hostile and honest texts of 64 MiB use. Each one runs in a process of its own,
// because the system only knows the highest use of a whole process.
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <functional>

#include "service/json.h"
#include "test_util.h"
#include "unit/engine_test_heap.h"

using namespace vw;
using namespace vw::service;

namespace {

std::string repeated(const std::string& head, const std::string& unit) {
  std::string text = head;
  text.reserve(kMaxBody);
  while (text.size() + unit.size() <= kMaxBody) text += unit;
  return text;
}

// The highest use of memory in MiB, with the text itself, and the code of the answer.
struct Use {
  uint64_t mib = 0;
  Code code = Code::kOk;
};
Use measure(const std::function<std::string()>& make_text) {
  const pid_t child = ::fork();
  REQUIRE(child >= 0);
  if (child == 0) {
    std::optional<uint64_t> row;
    const std::string text = make_text();
    ::_exit(static_cast<int>(parse_json(text, row).status().code()));
  }
  int status = 0;
  struct rusage usage {};
  REQUIRE(::wait4(child, &status, 0, &usage) == child);
  REQUIRE(WIFEXITED(status));
#if defined(__APPLE__)
  const auto bytes = static_cast<uint64_t>(usage.ru_maxrss);
#else
  const auto bytes = static_cast<uint64_t>(usage.ru_maxrss) * 1024;
#endif
  return {bytes >> 20, static_cast<Code>(WEXITSTATUS(status))};
}

std::string many_keys() {
  std::string text = R"({"rows":[{"metadata":{)";
  text.reserve(kMaxBody);
  for (uint64_t i = 0; text.size() + 20 < kMaxBody; ++i) text += '"' + std::to_string(i) + "\":0,";
  return text;
}
std::string many_vectors() {
  std::string row = R"({"vector":[0)";
  for (size_t i = 1; i < 8192; ++i) row += ",0";
  std::string text = repeated(R"({"rows":[)", row + "]},");
  text.back() = ']';
  return text + '}';
}

}  // namespace

TEST_CASE("a text of 64 MiB never uses more than 6 times its size" * doctest::skip(test::heap_in_use() == 0)) {
  const std::vector<std::pair<const char*, std::function<std::string()>>> texts = {
      {"numbers", [] { return repeated("[", "0,"); }},
      {"lists", [] { return repeated("[", "[],"); }},
      {"objects", [] { return repeated("[", "{},"); }},
      {"short strings", [] { return repeated("[", "\"\","); }},
      {"one broken string of 24 MiB", [] { return '"' + std::string(kMaxStringText - 10, 'a') + '\x01'; }},
      {"one object with many keys", many_keys},
      {"vectors of zeros", many_vectors},
  };
  for (const auto& [name, make_text] : texts) {
    const Use use = measure(make_text);
    MESSAGE(std::string(name), ": ", use.mib, " MiB at most, ", std::string(code_name(use.code)));
    CHECK(use.mib < 6 * 64);
  }
}

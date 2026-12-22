// Mistakes of our own code: the process stops instead of writing a segment that nobody can open.
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#include <cstdio>

#include "test_util.h"
#include "text/text.h"

using namespace vw;
using namespace vw::text;

namespace {

const HashKey kKey = {1, 2, 3};

// Runs `call` in a child process, because the right answer is that the process ends.
template <class Call>
bool stops(const Call& call) {
  const pid_t child = ::fork();
  REQUIRE(child >= 0);
  if (child == 0) {
    std::signal(SIGABRT, SIG_DFL);
    if (std::freopen("/dev/null", "w", stderr) == nullptr) ::_exit(2);
    call();
    ::_exit(0);
  }
  int state = 0;
  REQUIRE(::waitpid(child, &state, 0) == child);
  return WIFSIGNALED(state) && WTERMSIG(state) == SIGABRT;
}

}  // namespace

TEST_CASE("a sealed index is built only from what count_words returns") {
  const auto build = [](const Counted& row) { return stops([&] { static_cast<void>(SealedText::build({row}, kKey)); }); };
  CHECK_FALSE(build({{{"a", 2}, {"b", 1}}, 3}));
  CHECK(build({{{"a", 2}, {"b", 1}}, 4}));  // a wrong length
  CHECK(build({{{"a", 1}, {"a", 1}}, 2}));  // the same word twice
}

TEST_CASE("a search needs both of its questions") {
  const auto order = [](const Hit& a, const Hit& b) { return a.row < b.row; };
  const auto go_on = [] { return false; };
  CHECK_FALSE(stops([&] { static_cast<void>(search({}, {}, {}, 1, order, go_on)); }));
  CHECK(stops([&] { static_cast<void>(search({}, {}, {}, 1, nullptr, go_on)); }));
  CHECK(stops([&] { static_cast<void>(search({}, {}, {}, 1, order, nullptr)); }));
}

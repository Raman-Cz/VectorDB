// Mistakes of our own code: the process stops instead of giving a wrong answer.
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#include <cstdio>

#include "filter/filter.h"
#include "test_util.h"

using namespace vw;
using namespace vw::filter;

namespace {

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

TEST_CASE("a filter that skipped check_filter stops the process instead of reading missing values") {
  const Object object = {{"a", {1}}};
  const Filter good = {Op::kEq, "a", {{1}}, {}};
  const Filter no_value = {Op::kEq, "a", {}, {}};
  const Filter empty_not = {Op::kNot, "", {}, {}};
  const auto read = [](uint32_t) { return ByteSpan(); };
  CHECK_FALSE(stops([&] { static_cast<void>(matches(good, object)); }));
  CHECK(stops([&] { static_cast<void>(matches(no_value, object)); }));
  CHECK(stops([&] { static_cast<void>(matches(empty_not, object)); }));
  CHECK(stops([&] { static_cast<void>(matches_stored(no_value, {})); }));
  CHECK(stops([&] { static_cast<void>(find_rows(empty_not, 1, {}, read)); }));
}

TEST_CASE("a field index is not built from values of another type") {
  const auto build = [](FieldType type, Value value) {
    return stops([&] { static_cast<void>(FieldIndex::build(type, {value})); });
  };
  CHECK_FALSE(build(FieldType::kFloat, {1}));
  CHECK_FALSE(build(FieldType::kInt, {nullptr}));
  CHECK(build(FieldType::kInt, {1.0}));
  CHECK(build(FieldType::kString, {List{{"x"}}}));
  CHECK(build(FieldType::kInt, {true}));
}

TEST_CASE("a field index does not answer a group") {
  const FieldIndex index = FieldIndex::build(FieldType::kInt, {{{1}}});
  const Filter rule = {Op::kEq, "a", {{1}}, {}};
  CHECK_FALSE(stops([&] { static_cast<void>(index.find(rule)); }));
  CHECK(stops([&] { static_cast<void>(index.find({Op::kAnd, "", {}, {rule}})); }));
}

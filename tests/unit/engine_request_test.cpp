#include <cmath>
#include <functional>
#include <limits>
#include <random>

#include "engine/request.h"
#include "test_util.h"

using namespace vw;
using vw::test::bytes_of;
using vw::test::must;

namespace {

StoredRow row(std::string id) {
  return {std::move(id), {{1, {0.5F, -1.0F}}, {7, {3.0F}}}, {{2, "hello"}, {9, ""}}, bytes_of("meta")};
}

store::Schema schema() {
  store::Schema s;
  s.collection = 3;
  s.name = "docs";
  s.next_field_id = 2;
  s.vectors = {{1, "v", 2, 1, ""}};
  return s;
}

std::vector<Request> examples() {
  return {PutRows{3, {row("a"), row(std::string("\0\xFF", 2)), {"bare", {}, {}, {}}}}, DeleteRows{3, {"a", "b"}},
          SetSchema{schema()}, DropCollection{3}, PutRows{4, {}}, DeleteRows{4, {}}};
}

Bytes stored(const std::vector<Request>& requests) {
  ByteWriter out;
  for (const Request& request : requests) write_request(out, request);
  return out.take();
}

Status read_status(const std::vector<Request>& requests) {
  return read_requests(stored(requests), static_cast<uint32_t>(requests.size())).status();
}

}  // namespace

TEST_CASE("requests come back as they were, alone and together") {
  const std::vector<Request> all = examples();
  CHECK(must(read_requests(stored(all), static_cast<uint32_t>(all.size()))) == all);
  for (const Request& request : all) CHECK(must(read_requests(stored({request}), 1)) == std::vector<Request>{request});
  CHECK(must(read_requests({}, 0)).empty());
  int taken = 0;
  const Status stopped = for_each_request(stored(all), static_cast<uint32_t>(all.size()), [&](const Request& request) {
    CHECK(request == all[static_cast<size_t>(taken)]);
    return ++taken == 2 ? Status(Code::kIoError, "enough") : Status();
  });
  CHECK_CODE(stopped, Code::kIoError);
  CHECK(taken == 2);
}

TEST_CASE("the number of requests must fit the bytes exactly") {
  const Bytes bytes = stored(examples());
  CHECK_CODE(read_requests(bytes, 5).status(), Code::kDamaged);
  CHECK_CODE(read_requests(bytes, 7).status(), Code::kDamaged);
  CHECK_CODE(read_requests(bytes, std::numeric_limits<uint32_t>::max()).status(), Code::kDamaged);
  Bytes longer = bytes;
  longer.push_back(0);
  CHECK_CODE(read_requests(longer, 6).status(), Code::kDamaged);
}

TEST_CASE("each rule of a request is checked") {
  const float infinity = std::numeric_limits<float>::infinity();
  // The same row without a fault must be accepted, so that a refusal has only one reason.
  REQUIRE_OK(read_status({PutRows{3, {row("a"), row("b")}}}));
  const std::vector<std::pair<const char*, std::function<void(PutRows&)>>> faults = {
      {"collection 0", [](PutRows& r) { r.collection = 0; }},
      {"empty id", [](PutRows& r) { r.rows[1].id.clear(); }},
      {"long id", [](PutRows& r) { r.rows[1].id.assign(kMaxIdBytes + 1, 'x'); }},
      {"one id twice", [](PutRows& r) { r.rows[1].id = "a"; }},
      {"vector field 0", [](PutRows& r) { r.rows[1].vectors[0].field = 0; }},
      {"one vector field twice", [](PutRows& r) { r.rows[1].vectors[0].field = 7; }},
      {"vector fields fall", [](PutRows& r) { r.rows[1].vectors[0].field = 8; }},
      {"one text field twice", [](PutRows& r) { r.rows[1].texts[0].field = 9; }},
      {"vector without numbers", [](PutRows& r) { r.rows[1].vectors[0].values.clear(); }},
      {"vector too long", [](PutRows& r) { r.rows[1].vectors[0].values.assign(store::kMaxDim + 1, 1.0F); }},
      {"infinite number", [&](PutRows& r) { r.rows[1].vectors[0].values[1] = infinity; }},
      {"not a number", [](PutRows& r) { r.rows[1].vectors[0].values[0] = std::nanf(""); }},
  };
  for (const auto& [name, change] : faults) {
    CAPTURE(name);
    PutRows request{3, {row("a"), row("b")}};
    change(request);
    CHECK_CODE(read_status({request}), Code::kDamaged);
  }
  CHECK_CODE(read_status({DeleteRows{3, {"a", "a"}}}), Code::kDamaged);
  CHECK_CODE(read_status({DeleteRows{3, {""}}}), Code::kDamaged);
  CHECK_CODE(read_status({DropCollection{0}}), Code::kDamaged);
  store::Schema wrong = schema();
  wrong.next_field_id = 1;
  CHECK_CODE(read_status({SetSchema{wrong}}), Code::kDamaged);
}

TEST_CASE("the largest allowed values are accepted") {
  PutRows request{3, {}};
  for (uint32_t i = 0; i < kMaxRowsPerRequest; ++i) request.rows.push_back({std::to_string(i), {}, {}, {}});
  request.rows[0].id.assign(kMaxIdBytes, 'x');
  request.rows[0].vectors = {{1, std::vector<float>(store::kMaxDim, 1.0F)}};
  request.rows[0].texts = {{2, std::string(size_t{4} << 20, 't')}};
  REQUIRE_OK(read_status({request}));
  request.rows.push_back({"one more", {}, {}, {}});
  CHECK_CODE(read_status({request}), Code::kDamaged);
  // A delete by filter may name more rows than a put may hold.
  DeleteRows many{3, {}};
  for (uint32_t i = 0; i < 3 * kMaxRowsPerRequest; ++i) many.ids.push_back(std::to_string(i));
  REQUIRE_OK(read_status({many}));
}

TEST_CASE("requests that were cut at any place are damaged") {
  const std::vector<Request> all = examples();
  const Bytes bytes = stored(all);
  for (size_t length = 0; length < bytes.size(); ++length) {
    CAPTURE(length);
    CHECK_CODE(read_requests(ByteSpan(bytes).first(length), static_cast<uint32_t>(all.size())).status(), Code::kDamaged);
  }
}

TEST_CASE("random changes give a request or an error, and what is accepted can be stored again") {
  std::mt19937_64 random(test::seed_or(5));
  const std::vector<Request> all = examples();
  const Bytes bytes = stored(all);
  int accepted = 0;
  int refused = 0;
  for (int round = 0; round < 20'000; ++round) {
    Bytes changed = bytes;
    for (uint64_t n = 1 + random() % 3; n > 0; --n) changed[random() % changed.size()] = static_cast<uint8_t>(random());
    const auto result = read_requests(changed, static_cast<uint32_t>(all.size()));
    if (result.ok()) {
      ++accepted;
      CHECK(stored(result.value()) == changed);
    } else {
      ++refused;
      CHECK(result.status().code() == Code::kDamaged);
    }
  }
  CHECK(accepted > 100);
  CHECK(refused > 1000);
}

#include <functional>

#include "store/schema.h"
#include "test_util.h"

using namespace vw;
using namespace vw::store;
using vw::test::must;

namespace {

Schema example() {
  Schema schema;
  schema.collection = 7;
  schema.name = "docs";
  schema.version = 41;
  schema.next_field_id = 9;
  schema.default_vector = 3;
  schema.vectors = {{1, "v1", 4, 1, "old model"}, {3, "v2", kMaxDim, 3, ""}};
  schema.texts = {{4, "body"}, {5, "v1"}};  // the same name in another kind is fine
  schema.fields = {{8, "tenant", 1}, {2, "Jahr \xC3\xBC", 4}};
  return schema;
}

Bytes stored(const Schema& schema) {
  ByteWriter out;
  write_schema(out, schema);
  return out.take();
}

Status read_status(ByteSpan bytes) {
  ByteReader in(bytes);
  return read_schema(in).status();
}

}  // namespace

TEST_CASE("a schema comes back as it was, and the reader stands behind it") {
  Schema empty;
  empty.collection = 1;
  empty.name = "x";
  for (const Schema& schema : {example(), empty}) {
    REQUIRE_OK(check_schema(schema));
    Bytes bytes = stored(schema);
    bytes.push_back(99);
    ByteReader in(bytes);
    CHECK(must(read_schema(in)) == schema);
    CHECK(in.get<uint8_t>() == 99);
    CHECK(in.at_end());
  }
}

TEST_CASE("each rule of a schema is checked, before a write and after a read") {
  const std::vector<std::pair<const char*, std::function<void(Schema&)>>> faults = {
      {"collection number 0", [](Schema& s) { s.collection = 0; }},
      {"no collection name", [](Schema& s) { s.name.clear(); }},
      {"no field name", [](Schema& s) { s.texts[0].name.clear(); }},
      {"one name twice", [](Schema& s) { s.vectors[1].name = "v1"; }},
      {"one number twice in a kind", [](Schema& s) { s.vectors[1].id = 1; s.default_vector = 1; }},
      {"one number in two kinds", [](Schema& s) { s.texts[0].id = 1; }},
      {"field number 0", [](Schema& s) { s.fields[0].id = 0; }},
      {"field number not below the next one", [](Schema& s) { s.next_field_id = 8; }},
      {"dimension 0", [](Schema& s) { s.vectors[0].dim = 0; }},
      {"dimension too high", [](Schema& s) { s.vectors[0].dim = kMaxDim + 1; }},
      {"default is not a field", [](Schema& s) { s.default_vector = 2; }},
      {"default is a text field", [](Schema& s) { s.default_vector = 4; }},
      {"too many vector fields",
       [](Schema& s) {
         s.next_field_id = 100;
         for (uint32_t i = 20; s.vectors.size() <= kMaxVectorFields; ++i) s.vectors.push_back({i, std::to_string(i), 1, 1, ""});
       }},
  };
  for (const auto& [name, change] : faults) {
    CAPTURE(name);
    Schema schema = example();
    change(schema);
    CHECK_CODE(check_schema(schema), Code::kInvalidArgument);
    const Status status = read_status(stored(schema));
    CHECK(status.code() == Code::kDamaged);
    // The bytes are complete, so only the rule can be the reason.
    CHECK_MESSAGE(status.message().find("breaks a rule") != std::string::npos, status.message());
  }
}

TEST_CASE("a schema that was cut at any place is damaged") {
  const Bytes bytes = stored(example());
  for (size_t length = 0; length < bytes.size(); ++length) {
    CAPTURE(length);
    CHECK_CODE(read_status(ByteSpan(bytes).first(length)), Code::kDamaged);
  }
}

TEST_CASE("changed bytes give a valid schema or an error, and never a crash") {
  const Bytes bytes = stored(example());
  int errors = 0;
  int valid = 0;
  for (size_t at = 0; at < bytes.size(); ++at) {
    for (const uint8_t value : std::initializer_list<uint8_t>{0, 1, 127, 128, 255}) {
      Bytes changed = bytes;
      changed[at] = value;
      ByteReader in(changed);
      const auto result = read_schema(in);
      if (result.ok()) {
        CHECK(check_schema(result.value()).ok());
        ++valid;
      } else {
        ++errors;
        CHECK(result.status().code() == Code::kDamaged);
      }
    }
  }
  CHECK(errors > 100);
  CHECK(valid > 100);
}

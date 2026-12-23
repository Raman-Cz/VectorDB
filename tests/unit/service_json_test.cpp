// The JSON reader and writer: what they refuse, what they keep exactly, and their limits.
#include "service/json.h"

#include <cmath>
#include <limits>
#include <random>

#include "service/json_writer.h"
#include "test_util.h"

using namespace vw;
using namespace vw::service;
using namespace vw::test;

namespace {

Json parsed(std::string_view text) {
  std::optional<uint64_t> row;
  return must(parse_json(text, row));
}
Status fault_of(std::string_view text) {
  std::optional<uint64_t> row;
  return parse_json(text, row).status();
}
bool accepted(std::string_view text) { return fault_of(text).ok(); }
std::optional<uint64_t> row_of_fault(std::string_view text) {
  std::optional<uint64_t> row;
  CHECK_FALSE(parse_json(text, row).ok());
  return row;
}
const Json& at(const Json& json, const std::string& key) { return std::get<JsonObject>(json.data).at(key); }

std::string nested(int lists) { return std::string(static_cast<size_t>(lists), '[') + std::string(static_cast<size_t>(lists), ']'); }

template <class Number>
std::string written(Number number) {
  JsonWriter out;
  out.value(number);
  return out.take();
}

}  // namespace

TEST_CASE("each kind of value keeps its type") {
  const Json json = parsed(R"({"a": null, "b": true, "c": -7, "d": 1.0, "e": "x", "f": [1, "y"], "g": {}})");
  CHECK(std::holds_alternative<std::nullptr_t>(at(json, "a").data));
  CHECK(std::get<bool>(at(json, "b").data));
  CHECK(std::get<int64_t>(at(json, "c").data) == -7);
  CHECK(std::get<double>(at(json, "d").data) == 1.0);
  CHECK(std::get<std::string>(at(json, "e").data) == "x");
  CHECK(std::get<JsonList>(at(json, "f").data).size() == 2);
  CHECK(std::get<JsonObject>(at(json, "g").data).empty());
}

TEST_CASE("integers are exact up to the ends of 64 bits, and one more is an error") {
  CHECK(std::get<int64_t>(parsed("9223372036854775807").data) == std::numeric_limits<int64_t>::max());
  CHECK(std::get<int64_t>(parsed("-9223372036854775808").data) == std::numeric_limits<int64_t>::min());
  CHECK(std::get<int64_t>(parsed("9007199254740993").data) == 9007199254740993);  // no float can hold it
  for (const char* text : {"9223372036854775808", "18446744073709551615", "18446744073709551616", "-9223372036854775809"}) {
    CAPTURE(text);
    CHECK_CODE(fault_of(text), Code::kInvalidArgument);
    CHECK(fault_of(text).message().find("64 bits") != std::string::npos);
  }
}

TEST_CASE("a duplicate key is an error on every level") {
  CHECK_CODE(fault_of(R"({"a": 1, "a": 1})"), Code::kInvalidArgument);
  CHECK_CODE(fault_of(R"({"rows": [{"metadata": {"x": {"b": 1, "b": 2}}}]})"), Code::kInvalidArgument);
  CHECK_CODE(fault_of(R"({"a": 1, "\u0061": 2})"), Code::kInvalidArgument);  // the same key in another spelling
  CHECK(accepted(R"({"a": {"b": 1}, "b": {"b": 1}})"));
}

TEST_CASE("text that is no JSON is an error with its position") {
  for (const char* text : {"", " ", "{", "{\"a\"}", "[1,]", "{\"a\":1,}", "NaN", "Infinity", "-Infinity", "[1] 2", "'a'", "01", "+1",
                           ".5", "1.", "// x\n1", "\"\x01\"", "\"\\ud800\"", "\"\xff\"", "\"\xc0\x80\"", "tru", "nul"}) {
    CAPTURE(text);
    CHECK_CODE(fault_of(text), Code::kInvalidArgument);
  }
  CHECK(fault_of("{\n  \"a\": x}").message().find("line 2, column 8") != std::string::npos);
}

TEST_CASE("a zero byte does not hide the rest of the text") {
  using namespace std::string_view_literals;
  CHECK_CODE(fault_of("{}\0{\"ids\": 1}"sv), Code::kInvalidArgument);
  CHECK_CODE(fault_of("{}\0"sv), Code::kInvalidArgument);
}

TEST_CASE("a number outside the range of a float is an error, also with an exponent") {
  CHECK_CODE(fault_of("1e999"), Code::kInvalidArgument);
  CHECK_CODE(fault_of(R"({"vector": [1e999]})"), Code::kInvalidArgument);
  CHECK_CODE(fault_of(R"({"vector": [1, 1e39]})"), Code::kInvalidArgument);  // a double could hold it
  CHECK(std::get<double>(parsed("1e-999").data) == 0.0);
}

TEST_CASE("lists at the places of vectors become floats, other lists stay lists") {
  const auto is_floats = [](const Json& json) { return std::holds_alternative<Floats>(json.data); };
  CHECK(is_floats(at(parsed(R"({"vector": [1, 2.5]})"), "vector")));
  CHECK(is_floats(at(at(parsed(R"({"vectors": {"v1": []}})"), "vectors"), "v1")));
  CHECK(is_floats(std::get<JsonList>(at(parsed(R"({"queries": [[1]]})"), "queries").data).front()));
  const Json put = parsed(R"({"rows": [{"vector": [1], "vectors": {"v": [2]}, "metadata": {"vector": [3], "vectors": {"v": [4]}}}]})");
  const Json& row = std::get<JsonList>(at(put, "rows").data).front();
  CHECK(is_floats(at(row, "vector")));
  CHECK(is_floats(at(at(row, "vectors"), "v")));
  CHECK(std::get<int64_t>(std::get<JsonList>(at(at(row, "metadata"), "vector").data).front().data) == 3);
  CHECK_FALSE(is_floats(at(at(at(row, "metadata"), "vectors"), "v")));
  CHECK_FALSE(is_floats(at(parsed(R"({"ids": [1]})"), "ids")));
}

TEST_CASE("a vector holds numbers only") {
  for (const char* item : {"\"1\"", "null", "true", "[1]", "{}"}) {
    CAPTURE(item);
    CHECK_CODE(fault_of(std::string(R"({"vector": [1, )") + item + "]}"), Code::kInvalidArgument);
  }
}

TEST_CASE("a vector number is rounded once, straight to a float") {
  // This decimal lies just above the middle between 1 and the next float. As a double it is
  // exactly the middle, and a second rounding would then go down to 1.
  const Json json = parsed(R"({"vector": [1.00000005960464477540, -1.00000005960464477540, 100000000000000000000, 1e-60]})");
  const Floats& numbers = std::get<Floats>(at(json, "vector").data);
  CHECK(numbers[0] == std::nextafterf(1.0F, 2.0F));
  CHECK(numbers[1] == std::nextafterf(-1.0F, -2.0F));
  CHECK(numbers[2] == 1e20F);  // JavaScript writes 1e20 like this
  CHECK(numbers[3] == 0.0F);
}

TEST_CASE("every float survives a write and a read, also as text of a shortest form") {
  std::mt19937 random(static_cast<uint32_t>(seed_or(1)));
  INFO("VW_SEED=", seed_or(1));
  Floats numbers = {0.0F, -0.0F, 1.0F, 0.1F, 1e20F, std::numeric_limits<float>::max(), std::numeric_limits<float>::denorm_min()};
  while (numbers.size() < 8000) {
    const float number = std::bit_cast<float>(random());
    if (std::isfinite(number)) numbers.push_back(number);
  }
  JsonWriter out;
  out.begin_object();
  out.member("vector", numbers);
  out.end_object();
  const Json json = parsed(out.take());
  const Floats& back = std::get<Floats>(at(json, "vector").data);
  REQUIRE(back.size() == numbers.size());
  for (size_t i = 0; i < numbers.size(); ++i) {
    REQUIRE(std::bit_cast<uint32_t>(back[i]) == std::bit_cast<uint32_t>(numbers[i]));
  }
  CHECK(written(0.1F) == "0.1");
}

TEST_CASE("a float stays a float and an integer stays an integer") {
  CHECK(written(1.0) == "1.0");
  CHECK(written(-0.0) == "-0.0");
  CHECK(written(0.1) == "0.1");
  CHECK(written(int64_t{1}) == "1");
  CHECK(written(std::numeric_limits<uint64_t>::max()) == "18446744073709551615");
  CHECK(std::holds_alternative<double>(parsed(written(1e22)).data));
  CHECK(std::get<double>(parsed(written(1e300)).data) == 1e300);
}

TEST_CASE("strings survive a write and a read") {
  std::string all;
  for (char c = 1; c < 127; ++c) all += c;
  all += std::string("\0", 1) + "\xC3\xA4\xE2\x82\xAC\xF0\x9F\x98\x80\xE2\x80\xA8";
  JsonWriter out;
  out.value(all);
  CHECK(std::get<std::string>(parsed(out.take()).data) == all);
}

TEST_CASE("the writer never writes broken UTF-8") {
  JsonWriter out;
  out.value(std::string("a\xFF\xC3z"));
  CHECK(std::get<std::string>(parsed(out.take()).data) == "a\xEF\xBF\xBD\xEF\xBF\xBDz");
}

TEST_CASE("a text deeper than 64 levels is refused before its values exist") {
  CHECK(accepted(nested(64)));
  CHECK_CODE(fault_of(nested(65)), Code::kTooLarge);
  CHECK_CODE(fault_of(std::string(10'000'000, '[')), Code::kTooLarge);
  std::string objects;
  for (int i = 0; i < 1000; ++i) objects += R"({"a":)";
  CHECK_CODE(fault_of(objects), Code::kTooLarge);
}

TEST_CASE("a vector with more than 8,192 numbers is refused while it is read") {
  const auto body = [](size_t numbers) {
    std::string text = R"({"vector": [0)";
    for (size_t i = 1; i < numbers; ++i) text += ",0";
    return text + "]}";
  };
  CHECK(std::get<Floats>(at(parsed(body(8192)), "vector").data).size() == 8192);
  CHECK_CODE(fault_of(body(8193)), Code::kTooLarge);
}

TEST_CASE("one string or one number of endless length is refused before the parser sees it") {
  CHECK(accepted('"' + std::string(kMaxStringText, 'a') + '"'));
  CHECK_CODE(fault_of('"' + std::string(kMaxStringText + 1, 'a') + '"'), Code::kTooLarge);
  CHECK_CODE(fault_of('"' + std::string(kMaxStringText + 1, 'a')), Code::kTooLarge);  // it never ends
  CHECK_CODE(fault_of(std::string(kMaxNumberText + 1, '1')), Code::kTooLarge);
  CHECK_CODE(fault_of(std::string(60'000'000, '1')), Code::kTooLarge);
  // A quote after a backslash does not end the string.
  CHECK(std::get<std::string>(parsed(R"("\\\"[[")").data) == R"(\"[[)");
}

TEST_CASE("a fault inside of a row gives the position of the row") {
  CHECK(row_of_fault(R"({"rows": [{"id": "a"}, {"id": "b", "id": "c"}]})") == 1);
  CHECK(row_of_fault(R"({"rows": [{"id": "a"}, {"id": "b"}, {"vector": [1, "x"]}]})") == 2);
  CHECK(row_of_fault(R"({"rows": [{"metadata": {"n": 9223372036854775808}}]})") == 0);
  CHECK(row_of_fault(R"({"rows": [{}, {}, x]})") == 2);
  CHECK_FALSE(row_of_fault(R"({"rows": [{}], "rows": 1})").has_value());
  CHECK_FALSE(row_of_fault(R"({"filter": [{"a": 1, "a": 1}]})").has_value());
}

TEST_CASE("an error message quotes only the start of a long key") {
  const std::string key(1'000'000, 'k');
  CHECK(fault_of("{\"" + key + "\": 1, \"" + key + "\": 2}").message().size() < 300);
  CHECK(fault_of("[" + std::string(1000, 'x')).message().size() < 300);
  CHECK(fault_of("[\"" + std::string(1'000'000, 'x')).message().size() < 300);
}

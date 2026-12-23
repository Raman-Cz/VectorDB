#include "service/json.h"

#include <locale.h>
#if defined(__APPLE__)
#include <xlocale.h>
#endif

#include <cmath>
#include <initializer_list>
#include <limits>

#include "base/plant.h"
#include "base/utf8.h"
#include "engine/rows.h"
#include "json/json.hpp"

namespace vw::service {
namespace {

using Library = nlohmann::json;

constexpr size_t kMaxQuoted = 64;
constexpr size_t kMaxMessage = 200;
// A key in a map, with the links of the tree around it.
constexpr size_t kObjectEntryBytes = sizeof(JsonObject::value_type) + 4 * sizeof(void*);

Status too_large(std::string message) { return {Code::kTooLarge, std::move(message)}; }

// The parser holds a string twice while it reads it, and an error message holds it several times
// more. A number of many digits costs much time. So a scan refuses both before the parser starts.
// It also refuses a zero byte: the parser would take it for the end and ignore what follows.
Status check_tokens(std::string_view text) {
  if (text.find('\0') != std::string_view::npos && !VW_PLANT("service.zero_byte_ends_the_text")) {
    return invalid("the JSON text has a zero byte");
  }
  size_t start = 0;  // of the string or of the word that we are in
  bool in_string = false;
  for (size_t at = 0; at < text.size(); ++at) {
    const char c = text[at];
    if (in_string) {
      if (c == '"') {
        in_string = false;
        start = at + 1;
        continue;
      }
      if (at - start > kMaxStringText) return too_large("a string in the JSON text is longer than 24 MiB");
      if (c == '\\') ++at;  // the next character cannot end the string
    } else if (c == '"') {
      in_string = true;
      start = at;
    } else if (c <= ' ' || c == ',' || c == ':' || c == '[' || c == ']' || c == '{' || c == '}') {
      start = at + 1;
    } else if (at - start >= kMaxNumberText) {
      return too_large("a number in the JSON text has more than 1,024 characters");
    }
  }
  return {};
}

// The C functions follow the language of the program that loaded us, and in German the decimal
// point is a comma. This one always uses the point.
float text_to_float(const std::string& text) {
  static const locale_t plain = ::newlocale(LC_ALL_MASK, "C", nullptr);
  return ::strtof_l(text.c_str(), nullptr, plain);
}

// Receives the tokens and builds the values. `levels_` holds the open lists and objects.
class Builder final : public nlohmann::json_sax<Library> {
 public:
  bool null() override { return add(Json{nullptr}); }
  bool boolean(bool value) override { return add(Json{value}); }
  bool number_integer(int64_t value) override { return integer(value); }
  bool number_unsigned(uint64_t value) override {
    if (Floats* vector = open_vector()) return add_number(*vector, static_cast<float>(value));
    if (value > uint64_t{std::numeric_limits<int64_t>::max()}) return refuse_integer(std::to_string(value));
    return integer(static_cast<int64_t>(value));
  }
  bool number_float(double value, const std::string& text) override {
    if (Floats* vector = open_vector()) {
      return add_number(*vector, VW_PLANT("service.vector_rounded_twice") ? static_cast<float>(value) : text_to_float(text));
    }
    // The parser also calls this for an integer that is too long for it.
    if (text.find_first_of(".eE") == std::string::npos) return refuse_integer(text);
    return add(Json{value});
  }
  bool string(std::string& text) override {
    return use_memory(text.size()) && add(Json{text});
  }
  bool binary(Library::binary_t&) override { return refuse(invalid("binary values are not allowed")); }

  bool start_object(size_t) override { return open(Json{JsonObject{}}); }
  bool start_array(size_t) override { return open(is_vector_place() ? Json{Floats{}} : Json{JsonList{}}); }
  bool end_object() override { return close(); }
  bool end_array() override { return close(); }
  bool key(std::string& name) override {
    Level& level = levels_.back();
    level.key = name;
    auto& object = std::get<JsonObject>(level.container->data);
    if (object.contains(name) && !VW_PLANT("service.duplicate_key_accepted")) {
      return refuse(invalid("the key " + in_quotes(name) + " occurs twice in one object"));
    }
    return use_memory(VW_PLANT("service.keys_need_no_memory") ? 0 : kObjectEntryBytes + name.size());
  }

  bool parse_error(size_t, const std::string&, const Library::exception& error) override {
    // "[json.exception.parse_error.101] parse error at line 1, column 2: ..."
    const std::string_view text = error.what();
    const size_t start = text.find("] ");
    return refuse(invalid(std::string(utf8_prefix(text.substr(start == std::string_view::npos ? 0 : start + 2), kMaxMessage))));
  }

  Result<Json> finish(std::optional<uint64_t>& row) {
    if (fault_.ok()) return std::move(root_);
    const bool in_row = levels_.size() >= 2 && levels_[0].key == "rows" &&
                        std::holds_alternative<JsonList>(levels_[1].container->data);
    if (in_row) row = levels_[1].items;
    return fault_;
  }

 private:
  struct Level {
    Json* container = nullptr;
    std::string key;     // of an object: the last key
    uint64_t items = 0;  // of a list: complete items
  };

  bool refuse(Status status) {
    fault_ = std::move(status);
    return false;
  }
  bool refuse_integer(const std::string& text) {
    return refuse(invalid("the integer " + in_quotes(text) + " does not fit into 64 bits with a sign"));
  }

  bool use_memory(size_t bytes) {
    used_ += bytes;
    if (used_ <= kMaxParsedBytes || VW_PLANT("service.no_memory_limit")) return true;
    return refuse(too_large("the values of the request need more than 128 MiB of memory. Send fewer rows in one request"));
  }

  // Null if the innermost open list is no vector.
  Floats* open_vector() { return levels_.empty() ? nullptr : std::get_if<Floats>(&levels_.back().container->data); }
  bool add_number(Floats& vector, float number) {
    if (!std::isfinite(number)) return refuse(invalid("a number of a vector is outside of the range of a float"));
    if (vector.size() >= store::kMaxDim) return refuse(too_large("a vector has more than 8,192 numbers"));
    vector.push_back(number);
    return use_memory(sizeof(float));
  }
  bool integer(int64_t value) {
    if (Floats* vector = open_vector()) return add_number(*vector, static_cast<float>(value));
    return add(Json{value});
  }

  // Puts a complete value, or an empty container, in its place.
  Json* place(Json value) {
    if (levels_.empty()) {
      root_ = std::move(value);
      return &root_;
    }
    Level& level = levels_.back();
    if (auto* object = std::get_if<JsonObject>(&level.container->data)) {
      Json& target = (*object)[level.key];
      target = std::move(value);
      return &target;
    }
    return &std::get<JsonList>(level.container->data).emplace_back(std::move(value));
  }
  bool check_place() {
    if (open_vector() != nullptr) return refuse(invalid("a vector holds numbers only"));
    return use_memory(sizeof(Json));
  }
  bool add(Json value) {
    if (!check_place()) return false;
    place(std::move(value));
    count_item();
    return true;
  }
  bool open(Json container) {
    if (levels_.size() >= kMaxJsonDepth && !VW_PLANT("service.no_depth_limit")) {
      return refuse(too_large("the JSON text has more than 64 levels"));
    }
    if (!check_place()) return false;
    Json* target = place(std::move(container));
    levels_.push_back({target, {}, 0});
    return true;
  }
  bool close() {
    levels_.pop_back();
    count_item();
    return true;
  }
  void count_item() {
    if (!levels_.empty()) ++levels_.back().items;
  }

  // The places of vectors in all calls of docs/API.md. "*" stands for any key and for any item.
  bool is_vector_place() const {
    return path_is({"vector"}) || path_is({"vectors", "*"}) || path_is({"queries", "*"}) ||
           path_is({"rows", "*", "vector"}) || path_is({"rows", "*", "vectors", "*"});
  }
  bool path_is(std::initializer_list<std::string_view> pattern) const {
    if (pattern.size() != levels_.size()) return false;
    size_t i = 0;
    for (const std::string_view part : pattern) {
      const bool is_object = std::holds_alternative<JsonObject>(levels_[i].container->data);
      if (part != "*" && !(is_object && levels_[i].key == part)) return false;
      ++i;
    }
    return true;
  }

  Json root_;
  std::vector<Level> levels_;
  size_t used_ = 0;
  Status fault_;
};

}  // namespace

std::string in_quotes(std::string_view name) {
  const std::string_view start = utf8_prefix(name, kMaxQuoted);
  return "'" + std::string(start) + (start.size() < name.size() ? "...'" : "'");
}

Result<Json> parse_json(std::string_view text, std::optional<uint64_t>& row) {
  row.reset();
  if (text.size() > kMaxBody) return too_large("the request has more than 64 MiB");
  VW_TRY(check_tokens(text));
  Builder builder;
  static_cast<void>(Library::sax_parse(text, &builder));  // the builder remembers the fault
  return builder.finish(row);
}

}  // namespace vw::service

#include "service/fields.h"

#include <algorithm>
#include <limits>

#include "base/plant.h"

namespace vw::service {

Result<Fields> Fields::of(Json json, std::string what) {
  auto* object = std::get_if<JsonObject>(&json.data);
  if (object == nullptr) return invalid(what + " must be a JSON object");
  return Fields(std::move(*object), std::move(what));
}

Status Fields::missing(std::string_view key) const { return invalid(what_ + " needs the key " + in_quotes(key)); }
Status Fields::wrong_type(std::string_view key, const char* expected) const {
  return invalid(in_quotes(key) + " in " + what_ + " must be " + expected);
}

std::optional<Json> Fields::take(std::string_view key) {
  auto node = object_.extract(std::string(key));
  if (node.empty()) return std::nullopt;
  return std::move(node.mapped());
}

template <class Value>
Status Fields::read_as(std::string_view key, Value& out, const char* expected) {
  std::optional<Json> json = take(key);
  if (!json) return {};
  auto* value = std::get_if<Value>(&json->data);
  if (value == nullptr) return wrong_type(key, expected);
  out = std::move(*value);
  return {};
}

Status Fields::read(std::string_view key, std::string& out) { return read_as(key, out, "a string"); }
Status Fields::read(std::string_view key, bool& out) { return read_as(key, out, "true or false"); }
Status Fields::read(std::string_view key, std::vector<float>& out) { return read_as(key, out, "a list of numbers"); }
Status Fields::read(std::string_view key, JsonList& out) { return read_as(key, out, "a list"); }

Status Fields::read(std::string_view key, Json& out) {
  if (std::optional<Json> json = take(key)) out = std::move(*json);
  return {};
}

Status Fields::read(std::string_view key, uint32_t& out) {
  int64_t value = out;
  VW_TRY(read_as(key, value, "an integer"));
  constexpr int64_t kLargest = std::numeric_limits<uint32_t>::max();
  out = static_cast<uint32_t>(VW_PLANT("service.number_wraps") ? value : std::clamp(value, int64_t{0}, kLargest));
  return {};
}

Status Fields::read(std::string_view key, std::vector<std::string>& out) {
  constexpr const char* kExpected = "a list of strings";
  if (!has(key)) return {};
  JsonList list;
  VW_TRY(read_as(key, list, kExpected));
  out.clear();
  out.reserve(list.size());
  for (Json& item : list) {
    auto* text = std::get_if<std::string>(&item.data);
    if (text == nullptr) return wrong_type(key, kExpected);
    out.push_back(std::move(*text));
  }
  return {};
}

Status Fields::finish() const {
  if (object_.empty() || VW_PLANT("service.unknown_key_ignored")) return {};
  return invalid(what_ + " has the unknown key " + in_quotes(object_.begin()->first));
}

}  // namespace vw::service

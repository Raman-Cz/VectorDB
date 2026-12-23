// The keys of one JSON object, taken out one by one.
// Promise: no key of the user is ignored. finish() names a key that nobody asked for, so a typo
// becomes an error. Every call checks the type of its value.
// Design: docs/API.md section 1.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/status.h"
#include "service/json.h"

namespace vw::service {

class Fields {
 public:
  // `what` names the object in messages, for example "a row".
  static Result<Fields> of(Json json, std::string what);

  // The value, or nothing if the key is missing. The key is then gone.
  std::optional<Json> take(std::string_view key);

  // Each read() leaves `out` as it is if the key is missing. A null is a value of a wrong type.
  Status read(std::string_view key, std::string& out);
  Status read(std::string_view key, bool& out);
  Status read(std::string_view key, std::vector<std::string>& out);
  Status read(std::string_view key, std::vector<float>& out);
  Status read(std::string_view key, JsonList& out);
  Status read(std::string_view key, Json& out);
  // Any integer. One that does not fit becomes the smallest or the largest uint32_t. The engine
  // knows the limits, and it refuses both. Only a wrap-around would get past it.
  Status read(std::string_view key, uint32_t& out);

  // The same, and a missing key is an error.
  template <class Value>
  Status require(std::string_view key, Value& out) {
    if (!object_.contains(std::string(key))) return missing(key);
    return read(key, out);
  }
  // The same, and `out` stays empty if the key is missing.
  template <class Value>
  Status read(std::string_view key, std::optional<Value>& out) {
    if (!object_.contains(std::string(key))) return {};
    return read(key, out.emplace());
  }

  bool has(std::string_view key) const { return object_.contains(std::string(key)); }
  // Every handler calls this after its last read and before it changes anything.
  Status finish() const;

 private:
  Fields(JsonObject object, std::string what) : object_(std::move(object)), what_(std::move(what)) {}
  Status missing(std::string_view key) const;
  Status wrong_type(std::string_view key, const char* expected) const;
  template <class Value>
  Status read_as(std::string_view key, Value& out, const char* expected);

  JsonObject object_;
  std::string what_;
};

}  // namespace vw::service

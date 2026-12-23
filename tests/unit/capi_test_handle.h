// The C interface as a C++ object for tests. It frees every answer and closes every database.
#pragma once

#include <cstring>
#include <string>

#include "json/json.hpp"
#include "test_util.h"
#include "vecwell.h"

namespace vw::test {

using nlohmann::json;

struct Outcome {
  int result;
  json answer;
  std::string code() const { return answer.contains("error") ? answer["error"].value("code", "") : ""; }
};

// Checks the promises about `answer` in passing.
inline Outcome take(int result, char* answer, size_t length) {
  REQUIRE(answer != nullptr);
  CHECK(std::strlen(answer) == length);
  const Outcome outcome{result, json::parse(answer)};
  CHECK(outcome.answer.contains("error") == (result == VECWELL_ERROR));
  vecwell_free(answer);
  return outcome;
}

class Handle {
 public:
  explicit Handle(const std::string& folder, const std::string& options = "") {
    char* answer = nullptr;
    size_t length = 0;
    const int result = vecwell_open(folder.c_str(), options.data(), options.size(), &db, &answer, &length);
    opened = take(result, answer, length);
  }
  ~Handle() { vecwell_close(db, nullptr, nullptr); }
  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;

  Outcome call(const char* name, const json& body) const {
    const std::string text = body.dump();
    char* answer = nullptr;
    size_t length = 0;
    const int result = vecwell_call(db, name, text.data(), text.size(), &answer, &length);
    return take(result, answer, length);
  }
  Outcome put_vectors(const json& body, const char* field, const float* numbers, size_t rows, size_t dim) const {
    return with_vectors(vecwell_put_vectors, body, field, numbers, rows, dim);
  }
  Outcome set_vectors(const json& body, const char* field, const float* numbers, size_t rows, size_t dim) const {
    return with_vectors(vecwell_set_vectors, body, field, numbers, rows, dim);
  }
  Outcome close() const {
    char* answer = nullptr;
    size_t length = 0;
    const int result = vecwell_close(db, &answer, &length);
    return take(result, answer, length);
  }

  vecwell_db db = 0;
  Outcome opened;

 private:
  Outcome with_vectors(decltype(vecwell_put_vectors)* function, const json& body, const char* field, const float* numbers, size_t rows, size_t dim) const {
    const std::string text = body.dump();
    char* answer = nullptr;
    size_t length = 0;
    const int result = function(db, text.data(), text.size(), field, numbers, rows, dim, &answer, &length);
    return take(result, answer, length);
  }
};

}  // namespace vw::test

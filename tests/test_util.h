// Small helpers for tests.
#pragma once

#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <string>

#include "base/bytes.h"
#include "base/status.h"
#include "doctest/doctest.h"

#define REQUIRE_OK(expr)                              \
  do {                                                \
    const ::vw::Status vw_test_status = (expr);       \
    REQUIRE_MESSAGE(vw_test_status.ok(), vw_test_status.to_string()); \
  } while (false)

#define CHECK_CODE(expr, expected)                    \
  do {                                                \
    const ::vw::Status vw_test_status = (expr);       \
    CHECK_MESSAGE(vw_test_status.code() == (expected), vw_test_status.to_string()); \
  } while (false)

namespace vw::test {

// Unwraps a result, or stops the test case with the error text.
template <class T>
T must(Result<T> result) {
  REQUIRE_MESSAGE(result.ok(), result.status().to_string());
  return std::move(result).value();
}

inline Bytes bytes_of(std::string_view text) {
  const ByteSpan span = as_bytes(text);
  return {span.begin(), span.end()};
}

// The seed for random tests: VW_SEED if it is set, so that a failed run can be repeated.
inline uint64_t seed_or(uint64_t fallback) {
  const char* text = std::getenv("VW_SEED");
  return text == nullptr ? fallback : std::strtoull(text, nullptr, 10);
}

// A folder on the real disk that disappears with the object.
class TempFolder {
 public:
  TempFolder() {
    std::string pattern = (std::filesystem::temp_directory_path() / "vecwell-test-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    path_ = pattern;
  }
  ~TempFolder() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }
  TempFolder(const TempFolder&) = delete;
  TempFolder& operator=(const TempFolder&) = delete;
  const std::string& path() const { return path_; }

 private:
  std::string path_;
};

}  // namespace vw::test

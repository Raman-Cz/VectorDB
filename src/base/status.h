// Errors as values. Core code returns Status or Result<T> and throws nothing.
// Promise: the compiler reports every ignored error, because both types are [[nodiscard]].
// Design: docs/API.md section 1 (error codes), docs/CODE_RULES.md rule 6.
#pragma once

#include <optional>
#include <string>
#include <utility>

namespace vw {

enum class Code {
  kOk,
  kInvalidArgument,
  kNotFound,
  kAlreadyExists,
  kTooLarge,
  kResourceExhausted,  // memory or disk budget is full, nothing changed
  kOutcomeUnknown,     // the write may or may not exist after a reopen
  kReadOnly,           // an earlier disk write failed
  kDamaged,            // stored data failed a check
  kLocked,             // another process owns the folder
  kIoError,            // the operating system reported an error
  kInternal,           // a bug in vecwell
};

// The name that users see, for example "invalid_argument".
const char* code_name(Code code);

class [[nodiscard]] Status {
 public:
  Status() = default;
  Status(Code code, std::string message) : code_(code), message_(std::move(message)) {}

  bool ok() const { return code_ == Code::kOk; }
  Code code() const { return code_; }
  const std::string& message() const { return message_; }
  std::string to_string() const;

  // Adds context in front of the message: "open segment 34: footer is too short".
  Status with_context(const std::string& context) const;

 private:
  Code code_ = Code::kOk;
  std::string message_;
};

template <class T>
class [[nodiscard]] Result {
 public:
  Result(T value) : value_(std::move(value)) {}  // NOLINT: implicit on purpose
  Result(Status status) : status_(std::move(status)) {  // NOLINT: implicit on purpose
    if (status_.ok()) status_ = Status(Code::kInternal, "Result built from an ok status without a value");
  }

  bool ok() const { return value_.has_value(); }
  const Status& status() const { return status_; }
  T& value() & { return *value_; }
  const T& value() const& { return *value_; }
  T&& value() && { return std::move(*value_); }
  T* operator->() { return &*value_; }
  const T* operator->() const { return &*value_; }

 private:
  std::optional<T> value_;
  Status status_;
};

inline Status invalid(std::string message) { return {Code::kInvalidArgument, std::move(message)}; }
inline Status damaged(std::string message) { return {Code::kDamaged, std::move(message)}; }

}  // namespace vw

#define VW_CONCAT_INNER(a, b) a##b
#define VW_CONCAT(a, b) VW_CONCAT_INNER(a, b)

// Returns from the current function if `expr` is an error.
#define VW_TRY(expr)                                      \
  do {                                                    \
    ::vw::Status vw_status = (expr);                      \
    if (!vw_status.ok()) return vw_status;                \
  } while (false)

// VW_ASSIGN(auto file, fs.open(path)); returns from the function if the result is an error.
#define VW_ASSIGN(target, expr) VW_ASSIGN_INNER(VW_CONCAT(vw_result_, __LINE__), target, expr)
#define VW_ASSIGN_INNER(temp, target, expr) \
  auto temp = (expr);                       \
  if (!temp.ok()) return temp.status();     \
  target = std::move(temp).value()

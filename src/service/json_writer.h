// Values to JSON text.
// Promise: the text is always valid JSON in valid UTF-8. Reading it again gives the same integers,
// the same floats bit by bit, and a float never turns into an integer. With a MemoryShare, no byte
// is written before the share has room for it.
// Design: docs/API.md sections 1 and 8.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "service/memory_limit.h"

namespace vw::service {

inline constexpr size_t kMaxAnswer = size_t{64} << 20;  // of the JSON text

// The caller writes a key before each value of an object. The commas come by themselves.
class JsonWriter {
 public:
  enum class Limit { kNone, kTooLarge, kNoMemory };

  JsonWriter() = default;  // without any limit
  // For an answer that can be long. The share must live longer than the writer.
  explicit JsonWriter(MemoryShare& memory) : memory_(&memory) {}

  // The limit that stopped the writer. It has given its memory back then, and it ignores the rest.
  Limit stopped_by() const { return stopped_by_; }
  void begin_object() { open('{'); }
  void end_object() { close('}'); }
  void begin_list() { open('['); }
  void end_list() { close(']'); }
  void key(std::string_view name);

  void null() { word("null"); }
  void value(bool yes) { word(yes ? "true" : "false"); }
  void value(int64_t number);
  void value(uint64_t number);
  void value(float number);  // the shortest text that gives this float again
  void value(double number);
  void value(std::string_view text);
  void value(const std::string& text) { value(std::string_view(text)); }
  void value(const char* text) { value(std::string_view(text)); }  // else a pointer would become a bool
  void value(const std::vector<float>& numbers);
  void value(const std::vector<std::string>& texts);

  template <class Value>
  void member(std::string_view name, const Value& content) {
    key(name);
    value(content);
  }

  size_t size() const { return out_.size(); }
  std::string take() { return std::move(out_); }

 private:
  void open(char bracket);
  void close(char bracket);
  void word(std::string_view text);
  void next();  // the comma before a value, if there must be one
  template <class Number>
  void float_text(Number number);
  void string_text(std::string_view text);
  // Everything goes through this function.
  void put(std::string_view text) {
    const size_t needed = out_.size() + text.size();
    if (memory_ == nullptr || needed <= memory_->bytes() || get_memory(needed)) out_ += text;
  }
  void put(char letter) { put(std::string_view(&letter, 1)); }
  bool get_memory(size_t needed);

  std::string out_;
  MemoryShare* memory_ = nullptr;
  Limit stopped_by_ = Limit::kNone;
  bool needs_comma_ = false;
};

}  // namespace vw::service

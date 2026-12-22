// Values to JSON text.
// Promise: the text is always valid JSON in valid UTF-8. Reading it again gives the same integers,
// the same floats bit by bit, and a float never turns into an integer.
// Design: docs/API.md section 1.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace vw::service {

// The caller writes a key before each value of an object. The commas come by themselves.
class JsonWriter {
 public:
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

  std::string out_;
  bool needs_comma_ = false;
};

}  // namespace vw::service

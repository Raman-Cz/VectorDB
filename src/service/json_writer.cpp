#include "service/json_writer.h"

#include <array>
#include <charconv>

#include "base/check.h"
#include "base/plant.h"
#include "base/utf8.h"

namespace vw::service {
namespace {

constexpr std::string_view kReplacement = "\xEF\xBF\xBD";  // U+FFFD, for bytes that are not UTF-8

}  // namespace

void JsonWriter::next() {
  if (needs_comma_) out_ += ',';
  needs_comma_ = true;
}
void JsonWriter::open(char bracket) {
  next();
  out_ += bracket;
  needs_comma_ = false;
}
void JsonWriter::close(char bracket) {
  out_ += bracket;
  needs_comma_ = true;
}
void JsonWriter::word(std::string_view text) {
  next();
  out_ += text;
}

void JsonWriter::key(std::string_view name) {
  next();
  string_text(name);
  out_ += ':';
  needs_comma_ = false;
}

void JsonWriter::value(int64_t number) { word(std::to_string(number)); }
void JsonWriter::value(uint64_t number) { word(std::to_string(number)); }
void JsonWriter::value(float number) {
  next();
  float_text(number);
}
void JsonWriter::value(double number) {
  next();
  float_text(number);
}
void JsonWriter::value(std::string_view text) {
  next();
  string_text(text);
}
void JsonWriter::value(const std::vector<float>& numbers) {
  begin_list();
  for (const float number : numbers) value(number);
  end_list();
}
void JsonWriter::value(const std::vector<std::string>& texts) {
  begin_list();
  for (const std::string& text : texts) value(text);
  end_list();
}

template <class Number>
void JsonWriter::float_text(Number number) {
  std::array<char, 32> buffer;
  const std::to_chars_result end = std::to_chars(buffer.data(), buffer.data() + buffer.size(), number);
  VW_CHECK(end.ec == std::errc());
  const std::string_view text(buffer.data(), static_cast<size_t>(end.ptr - buffer.data()));
  out_ += text;
  // "1" would come back as an integer, and "-0" would lose its sign.
  if (text.find_first_of(".e") == std::string_view::npos && !VW_PLANT("service.float_becomes_integer")) out_ += ".0";
}

void JsonWriter::string_text(std::string_view text) {
  constexpr char kHex[] = "0123456789abcdef";
  out_ += '"';
  for (size_t at = 0; at < text.size();) {
    const char c = text[at];
    if (c == '"' || c == '\\') {
      out_ += '\\';
      out_ += c;
      ++at;
    } else if (c >= 0 && c < 0x20) {
      out_ += "\\u00";
      out_ += kHex[c >> 4];
      out_ += kHex[c & 15];
      ++at;
    } else if (c >= 0) {
      out_ += c;
      ++at;
    } else {
      const uint32_t bytes = utf8_character_at(text, at).bytes;
      out_ += bytes == 0 ? kReplacement : text.substr(at, bytes);
      at += bytes == 0 ? 1 : bytes;
    }
  }
  out_ += '"';
}

}  // namespace vw::service

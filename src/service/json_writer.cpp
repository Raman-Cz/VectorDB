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
  if (needs_comma_) put(',');
  needs_comma_ = true;
}
void JsonWriter::open(char bracket) {
  next();
  put(bracket);
  needs_comma_ = false;
}
void JsonWriter::close(char bracket) {
  put(bracket);
  needs_comma_ = true;
}
void JsonWriter::word(std::string_view text) {
  next();
  put(text);
}

void JsonWriter::key(std::string_view name) {
  next();
  string_text(name);
  put(':');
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
  put(text);
  // "1" would come back as an integer, and "-0" would lose its sign.
  if (text.find_first_of(".e") == std::string_view::npos && !VW_PLANT("service.float_becomes_integer")) put(".0");
}

void JsonWriter::string_text(std::string_view text) {
  constexpr char kHex[] = "0123456789abcdef";
  put('"');
  size_t start = 0;  // of the part that needs no change and is not written yet
  size_t at = 0;
  const auto replace = [&](std::string_view other) {
    put(text.substr(start, at - start));
    put(other);
    start = ++at;
  };
  while (at < text.size()) {
    const char c = text[at];
    if (c == '"' || c == '\\') {
      replace(c == '"' ? "\\\"" : "\\\\");
    } else if (c >= 0 && c < 0x20) {
      const char code[] = {'\\', 'u', '0', '0', kHex[c >> 4], kHex[c & 15]};
      replace({code, sizeof code});
    } else if (c >= 0) {
      ++at;
    } else if (const uint32_t bytes = utf8_character_at(text, at).bytes; bytes == 0) {
      replace(kReplacement);
    } else {
      at += bytes;
    }
  }
  put(text.substr(start));
  put('"');
}

bool JsonWriter::get_memory(size_t needed) {
  constexpr size_t kStep = 65536;
  if (stopped_by_ != Limit::kNone) return false;
  if (needed > kMaxAnswer && !VW_PLANT("service.answer_without_limit")) {
    stopped_by_ = Limit::kTooLarge;
  } else if (!memory_->grow_to((needed + kStep - 1) / kStep * kStep) && !VW_PLANT("service.answers_without_common_limit")) {
    stopped_by_ = Limit::kNoMemory;
  }
  if (stopped_by_ != Limit::kNone) {
    std::string().swap(out_);
    memory_->clear();
    return false;
  }
  // The system gives real memory only to the part that we write to. So a long answer reserves its
  // highest size once. Growing in steps would copy the text, and need up to three times its size.
  if (out_.capacity() < needed && needed <= kMaxAnswer) out_.reserve(needed <= kStep ? kStep : kMaxAnswer);
  return true;
}

}  // namespace vw::service

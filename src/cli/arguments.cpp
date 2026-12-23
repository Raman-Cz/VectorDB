#include "cli/arguments.h"

#include <algorithm>
#include <charconv>

namespace vw::cli {

bool asks_for_help(const std::vector<std::string>& words) {
  return std::ranges::any_of(words, [](const std::string& word) { return word == "--help" || word == "-h"; });
}

Result<Arguments> parse_arguments(const std::vector<std::string>& words, const Usage& usage) {
  Arguments arguments;
  for (size_t i = 0; i < words.size(); ++i) {
    if (!words[i].starts_with("-")) {
      arguments.values.push_back(words[i]);
      continue;
    }
    // Both forms are common: --port 7431 and --port=7431.
    const size_t equal_sign = words[i].find('=');
    const std::string name = words[i].substr(0, equal_sign);
    if (std::ranges::find(usage.flags, name) != usage.flags.end()) {
      if (equal_sign != std::string::npos) return invalid("option " + name + " takes no value");
      arguments.flags.insert(name);
      continue;
    }
    if (std::ranges::find(usage.options, name) == usage.options.end()) return invalid("unknown option " + name);
    if (arguments.options.contains(name)) return invalid("option " + name + " is there twice");
    if (equal_sign == std::string::npos && i + 1 == words.size()) return invalid("option " + name + " needs a value");
    arguments.options[name] = equal_sign == std::string::npos ? words[++i] : words[i].substr(equal_sign + 1);
  }
  if (arguments.values.size() < usage.values.size()) return invalid("missing " + std::string(usage.values[arguments.values.size()]));
  if (arguments.values.size() > usage.values.size()) return invalid("unexpected word '" + arguments.values[usage.values.size()] + "'");
  return arguments;
}

Result<uint64_t> parse_number(std::string_view text, uint64_t highest) {
  uint64_t number = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
  if (error != std::errc() || end != text.data() + text.size() || number > highest) {
    return invalid("'" + std::string(text) + "' is not a whole number from 0 to " + std::to_string(highest));
  }
  return number;
}

}  // namespace vw::cli

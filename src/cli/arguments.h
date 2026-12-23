// The words behind the name of the program.
#pragma once

#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "base/status.h"

namespace vw::cli {

// What one command takes.
struct Usage {
  std::vector<std::string_view> values;        // for example <folder>
  std::vector<std::string_view> options = {};  // with a value, for example --port
  std::vector<std::string_view> flags = {};    // without a value, for example --dashboard
};

struct Arguments {
  std::vector<std::string> values;  // as many as Usage::values
  std::map<std::string, std::string, std::less<>> options;
  std::set<std::string, std::less<>> flags;
};

bool asks_for_help(const std::vector<std::string>& words);
// Unknown options, missing values and words that are too many are errors.
Result<Arguments> parse_arguments(const std::vector<std::string>& words, const Usage& usage);
// A whole number from 0 to `highest`, with digits only.
Result<uint64_t> parse_number(std::string_view text, uint64_t highest);

}  // namespace vw::cli

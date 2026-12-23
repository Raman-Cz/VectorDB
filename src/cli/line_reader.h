// Reads text line by line, with a limit for the length of a line.
#pragma once

#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>

#include "base/status.h"

namespace vw::cli {

class LineReader {
 public:
  explicit LineReader(std::FILE* file) : file_(file) {}
  // Without the line end. Nothing at the end of the input. The last line may miss its line end.
  Result<std::optional<std::string>> next();
  uint64_t number() const { return number_; }  // of the last line. The first one has number 1

 private:
  std::FILE* file_;
  uint64_t number_ = 0;
  std::string block_;  // read from the file and not returned yet
  size_t position_ = 0;
};

}  // namespace vw::cli

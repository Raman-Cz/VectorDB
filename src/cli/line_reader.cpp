#include "cli/line_reader.h"

#include <cerrno>
#include <cstring>

#include "base/plant.h"
#include "service/json.h"

namespace vw::cli {

Result<std::optional<std::string>> LineReader::next() {
  constexpr size_t kBlock = size_t{1} << 18;
  ++number_;
  std::string line;
  while (true) {
    const size_t end = block_.find('\n', position_);
    line.append(block_, position_, end - position_);
    if (line.size() > service::kMaxBody && !VW_PLANT("cli.line_of_any_length")) return Status(Code::kTooLarge, "line " + std::to_string(number_) + " is longer than 64 MiB");
    if (end != std::string::npos) {
      position_ = end + 1;
      return std::optional(std::move(line));
    }
    position_ = 0;
    block_.resize(kBlock);
    block_.resize(std::fread(block_.data(), 1, kBlock, file_));
    if (!block_.empty()) continue;
    if (std::ferror(file_) != 0) return Status(Code::kIoError, std::string("cannot read the input: ") + std::strerror(errno));
    if (line.empty()) return std::optional<std::string>();
    return std::optional(std::move(line));
  }
}

}  // namespace vw::cli

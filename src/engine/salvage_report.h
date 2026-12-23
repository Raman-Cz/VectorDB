// Collects what a salvage could not read.
// Promise: one line for each problem, and a limit for hostile files with millions of them.
// Design: docs/DESIGN.md section 12.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "base/status.h"

namespace vw {

// "1 row", "2 rows".
inline std::string count_of(uint64_t count, const std::string& thing) {
  return std::to_string(count) + " " + thing + (count == 1 ? "" : "s");
}
// The bytes from `begin` up to, but without, `end`.
inline std::string bytes_from(uint64_t begin, uint64_t end) {
  return "bytes " + std::to_string(begin) + " to " + std::to_string(end - 1);
}

// For the newest log. A log that was cut between two groups looks the same as one after a crash.
inline std::string no_clean_end(uint64_t last_seq) {
  return "the last log has no clean end. The database is open, or it was not closed, or the end of the file is missing. "
         "In the last case, requests after seq " + std::to_string(last_seq) + " are lost";
}

class Problems {
 public:
  // `file` is the name of the file, or another thing that has a problem. The line starts with it.
  void add(const std::string& file, const std::string& text) {
    if (++counts_[file] <= kMaxLines) lines_.push_back(file + ": " + text);
  }
  bool empty() const { return counts_.empty(); }
  // No problem, but the user must know it.
  void note(const std::string& file, const std::string& text) { notes_.push_back(file + ": " + text); }
  // Something is missing that can hold a newer version of a row, or its delete.
  void newer_data_can_be_missing() { newer_ = true; }

  // The lines of `other`, but not its notes and its remark about newer data: these are for a salvage.
  void append(Problems other) {
    other.newer_ = false;
    for (std::string& line : other.take()) lines_.push_back(std::move(line));
  }

  std::vector<std::string> take() {
    for (const auto& [file, count] : counts_) {
      if (count > kMaxLines) lines_.push_back(file + ": " + count_of(count - kMaxLines, "more problem") + " of this file");
    }
    if (newer_) {
      lines_.push_back("Because of these problems, a row can be older than its last confirmed write, and deleted rows can be back");
    }
    return std::move(lines_);
  }
  std::vector<std::string> take_notes() { return std::move(notes_); }

 private:
  static constexpr uint64_t kMaxLines = 100;  // for each file
  std::map<std::string, uint64_t> counts_;
  std::vector<std::string> lines_;
  std::vector<std::string> notes_;
  bool newer_ = false;
};

// The message of an error without the name of the file, which already starts the line.
inline std::string reason_of(const Status& status, const std::string& file) {
  const std::string& text = status.message();
  return text.starts_with(file + ": ") ? text.substr(file.size() + 2) : text;
}

}  // namespace vw

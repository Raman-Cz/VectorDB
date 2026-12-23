// What is left of a damaged segment file. Only salvage uses this: a normal open refuses the file.
// Promise: every value that this part returns was stored for this row and passed its checksum. What
// cannot be read is marked as lost. The memory is a few chunks, and the time grows with the size of
// the file only.
// Design: docs/DESIGN.md section 12. The sections are the table in segment_format.h.
//
// It does not check what the values mean, exactly like SegmentReader.
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "store/container.h"

namespace vw::store {

// `value` is empty if the row never had this part, or if it is lost.
template <class T>
struct RowPart {
  std::optional<T> value;
  bool lost = false;
  uint64_t lost_at = 0;  // the position in the file that could not be read
};

struct RowRemains {
  RowPart<std::string> id;  // without it the row is lost, and the rest was not read
  RowPart<Bytes> metadata;  // every row has it
  std::map<uint32_t, RowPart<std::string>> texts;          // by field number
  std::map<uint32_t, RowPart<std::vector<float>>> vectors;
};

// Reads small parts of one section. It keeps one chunk, so parts in rising order are cheap.
class SectionWindow {
 public:
  SectionWindow() = default;  // like a section that is missing: every read fails
  SectionWindow(const ContainerReader& file, const std::string& name);
  bool exists() const { return file_ != nullptr; }
  uint64_t length() const { return length_; }
  uint64_t failed_at() const { return start_ + failed_; }  // in the file, after a read that failed
  // False if a byte is damaged, not readable, or outside of the section.
  bool read(uint64_t offset, std::span<uint8_t> out);
  template <class T>
  std::optional<T> number(uint64_t index) {
    std::array<uint8_t, sizeof(T)> bytes{};
    if (index >= length_ / sizeof(T) || !read(index * sizeof(T), bytes)) return std::nullopt;
    ByteReader in(bytes);
    return in.get<T>();
  }

 private:
  const ContainerReader* file_ = nullptr;
  std::string name_;
  uint64_t start_ = 0;   // of the section in the file
  uint64_t length_ = 0;
  uint64_t failed_ = 0;
  ContainerReader::Range range_;  // the part of the section that was read last
  Bytes chunk_;                   // its bytes, or nothing if they are bad
};

class SegmentRemains {
  struct Token {};  // only open() can make one

 public:
  SegmentRemains(Token, ContainerReader file, std::vector<std::string> faults, uint32_t rows)
      : file_(std::move(file)), faults_(std::move(faults)), row_count_(rows) {}
  // kDamaged if nothing can be read, not even the number of rows.
  static Result<std::unique_ptr<SegmentRemains>> open(Fs& fs, const std::string& folder, const Id16& database_id,
                                                      uint64_t number);
  SegmentRemains(const SegmentRemains&) = delete;
  SegmentRemains& operator=(const SegmentRemains&) = delete;

  const std::vector<std::string>& faults() const { return faults_; }  // of header and footer
  std::vector<ContainerReader::BadPart> find_bad_parts() const { return file_.find_bad_parts(); }
  uint32_t row_count() const { return row_count_; }
  Result<Bytes> extra(const std::string& name) const;

  // Goes to row 0. `dims` holds the dimension of each vector field that the caller wants, because the
  // section with the dimensions can be damaged too. Fields without a column are left out.
  void start(const std::map<uint32_t, uint32_t>& dims, const std::vector<uint32_t>& text_fields);
  // The next row. A caller may ask row_count() times.
  RowRemains next();

 private:
  // Items of any length, one after the other: ids, metadata, texts.
  struct Items {
    SectionWindow starts;
    SectionWindow bytes;
    uint64_t end = 0;  // no later item starts before it
    RowPart<Bytes> read(uint32_t row);
  };
  struct Texts {
    Items items;
    SectionWindow present;
    RowPart<std::string> read(uint32_t row);
  };
  struct Vectors {
    SectionWindow rows;
    SectionWindow data;
    uint32_t dim = 0;
    uint32_t row_count = 0;
    bool usable = false;   // the sizes of the sections fit, and so far the row numbers too
    uint64_t slot = 0;     // the first one that can belong to the next row
    bool unknown = false;  // a damaged row number stands before this slot
    uint64_t unknown_at = 0;
    std::optional<uint32_t> last_owner;
    RowPart<std::vector<float>> read(uint32_t row);
    std::optional<uint32_t> owner_from(uint32_t row);
  };

  const ContainerReader file_;
  const std::vector<std::string> faults_;
  const uint32_t row_count_;
  uint32_t row_ = 0;  // the next one
  Items ids_;
  Items metadata_;
  std::map<uint32_t, Texts> texts_;
  std::map<uint32_t, Vectors> vectors_;
};

}  // namespace vw::store

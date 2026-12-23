// A segment whose content comes one part at a time.
#include <algorithm>

#include "store_test_segments.h"

using namespace vw;
using namespace vw::store;
using namespace vw::test;

namespace {

// Two rows with one text each. A test can make single answers wrong.
class SmallSource final : public ContentSource {
 public:
  uint32_t row_count() const override { return 2; }
  std::string_view id(uint32_t row) const override { return row == 0 ? "a" : "b"; }
  ByteSpan metadata(uint32_t) const override { return {}; }
  std::vector<uint32_t> text_fields() const override { return {3}; }
  std::optional<uint64_t> text_size(uint32_t, uint32_t) const override { return 4; }
  Result<std::string> text(uint32_t, uint32_t row) override {
    if (!text_error.ok()) return text_error;
    return row == 0 ? "text" : second_text;
  }
  std::vector<std::pair<uint32_t, uint32_t>> vector_fields() const override { return {{1, 2}}; }
  Result<VectorColumn> vectors(uint32_t) override { return column; }
  std::vector<std::string> extra_names() const override { return {"z", "a"}; }
  Status write_extra(const std::string& name, const Output& out) override {
    for (int i = 0; i < 3; ++i) VW_TRY(out(as_bytes(name)));
    return extra_error;
  }

  std::string second_text = "more";
  Status text_error;
  Status extra_error;
  VectorColumn column{2, {1}, {5, 6}};
};

Status write(Fs& fs, SmallSource& source) {
  return write_segment(must(fs.create("db/00000034.seg")), id16(1), 34, kKey, source).status();
}

}  // namespace

TEST_CASE("each part of a source arrives in the file") {
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  SmallSource source;
  REQUIRE_OK(write(fs, source));
  const auto file = must(open_sample(fs));
  CHECK(file->id(1) == "b");
  CHECK(must(file->text(3, 1)) == "more");
  CHECK(file->text_size(3, 1) == 4);
  CHECK_FALSE(file->text_size(4, 1).has_value());
  CHECK_FALSE(file->text_size(3, 2).has_value());
  CHECK(file->vectors(1)->data == std::vector<float>{5, 6});
  CHECK(as_text(must(file->extra("z"))) == "zzz");
  CHECK(as_text(must(file->extra("a"))) == "aaa");
  CHECK(file->largest_extra() == 3);
  REQUIRE_OK(file->check_all());
}

TEST_CASE("an error of the source, or an answer that contradicts another one, ends the writing") {
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  const auto status_with = [&](const std::function<void(SmallSource&)>& change) {
    SmallSource source;
    change(source);
    const Status status = write(fs, source);
    REQUIRE_OK(fs.remove("db/00000034.seg"));
    return status;
  };
  REQUIRE_OK(status_with([](SmallSource&) {}));
  CHECK_CODE(status_with([](SmallSource& s) { s.second_text = "longer"; }), Code::kDamaged);
  CHECK_CODE(status_with([](SmallSource& s) { s.second_text = "x"; }), Code::kDamaged);
  CHECK_CODE(status_with([](SmallSource& s) { s.text_error = Status(Code::kIoError, "read"); }), Code::kIoError);
  CHECK_CODE(status_with([](SmallSource& s) { s.extra_error = Status(Code::kIoError, "read"); }), Code::kIoError);
  CHECK_CODE(status_with([](SmallSource& s) { s.column.dim = 1; s.column.data = {5}; }), Code::kInvalidArgument);
  CHECK_CODE(status_with([](SmallSource& s) { s.column.rows = {2}; }), Code::kInvalidArgument);
}

TEST_CASE("positions and numbers that need several pieces are complete") {
  // One piece has 8,192 positions. The text field has gaps.
  const uint32_t rows = static_cast<uint32_t>(2 * kChunkSize / sizeof(uint64_t)) + 1;
  SegmentContent content;
  for (uint32_t row = 0; row < rows; ++row) {
    content.ids.push_back(std::to_string(row));
    content.metadata.push_back(Bytes(row % 3, static_cast<uint8_t>(row)));
    content.texts[2].push_back(row % 5 == 0 ? std::nullopt : std::optional(std::string(row % 4, 't')));
  }
  SimFs fs(1);
  REQUIRE_OK(fs.create_folder("db"));
  must(write_sample(fs, content));
  const auto file = must(open_sample(fs));
  REQUIRE(file->row_count() == rows);
  auto texts = must(file->open_texts());
  for (uint32_t row = 0; row < rows; ++row) {
    REQUIRE(file->id(row) == content.ids[row]);
    REQUIRE(std::ranges::equal(file->metadata(row), content.metadata[row]));
    REQUIRE(file->text_size(2, row) == (row % 5 == 0 ? std::nullopt : std::optional<uint64_t>(row % 4)));
    REQUIRE(must(texts.text(2, row)) == content.texts[2][row]);
  }
}

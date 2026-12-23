#include "engine/salvage_segment.h"

#include <algorithm>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include "base/plant.h"
#include "store/segment_remains.h"

namespace vw {
namespace {

using BadPart = store::ContainerReader::BadPart;

std::string describe_open_error(const Status& status, const std::string& file) {
  return status.code() == Code::kNotFound ? "the file is missing. " : "the file cannot be used: " + reason_of(status, file) + ". ";
}

// Counts what was lost, for each damaged part of the file.
class Losses {
 public:
  explicit Losses(std::vector<BadPart> parts) : parts_(std::move(parts)), counts_(parts_.size() + 1) {}

  // `what` is empty for a whole row, or it names a part of a row.
  void add(uint64_t position, const std::string& what) {
    const auto after = std::ranges::upper_bound(parts_, position, {}, &BadPart::at);
    const bool found = after != parts_.begin() && position < std::prev(after)->at + std::prev(after)->bytes;
    ++counts_[found ? static_cast<size_t>(std::prev(after) - parts_.begin()) : parts_.size()][what];
  }
  void add_wrong_value(const std::string& what) { ++counts_.back()[what]; }

  void report(const std::string& file, Problems& problems) const {
    for (size_t i = 0; i < parts_.size(); ++i) problems.add(file, name_of(parts_[i]) + ". " + describe(counts_[i]));
    if (!counts_.back().empty()) problems.add(file, "values in it do not fit together. " + describe(counts_.back()));
  }

 private:
  using Counts = std::map<std::string, uint64_t>;
  static std::string describe(const Counts& counts) {
    if (counts.empty()) return "Nothing is lost by that";
    std::string text;
    for (const auto& [what, count] : counts) {
      text += (text.empty() ? "Lost: " : ", ") + (what.empty() ? "" : what + " of ") + count_of(count, "row");
    }
    return text;
  }

  const std::vector<BadPart> parts_;  // by position
  std::vector<Counts> counts_;        // for each part, and at the end for what is in no part
};

// Puts one row together from what is left of it. The id must be there.
Row make_row(store::RowRemains remains, const store::Schema& schema, Losses& losses) {
  Row row;
  row.id = std::move(*remains.id.value);
  if (remains.metadata.lost) {
    losses.add(remains.metadata.lost_at, "the metadata");
  } else if (auto metadata = filter::read_object(*remains.metadata.value); metadata.ok()) {
    row.metadata = std::move(metadata).value();
  } else {
    losses.add_wrong_value("the metadata");
  }
  for (const store::TextField& field : schema.texts) {
    auto& part = remains.texts[field.id];
    if (part.lost) losses.add(part.lost_at, "the text " + field.name);
    if (part.value.has_value()) row.texts.emplace(field.name, std::move(*part.value));
  }
  for (const store::VectorField& field : schema.vectors) {
    auto& part = remains.vectors[field.id];
    if (part.lost) losses.add(part.lost_at, "the vector " + field.name);
    if (part.value.has_value()) row.vectors.emplace(field.name, std::move(*part.value));
  }
  return row;
}

}  // namespace

Status salvage_segment(Fs& fs, const std::string& folder, const store::Id16& database_id, const SegmentSource& source,
                       const store::Schema& schema, Problems& problems, const std::function<Status(Row)>& visit) {
  const std::string name = store::file_name(store::FileKind::kSegment, source.number);
  const std::string expected = source.row_count.has_value() ? count_of(*source.row_count - source.marks.size(), "row") : "all rows in it";
  const auto opened = store::SegmentRemains::open(fs, folder, database_id, source.number);
  if (!opened.ok()) {
    problems.add(name, describe_open_error(opened.status(), name) + "Lost: " + expected);
    return {};
  }
  store::SegmentRemains& remains = *opened.value();
  if (source.row_count.has_value() && remains.row_count() != *source.row_count && !VW_PLANT("engine.salvage_wrong_row_count")) {
    problems.add(name, "the file has " + count_of(remains.row_count(), "row") + ", but the manifest expects " + std::to_string(*source.row_count) +
                           ". So nobody can tell which rows are deleted. Lost: " + expected);
    return {};
  }
  for (const std::string& fault : remains.faults()) problems.add(name, fault);

  std::map<uint32_t, uint32_t> dims;
  std::vector<uint32_t> texts;
  for (const store::VectorField& field : schema.vectors) dims.emplace(field.id, field.dim);
  for (const store::TextField& field : schema.texts) texts.push_back(field.id);
  Losses losses(remains.find_bad_parts());
  remains.start(dims, texts);
  auto mark = source.marks.begin();
  for (uint32_t i = 0; i < remains.row_count(); ++i) {
    store::RowRemains row = remains.next();
    if (mark != source.marks.end() && *mark == i) {
      ++mark;
      continue;
    }
    if (row.id.lost) {
      if (!VW_PLANT("engine.lost_row_not_said")) losses.add(row.id.lost_at, "");
      continue;
    }
    VW_TRY(visit(make_row(std::move(row), schema, losses)));
  }
  losses.report(name, problems);
  return {};
}

std::string name_of(const BadPart& part) {
  std::string sections;
  for (const std::string& name : part.sections) sections += (sections.empty() ? "" : ", ") + name;
  return bytes_from(part.at, part.at + part.bytes) + " (" + sections + ") are damaged";
}

void report_unused_segment(Fs& fs, const std::string& folder, const store::Id16& database_id, const SegmentSource& source,
                           const std::string& collection, Problems& problems) {
  if (VW_PLANT("engine.dropped_segment_not_said")) return;
  const std::string name = store::file_name(store::FileKind::kSegment, source.number);
  const std::string nothing_lost = "Nothing is lost by that: it held only the dropped collection " + collection;
  const auto remains = store::SegmentRemains::open(fs, folder, database_id, source.number);
  if (!remains.ok()) {
    problems.add(name, describe_open_error(remains.status(), name) + nothing_lost);
    return;
  }
  for (const std::string& fault : remains.value()->faults()) problems.add(name, fault);
  for (const BadPart& part : remains.value()->find_bad_parts()) problems.add(name, name_of(part) + ". " + nothing_lost);
}

}  // namespace vw

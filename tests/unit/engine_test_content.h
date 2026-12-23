// The content of a new segment in memory, so that a test can look at it or change it before it is
// written. The engine itself never holds all of it.
#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "engine/picked_content.h"
#include "engine/segment_sections.h"

namespace vw {

// The keyword index, made in the plain way from the texts. The engine joins the indexes of the
// sources, and both must give the same bytes.
inline Bytes plain_words(const std::vector<std::optional<std::string>>& texts, const HashKey& key) {
  std::vector<text::Counted> counted;
  Bitmap present(static_cast<uint32_t>(texts.size()));
  for (const auto& text : texts) {
    if (text) present.set(static_cast<uint32_t>(counted.size()));
    counted.push_back(text ? text::count_words(*text) : text::Counted());
  }
  ByteWriter bytes;
  sections::write_bits(bytes, present);
  text::SealedText::build(counted, key).write(bytes);
  return bytes.take();
}

inline Result<store::SegmentContent> build_content(const store::Schema& schema, const std::vector<Pick>& picks,
                                                   const HashKey& key, ThreadPool& pool) {
  PickedContent source(schema, picks, pool);
  VW_TRY(source.prepare());
  store::SegmentContent content;
  for (uint32_t row = 0; row < source.row_count(); ++row) {
    content.ids.emplace_back(source.id(row));
    content.metadata.emplace_back(source.metadata(row).begin(), source.metadata(row).end());
  }
  for (const uint32_t field : source.text_fields()) {
    std::vector<std::optional<std::string>>& texts = content.texts[field];
    for (uint32_t row = 0; row < source.row_count(); ++row) {
      texts.emplace_back();
      if (!source.text_size(field, row)) continue;
      VW_ASSIGN(texts.back(), source.text(field, row));
    }
  }
  for (const auto& [field, dim] : source.vector_fields()) {
    VW_ASSIGN(content.vectors[field], source.vectors(field));
  }
  for (const std::string& name : source.extra_names()) {
    Bytes& bytes = content.extra[name];
    VW_TRY(source.write_extra(name, [&](ByteSpan piece) -> Status {
      bytes.insert(bytes.end(), piece.begin(), piece.end());
      return {};
    }));
  }
  for (const auto& [field, texts] : content.texts) {
    if (content.extra.at(sections::words(field)) != plain_words(texts, key)) return Status(Code::kInternal, "a joined index is wrong");
  }
  return content;
}

}  // namespace vw

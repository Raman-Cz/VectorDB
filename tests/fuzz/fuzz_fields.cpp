// Target "fields": the small stored forms that no index module knows.
// - "list": which fields a segment knows (sections::FieldList).
// - "bits": which rows have a text.
// - "object": the metadata of one row. An object has exactly one stored form, and a filter gives
//   the same answer on the stored form and on the object.
#include <algorithm>

#include "base/check.h"
#include "engine/segment_sections.h"
#include "fuzz_chooser.h"
#include "fuzz_sections.h"

using namespace vw;
using namespace vw::fuzz;

namespace {

void read_list(ByteSpan bytes) {
  const auto list = sections::FieldList::read(bytes);
  if (!list.ok()) return;
  ByteWriter again;
  list.value().write(again);
  VW_CHECK(std::ranges::equal(again.span(), bytes));
}

void read_bits(ByteSpan bytes) {
  ByteReader in(bytes);
  const uint32_t rows = in.get<uint16_t>();
  const auto bits = sections::read_bits(in, rows);
  if (!bits.ok()) return;
  VW_CHECK(bits->size() == rows);
  ByteWriter again;
  sections::write_bits(again, bits.value());
  VW_CHECK(std::ranges::equal(again.span(), bytes.subspan(2, again.size())));
}

void read_object(ByteSpan bytes, ByteSpan rules) {
  const auto object = filter::read_object(bytes);
  if (!object.ok()) {
    VW_CHECK(object.status().code() == Code::kDamaged);
    return;
  }
  VW_CHECK(filter::check_metadata(object.value()).ok());
  ByteWriter again;
  filter::write_object(again, object.value());
  VW_CHECK(std::ranges::equal(again.span(), bytes));

  Chooser choose(rules);
  for (int i = 0; i < 4; ++i) {
    filter::Filter rule = choose.filter();
    // Half of the rules look for a value of this object.
    if (!object->empty() && rule.op < filter::Op::kAnd && choose.one_in(2)) {
      const auto entry = std::next(object->begin(), static_cast<std::ptrdiff_t>(choose.pick(object->size() % 200 + 1) % object->size()));
      rule.field = entry->first;
      if (!rule.values.empty()) rule.values[0] = entry->second;
    }
    if (!filter::check_filter(rule).ok()) continue;
    VW_CHECK(filter::matches(rule, object.value()) == filter::matches_stored(rule, bytes));
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  Sections sections = unpack({data, size});
  const Section* rules = find(sections, "rules");
  for (const Section& section : sections) {
    if (section.name == "list") read_list(section.bytes);
    if (section.name == "bits") read_bits(section.bytes);
    if (section.name == "object") read_object(section.bytes, rules == nullptr ? ByteSpan() : ByteSpan(rules->bytes));
  }
  return 0;
}

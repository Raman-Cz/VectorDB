// Target "field_index": the bytes of the index of one declared field.
// An index that is read is exactly the one that build() makes from its values, and it finds the
// same rows as the plain check of each value.
#include <algorithm>

#include "base/check.h"
#include "fuzz_chooser.h"
#include "fuzz_sections.h"

using namespace vw;
using namespace vw::fuzz;

namespace {

using Values = std::vector<std::optional<filter::Value>>;

// One table of the stored form. See "Layout" in src/filter/field_index.cpp.
template <class GetKey>
void read_table(ByteReader& in, const GetKey& get_key, Values& values) {
  std::vector<filter::Value> keys(in.get<uint64_t>());
  for (filter::Value& key : keys) key = get_key();
  std::vector<uint32_t> ends(keys.size());
  for (uint32_t& end : ends) end = in.get<uint32_t>();
  const auto rows = in.get<uint64_t>();
  for (uint64_t i = 0, key = 0; i < rows; ++i) {
    while (i == ends[key]) ++key;
    values.at(in.get<uint32_t>()) = keys[key];
  }
}

// The value of each row, read by this file. The index passed read() before.
Values values_of(ByteSpan index, filter::FieldType type, uint32_t row_count) {
  Values values(row_count);
  ByteReader in(index.subspan(5));
  for (uint64_t nulls = in.get<uint64_t>(); nulls > 0; --nulls) values.at(in.get<uint32_t>()) = filter::Value{nullptr};
  read_table(in, [&] { return filter::Value{std::string(in.get_string(UINT32_MAX))}; }, values);
  read_table(in, [&] {
    const auto number = in.get<int64_t>();
    return type == filter::FieldType::kBool ? filter::Value{number == 1} : filter::Value{number};
  }, values);
  read_table(in, [&] { return filter::Value{in.get<double>()}; }, values);
  VW_CHECK(in.at_end());
  return values;
}

void compare(const filter::FieldIndex& index, const Values& values, const filter::Filter& rule) {
  const Bitmap found = index.find(rule);
  VW_CHECK(found.size() == values.size());
  for (uint32_t row = 0; row < values.size(); ++row) {
    filter::Object metadata;
    if (values[row]) metadata["field"] = *values[row];
    VW_CHECK(found.test(row) == filter::matches(rule, metadata));
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  Sections sections = unpack({data, size});
  const Section* params = find(sections, "params");
  const Section* bytes = find(sections, "index");
  const Section* rules = find(sections, "rules");
  if (params == nullptr || bytes == nullptr) return 0;
  ByteReader in(params->bytes);
  const auto type = static_cast<filter::FieldType>(1 + in.get<uint8_t>() % 4);
  const uint32_t row_count = in.get<uint16_t>();
  const auto index = filter::FieldIndex::read(bytes->bytes, type, row_count);
  if (!index.ok()) {
    VW_CHECK(index.status().code() == Code::kDamaged);
    return 0;
  }
  const Values values = values_of(bytes->bytes, type, row_count);
  ByteWriter again;
  const auto built = filter::FieldIndex::build(type, values);
  VW_CHECK(built.ok());
  built->write(again);
  VW_CHECK(std::ranges::equal(again.span(), bytes->bytes));

  Chooser choose(rules == nullptr ? ByteSpan() : ByteSpan(rules->bytes));
  for (int i = 0; i < 8 && (i == 0 || choose.more()); ++i) {
    filter::Filter rule;
    rule.field = "field";
    rule.op = static_cast<filter::Op>(choose.pick(9));
    const size_t wanted = rule.op == filter::Op::kExists ? 0 : (rule.op == filter::Op::kIn ? 1 + choose.pick(4) : 1);
    for (size_t left = wanted; left > 0; --left) {
      // Half of the wanted values are values of the index.
      const std::optional<filter::Value> stored = values.empty() ? std::nullopt : values[choose.raw<uint16_t>() % values.size()];
      rule.values.push_back(stored && choose.one_in(2) ? *stored : choose.value(20));
    }
    if (filter::check_filter(rule).ok()) compare(index.value(), values, rule);
  }
  return 0;
}

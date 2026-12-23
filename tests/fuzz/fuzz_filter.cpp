// Target "filter": random rows and filters. For each row, five ways must give the same answer: the
// rules of fuzz_rules.h, the plain check, the check of the stored form, and the search over all
// rows with and without field indexes.
#include "base/check.h"
#include "fuzz_chooser.h"
#include "fuzz_rules.h"

using namespace vw;
using namespace vw::fuzz;

namespace {

struct Declared {
  std::string name;
  filter::FieldType type;
};
const std::array<Declared, 4> kDeclared = {{{"tenant", filter::FieldType::kString},
                                            {"year", filter::FieldType::kInt},
                                            {"price", filter::FieldType::kFloat},
                                            {"a", filter::FieldType::kBool}}};

struct Rows {
  std::vector<filter::Object> objects;
  std::vector<Bytes> stored;
  std::map<std::string, filter::FieldIndex> indexes;
};

filter::Object make_row(Chooser& choose) {
  filter::Object row = choose.object(1);
  for (const Declared& field : kDeclared) {
    if (choose.one_in(4)) continue;
    row[field.name] = choose.value_of(field.type);
  }
  return row;
}

// Rows that check_metadata() refuses are left out.
Rows make_rows(Chooser& choose) {
  Rows rows;
  const size_t wanted = choose.pick(40);
  while (rows.objects.size() < wanted && choose.more()) {
    filter::Object row = make_row(choose);
    const Status status = filter::check_metadata(row);
    VW_CHECK(status.ok() == rules::allowed(row, 1));
    if (!status.ok()) continue;
    ByteWriter out;
    filter::write_object(out, row);
    const auto again = filter::read_object(out.span());
    VW_CHECK(again.ok() && filter::equal(filter::Value{again.value()}, filter::Value{row}));
    rows.stored.push_back(out.take());
    rows.objects.push_back(std::move(row));
  }
  for (const Declared& field : kDeclared) {
    std::vector<std::optional<filter::Value>> values;
    bool accepted = true;
    for (const filter::Object& row : rows.objects) {
      const auto value = row.find(field.name);
      values.push_back(value == row.end() ? std::nullopt : std::optional(value->second));
      accepted = accepted && (value == row.end() || filter::accepts(field.type, value->second));
    }
    auto index = filter::FieldIndex::build(field.type, values);
    VW_CHECK(index.ok() == accepted);
    if (accepted) rows.indexes.emplace(field.name, std::move(index).value());
  }
  return rows;
}

filter::FoundRows find(const Rows& rows, const filter::Filter& rule, bool with_indexes, uint32_t questions) {
  std::map<std::string, const filter::FieldIndex*> indexes;
  for (const auto& [name, index] : rows.indexes) {
    if (with_indexes) indexes[name] = &index;
  }
  uint32_t asked = 0;
  auto found = filter::find_rows(rule, static_cast<uint32_t>(rows.stored.size()), indexes,
                                 [&](uint32_t row) { return ByteSpan(rows.stored[row]); }, [&] { return ++asked > questions; });
  VW_CHECK(found.ok() && found->rows.size() == rows.stored.size());
  return std::move(found).value();
}

void compare(const Rows& rows, const filter::Filter& rule, uint32_t questions) {
  const filter::FoundRows by_index = find(rows, rule, true, UINT32_MAX);
  const filter::FoundRows by_row = find(rows, rule, false, UINT32_MAX);
  VW_CHECK(!by_index.stopped && !by_row.stopped);
  for (uint32_t row = 0; row < rows.objects.size(); ++row) {
    const bool right = rules::passes(rule, rows.objects[row]);
    VW_CHECK(filter::matches(rule, rows.objects[row]) == right);
    VW_CHECK(filter::matches_stored(rule, rows.stored[row]) == right);
    VW_CHECK(by_index.rows.test(row) == right);
    VW_CHECK(by_row.rows.test(row) == right);
  }
  // A search that is stopped returns only rows that are known to match.
  for (const bool with_indexes : {true, false}) {
    const filter::FoundRows cut = find(rows, rule, with_indexes, questions);
    if (!cut.stopped) VW_CHECK(cut.rows == by_row.rows);
    cut.rows.for_each([&](uint32_t row) { VW_CHECK(by_row.rows.test(row)); });
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  // The filters come first, so that a change of a row does not change them.
  Chooser choose({data, size});
  std::vector<filter::Filter> filters;
  for (size_t count = 1 + choose.pick(3); count > 0; --count) filters.push_back(choose.filter());
  const auto questions = static_cast<uint32_t>(choose.pick(4));
  const Rows rows = make_rows(choose);
  for (const filter::Filter& rule : filters) {
    const Status status = filter::check_filter(rule);
    VW_CHECK(status.ok() == rules::allowed(rule));
    if (status.ok()) compare(rows, rule, questions);
  }
  return 0;
}

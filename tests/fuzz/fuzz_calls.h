// Makes the arguments of random calls. Most of them are correct, and some break one rule.
#pragma once

#include <string>
#include <vector>

#include "engine/types.h"
#include "fuzz_chooser.h"

namespace vw::fuzz {

class Calls {
 public:
  explicit Calls(Chooser& choose) : choose_(choose) {}

  std::string collection() {
    if (rarely()) return bad_name();
    static const std::array<std::string, 3> kNames = {"docs", "docs", "second"};
    return choose_.any_of(kNames);
  }
  std::string vector_field() { return name_of({"v1", "v2", "v3"}); }
  std::string text_field() { return name_of({"body", "title", "v1"}); }
  std::string metadata_field() { return name_of({"tenant", "year", "price"}); }

  std::string id() {
    if (!rarely()) return "row" + std::to_string(choose_.pick(24));
    static const std::array<std::string, 8> kIds = {"", std::string(512, 'i'), std::string(513, 'i'), "a\nb", "\x7F", "\xC2\x85", "\xFF",
                                                    "\xF0\x9F\x98\x80"};
    return choose_.any_of(kIds);
  }
  std::vector<std::string> ids() {
    if (very_rarely()) return std::vector<std::string>(choose_.one_in(2) ? 10'001 : 10'000, "row1");
    std::vector<std::string> out;
    for (size_t left = choose_.pick(6); left > 0; --left) out.push_back(id());
    return out;
  }

  std::vector<float> vector(uint32_t dim) {
    if (rarely()) dim = static_cast<uint32_t>(choose_.pick(6));
    if (very_rarely()) dim = 8193;
    std::vector<float> out(dim);
    for (float& number : out) number = one_number();
    return out;
  }
  std::string text() {
    static const std::array<std::string, 8> kTexts = {"red blue", "red red green", "Blue!", "", "...", "\xE4\xB8\xAD\xE6\x96\x87", "\xC3\x89t\xC3\xA9 a", "a"};
    if (very_rarely()) return std::string((size_t{4} << 20) + choose_.pick(2), ' ');
    return rarely() ? choose_.text() : choose_.any_of(kTexts);
  }
  filter::Object metadata() {
    filter::Object out;
    if (choose_.one_in(2)) out["tenant"] = choose_.value_of(filter::FieldType::kString);
    if (choose_.one_in(2)) out["year"] = choose_.value_of(filter::FieldType::kInt);
    if (choose_.one_in(3)) out["price"] = choose_.value_of(filter::FieldType::kFloat);
    if (choose_.one_in(4)) out[choose_.text()] = choose_.value();
    return out;
  }
  // `known` gives the right dimensions.
  Row row(const std::vector<VectorFieldSpec>& known) {
    Row out;
    out.id = id();
    for (const VectorFieldSpec& field : known) {
      if (choose_.one_in(2)) out.vectors[field.name] = vector(field.dim);
    }
    if (rarely()) out.vectors[vector_field()] = vector(2);
    if (choose_.one_in(2)) out.texts["body"] = text();
    if (choose_.one_in(4)) out.texts[text_field()] = text();
    out.metadata = metadata();
    return out;
  }
  RowChange change(const std::vector<VectorFieldSpec>& known) {
    const Row parts = row(known);
    RowChange out;
    out.id = parts.id;
    for (const auto& [name, vector] : parts.vectors) out.vectors[name] = maybe(vector);
    for (const auto& [name, text] : parts.texts) out.texts[name] = maybe(text);
    for (const auto& [name, value] : parts.metadata) out.metadata[name] = maybe(value);
    return out;
  }

  VectorFieldSpec new_vector() {
    static const std::array<uint32_t, 8> kDims = {2, 3, 1, 2, 3, 0, 8192, 8193};
    VectorFieldSpec out;
    out.name = vector_field();
    out.dim = rarely() ? choose_.any_of(kDims) : 1 + static_cast<uint32_t>(choose_.pick(4));
    out.metric = static_cast<index::Metric>(rarely() ? choose_.pick(6) : 1 + choose_.pick(3));
    if (rarely()) out.model = choose_.one_in(2) ? std::string(512 + choose_.pick(2), 'm') : choose_.text();
    return out;
  }
  IndexedFieldSpec new_field() {
    return {metadata_field(), static_cast<filter::FieldType>(rarely() ? choose_.pick(7) : 1 + choose_.pick(4))};
  }
  CollectionSpec spec() {
    CollectionSpec out;
    out.name = collection();
    const size_t vectors = very_rarely() ? 15 + choose_.pick(4) : choose_.pick(3);
    for (size_t i = 0; i < vectors; ++i) {
      out.vectors.push_back(new_vector());
      if (vectors > 3) out.vectors.back().name = "many" + std::to_string(i);
    }
    if (!out.vectors.empty() && !choose_.one_in(4)) out.default_vector = out.vectors[choose_.pick(out.vectors.size())].name;
    if (rarely()) out.default_vector = vector_field();
    for (size_t left = choose_.pick(3); left > 0; --left) out.texts.push_back(text_field());
    for (size_t left = choose_.pick(3); left > 0; --left) out.fields.push_back(new_field());
    return out;
  }
  SchemaChange schema_change() {
    SchemaChange out;
    for (int count = rarely() ? 2 : 1; count > 0; --count) {
      switch (choose_.pick(5)) {
        case 0: out.add_vector = new_vector(); break;
        case 1: out.drop_vector = vector_field(); break;
        case 2: out.default_vector = vector_field(); break;
        case 3: out.add_text = text_field(); break;
        default: out.add_field = new_field(); break;
      }
    }
    out.force = out.default_vector ? choose_.one_in(2) : rarely();
    return out;
  }

  bool rarely() { return choose_.one_in(16); }
  bool very_rarely() { return choose_.one_in(200); }

 private:
  template <class T>
  std::optional<T> maybe(const T& value) {
    return choose_.one_in(4) ? std::nullopt : std::optional<T>(value);
  }
  std::string name_of(const std::array<std::string, 3>& names) { return rarely() ? bad_name() : choose_.any_of(names); }
  std::string bad_name() {
    static const std::array<std::string, 7> kNames = {"", "a b", std::string(64, 'n'), std::string(65, 'n'), "../x", "\xC3\xA9", "other"};
    return choose_.any_of(kNames);
  }
  float one_number() {
    static const std::array<float, 14> kNumbers = {1.0F, 0.0F, -1.0F, 0.5F, 2.0F, 3.0F, -0.25F, 1e18F, -1e17F, 1e-30F, 1e-45F, 3e38F,
                                                   std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()};
    return kNumbers[choose_.pick(rarely() ? kNumbers.size() : 7)];
  }

  Chooser& choose_;
};

}  // namespace vw::fuzz

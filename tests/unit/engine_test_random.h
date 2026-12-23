// Random rows, questions and histories. One seed gives one run.
#pragma once

#include <algorithm>
#include <random>

#include "engine_test_world.h"

namespace vw::test {

class Chooser {
 public:
  explicit Chooser(uint64_t seed) : random_(seed) {}
  uint32_t below(uint32_t limit) { return static_cast<uint32_t>(random_() % limit); }
  bool one_in(uint32_t n) { return below(n) == 0; }
  template <class T>
  const T& of(const std::vector<T>& items) { return items[below(static_cast<uint32_t>(items.size()))]; }

 private:
  std::mt19937_64 random_;
};

inline std::string random_id(Chooser& choose, uint32_t ids) {
  const uint32_t i = choose.below(ids);
  return i % 7 == 3 ? "\xC3\xA9" + std::to_string(i) : (i % 2 == 0 ? "Row-" : "row-") + std::to_string(i);
}

// Exact vectors: for cosine one number is 1, or four numbers are a half.
inline std::vector<float> random_vector(Chooser& choose, const store::VectorField& field) {
  std::vector<float> out(field.dim, 0.0F);
  const auto sign = [&] { return choose.one_in(3) ? -1.0F : 1.0F; };
  if (metric_of(field) != Metric::kCosine) {
    for (float& x : out) x = sign() * static_cast<float>(choose.below(4));
  } else if (choose.one_in(2)) {
    const uint32_t first = choose.below(field.dim - 3);
    for (uint32_t i = first; i < first + 4; ++i) out[i] = 0.5F * sign();
  } else {
    out[choose.below(field.dim)] = sign();
  }
  return out;
}

inline std::string random_text(Chooser& choose) {
  static const std::vector<std::string> kWords = {"red", "Red", "blue", "green", "E1234", "404", "...", "a"};
  std::string out;
  for (uint32_t i = choose.below(9); i > 0; --i) out += choose.of(kWords) + (choose.one_in(4) ? ", " : " ");
  return out;
}

inline filter::Value random_value(Chooser& choose, const std::string& field) {
  if (field == "tenant") return value(std::string(1, static_cast<char>('a' + choose.below(3))));
  if (field == "year") return value(2020 + static_cast<int>(choose.below(4)));
  switch (choose.below(7)) {
    case 0: return null_value();
    case 1: return value(choose.one_in(2));
    case 2: return value(static_cast<int>(choose.below(3)));
    case 3: return value(0.5 * choose.below(5));
    case 4: return {filter::List{value(1), value("x"), null_value()}};
    default: return value(choose.one_in(2) ? "x" : "y");
  }
}

inline const std::vector<std::string> kNames = {"tenant", "year", "tag", "lang", "nowhere"};

inline TestRow random_row(Chooser& choose, const store::Schema& schema, const std::string& id) {
  TestRow row{id, {}, {}, {}};
  for (const auto& field : schema.vectors) {
    if (!choose.one_in(4)) row.vectors[field.id] = random_vector(choose, field);
  }
  for (const auto& field : schema.texts) {
    if (!choose.one_in(3)) row.texts[field.id] = random_text(choose);
  }
  for (const std::string& name : kNames) {
    if (name == "nowhere" || choose.one_in(3)) continue;
    const bool declared = field_id(schema.fields, name) != 0;
    row.metadata[name] = declared && choose.one_in(8) ? null_value() : random_value(choose, name);
  }
  // `tag` becomes a string field later. Then only strings are allowed.
  if (field_id(schema.fields, "tag") != 0) row.metadata["tag"] = value("x");
  return row;
}

inline filter::Filter random_filter(Chooser& choose, bool declared_only = false, uint32_t depth = 0) {
  using filter::Op;
  filter::Filter f;
  if (depth < 3 && choose.one_in(2)) {
    f.op = choose.of(std::vector<Op>{Op::kAnd, Op::kOr, Op::kNot});
    for (uint32_t i = f.op == Op::kNot ? 1 : 1 + choose.below(3); i > 0; --i) {
      f.children.push_back(random_filter(choose, declared_only, depth + 1));
    }
    return f;
  }
  f.field = declared_only ? kNames[choose.below(2)] : choose.of(kNames);
  f.op = choose.of(std::vector<Op>{Op::kEq, Op::kNe, Op::kIn, Op::kLt, Op::kLte, Op::kGt, Op::kGte, Op::kExists, Op::kContains});
  if (f.op == Op::kExists) return f;
  for (uint32_t i = f.op == Op::kIn ? 1 + choose.below(3) : 1; i > 0; --i) f.values.push_back(random_value(choose, f.field));
  return f;
}

inline Include random_include(Chooser& choose) { return {choose.one_in(2), choose.one_in(2), choose.one_in(2)}; }

inline SearchRequest random_search(Chooser& choose, const store::Schema& schema) {
  SearchRequest request;
  const uint32_t kind = choose.below(3);
  if (kind != 1) {
    const store::VectorField& field = choose.of(schema.vectors);
    request.vector = random_vector(choose, field);
    if (field.id != schema.default_vector || choose.one_in(2)) request.vector_field = field.name;
  }
  if (kind != 0) {
    request.text = random_text(choose) + choose.of(std::vector<std::string>{"red", "blue", "unheard"});
    for (const auto& field : schema.texts) {
      if (choose.one_in(3)) request.text_fields.push_back(field.name);
    }
  }
  request.k = choose.one_in(4) ? 1000 : 1 + choose.below(12);
  request.exact = choose.one_in(2);
  if (!choose.one_in(3)) request.filter = random_filter(choose);
  request.include = random_include(choose);
  return request;
}

inline ListRequest random_list(Chooser& choose, const store::Schema& schema, uint32_t ids) {
  ListRequest request;
  if (choose.one_in(2)) request.filter = random_filter(choose);
  if (choose.one_in(3)) request.missing_vector = choose.of(schema.vectors).name;
  request.limit = 1 + choose.below(ids);
  if (choose.one_in(2)) request.after = random_id(choose, ids);
  request.include = random_include(choose);
  return request;
}

// Drops and adds fields. An old name can come back with a new number and another dimension.
inline store::Schema random_schema_change(Chooser& choose, const World& world) {
  store::Schema next = world.schema();
  next.version = world.seq() + 1;
  switch (choose.below(4)) {
    case 0:
      if (next.vectors.size() > 1) {
        std::erase_if(next.vectors, [&](const auto& field) { return field.id != next.default_vector; });
      }
      break;
    case 1: {
      if (next.vectors.size() > 2) break;
      const auto metric = choose.of(std::vector<Metric>{Metric::kCosine, Metric::kDot, Metric::kL2});
      const std::string name = field_id(next.vectors, "v2") == 0 ? "v2" : field_id(next.vectors, "v3") == 0 ? "v3" : "v4";
      next.vectors.push_back(vector_field(next.next_field_id++, name, 4 + choose.below(3), metric));
      break;
    }
    case 2:
      if (next.texts.size() < 4) {
        next.texts.push_back({next.next_field_id, "text" + std::to_string(next.next_field_id)});
        ++next.next_field_id;
      }
      break;
    default: {
      // Allowed only if every visible row has a string, a null or nothing in `tag`.
      const auto fits = [](const Version* v) {
        const auto tag = v->row.metadata.find("tag");
        return tag == v->row.metadata.end() || std::holds_alternative<std::string>(tag->second.data) ||
               std::holds_alternative<std::nullptr_t>(tag->second.data);
      };
      if (field_id(next.fields, "tag") != 0 || !std::ranges::all_of(world.reference.visible(world.seq()), fits)) break;
      next.fields.push_back(indexed_field(next.next_field_id++, "tag", filter::FieldType::kString));
    }
  }
  return next;
}

// One random step of a history. `ids` is how many different ids exist.
inline void random_step(Chooser& choose, World& world, uint32_t ids) {
  switch (choose.below(12)) {
    case 0: world.flush_build(); break;
    case 1: world.flush_publish(); break;
    case 2: world.merge_build(choose.below(3), 1 + choose.below(3)); break;
    case 3: world.merge_publish(); break;
    case 4: if (choose.one_in(3)) world.change_schema(random_schema_change(choose, world)); break;
    case 5:
    case 6: {
      std::set<std::string> gone;
      for (uint32_t i = choose.below(ids / 2 + 1); i > 0; --i) gone.insert(random_id(choose, ids));
      world.remove({gone.begin(), gone.end()});
      break;
    }
    default: {
      std::map<std::string, TestRow> rows;
      for (uint32_t i = 1 + choose.below(ids / 2 + 1); i > 0; --i) {
        const std::string id = random_id(choose, ids);
        rows[id] = random_row(choose, world.schema(), id);
      }
      std::vector<TestRow> list;
      for (auto& [id, row] : rows) list.push_back(std::move(row));
      world.put(list);
    }
  }
}

}  // namespace vw::test

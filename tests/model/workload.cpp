#include "model/workload.h"

#include <algorithm>
#include <bit>
#include <limits>

#include "model/model.h"

namespace vw::model {
namespace {

using filter::Filter;
using filter::Value;
using Kind = OpKind;

const std::vector<std::string> kCollections = {"docs", "notes", "x-2"};
const std::vector<std::string> kVectors = {"v1", "v2", "v3"};
const std::vector<std::string> kTexts = {"body", "title"};
const std::vector<std::string> kIds = {"a", "b", "c", "d", "e", "B", "a1", "\xC3\xA9", "\xE6\x97\xA5\xE6\x9C\xAC", "f"};
const std::vector<std::string> kKeys = {"tenant", "year", "price", "ok", "tags", "extra", "lang"};
const std::vector<std::string> kWords = {
    "error", "Error", "E1234", "404", "hello", "world", "a", "the", "caf\xC3\xA9", "CAF\xC3\x89",
    "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", "\xE6\x97\xA5", "\xE0\xA4\xB9\xE0\xA4\xBF\xE0\xA4\xA8\xE0\xA5\x8D\xE0\xA4\xA6\xE0\xA5\x80", "hello-world", "\xF0\x9F\x99\x82"};

filter::FieldType type_of_key(const std::string& key) {
  if (key == "year") return filter::FieldType::kInt;
  if (key == "price") return filter::FieldType::kFloat;
  if (key == "ok") return filter::FieldType::kBool;
  return filter::FieldType::kString;
}

class Generator {
 public:
  Generator(uint64_t seed, Shape shape) : dice_(seed * 4 + static_cast<uint64_t>(shape)), shape_(shape) {}
  Workload make();

 private:
  void add(Op op);
  Op request();
  Op background();
  Op read();
  Op fault();
  Op create();
  Op schema(const std::string& collection);
  Op put(const std::string& collection);
  Op set(const std::string& collection);
  Op search(const std::string& collection);
  void spoil(Op& op);

  CollectionSpec spec_of(const std::string& collection) const;
  std::string any_collection();
  std::string id();
  std::string rare_text() {
    std::string text = "zq";
    for (int i = 0; i < 10; ++i) text += "0123456789abcdefghijklmnopqrstuvwxyz"[dice_.pick(36)];
    return text;
  }
  std::vector<float> vector(const VectorFieldSpec& field);
  std::string text();
  Value value(const std::string& key, bool natural);
  filter::Object metadata(const CollectionSpec& spec);
  Filter filter(const std::vector<std::string>& keys, int depth);
  Row row(const CollectionSpec& spec);
  VectorFieldSpec vector_field(const std::string& name);

  Dice dice_;
  Shape shape_;
  Model world_;  // what the database holds if every request works
  std::vector<Op> ops_;
  std::vector<std::vector<float>> used_vectors_;
  bool bulk_done_ = false;
};

CollectionSpec Generator::spec_of(const std::string& collection) const {
  const ModelCollection* known = world_.find(collection);
  return known == nullptr ? CollectionSpec{} : known->spec;
}

std::string Generator::any_collection() {
  if (dice_.chance(3)) return "nowhere";
  std::vector<std::string> known;
  for (const auto& [name, collection] : world_.collections) known.push_back(name);
  return known.empty() ? dice_.from(kCollections) : dice_.from(known);
}

std::string Generator::id() { return dice_.chance(8) ? rare_text() : dice_.from(kIds); }

std::vector<float> Generator::vector(const VectorFieldSpec& field) {
  const uint64_t way = dice_.pick(10);
  std::vector<float> result;
  if (way < 2) {  // a copy of an earlier vector
    for (const std::vector<float>& used : used_vectors_) {
      if (used.size() == field.dim && dice_.chance(60)) result = used;
    }
  }
  while (result.size() < field.dim) {
    if (way < 6) {
      result.push_back(dice_.from(std::vector<float>{0, 1, -1, 2, 0.5F}));
    } else {  // rare: the last bits of every number are set
      const auto bits = static_cast<uint32_t>((dice_.pick(2) << 31) | ((126 - dice_.pick(3)) << 23) |
                                              (dice_.pick(1U << 15) << 8) | (1 + dice_.pick(255)));
      result.push_back(std::bit_cast<float>(bits));
    }
  }
  if (std::all_of(result.begin(), result.end(), [](float x) { return x == 0; })) result[0] = 1;
  if (used_vectors_.size() < 12) used_vectors_.push_back(result);
  return result;
}

std::string Generator::text() {
  if (dice_.chance(8)) return "";
  if (dice_.chance(4)) return "?! ...";
  std::string text;
  for (uint64_t left = dice_.pick(7); left > 0; --left) text += dice_.from(kWords) + (dice_.chance(20) ? ", " : " ");
  if (dice_.chance(40)) text += rare_text() + " ";
  return text + dice_.from(kWords);
}

Value Generator::value(const std::string& key, bool natural) {
  const std::string& kind = natural ? key : dice_.from(kKeys);
  if (dice_.chance(6)) return {nullptr};
  if (kind == "year") {
    if (dice_.chance(10)) return {dice_.from(std::vector<int64_t>{9007199254740993, std::numeric_limits<int64_t>::max(),
                                                                 std::numeric_limits<int64_t>::min(), 0, -1})};
    return {static_cast<int64_t>(2019 + dice_.pick(4))};
  }
  if (kind == "price") {
    if (dice_.chance(20)) return {static_cast<int64_t>(1 + dice_.pick(3))};
    return {dice_.from(std::vector<double>{1, 1.5, 2, 9007199254740992.0, 9223372036854775808.0, -0.5, 2020.0})};
  }
  if (kind == "ok") return {dice_.chance(50)};
  if (kind == "tags") {
    filter::List list;
    for (uint64_t left = dice_.pick(4); left > 0; --left) list.push_back(value(dice_.from(kKeys), false));
    return {list};
  }
  if (kind == "extra" && dice_.chance(40)) return {filter::Object{{"x", value("year", true)}, {"y", {nullptr}}}};
  return {dice_.from(std::vector<std::string>{"t1", "t2", "T1", "", "de", "2020", "caf\xC3\xA9"})};
}

filter::Object Generator::metadata(const CollectionSpec& spec) {
  filter::Object result;
  for (const std::string& key : kKeys) {
    if (dice_.chance(55)) continue;
    const bool declared = find_field(spec, key) != nullptr;
    result[key] = value(key, declared || dice_.chance(80));
    if (declared && !fits(find_field(spec, key)->type, result[key])) result.erase(key);
  }
  return result;
}

Filter Generator::filter(const std::vector<std::string>& keys, int depth) {
  using filter::Op;
  Filter result;
  if (depth < 3 && dice_.chance(30)) {
    result.op = dice_.from(std::vector<Op>{Op::kAnd, Op::kOr, Op::kNot});
    const uint64_t children = result.op == Op::kNot ? 1 : 1 + dice_.pick(3);
    while (result.children.size() < children) result.children.push_back(filter(keys, depth + 1));
    return result;
  }
  result.op = static_cast<Op>(dice_.pick(9));  // the rules with a field come first
  result.field = dice_.from(keys);
  if (result.op == Op::kExists) return result;
  const uint64_t values = result.op == Op::kIn ? 1 + dice_.pick(3) : 1;
  while (result.values.size() < values) result.values.push_back(value(result.field, dice_.chance(85)));
  if (result.op == Op::kContains) result.values = {value("tenant", true)};
  return result;
}

Row Generator::row(const CollectionSpec& spec) {
  Row result;
  result.id = id();
  for (const VectorFieldSpec& field : spec.vectors) {
    if (dice_.chance(75)) result.vectors[field.name] = vector(field);
  }
  for (const std::string& name : spec.texts) {
    if (dice_.chance(70)) result.texts[name] = text();
  }
  result.metadata = metadata(spec);
  return result;
}

VectorFieldSpec Generator::vector_field(const std::string& name) {
  VectorFieldSpec field;
  field.name = name;
  field.dim = dice_.chance(85) ? 2 + static_cast<uint32_t>(name.back() - '1') : 1 + static_cast<uint32_t>(dice_.pick(8));
  field.metric = static_cast<index::Metric>(1 + dice_.pick(3));
  if (dice_.chance(30)) field.model = "model-" + std::to_string(dice_.pick(3));
  return field;
}

Op Generator::create() {
  Op op{.kind = Kind::kCreate};
  op.spec.name = dice_.from(kCollections);
  for (const std::string& name : kVectors) {
    if (dice_.chance(60)) op.spec.vectors.push_back(vector_field(name));
  }
  if (op.spec.vectors.size() > 1 || (op.spec.vectors.size() == 1 && dice_.chance(30))) {
    op.spec.default_vector = dice_.from(op.spec.vectors).name;
  }
  for (const std::string& name : kTexts) {
    if (dice_.chance(65)) op.spec.texts.push_back(name);
  }
  for (const std::string& key : kKeys) {
    if (key != "tags" && key != "extra" && dice_.chance(50)) op.spec.fields.push_back({key, type_of_key(key)});
  }
  return op;
}

Op Generator::schema(const std::string& collection) {
  Op op{.kind = Kind::kSchema, .collection = collection};
  const std::string name = dice_.from(kVectors);
  switch (dice_.pick(7)) {
    case 0:
    case 1: op.change.add_vector = vector_field(name); break;
    case 2:
    case 3: op.change.drop_vector = name; break;
    case 4:
      op.change.default_vector = name;
      op.change.force = dice_.chance(50);
      break;
    case 5: op.change.add_text = dice_.from(kTexts); break;
    default: {
      const std::string& key = dice_.from(kKeys);
      op.change.add_field = IndexedFieldSpec{key, type_of_key(key)};
    }
  }
  return op;
}

Op Generator::put(const std::string& collection) {
  Op op{.kind = Kind::kPut, .collection = collection};
  const CollectionSpec spec = spec_of(collection);
  if (shape_ != Shape::kShort && !bulk_done_ && dice_.chance(3)) {
    bulk_done_ = true;
    for (int i = 0; i < 130; ++i) {
      op.rows.push_back(row(spec));
      op.rows.back().id = "r" + std::to_string(i);
    }
    return op;
  }
  for (uint64_t left = 1 + dice_.pick(4); left > 0; --left) op.rows.push_back(row(spec));
  if (dice_.chance(2)) op.rows.clear();
  return op;
}

Op Generator::set(const std::string& collection) {
  Op op{.kind = Kind::kSet, .collection = collection};
  const CollectionSpec spec = spec_of(collection);
  for (uint64_t left = 1 + dice_.pick(3); left > 0; --left) {
    const Row fresh = row(spec);
    RowChange change;
    change.id = fresh.id;
    for (const auto& [name, vector] : fresh.vectors) {
      if (dice_.chance(40)) change.vectors[name] = dice_.chance(40) ? std::nullopt : std::optional(vector);
    }
    for (const auto& [name, text] : fresh.texts) {
      if (dice_.chance(40)) change.texts[name] = dice_.chance(40) ? std::nullopt : std::optional(text);
    }
    for (const auto& [name, value] : fresh.metadata) {
      if (dice_.chance(60)) change.metadata[name] = dice_.chance(30) ? std::nullopt : std::optional(value);
    }
    op.changes.push_back(std::move(change));
  }
  return op;
}

Op Generator::search(const std::string& collection) {
  Op op{.kind = Kind::kSearch, .collection = collection};
  const CollectionSpec spec = spec_of(collection);
  SearchRequest& request = op.search;
  if (!spec.vectors.empty() && dice_.chance(70)) {
    const VectorFieldSpec& field = dice_.from(spec.vectors);
    request.vector = vector(field);
    if (field.name != spec.default_vector || dice_.chance(50)) request.vector_field = field.name;
  }
  if (!spec.texts.empty() && (!request.vector || dice_.chance(40))) {
    request.text = dice_.from(kWords);
    for (uint64_t left = dice_.pick(3); left > 0; --left) *request.text += " " + dice_.from(kWords);
    if (dice_.chance(40)) request.text_fields = {dice_.from(spec.texts)};
  }
  request.k = dice_.from(std::vector<uint32_t>{1, 2, 3, 5, 10, 40, 1000});
  if (dice_.chance(50)) request.filter = filter(dice_.chance(90) ? kKeys : std::vector<std::string>{"no_such", "tenant"}, 1);
  request.exact = dice_.chance(40);
  if (dice_.chance(20)) request.effort = dice_.from(std::vector<uint32_t>{10, 50, 4096});
  if (dice_.chance(10)) request.time_limit_ms = 1 + static_cast<uint32_t>(dice_.pick(12));
  request.include = {dice_.chance(40), dice_.chance(40), dice_.chance(40)};
  return op;
}

Op Generator::request() {
  if (world_.collections.empty() || (world_.collections.size() < 3 && dice_.chance(6))) return create();
  const std::string collection = any_collection();
  const uint64_t way = dice_.pick(100);
  Op op;
  if (way < 52) {
    op = put(collection);
  } else if (way < 68) {
    op = set(collection);
  } else if (way < 80) {
    op = {.kind = Kind::kRemove, .collection = collection};
    for (uint64_t left = 1 + dice_.pick(3); left > 0; --left) op.ids.push_back(id());
    const ModelCollection* known = world_.find(collection);
    if (known != nullptr && !known->rows.empty() && dice_.chance(70)) {
      op.ids.push_back(std::next(known->rows.begin(), static_cast<int64_t>(dice_.pick(known->rows.size())))->first);
    }
  } else if (way < 86) {
    op = {.kind = Kind::kRemoveWhere, .collection = collection};
    std::vector<std::string> declared;
    for (const IndexedFieldSpec& field : spec_of(collection).fields) declared.push_back(field.name);
    op.filter = filter(declared.empty() ? kKeys : declared, 1);
  } else if (way < 96) {
    op = schema(collection);
  } else {
    op = {.kind = Kind::kDrop, .collection = collection};
  }
  op.durability = dice_.chance(35) ? Durability::kOs : Durability::kDisk;
  return op;
}

Op Generator::read() {
  const std::string collection = any_collection();
  Op op{.kind = Kind::kSearch, .collection = collection};
  switch (dice_.pick(8)) {
    case 0:
      op.kind = Kind::kGet;
      for (uint64_t left = 1 + dice_.pick(4); left > 0; --left) op.ids.push_back(id());
      op.include = {dice_.chance(50), dice_.chance(50), dice_.chance(50)};
      return op;
    case 1:
    case 2: {
      op.kind = Kind::kList;
      op.list.limit = dice_.from(std::vector<uint32_t>{1, 2, 3, 7, 100});
      if (dice_.chance(50)) op.list.filter = filter(kKeys, 1);
      if (dice_.chance(50)) op.list.after = id();
      const CollectionSpec spec = spec_of(collection);
      if (!spec.vectors.empty() && dice_.chance(40)) op.list.missing_vector = dice_.from(spec.vectors).name;
      op.list.include = {dice_.chance(50), dice_.chance(50), dice_.chance(50)};
      return op;
    }
    case 3:
      op.kind = Kind::kCountWhere;
      op.filter = filter(kKeys, 1);
      return op;
    default: return search(collection);
  }
}

Op Generator::background() {
  const uint64_t way = dice_.pick(100);
  if (way < 45) return {.kind = Kind::kStep};
  if (way < 60) return {.kind = Kind::kFlush};
  if (way < 72) return {.kind = Kind::kMerge};
  if (way < 86) return {.kind = Kind::kPurge, .amount = dice_.pick(3)};
  if (way < 91) return {.kind = Kind::kBackup};
  if (way < 96) return {.kind = Kind::kDrain};
  return {.kind = Kind::kAge};
}

Op Generator::fault() {
  const uint64_t way = dice_.pick(100);
  Op op{.kind = Kind::kFault};
  op.amount = dice_.pick(12);
  if (way < 24) {
    op.fault = Fault::kPowerCut;
  } else if (way < 42) {
    op.fault = Fault::kKill;
  } else if (way < 54) {
    op.fault = Fault::kFailSync;
  } else if (way < 62) {
    op.fault = Fault::kFailChange;
  } else if (way < 71) {
    op.fault = Fault::kFailRead;
  } else if (way < 80) {
    op.fault = Fault::kLittleSpace;
    op.amount = dice_.pick(200) << 10;
  } else if (way < 88) {
    op.fault = Fault::kFullAtChange;
  } else if (way < 93) {
    op.fault = dice_.chance(50) ? Fault::kClockForward : Fault::kClockBack;
    op.amount = dice_.from(std::vector<uint64_t>{2'000, 86'400'000, 700'000'000, 40'000'000'000});
  } else {
    op.kind = Kind::kUnreadable;
  }
  return op;
}

// Breaks one rule of a legal request.
void Generator::spoil(Op& op) {
  const std::vector<std::string> bad_ids = {"", std::string(513, 'x'), "line\nbreak", "\xFF\xFE", "\xED\xA0\x80"};
  if (op.kind == Kind::kCreate) {
    op.spec.name = dice_.from(std::vector<std::string>{"", "with space", std::string(65, 'n'), "docs/..", "caf\xC3\xA9"});
  } else if (op.kind == Kind::kPut && !op.rows.empty()) {
    Row& row = op.rows.back();  // the rows before it are fine, and must not be stored
    const uint64_t way = dice_.pick(6);
    if (way == 0) row.id = dice_.from(bad_ids);
    if (way == 1) row.vectors["v9"] = {1, 2};
    if (way == 2) row.texts["none"] = "text";
    if (way == 3) row.metadata["year"] = {std::numeric_limits<double>::infinity()};
    if (way == 4) row.metadata["tenant"] = {std::string("\xC0\xAF")};
    if (way == 5 && !row.vectors.empty()) {
      std::vector<float>& vector = row.vectors.begin()->second;
      const uint64_t fault = dice_.pick(4);
      if (fault == 0) vector.push_back(1);
      if (fault == 1) vector[0] = std::numeric_limits<float>::quiet_NaN();
      if (fault == 2) vector.assign(vector.size(), 0.0F);
      if (fault == 3) vector[0] = 3e18F;
    }
  } else if (op.kind == Kind::kSearch) {
    const uint64_t way = dice_.pick(7);
    if (way == 0) op.search.k = 0;
    if (way == 1) op.search.k = 1001;
    if (way == 2) op.search.effort = dice_.chance(50) ? 9 : 4097;
    if (way == 3) op.search.text = " ?! ";
    if (way == 4) op.search.filter = Filter{};
    if (way == 5) op.search.vector = std::vector<float>(17, 1.0F);
    if (way == 6) op.search.vector_field = "v9";
    if (way == 6 && !op.search.vector) op.search.vector = std::vector<float>{1};
  } else if (op.kind == Kind::kList) {
    if (dice_.chance(50)) op.list.limit = 0;
    if (op.list.limit != 0) op.list.missing_vector = "v9";
  } else if (op.kind == Kind::kRemoveWhere) {
    op.filter = Filter{};
    if (dice_.chance(50)) *op.filter = {filter::Op::kExists, "no_such", {}, {}};
  } else if (op.kind == Kind::kRemove) {
    op.ids.push_back(dice_.from(bad_ids));
  }
}

void Generator::add(Op op) {
  op.salt = dice_.next();
  switch (op.kind) {
    case Kind::kCreate: static_cast<void>(world_.create_collection(op.spec)); break;
    case Kind::kDrop: static_cast<void>(world_.drop_collection(op.collection)); break;
    case Kind::kSchema: static_cast<void>(world_.change_schema(op.collection, op.change)); break;
    case Kind::kPut: static_cast<void>(world_.put(op.collection, op.rows)); break;
    case Kind::kSet: static_cast<void>(world_.set(op.collection, op.changes)); break;
    case Kind::kRemove: static_cast<void>(world_.remove(op.collection, op.ids)); break;
    default: break;  // a delete by filter is rare enough to ignore it here
  }
  ops_.push_back(std::move(op));
}

Workload Generator::make() {
  Workload work;
  Options& options = work.options;
  options.flush_bytes = dice_.from(std::vector<uint64_t>{2 << 10, 8 << 10, 64 << 10});
  options.log_flush_bytes = dice_.from(std::vector<uint64_t>{32 << 10, 128 << 10, 1 << 20});
  options.graph_min_rows = dice_.from(std::vector<uint32_t>{8, 40, 100'000});
  options.max_segment_rows = dice_.from(std::vector<uint32_t>{6, 50, 1000});
  options.min_free_disk = 128 << 10;
  options.min_free_for_deletes = 32 << 10;
  options.workers = 0;
  options.manual = true;
  work.tight_memory = shape_ == Shape::kPlain && dice_.chance(10);
  options.memory_budget = work.tight_memory ? 4 << 20 : 1 << 30;

  const size_t length = shape_ == Shape::kPlain ? 120 : shape_ == Shape::kMixed ? 150 : shape_ == Shape::kShort ? 14 : 25;
  add(create());
  while (ops_.size() < length) {
    const uint64_t way = dice_.pick(100);
    if (shape_ == Shape::kMixed && way < 9) {
      add(fault());
      // Most faults hit a write. One in three shall hit a purge, a merge, a flush or a backup.
      const bool full = ops_.back().fault == Fault::kLittleSpace || ops_.back().fault == Fault::kFullAtChange;
      if (dice_.chance(33)) {
        add(dice_.chance(50) ? Op{.kind = dice_.chance(50) ? Kind::kPurge : Kind::kAge, .amount = 1} : background());
      }
      if (full) {
        for (uint64_t left = 3 + dice_.pick(5); left > 0; --left) add(request());
        add({.kind = Kind::kFreeDisk});
      }
      continue;
    }
    const uint64_t reads = shape_ == Shape::kPlain ? 35 : shape_ == Shape::kMixed ? 12 : 0;
    Op op = way < 60 - reads / 2 ? request() : way < 97 - reads ? background() : way < 97 ? read() : Op{.kind = Kind::kReopen};
    if (op.kind == Kind::kReopen && dice_.chance(30)) op.kind = Kind::kCheck;
    if (dice_.chance(5)) spoil(op);
    add(std::move(op));
  }
  if (shape_ == Shape::kDamage) add({.kind = Kind::kDamage});
  work.ops = std::move(ops_);
  return work;
}

}  // namespace

uint64_t Dice::next() {  // SplitMix64
  state_ += 0x9E3779B97F4A7C15U;
  uint64_t z = state_;
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9U;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBU;
  return z ^ (z >> 31);
}

Workload make_workload(uint64_t seed, Shape shape) { return Generator(seed, shape).make(); }

}  // namespace vw::model

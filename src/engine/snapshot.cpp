#include "engine/snapshot.h"

#include <algorithm>

#include "base/plant.h"
#include "engine/matching.h"

namespace vw {

Result<const CollectionView*> Snapshot::collection(const std::string& name) const {
  const auto entry = collections.find(name);
  if (entry == collections.end()) return Status(Code::kNotFound, "there is no collection " + name);
  return entry->second.get();
}

std::optional<RowPlace> find_row(const CollectionView& view, std::string_view id, uint64_t seq) {
  for (uint32_t i = 0; i < view.sources.size(); ++i) {
    if (const std::optional<uint32_t> row = view.sources[i]->find(id, seq)) return RowPlace{i, *row};
  }
  return std::nullopt;
}

Result<Row> read_row(const CollectionView& view, RowPlace place, Include include) {
  const RowSource& source = *view.sources[place.source];
  Row out;
  out.id = source.id(place.row);
  if (include.vectors) {
    for (const store::VectorField& field : view.schema->vectors) {
      const std::span<const float> vector = source.vector(field.id, place.row);
      if (!vector.empty()) out.vectors.emplace(field.name, std::vector<float>(vector.begin(), vector.end()));
    }
  }
  if (include.texts) {
    for (const store::TextField& field : view.schema->texts) {
      VW_ASSIGN(auto text, source.text(field.id, place.row));
      if (text) out.texts.emplace(field.name, *std::move(text));
    }
  }
  if (include.metadata) {
    VW_ASSIGN(out.metadata, filter::read_object(source.metadata(place.row)));
  }
  return out;
}

namespace {

// A value in memory is much larger than in a file: a list of 1,000 nulls has 1 KB there.
uint64_t memory_of(const filter::Value& value) {
  uint64_t bytes = sizeof(value);
  if (const auto* text = std::get_if<std::string>(&value.data)) bytes += text->size();
  if (const auto* list = std::get_if<filter::List>(&value.data)) {
    for (const filter::Value& item : *list) bytes += memory_of(item);
  }
  if (const auto* object = std::get_if<filter::Object>(&value.data)) {
    for (const auto& [name, item] : *object) bytes += sizeof(name) + name.size() + memory_of(item);
  }
  return bytes;
}

uint64_t memory_of(const Row& row) {
  uint64_t bytes = sizeof(row) + row.id.size();
  for (const auto& [name, values] : row.vectors) bytes += values.size() * sizeof(float);
  for (const auto& [name, text] : row.texts) bytes += text.size();
  for (const auto& [name, value] : row.metadata) bytes += sizeof(name) + name.size() + memory_of(value);
  return bytes;
}

// Gives the rows of an answer to `take`, or collects them.
class RowsOut {
 public:
  RowsOut(const TakeRow& take, std::vector<Row>& rows) : take_(take), rows_(rows) {}
  // False: the answer ends with this row.
  bool add(Row row) {
    if (take_) return take_(std::move(row));
    full_ = !size_.add(row);
    rows_.push_back(std::move(row));
    return !full_;
  }
  bool is_full() const { return full_; }  // of the memory limit, not because `take` has enough

 private:
  const TakeRow& take_;
  std::vector<Row>& rows_;
  AnswerSize size_;
  bool full_ = false;
};

}  // namespace

bool AnswerSize::add(const Row& row) {
  bytes_ += memory_of(row);
  return bytes_ <= kMaxAnswerBytes || VW_PLANT("engine.answer_without_limit");
}

Status too_large_answer(const std::string& what) {
  return Status(Code::kTooLarge, "the answer takes more than 64 MiB. Ask for fewer " + what +
                                     ", or for fewer parts of each row");
}

Result<GetResult> get_rows(const Snapshot& snapshot, const std::string& collection,
                           const std::vector<std::string>& ids, Include include, const TakeRow& take) {
  VW_ASSIGN(const CollectionView* view, snapshot.collection(collection));
  if (ids.size() > kMaxRowsPerRequest) return Status(Code::kTooLarge, "one request can ask for at most 10,000 ids");
  for (const std::string& id : ids) VW_TRY(check_id(id));
  GetResult result;
  result.seq = snapshot.seq;
  RowsOut out(take, result.rows);
  for (const std::string& id : ids) {
    const std::optional<RowPlace> place = find_row(*view, id, snapshot.seq);
    if (!place) {
      result.missing.push_back(id);
      continue;
    }
    VW_ASSIGN(Row row, read_row(*view, *place, include));
    if (out.add(std::move(row))) continue;
    if (out.is_full()) return too_large_answer("ids");
    break;
  }
  return result;
}

namespace {

// Finds the first ids of a list behind `after`. It keeps only `size` of them at any time.
class Page {
 public:
  using Entry = std::pair<std::string_view, RowPlace>;
  Page(const std::string& after, size_t size) : after_(after), size_(size) {}

  void add(std::string_view id, RowPlace place) {
    if (id < after_ || (id == after_ && !repeat_last_)) return;
    if (entries_.size() == size_) {
      if (id >= entries_.front().first) return;
      std::pop_heap(entries_.begin(), entries_.end(), by_id);
      entries_.pop_back();
    }
    entries_.emplace_back(id, place);
    std::push_heap(entries_.begin(), entries_.end(), by_id);
  }
  // In id order. This ends the use of the object.
  std::vector<Entry> take() {
    std::sort_heap(entries_.begin(), entries_.end(), by_id);
    return std::move(entries_);
  }

 private:
  static bool by_id(const Entry& a, const Entry& b) { return a.first < b.first; }

  const std::string_view after_;
  const size_t size_;
  const bool repeat_last_ = VW_PLANT("engine.list_repeats_last_id");
  std::vector<Entry> entries_;  // a heap: the largest id is in front
};

}  // namespace

Result<ListResult> list_rows(const Snapshot& snapshot, const std::string& collection, const ListRequest& request,
                             const TakeRow& take) {
  VW_ASSIGN(const CollectionView* view, snapshot.collection(collection));
  if (request.limit == 0) return invalid("limit must be at least 1");
  if (request.limit > kMaxRowsPerRequest) return Status(Code::kTooLarge, "limit can be at most 10,000");
  uint32_t missing_vector = 0;
  if (!request.missing_vector.empty()) {
    VW_ASSIGN(const store::VectorField* field, vector_field_named(*view->schema, request.missing_vector));
    missing_vector = field->id;
  }
  VW_ASSIGN(Matching rows, match_rows(*view, snapshot.seq, request.filter, {}));

  ListResult result;
  result.seq = snapshot.seq;
  if (request.filter && !VW_PLANT("service.list_hides_a_typo")) result.unknown_fields = unknown_fields(*view, rows, *request.filter, {}).names;
  Page first_rows(request.after, size_t{request.limit} + 1);  // one more says if there is a next page
  for (uint32_t i = 0; i < view->sources.size(); ++i) {
    const RowSource& source = *view->sources[i];
    Bitmap& matching = rows.sources[i].matching;
    if (missing_vector != 0) {
      Bitmap without = source.with_vector(missing_vector, rows.sources[i].rows);
      without.flip();
      matching &= without;
    }
    result.total += matching.count();
    matching.for_each([&](uint32_t row) { first_rows.add(source.id(row), {i, row}); });
  }
  std::vector<Page::Entry> page = first_rows.take();
  RowsOut out(take, result.rows);
  bool has_next = page.size() > request.limit;
  if (has_next) page.pop_back();
  for (size_t i = 0; i < page.size(); ++i) {
    const auto& [id, place] = page[i];
    VW_ASSIGN(Row row, read_row(*view, place, request.include));
    const bool more = out.add(std::move(row));
    const bool is_last = i + 1 == page.size();
    if (!more && !is_last && !VW_PLANT("engine.short_page_is_the_last")) has_next = true;
    if ((!more || is_last) && has_next) result.next = std::string(id);
    if (!more) break;
  }
  return result;
}

Result<std::vector<RowPlace>> rows_that_match(const CollectionView& view, uint64_t seq, const filter::Filter& filter) {
  VW_TRY(filter::check_filter(filter));
  for (const std::string& field : filter::fields_of(filter)) {
    if (field_named(view.schema->fields, field) != nullptr || VW_PLANT("engine.delete_by_undeclared_field")) continue;
    return Status(Code::kNotFound, "a delete by filter can use declared fields only, and " + field +
                                       " is not declared");
  }
  VW_ASSIGN(const Matching rows, match_rows(view, seq, filter, {}));
  std::vector<RowPlace> places;
  for (uint32_t i = 0; i < rows.sources.size(); ++i) {
    rows.sources[i].matching.for_each([&](uint32_t row) { places.push_back({i, row}); });
  }
  return places;
}

}  // namespace vw

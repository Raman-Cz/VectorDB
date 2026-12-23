// A fixed view of the database, and every question that can be asked about it.
// Promise: nothing here changes the database or waits for a writer. The same snapshot gives the
// same answer, also while the committer goes on.
// Design: docs/DESIGN.md sections 8 to 11. The meaning of each call: docs/API.md sections 4 to 6.
#pragma once

#include <compare>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "engine/rows.h"
#include "engine/types.h"
#include "fs/fs.h"

namespace vw {

struct CollectionView {
  std::shared_ptr<const store::Schema> schema;
  Totals totals;  // at the seq of the snapshot
  // Memtables from new to old, then segments. A visible row is in exactly one of them.
  std::vector<std::shared_ptr<const RowSource>> sources;
};

struct Snapshot {
  uint64_t seq = 0;
  std::map<std::string, std::shared_ptr<const CollectionView>> collections;  // by name
  Result<const CollectionView*> collection(const std::string& name) const;   // kNotFound
};

// One visible row.
struct RowPlace {
  uint32_t source = 0;  // position in CollectionView::sources
  uint32_t row = 0;
  friend auto operator<=>(const RowPlace&, const RowPlace&) = default;
};
std::optional<RowPlace> find_row(const CollectionView& view, std::string_view id, uint64_t seq);
// The row as a user sees it: fields by name, and only fields of the schema. An error if a text
// cannot be read. set() also uses it.
Result<Row> read_row(const CollectionView& view, RowPlace place, Include include);

// An answer that collects its rows ends when they take more memory than this. One row always fits.
// Whoever needs more uses the form with `take`.
inline constexpr uint64_t kMaxAnswerBytes = uint64_t{64} << 20;
class AnswerSize {
 public:
  // False: with this row, the answer is too large.
  bool add(const Row& row);

 private:
  uint64_t bytes_ = 0;
};
Status too_large_answer(const std::string& what);  // kTooLarge; `what` is "ids" or "hits"

// The three calls below put their rows into the result, or give them to `take` if there is one.
// Without `take`, kTooLarge: the rows pass kMaxAnswerBytes. A list ends its page instead.
//
// One answer for each id, also if an id is repeated. An id that no row can have is just missing.
// At most 10,000 ids (else kTooLarge).
Result<GetResult> get_rows(const Snapshot& snapshot, const std::string& collection,
                           const std::vector<std::string>& ids, Include include, const TakeRow& take = {});
// `limit` is 1 to 10,000. It has no time limit. A page that ends early has at least one row, and
// `next` still is right.
Result<ListResult> list_rows(const Snapshot& snapshot, const std::string& collection, const ListRequest& request,
                             const TakeRow& take = {});
// The clock is asked only if the request has a time limit.
Result<SearchResponse> search_rows(const Snapshot& snapshot, const std::string& collection,
                                   const SearchRequest& request, Clock& clock, const TakeHit& take = {});

// For a delete by filter and its dry run: declared fields only (else kNotFound), no time limit. In no
// special order.
Result<std::vector<RowPlace>> rows_that_match(const CollectionView& view, uint64_t seq, const filter::Filter& filter);

}  // namespace vw

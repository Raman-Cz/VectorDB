// A database in plain memory. It answers every call of vw::Database from the rules of docs/API.md.
// It is slow and obvious on purpose: every search looks at every row, in 64-bit numbers.
// A Model is a value. The checker keeps one copy for each request, so it can compare a recovered
// database with "the state after the first k requests" for any k. Rows are shared, so a copy is small.
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "engine/types.h"
#include "model/rules.h"

namespace vw::model {

using RowPtr = std::shared_ptr<const Row>;  // vectors as the client sent them

struct ModelCollection {
  CollectionSpec spec;  // default_vector is always filled in if there is a vector field
  std::map<std::string, RowPtr> rows;
};

struct WriteAnswer {
  Codes errors;        // empty: the request is legal
  WriteResult counts;  // without seq, epoch and durability
  bool changed = false;
};

struct ListAnswer {
  Codes errors;
  std::vector<RowPtr> rows;
  std::optional<std::string> next;
  uint64_t total = 0;
};

// One row that a search may return.
struct Candidate {
  std::string id;
  double score = 0;
  double slack = 0;   // how far a score in 32-bit numbers may be away
  std::string twin;   // rows with the same twin text must get exactly the same score
};
struct SearchAnswer {
  Codes errors;
  std::optional<std::vector<Candidate>> by_vector;  // every matching row, best first, then by id
  std::optional<std::vector<Candidate>> by_text;
  uint64_t matches = 0;   // rows that could be in the answer
  uint64_t expected = 0;  // min(k, matches)
  uint64_t rows_without_vector = 0;
  std::vector<std::string> unknown_fields;
};

class Model {
 public:
  std::map<std::string, ModelCollection> collections;
  uint64_t seq = 0;  // of the last request; the engine chooses the numbers

  WriteAnswer create_collection(const CollectionSpec& spec);
  WriteAnswer drop_collection(const std::string& name);
  WriteAnswer change_schema(const std::string& collection, const SchemaChange& change);
  WriteAnswer put(const std::string& collection, const std::vector<Row>& rows);
  WriteAnswer set(const std::string& collection, const std::vector<RowChange>& changes);
  WriteAnswer remove(const std::string& collection, const std::vector<std::string>& ids);
  WriteAnswer remove_where(const std::string& collection, const filter::Filter& filter);

  ListAnswer list(const std::string& collection, const ListRequest& request) const;
  SearchAnswer search(const std::string& collection, const SearchRequest& request) const;

  const ModelCollection* find(const std::string& collection) const;
};

// docs/API.md section 6.
bool same_value(const filter::Value& a, const filter::Value& b);
bool passes(const filter::Filter& filter, const filter::Object& metadata);

// What the database gives back for a stored vector: the unit vector for cosine.
std::vector<float> stored_vector(const std::vector<float>& vector, index::Metric metric);

}  // namespace vw::model

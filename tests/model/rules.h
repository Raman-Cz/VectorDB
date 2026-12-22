// What makes a request illegal, written from docs/API.md only.
// Each check adds every error code that the request deserves. No code means that it is legal. If a
// request has several faults, any of their codes is a right answer.
// The model and the toy engine share these checks. Everything else exists twice.
#pragma once

#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "engine/types.h"

namespace vw::model {

using Codes = std::set<Code>;

inline constexpr size_t kRowsPerRequest = 10'000;
inline constexpr size_t kIdsPerGet = 10'000;
inline constexpr uint32_t kRowsPerPage = 10'000;
inline constexpr size_t kIdBytes = 512;
inline constexpr size_t kVectorFields = 16;
inline constexpr uint32_t kNumbersInVector = 8'192;
inline constexpr size_t kMetadataBytes = size_t{1} << 20;
inline constexpr int kMetadataDepth = 16;
inline constexpr size_t kTextBytes = size_t{4} << 20;
inline constexpr uint32_t kMaxK = 1'000;
inline constexpr int kFilterDepth = 16;
inline constexpr size_t kFilterParts = 1'024;
inline constexpr size_t kFilterValues = 10'000;

bool is_utf8(std::string_view text);

const VectorFieldSpec* find_vector(const CollectionSpec& spec, const std::string& name);
const IndexedFieldSpec* find_field(const CollectionSpec& spec, const std::string& name);
bool has_text(const CollectionSpec& spec, const std::string& name);

void check_name(const std::string& name, Codes& codes);
void check_id(const std::string& id, Codes& codes);
void check_get(const std::vector<std::string>& ids, Codes& codes);
void check_vector(std::span<const float> vector, const VectorFieldSpec& field, Codes& codes);
void check_vector_field(const VectorFieldSpec& field, Codes& codes);
void check_spec(const CollectionSpec& spec, Codes& codes);
bool fits(filter::FieldType type, const filter::Value& value);
void check_rows(const CollectionSpec& spec, const std::vector<Row>& rows, Codes& codes);
void check_changes(const CollectionSpec& spec, const std::vector<RowChange>& changes, Codes& codes);
void check_schema_change(const CollectionSpec& spec, const SchemaChange& change, Codes& codes);
void check_filter(const filter::Filter& filter, Codes& codes);
// A filter for a delete: declared fields only.
void check_delete_filter(const CollectionSpec& spec, const filter::Filter& filter, Codes& codes);
void check_search(const CollectionSpec& spec, const SearchRequest& request, Codes& codes);
void check_list(const CollectionSpec& spec, const ListRequest& request, Codes& codes);
void add_field_names(const filter::Filter& filter, std::set<std::string>& names);

}  // namespace vw::model

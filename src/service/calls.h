// The calls of docs/API.md, one function for each. Only service.cpp uses this file.
// Promise: a call reads all of its keys and refuses unknown ones before it changes anything.
#pragma once

#include <functional>
#include <optional>
#include <string>

#include "service/fields.h"
#include "service/service.h"

namespace vw::service {

struct Call {
  Database& database;
  Stopper& stopper;
  const std::string& backup_folder;
  Fields fields;
  std::string collection;                // empty for calls without one
  const std::optional<RawVectors>& vectors;
  std::optional<uint64_t> row = {};      // set while one row is read, so that an error can name it
};

using CallResult = Result<std::string>;  // the JSON of the answer

// A page of `list` ends after the row that brings it to this size. All others are an error if they
// pass kMaxAnswer. The size is the one of the JSON text.
inline constexpr size_t kFullPage = size_t{16} << 20;
inline constexpr size_t kMaxAnswer = size_t{64} << 20;
Status answer_too_large(const char* fewer);  // `fewer` says how to get fewer rows

CallResult create_collection(Call& call);
CallResult list_collections(Call& call);
CallResult show_collection(Call& call);
CallResult drop_collection(Call& call);
CallResult change_fields(Call& call);

CallResult put_rows(Call& call);
CallResult set_rows(Call& call);
CallResult delete_rows(Call& call);
CallResult get_rows(Call& call);
CallResult list_rows(Call& call);

CallResult search(Call& call);
CallResult quality(Call& call);

CallResult show_stats(Call& call);
CallResult show_health(Call& call);
CallResult flush(Call& call);
CallResult merge(Call& call);
CallResult purge(Call& call);
CallResult check(Call& call);
CallResult backup(Call& call);

// The work of `purge`, for a database that the caller describes with two functions.
CallResult purge_with(const std::function<Result<uint64_t>()>& start, const std::function<Stats()>& stats, bool wait, Stopper& stopper);
// Ok means that every deleted row up to `target` is gone from the disk. A stop is an error.
Status wait_until_purged(const std::function<Stats()>& stats, uint64_t target, Stopper& stopper);

// The common part of put_rows and Service::put_lines. After an error, `row` is the wrong row, if
// the message of the engine names one.
CallResult put_all(Database& database, const std::string& collection, std::vector<Row> rows, Durability durability,
                   std::optional<uint64_t>& row);

}  // namespace vw::service

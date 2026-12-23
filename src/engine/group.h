// From waiting calls to one group of the log.
// Promise: a call that is in a group fits the state after all calls before it, so the log never
// holds a request that cannot be applied again. A call that is refused has changed nothing.
// Design: docs/DESIGN.md section 4, steps 3 to 7.
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "engine/prepare.h"
#include "engine/request_memory.h"
#include "engine/state.h"

namespace vw {

inline constexpr uint64_t kMaxRequestBytes = uint64_t{64} << 20;
inline constexpr uint64_t kGroupBytes = uint64_t{16} << 20;  // a larger request is a group of its own

// --- What a caller's thread hands to the committer. The heavy checks are done. ---
struct PutCall {
  std::string collection;
  uint64_t version = 0;   // of the schema that the rows were prepared for
  PutRows request;
  std::vector<Words> words;
  Bytes stored;           // the request in the form of the log
  uint64_t memory = 0;    // what the memtable needs
  Reservation reserved;   // the same bytes, or nothing: then the committer asks the budget
};
struct SetCall {
  std::string collection;
  uint64_t number = 0;
  uint64_t version = 0;
  std::vector<PreparedChange> changes;  // each id once
};
struct RemoveCall {
  std::string collection;
  std::vector<std::string> ids;  // rising, each once
};
struct RemoveWhereCall {
  std::string collection;
  filter::Filter filter;
};
struct CreateCall {
  CollectionSpec spec;
};
struct DropCall {
  std::string name;
};
struct ChangeCall {
  std::string collection;
  SchemaChange change;
};
using Call = std::variant<PutCall, SetCall, RemoveCall, RemoveWhereCall, CreateCall, DropCall, ChangeCall>;

// `memory` must live until the answer.
Result<PutCall> make_put(const store::Schema& schema, std::vector<Row> rows, RequestMemory& memory);
Result<SetCall> make_set(const store::Schema& schema, std::vector<RowChange> changes, RequestMemory& memory);
Result<RemoveCall> make_remove(const std::string& collection, std::vector<std::string> ids);

// The size of a call while it waits, for the limit of the queue.
uint64_t waiting_bytes(const Call& call);
// What the row holds. In the log it takes a few bytes more.
uint64_t stored_bytes(const StoredRow& row);
// Deletes free space in the end, so they may use the last part of memory and disk.
bool is_delete(const Call& call);

// --- One group. ---
struct Entry {
  Change change;
  Reservation memory;
  WriteResult result;  // `missing` is complete; apply() gives the counts
  bool logged = true;  // false: it changes nothing, so it gets no seq and no place in the log
};

class Group {
 public:
  // `view` is the last published snapshot. It equals the state, because each group ends with a
  // publish. `free_disk` is what the disk has now.
  Group(const State& state, const Published& view, Shared& shared, uint64_t free_disk)
      : state_(state), view_(view), shared_(shared), free_disk_(free_disk) {}

  // Checks the call against everything before it, and adds it. An error refuses only this call.
  // False: the call must see this group applied first, or the group is full. The call is unchanged.
  // Finish this group, and offer the call to the next one. An empty group never answers false.
  Result<bool> offer(Call& call);

  const std::vector<Entry>& entries() const { return entries_; }
  std::vector<Entry>& entries() { return entries_; }
  ByteSpan payload() const { return payload_; }
  uint32_t logged() const;  // the number of requests in the payload
  bool memory_is_short() const { return memory_is_short_; }  // a request was refused for this reason

 private:
  struct Evaluated {
    Change change;
    WriteResult result;
    Bytes stored;
    Reservation memory;
  };
  Result<Evaluated> evaluate(PutCall& call);
  Result<Evaluated> evaluate(SetCall& call);
  Result<Evaluated> evaluate(RemoveCall& call);
  Result<Evaluated> evaluate(RemoveWhereCall& call);
  Result<Evaluated> evaluate(CreateCall& call);
  Result<Evaluated> evaluate(DropCall& call);
  Result<Evaluated> evaluate(ChangeCall& call);
  bool must_wait(const Call& call);
  Status check_disk(const Call& call, uint64_t bytes) const;
  // Refuses the request if the budget is full.
  Status reserve(uint64_t bytes, Reservation& memory);
  Result<const Collection*> collection(const std::string& name) const;
  // What this group has done to a row so far. Nothing: it did not touch the row.
  std::optional<bool> touched(uint64_t collection, const std::string& id);

  const State& state_;
  const Published& view_;
  Shared& shared_;
  const uint64_t free_disk_;
  std::vector<Entry> entries_;
  Bytes payload_;
  bool memory_is_short_ = false;
  bool closed_ = false;  // after a change of a schema nothing else fits into the group
  // Rows of the first `noted_` entries: true if the row exists after them. Most groups never ask,
  // so the map is filled only at the first question.
  std::map<uint64_t, std::map<std::string, bool, std::less<>>> rows_;
  size_t noted_ = 0;
};

}  // namespace vw

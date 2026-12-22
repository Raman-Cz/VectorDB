// Random requests from one seed: legal, illegal, and faults of the disk.
// Promise: one seed gives one list. Each entry carries its own random number (`salt`), so a list
// with some entries left out still runs in the same way. The shrinker needs this.
// There are few ids, collections and fields on purpose, so that requests collide often.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "engine/types.h"

namespace vw::model {

// A small random number generator that gives the same numbers on every machine.
class Dice {
 public:
  explicit Dice(uint64_t seed) : state_(seed) {}
  uint64_t next();
  uint64_t pick(uint64_t bound) { return bound <= 1 ? 0 : next() % bound; }  // 0 .. bound - 1
  bool chance(uint64_t percent) { return pick(100) < percent; }
  template <class T>
  const T& from(const std::vector<T>& items) {
    return items[pick(items.size())];
  }

 private:
  uint64_t state_;
};

enum class OpKind {
  kCreate, kDrop, kSchema, kPut, kSet, kRemove, kRemoveWhere,  // change data
  kCountWhere, kGet, kList, kSearch, kCheck,                   // read
  kFlush, kMerge, kPurge, kBackup, kStep, kDrain,              // background work
  kAge,         // the clock moves past the purge age, and all work that is due then runs
  kReopen,      // close and open
  kFault,       // `fault` happens after `amount` more disk operations, writes or syncs
  kFreeDisk,    // ends a full disk
  kUnreadable,  // close, make one file unreadable, open, make it readable, open
  kDamage,      // close or crash, then change bits until an open succeeds; ends the run
};
enum class Fault { kPowerCut, kKill, kFailChange, kFailSync, kFailRead, kLittleSpace, kFullAtChange, kClockForward, kClockBack };

struct Op {
  OpKind kind = OpKind::kCheck;
  uint64_t salt = 0;
  std::string collection = {};
  CollectionSpec spec = {};
  SchemaChange change = {};
  std::vector<Row> rows = {};
  std::vector<RowChange> changes = {};
  std::vector<std::string> ids = {};
  std::optional<filter::Filter> filter = {};
  ListRequest list = {};
  SearchRequest search = {};
  Include include = {};
  Durability durability = Durability::kDisk;
  Fault fault = Fault::kPowerCut;
  uint64_t amount = 0;
};
std::string describe(const Op& op);
void spoil(Op& op, Dice& dice);  // breaks one rule of a legal request
std::string describe(const filter::Value& value);
std::string describe(const Row& row);
// At most `limit` bytes. Control characters and bytes that are not UTF-8 are shown as \xNN.
std::string printable(const std::string& text, size_t limit);

enum class Shape {
  kPlain,   // 120 entries, no faults
  kShort,   // about 14 entries, for a crash at every single disk operation
  kMixed,   // 150 entries with every kind of fault
  kDamage,  // about 25 entries, then damaged files
};

struct Workload {
  Options options;
  bool tight_memory = false;  // writes may be refused for lack of memory
  std::vector<Op> ops;
};
Workload make_workload(uint64_t seed, Shape shape);

// Rare marks: bytes that appear only if a file holds exactly this row. The purge check needs them.
bool is_rare(const std::string& text);
bool is_rare(const std::vector<float>& vector);

}  // namespace vw::model

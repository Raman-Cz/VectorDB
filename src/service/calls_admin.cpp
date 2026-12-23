// The calls for collections and for the operation of the database (docs/API.md sections 2 and 7).
#include <algorithm>

#include "base/plant.h"
#include "engine/catalog.h"
#include "service/calls.h"
#include "service/json_writer.h"
#include "service/schema_json.h"

namespace vw::service {
namespace {

// Changes the schema. We ask for the epoch first: it stays the same while the database is open, and
// after the change, no error may hide that it happened.
CallResult change(const Call& call, const std::string& name, const std::function<Result<uint64_t>()>& run) {
  VW_ASSIGN(const Stats stats, stats_of(call.database));
  VW_ASSIGN(const uint64_t seq, run());
  JsonWriter out;
  out.begin_object();
  out.member("name", name);
  out.member("seq", seq);
  out.member("epoch", stats.epoch);
  out.end_object();
  return out.take();
}

std::string one_number(const char* name, uint64_t number) {
  JsonWriter out;
  out.begin_object();
  out.member(name, number);
  out.end_object();
  return out.take();
}

void write_recovery(JsonWriter& out, const RecoveryReport& report) {
  out.begin_object();
  out.member("replayed_requests", report.replayed_requests);
  out.member("dropped_bytes", report.dropped_bytes);
  if (!report.dropped_file.empty()) {
    out.member("dropped_file", report.dropped_file);
    out.member("dropped_at", report.dropped_at);
  }
  out.member("removed_orphans", report.removed_orphans);
  out.member("damaged_graphs", report.damaged_graphs);
  out.end_object();
}

void write_numbers(JsonWriter& out, const CollectionStats& stats) {
  out.begin_object();
  out.member("rows", stats.rows);
  out.member("deleted_rows", stats.deleted_rows);
  out.member("segments", stats.segments);
  out.member("graphs", stats.graphs);
  out.member("untrusted_graphs", stats.untrusted_graphs);
  out.key("rows_with_vector");
  out.begin_object();
  for (const auto& [name, rows] : stats.rows_with_vector) out.member(name, rows);
  out.end_object();
  out.end_object();
}

// A process keeps its open files when somebody deletes or replaces their folder. The engine goes on, and
// confirms rows that no later open finds. Only a look at the folder shows it. Another error, for example
// too many open files, proves nothing about the folder.
bool folder_is_gone(const Call& call) {
  if (VW_PLANT("service.lost_folder_is_ready")) return false;
  const Result<std::vector<std::string>> names = call.env.fs.list(call.database.folder());
  if (!names.ok()) return names.status().code() == Code::kNotFound;
  return std::ranges::find(names.value(), "LOCK") == names->end();
}

void write_purge(JsonWriter& out, const Stats& stats) {
  if (stats.purge_target == 0) return out.null();
  const bool done = stats.purged_seq >= stats.purge_target;
  // Without writes, no purge ends.
  const std::string& error = stats.read_only && !done ? stats.read_only_reason : stats.purge_error;
  const bool failed = !error.empty() && !VW_PLANT("service.purge_error_is_hidden");
  out.begin_object();
  out.member("target_seq", stats.purge_target);
  out.member("done", done);
  out.key("error");
  if (failed) {
    out.value(error);
  } else {
    out.null();
  }
  out.member("tries_again", failed && !stats.read_only);
  out.end_object();
}

struct State {
  const char* name;
  std::string reason;  // empty if all is well
};
State state_of(const Call& call, const Stats& stats) {
  if (folder_is_gone(call)) {
    return {"folder_gone", "the folder " + call.database.folder() + " was deleted, moved or replaced. The program still has its files open, but new writes are lost when it ends"};
  }
  if (stats.read_only) return {"read_only", stats.read_only_reason};
  return {"ready", ""};
}

}  // namespace

CallResult create_collection(Call& call) {
  VW_ASSIGN(const CollectionSpec spec, read_spec(call.fields));
  VW_TRY(call.fields.finish());
  return change(call, spec.name, [&] { return call.database.create_collection(spec); });
}

CallResult list_collections(Call& call) {
  VW_TRY(call.fields.finish());
  VW_ASSIGN(const Stats stats, stats_of(call.database));
  JsonWriter out(call.memory);
  out.begin_object();
  out.key("collections");
  out.begin_list();
  for (const auto& [name, collection] : stats.collections) write_spec(out, collection.spec);
  out.end_list();
  out.end_object();
  return finish(out, "Or ask for one collection");
}

CallResult show_collection(Call& call) {
  VW_TRY(call.fields.finish());
  VW_ASSIGN(const CollectionSpec spec, spec_of(call.database, call.collection));
  JsonWriter out(call.memory);
  write_spec(out, spec);
  return finish(out, "");
}

CallResult drop_collection(Call& call) {
  VW_TRY(call.fields.finish());
  return change(call, call.collection, [&] { return call.database.drop_collection(call.collection); });
}

CallResult change_fields(Call& call) {
  VW_ASSIGN(const SchemaChange wanted, read_change(call.fields));
  VW_TRY(call.fields.finish());
  return change(call, call.collection, [&] { return call.database.change_schema(call.collection, wanted); });
}

CallResult show_stats(Call& call) {
  VW_TRY(call.fields.finish());
  VW_ASSIGN(const Stats stats, stats_of(call.database));
  const State state = state_of(call, stats);
  JsonWriter out;
  out.begin_object();
  out.member("state", state.name);
  if (!state.reason.empty()) out.member("reason", state.reason);
  out.member("seq", stats.seq);
  out.member("durable_seq", VW_PLANT("service.every_write_is_durable") ? stats.seq : stats.durable_seq);
  out.member("flushed_seq", stats.flushed_seq);
  out.member("purged_seq", stats.purged_seq);
  out.member("epoch", stats.epoch);
  out.key("recovery");
  write_recovery(out, stats.recovery);
  out.key("memory");
  out.begin_object();
  out.member("used", stats.memory_used);
  out.member("budget", stats.memory_budget);
  out.member("waiting_memtables", stats.waiting_memtables);
  out.end_object();
  out.key("job_error");
  if (stats.job_error.empty()) {
    out.null();
  } else {
    out.value(stats.job_error);
  }
  out.key("purge");
  write_purge(out, stats);
  out.member("old_files", stats.old_files);
  out.key("collections");
  out.begin_object();
  for (const auto& [name, collection] : stats.collections) {
    out.key(name);
    write_numbers(out, collection);
  }
  out.end_object();
  out.end_object();
  return out.take();
}

CallResult show_health(Call& call) {
  VW_TRY(call.fields.finish());
  VW_ASSIGN(const Stats stats, stats_of(call.database));
  JsonWriter out;
  out.begin_object();
  out.member("state", state_of(call, stats).name);  // without the reason: nobody needs a key for this call
  out.end_object();
  return out.take();
}

CallResult flush(Call& call) {
  VW_TRY(call.fields.finish());
  VW_ASSIGN(const uint64_t seq, call.database.flush());
  return one_number("seq", seq);
}

CallResult merge(Call& call) {
  VW_TRY(call.fields.finish());
  VW_TRY(call.database.merge());
  return std::string("{}");
}

Status wait_until_purged(const std::function<Stats()>& stats, uint64_t target, Stopper& stopper) {
  constexpr uint32_t kPauseMs = 20;
  while (true) {
    const Stats now = stats();
    if (now.purged_seq >= target) return {};
    if (now.read_only) return {Code::kReadOnly, "the purge cannot finish: " + now.read_only_reason};
    // An answer without an error would mean that the rows are gone from the disk.
    if (stopper.wait_ms(kPauseMs)) {
      if (VW_PLANT("service.stopped_purge_is_done")) return {};
      return {Code::kOutcomeUnknown, "the program stops, and the purge up to seq " + std::to_string(target) +
                                         " is not complete. Start it again after the next open"};
    }
  }
}

CallResult purge_with(const std::function<Result<uint64_t>()>& start, const std::function<Stats()>& stats, bool wait, Stopper& stopper) {
  if (!wait || VW_PLANT("service.purge_never_waits")) {
    VW_ASSIGN(const uint64_t target, start());
    return one_number("target_seq", target);
  }
  // We ask for the place first. After an error, no purge has started.
  const Place place(stopper.waiting_purges);
  if (!place.taken() && !VW_PLANT("service.every_purge_may_wait")) {
    return Status(Code::kResourceExhausted, std::to_string(stopper.waiting_purges.count()) + " purges wait already. Nothing changed. Start this one without 'wait' and ask GET /v1/stats until 'purged_seq' reaches 'target_seq'");
  }
  VW_ASSIGN(const uint64_t target, start());
  VW_TRY(wait_until_purged(stats, target, stopper));
  return one_number("target_seq", target);
}

CallResult purge(Call& call) {
  bool wait = false;
  VW_TRY(call.fields.read("wait", wait));
  VW_TRY(call.fields.finish());
  return purge_with([&] { return call.database.purge(); }, [&] { return call.database.stats(); }, wait, call.stopper);
}

CallResult check(Call& call) {
  VW_TRY(call.fields.finish());
  const Status status = call.database.check();
  if (!VW_PLANT("service.check_hides_the_damage")) VW_TRY(status);
  return std::string(R"({"ok":true})");
}

CallResult backup(Call& call) {
  std::string name;
  VW_TRY(call.fields.require("name", name));
  VW_TRY(call.fields.finish());
  if (call.backup_folder.empty()) return invalid("there is no folder for backups. Name one with --backup-dir when you start the server");
  // The rule for names has no dot and no slash, so the backup cannot leave its folder.
  if (!VW_PLANT("service.backup_name_not_checked")) VW_TRY(check_name(name, "backup"));
  const std::string folder = join_path(call.backup_folder, name);
  VW_TRY(call.database.backup(folder));
  JsonWriter out;
  out.begin_object();
  out.member("name", name);
  out.member("folder", folder);
  out.end_object();
  return out.take();
}

}  // namespace vw::service

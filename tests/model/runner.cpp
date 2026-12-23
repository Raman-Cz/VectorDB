// Sends the requests and compares the answers. judge.cpp decides which errors are right.
#include "model/runner.h"

#include <algorithm>

namespace vw::model {
namespace {

WriteAnswer apply(Model& model, const Op& op) {
  switch (op.kind) {
    case OpKind::kCreate: return model.create_collection(op.spec);
    case OpKind::kDrop: return model.drop_collection(op.collection);
    case OpKind::kSchema: return model.change_schema(op.collection, op.change);
    case OpKind::kPut: return model.put(op.collection, op.rows);
    case OpKind::kSet: return model.set(op.collection, op.changes);
    case OpKind::kRemove: return model.remove(op.collection, op.ids);
    default: return model.remove_where(op.collection, *op.filter);
  }
}

// Changes of the schema have no level in the interface. They must reach the disk (question 1).
Result<WriteResult> with_seq(const Result<uint64_t>& seq, uint64_t epoch) {
  if (!seq.ok()) return seq.status();
  WriteResult result;
  result.seq = seq.value();
  result.epoch = epoch;
  return result;
}

Result<WriteResult> send(Database& db, const Op& op, uint64_t epoch) {
  switch (op.kind) {
    case OpKind::kCreate: return with_seq(db.create_collection(op.spec), epoch);
    case OpKind::kDrop: return with_seq(db.drop_collection(op.collection), epoch);
    case OpKind::kSchema: return with_seq(db.change_schema(op.collection, op.change), epoch);
    case OpKind::kPut: return db.put(op.collection, op.rows, op.durability);
    case OpKind::kSet: return db.set(op.collection, op.changes, op.durability);
    case OpKind::kRemove: return db.remove(op.collection, op.ids, op.durability);
    default: return db.remove_where(op.collection, *op.filter, op.durability);
  }
}

bool has_level(const Op& op) {
  return op.kind != OpKind::kCreate && op.kind != OpKind::kDrop && op.kind != OpKind::kSchema;
}

// It may use the space that is kept for deletes.
bool frees_space(const Op& op) {
  return op.kind == OpKind::kRemove || op.kind == OpKind::kRemoveWhere || op.kind == OpKind::kDrop;
}

}  // namespace

Runner::Runner(const RunConfig& config, const Workload& workload)
    : config_(config),
      work_(workload),
      disk_(config.seed * 1'000'003 + config.disk_seed),
      fs_(disk_),
      random_(config.seed),
      env_{fs_, clock_, random_},
      options_(workload.options) {
  options_.manual = !config.threads;
  points_.emplace_back();
}

// A failed run can leave the database in any state. Nothing may be written any more.
Runner::~Runner() {
  if (!disk_.stopped()) disk_.crash_at(disk_.operations() + 1);
  db_.reset();
}

void Runner::add_point(Model next, bool changed) {
  Point point;
  point.proof = disk_safe_;
  if (changed) {
    point.died = died_between(now(), next);
    remember_versions(now(), next);
  }
  point.state = std::move(next);
  points_.push_back(std::move(point));
}

void Runner::write(const Op& op) {
  Model next = now();
  const WriteAnswer want = apply(next, op);
  const bool legal = !read_only_ && want.errors.empty() && want.changed;
  const bool two_wait = db_->stats().waiting_memtables >= 2;
  const Result<uint64_t> space = disk_.free_space(kFolder);
  const uint64_t free = space.ok() ? space.value() : 0;
  static_cast<void>(fs_.take_free_answer());
  const Result<WriteResult> got = send(*db_, op, last_epoch_);
  const std::optional<uint64_t> engine_saw = fs_.take_free_answer();
  note(got.ok() ? "ok, seq " + std::to_string(got.value().seq) : got.status().to_string());
  if (legal && !disk_.stopped() && !failed_in_this_call() && !config_.threads) {  // docs/DESIGN.md section 4, "Full disk"
    if (two_wait) {
      // The current memtable may still have space, and nobody outside can see that.
      counters_.add(got.ok() ? "write accepted, two memtables wait" : "write refused, two memtables wait");
    } else if (frees_space(op) && free > options_.min_free_for_deletes + (48 << 10)) {
      require(got.ok(), "a delete or a drop was refused although its reserved space is free: " + got.status().to_string());
      if (free < options_.min_free_disk) counters_.add("delete accepted, disk almost full");
    } else if (!frees_space(op) && fs_.full()) {
      // The space of removed files comes back late, so only the number that the engine got counts.
      require(!got.ok() || engine_saw, "a write did not ask for the free space");
      require(!got.ok() || *engine_saw >= options_.min_free_disk, "the write was accepted although the free space is below the limit");
      if (!got.ok()) counters_.add("write refused, disk almost full");
    }
  }
  require(disk_.stopped() || db_->stats().waiting_memtables <= 2, "more than two sealed memtables wait");
  judge_write(op, want, std::move(next), got);
}

void Runner::judge_write(const Op& op, const WriteAnswer& want, Model next, const Result<WriteResult>& got) {
  if (!got.ok()) {
    // Such a request is refused before anybody looks at the state or at the disk. Only a change of
    // the schema needs the rows for this.
    const bool wrong = want.errors.contains(Code::kInvalidArgument) || want.errors.contains(Code::kTooLarge);
    if (wrong && op.kind != OpKind::kSchema && !want.errors.contains(got.status().code())) {
      fail("a wrong request answered " + got.status().to_string() + ", but it should answer " + text_of(want.errors));
    }
    judge_error(got.status(), want.errors, "the write");
    if (got.status().code() == Code::kOutcomeUnknown) {
      require(want.errors.empty(), "an illegal request got outcome_unknown");
      counters_.add("outcome_unknown");
      unknown_ = std::move(next);
      answered_unknown_ = true;
    }
    return;
  }
  const WriteResult& result = got.value();
  require(want.errors.empty(), "the request was accepted, but it should answer " + text_of(want.errors));
  require(!read_only_ || !want.changed, "a read-only database accepted a write");
  const auto same = [&](uint64_t want_count, uint64_t got_count, const std::string& name) {
    require(want_count == got_count, name + " is " + std::to_string(got_count) + ", not " + std::to_string(want_count));
  };
  same(want.counts.inserted, result.inserted, "inserted");
  same(want.counts.replaced, result.replaced, "replaced");
  same(want.counts.changed, result.changed, "changed");
  same(want.counts.deleted, result.deleted, "deleted");
  const std::vector<std::string>& missing = result.missing;
  require(want.counts.missing.size() == missing.size() &&
              std::is_permutation(missing.begin(), missing.end(), want.counts.missing.begin()),
          "`missing` is wrong");
  same(last_epoch_, result.epoch, "epoch");
  require(result.durability == Durability::kDisk || op.durability == Durability::kOs || !has_level(op),
          "a `disk` write reached only `os`");
  if (!want.changed) {  // docs/API.md section 3
    require(result.seq == now().seq, "a write without a change got seq " + std::to_string(result.seq) + ", not the current one");
    const std::vector<DiskEvent> events = fs_.events_since(call_start_);
    // A `disk` write may save the earlier `os` writes. The toy engine then writes its whole state again.
    const bool only_log = op.durability == Durability::kDisk;
    const bool logged = std::any_of(events.begin(), events.end(), [&](const DiskEvent& event) {
      const bool counts = !only_log || event.path.ends_with(".wal");
      return counts && event.verb == Verb::kWrite && event.offset > 0;  // at 0 it could be the header of a new log
    });
    require(!logged || config_.threads, "a write without a change was logged");
    if (result.durability == Durability::kDisk) disk_safe_ = points_.size() - 1;  // also the `os` writes before it
    return counters_.add("a write without a change");
  }
  require(result.seq > now().seq, "seq " + std::to_string(result.seq) + " was given out before");
  next.seq = result.seq;
  add_point(std::move(next), true);
  counters_.add(result.durability == Durability::kDisk ? "write on disk" : "write in the OS cache");
  if (result.durability == Durability::kDisk) disk_safe_ = points_.size() - 1;
}

void Runner::read(const Op& op) {
  const size_t events = fs_.event_count();
  const ModelCollection* collection = now().find(op.collection);
  switch (op.kind) {
    case OpKind::kGet: {
      const Result<GetResult> got = db_->get(op.collection, op.ids, op.include);
      Codes want;
      if (collection == nullptr) want.insert(Code::kNotFound);
      check_get(op.ids, want);
      if (!got.ok()) return judge_error(got.status(), want, "get");
      require(want.empty(), "get worked, but it should answer " + text_of(want));
      size_t row = 0;
      size_t missing = 0;
      for (const std::string& id : op.ids) {
        const auto stored = collection->rows.find(id);
        if (stored == collection->rows.end()) {
          require(missing < got->missing.size() && got->missing[missing++] == id, "get: `missing` lacks " + id);
        } else {
          require(row < got->rows.size(), "get: row " + id + " is missing");
          require_same(difference_in_row(*stored->second, collection->spec, op.include, got->rows[row++]), "get");
        }
      }
      require(row == got->rows.size() && missing == got->missing.size(), "get returned too much");
      require(got->seq == now().seq, "get: seq is wrong");
      break;
    }
    case OpKind::kList: {
      const ListAnswer want = now().list(op.collection, op.list);
      const Result<ListResult> got = db_->list(op.collection, op.list);
      if (!got.ok()) return judge_error(got.status(), want.errors, "list");
      require(want.errors.empty(), "list worked, but it should answer " + text_of(want.errors));
      require_same(difference_in_list(want, op.list, collection->spec, got.value()), "list");
      require(got->seq == now().seq, "list: seq is wrong");
      break;
    }
    case OpKind::kCountWhere: {
      Model copy = now();
      const WriteAnswer want = copy.remove_where(op.collection, *op.filter);
      const Result<uint64_t> got = db_->count_where(op.collection, *op.filter);
      if (!got.ok()) return judge_error(got.status(), want.errors, "count_where");
      require(want.errors.empty(), "count_where worked, but it should answer " + text_of(want.errors));
      require(got.value() == want.counts.deleted, "count_where is " + std::to_string(got.value()) + ", not " +
                                                      std::to_string(want.counts.deleted));
      break;
    }
    case OpKind::kCheck: {
      const Status got = db_->check();
      // After a failed sync the disk itself has lost bytes, and check() may say so.
      if (!got.ok() && !may_be_read_only_) judge_error(got, {}, "check() of a healthy database");
      break;
    }
    default: {
      const SearchAnswer want = now().search(op.collection, op.search);
      const uint64_t start = clock_.now();
      clock_.set_cost(op.search.time_limit_ms > 0 ? 1 : 0, op.salt % 4 == 0 ? 3'600'000 : 0);
      const Result<SearchResponse> got = db_->search(op.collection, op.search);
      clock_.set_cost(0, 0);
      if (!got.ok()) return judge_error(got.status(), want.errors, "search");
      require(want.errors.empty(), "search worked, but it should answer " + text_of(want.errors));
      require_same(difference_in_search(want, op.search, *collection, got.value()), "search");
      require(!got->stopped_early || clock_.passed_since(start) >= op.search.time_limit_ms, "search stopped before its time limit");
      require(got->seq == now().seq, "search: seq is wrong");
      counters_.add(got->stopped_early ? "search stopped early" : got->exact ? "exact search" : "graph search");
      if (op.search.vector && op.search.text) counters_.add("hybrid search");
    }
  }
  require(config_.threads || !fs_.changed_since(events), "a read changed the disk");
}

bool Runner::one_step(Step step) {
  const Status status = db_->run_step(step);
  note("  step " + std::to_string(static_cast<int>(step)) + ": " + (status.ok() ? "ok" : status.to_string()));
  if (!status.ok()) {
    judge_error(status, {}, "a step of background work");
  } else if (step == Step::kLogSync) {
    disk_safe_ = points_.size() - 1;
  } else if (step == Step::kSeal) {
    confirm_all();
  } else if (step != Step::kFlushBuild && step != Step::kMergeBuild) {
    // docs/DESIGN.md section 6, "Publishing", step 4. A result may also be discarded without a sync.
    const std::vector<DiskEvent> events = fs_.events_since(call_start_);
    if (std::any_of(events.begin(), events.end(), [](const DiskEvent& e) { return e.verb == Verb::kRename; })) confirm_all();
  }
  after_call();
  return status.ok();
}

// Runs background work until nothing is left but syncs. False: a fault has stopped it.
bool Runner::drain(Dice& dice) {
  const uint64_t session = session_;
  for (int count = 0; session == session_ && !read_only_; ++count) {
    std::vector<Step> steps = db_->possible_steps();
    std::erase_if(steps, [](Step step) { return step == Step::kLogSync || step == Step::kSeal; });
    if (steps.empty()) return !troubled() && !may_be_read_only_ && !disturbed_;
    if (count >= 500 && troubled()) return false;  // it tries again until the disk has space
    require(count < 500, "the background work does not end");
    call_start_ = fs_.event_count();
    if (!one_step(dice.from(steps))) return false;
  }
  return false;
}

void Runner::work(const Op& op) {
  Dice dice(op.salt);
  disturbed_ = false;  // new work must not suffer from an old failure
  const uint64_t session = session_;
  const auto judge = [&](const Status& status, const std::string& what) {
    note(what + ": " + (status.ok() ? "ok" : status.to_string()));
    if (!status.ok()) judge_error(status, {}, what);
    return status.ok();
  };
  switch (op.kind) {
    case OpKind::kStep: {
      const std::vector<Step> steps = db_->possible_steps();
      if (!steps.empty()) one_step(dice.from(steps));
      return;
    }
    case OpKind::kDrain: drain(dice); return;
    case OpKind::kMerge: judge(db_->merge(), "merge"); return;
    case OpKind::kFlush:
    case OpKind::kPurge: {
      const bool purge = op.kind == OpKind::kPurge;
      const Result<uint64_t> got = purge ? db_->purge() : db_->flush();
      if (!judge(got.status(), purge ? "purge" : "flush")) return;
      require(got.value() == now().seq, "it answered seq " + std::to_string(got.value()) + ", not " + std::to_string(now().seq));
      // A flush answers when it is done. A purge only starts: it promises nothing before purged_seq says so.
      if (!purge) {
        require(config_.threads || disk_.stopped() || db_->stats().flushed_seq >= got.value(), "flushed_seq is too low after a flush");
        if (!disk_.stopped()) confirm_all();
      }
      if (!purge || op.amount == 0 || config_.threads) return;
      after_call();
      if (session != session_ || !drain(dice)) return;
      require(db_->stats().purged_seq >= got.value(), "all work is done, but the purge is not");
      for (const auto& [name, collection] : db_->stats().collections) {
        require(collection.deleted_rows == 0, "deleted rows are left after a purge");
      }
      return;
    }
    default: {  // kAge
      const uint64_t seq = now().seq;
      // An engine may measure the age with the wall clock, because the log holds only this one.
      clock_.advance(options_.purge_age_ms + 1 + turned_back_ms_);
      if (!judge(db_->flush().status(), "flush")) return;
      after_call();
      if (session != session_ || read_only_ || !judge(db_->merge(), "merge")) return;
      after_call();
      if (session != session_ || config_.threads || !drain(dice)) return;
      check_purged(seq, "after the purge age");
      counters_.add("purge age passed");
    }
  }
}

void Runner::execute(const Op& op) {
  Dice dice(op.salt);
  if (watchdog_) watchdog_->next_call();
  call_start_ = fs_.event_count();
  const uint64_t session = session_;
  switch (op.kind) {
    case OpKind::kCreate:
    case OpKind::kDrop:
    case OpKind::kSchema:
    case OpKind::kPut:
    case OpKind::kSet:
    case OpKind::kRemove:
    case OpKind::kRemoveWhere: write(op); break;
    case OpKind::kCountWhere:
    case OpKind::kGet:
    case OpKind::kList:
    case OpKind::kSearch:
    case OpKind::kCheck: read(op); break;
    case OpKind::kFlush:
    case OpKind::kMerge:
    case OpKind::kPurge:
    case OpKind::kStep:
    case OpKind::kDrain:
    case OpKind::kAge: work(op); break;
    case OpKind::kBackup: backup(op); break;
    case OpKind::kReopen: reopen(dice); break;
    case OpKind::kUnreadable: one_unreadable_file(dice); break;
    case OpKind::kDamage: damage_files(dice); break;
    case OpKind::kFreeDisk:
      fs_.disarm();
      fs_.empty_disk();
      was_full_ = false;
      clock_.advance(2000);  // the engine may wait one second before it tries a flush again
      if (!read_only_) work(Op{.kind = OpKind::kFlush});
      break;
    case OpKind::kFault:
      if (op.fault == Fault::kPowerCut || op.fault == Fault::kKill) {
        crash_kind_ = op.fault;
        disk_.crash_at(disk_.operations() + 1 + op.amount);
      }
      if (op.fault == Fault::kFailChange) fs_.fail_change_after(op.amount);
      if (op.fault == Fault::kFailSync) fs_.fail_sync_after(op.amount);
      if (op.fault == Fault::kFailRead) fs_.fail_read_after(op.amount);
      if (op.fault == Fault::kLittleSpace) fs_.set_free(op.amount);
      if (op.fault == Fault::kFullAtChange) fs_.fill_at_change_after(op.amount);
      if (op.fault == Fault::kClockForward) clock_.jump_wall(static_cast<int64_t>(op.amount));
      if (op.fault == Fault::kClockBack) {
        clock_.jump_wall(-static_cast<int64_t>(op.amount));
        turned_back_ms_ += op.amount;
      }
      if (op.fault == Fault::kClockForward || op.fault == Fault::kClockBack) counters_.add("wall clock moved");
      return;
  }
  if (ended_) return;
  if (session == session_) after_call();
  if (ended_) return;
  const bool often = config_.shape == Shape::kPlain || dice.chance(20);
  if (often && config_.crash_at == 0) {
    must_be_right([&] {
      require_same(difference_in_state(now(), read_state(*db_, false)), "the state after this request is wrong");
    });
  }
  if (read_only_ && ++calls_while_read_only_ > 3) {
    counters_.add("reopen of a read-only database");
    reopen(dice);
  }
}

// After all requests: the database must still accept writes, close, open, and be complete.
void Runner::finish() {
  Dice dice(config_.seed);
  fs_.disarm();
  fs_.empty_disk();
  if (config_.crash_at == 0) disk_.crash_at(0);
  // With threads, a step that met a fault can still run. After a close and an open, nothing is left of it.
  if (may_be_read_only_ || (config_.threads && fs_.failed_since(session_start_))) reopen(dice);
  was_full_ = false;
  work(Op{.kind = OpKind::kFlush});  // two waiting memtables would refuse the writes
  after_call();
  Op create{.kind = OpKind::kCreate};
  create.spec.name = "probe";
  create.spec.vectors = {{"v", 2, index::Metric::kL2, ""}};
  create.spec.texts = {"t"};
  Op put{.kind = OpKind::kPut, .collection = "probe"};
  put.rows = {{"p", {{"v", {1, 2}}}, {{"t", "last words"}}, {{"n", {int64_t{1}}}}}};
  for (const Op& op : {create, put, put}) {
    note("# " + describe(op));
    const uint64_t before = now().seq;
    write(op);
    // The planned crash of a short run can still come here, and take the new collection with it.
    const bool excused = disk_.stopped() || (op.kind == OpKind::kPut && now().find("probe") == nullptr);
    require(excused || now().seq > before, "the database does not accept new writes: " + answers_.back());
    after_call();
  }
  must_be_right([&] {
    require_same(difference_in_state(now(), read_state(*db_, false)), "the state after the last write is wrong");
    verify_answers(false);
  });
  reopen(dice);
  counters_.add("runs to the end");
}

}  // namespace vw::model

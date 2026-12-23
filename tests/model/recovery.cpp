// Crashes, reopens, unreadable files and damaged bytes.
#include <algorithm>

#include "model/runner.h"
#include "model/words.h"

namespace vw::model {
namespace {

const std::set<Code> kReadFaults = {Code::kDamaged, Code::kIoError};

// The aimed faults are for the engine's own work, not for the questions of the checker.
class Pause {
 public:
  explicit Pause(WatchFs& fs) : fs_(fs) { fs_.pause(true); }
  ~Pause() { fs_.pause(false); }
  Pause(const Pause&) = delete;
  Pause& operator=(const Pause&) = delete;

 private:
  WatchFs& fs_;
};

}  // namespace

// Reads all rows page by page. After damage, a refusal to read is a right answer.
Dump Runner::read_state(Database& database, bool damaged) {
  const Pause pause(fs_);
  Dump dump;
  dump.stats = database.stats();
  for (const auto& [name, stats] : dump.stats.collections) {
    Dump::Part& part = dump.collections[name];
    part.stats = stats;
    for (const bool texts : {true, false}) {
      ListRequest request;
      request.limit = 50;
      request.include = {true, texts, true};
      part.rows.clear();
      Status status;
      while (true) {
        Result<ListResult> page = database.list(name, request);
        status = page.status();
        if (!page.ok()) break;
        for (Row& row : page->rows) {
          require(part.rows.empty() || part.rows.back().id < row.id, "list: rows are not in id order");
          part.rows.push_back(std::move(row));
        }
        if (!page->next) break;
        require(!part.rows.empty() && *page->next == part.rows.back().id && !page->rows.empty(), "list: `next` is wrong");
        request.after = *page->next;
      }
      if (status.ok()) break;
      require(damaged && kReadFaults.contains(status.code()), "list failed: " + status.to_string());
      (texts ? part.texts_unreadable : part.rows_unreadable) = true;
    }
  }
  return dump;
}

// Every live row must be found by an exact search, and by a word of its text.
void Runner::verify_answers(bool damaged) {
  const Pause pause(fs_);
  for (const auto& [name, collection] : now().collections) {
    std::vector<SearchRequest> requests;
    for (const VectorFieldSpec& field : collection.spec.vectors) {
      SearchRequest request;
      request.vector = std::vector<float>(field.dim, 1.0F);
      request.vector_field = field.name;
      for (const auto& [id, row] : collection.rows) {
        if (row->vectors.contains(field.name)) request.vector = row->vectors.at(field.name);
      }
      requests.push_back(std::move(request));
    }
    for (const std::string& field : collection.spec.texts) {
      std::string words = "error";
      for (const auto& [id, row] : collection.rows) {
        if (row->texts.contains(field) && words.size() < 300) words += " " + row->texts.at(field);
      }
      requests.emplace_back();
      requests.back().text = words;
      requests.back().text_fields = {field};
    }
    for (SearchRequest& request : requests) {
      request.k = kMaxK;
      request.exact = true;
      const SearchAnswer want = now().search(name, request);
      const Result<SearchResponse> got = db_->search(name, request);
      if (!got.ok() && damaged && kReadFaults.contains(got.status().code())) continue;
      require(got.ok(), "an exact search failed: " + got.status().to_string());
      require_same(difference_in_search(want, request, collection, got.value()), "search for every row in " + name);
    }
  }
}

// Finds the request after which the recovered state stood, and goes on from there.
void Runner::settle(size_t floor, bool damaged, const std::string& what) {
  const Dump dump = read_state(*db_, damaged);
  const Stats& stats = dump.stats;
  if (session_ == 0) points_.back().state.seq = stats.seq;  // a new database chooses its first seq
  const size_t last = points_.size() - 1;
  const auto same_as = [&](const Model& state) { return difference_in_state(state, dump).empty(); };
  std::optional<size_t> found;
  for (size_t i = last + 1; i-- > floor && !found;) {
    if (points_[i].state.seq == stats.seq && same_as(points_[i].state)) found = i;
  }
  const bool unknown_happened = !found && unknown_ && stats.seq > now().seq && same_as(*unknown_);
  if (!found && !unknown_happened) {
    std::string text = what + ": the state fits no request that may be the last one.";
    int shown = 0;
    for (size_t i = last + 1; i-- > 0 && shown < 2;) {
      if (!same_as(points_[i].state)) continue;
      ++shown;
      text += "\n  It is the state after seq " + std::to_string(points_[i].state.seq) + ", and stats() says seq " +
              std::to_string(stats.seq) + ". Confirmed: up to seq " + std::to_string(points_[floor].state.seq) + ".";
    }
    fail(text + "\n  Compared with the newest state (seq " + std::to_string(now().seq) + "): " +
         difference_in_state(now(), dump) + "\n  Compared with the oldest allowed state (seq " +
         std::to_string(points_[floor].state.seq) + "): " + difference_in_state(points_[floor].state, dump));
  }
  if (unknown_) counters_.add(unknown_happened ? "unknown request survived" : "unknown request vanished");
  if (unknown_happened) {
    unknown_->seq = stats.seq;
    add_point(std::move(*unknown_), true);
    found = last + 1;
  } else if (*found < last) {
    counters_.add(damaged ? "unproven write dropped after damage" : "unconfirmed write lost");
  }
  for (size_t i = 1; i <= *found; ++i) {
    for (const std::string& mark : points_[i].died) dead_marks_[mark] = points_[i].state.seq;
  }
  points_ = {Point{std::move(points_[*found].state), 0, {}}};
  unknown_.reset();
  disk_safe_ = proven_ = 0;
  must_be_read_only_ = may_be_read_only_ = read_only_ = sync_failed_ = was_full_ = disturbed_ = false;
  broken_logs_.clear();
  calls_while_read_only_ = 0;
  events_seen_ = call_start_ = session_start_ = fs_.event_count();
  ++session_;
  note(what + ": open, seq " + std::to_string(stats.seq) + ", epoch " + std::to_string(stats.epoch));

  require(stats.epoch > last_epoch_, "the epoch did not rise: " + std::to_string(stats.epoch));
  last_epoch_ = stats.epoch;
  // With threads, a fault that was planned for the open can hit the first background work instead.
  if (config_.threads && stats.read_only && fs_.failed_since(open_start_)) may_be_read_only_ = read_only_ = true;
  require(!stats.read_only || read_only_, "a fresh database is read-only");
  require(stats.durable_seq == stats.seq, "the recovered state is not durable: durable_seq " + std::to_string(stats.durable_seq));
  require(stats.purged_seq >= purged_seq_, "purged_seq went down");
  purged_seq_ = stats.purged_seq;
  if (stats.recovery.dropped_bytes > 0) counters_.add("torn end dropped");
  if (stats.recovery.replayed_requests > 0) counters_.add("requests replayed");
  if (stats.recovery.removed_orphans > 0) counters_.add("orphan files removed");
  must_be_right([&] {
    if (damaged) return verify_answers(true);
    const size_t events = fs_.event_count();
    const Status checked = db_->check();
    require(checked.ok(), "check() after " + what + ": " + checked.to_string());
    require(config_.threads || !fs_.changed_since(events), "check() changed the disk");
    verify_answers(false);
    if (purged_seq_ > 0) check_purged(purged_seq_, "after " + what);
  });
}

void Runner::cut(bool power) {
  if (power) {
    disk_.power_cut();
    if (folder_at_risk_) folder_lost_ = !disk_.list(kFolder).ok();
    folder_at_risk_ = false;  // what is still there is safe now
  } else {
    disk_.process_kill();
  }
  fs_.disarm();
  fs_.empty_disk();
}

// docs/DESIGN.md section 7: the sync of the folder above a new `db` fails. The next sync would say
// ok, but the name would not be safe. So open() must remove the new folder. Only a third fault, a
// crash or a failure before the folder is gone, may leave it.
void Runner::judge_new_folder(size_t first_event) {
  size_t failed = 0;  // the event behind the failed sync
  bool removed = false;
  bool disturbed = false;
  const std::vector<DiskEvent> events = fs_.events_since(first_event);
  for (size_t i = 0; i < events.size(); ++i) {
    const DiskEvent& event = events[i];
    const bool good = event.result == Code::kOk;
    if (event.verb == Verb::kCreateFolder && event.path == kFolder && good) folder_at_risk_ = false;  // a new name
    if (event.verb == Verb::kSyncFolder && event.path == parent_folder(kFolder) && !good && !event.stopped) {
      failed = i + 1;
    } else if (failed > 0) {
      removed = removed || (event.verb == Verb::kRemoveFolder && event.path == kFolder && good);
      disturbed = disturbed || !good;
    }
  }
  if (failed == 0) return;
  require(removed || disturbed, "open() keeps the new folder although the sync of its parent folder failed");
  counters_.add(removed ? "new folder removed after a failed sync of its parent" : "new folder left behind by two faults");
  folder_at_risk_ = !removed;
}

// Opens the database. Crashes and faults may come on the way, but the last try must work.
void Runner::open_through_faults(bool power, Dice& dice) {
  const bool waits_for_crash = config_.crash_at > 0 && !crashed_;
  const uint64_t way = dice.pick(100);
  int planned = waits_for_crash ? 0 : way < 45 ? 0 : way < 80 ? 1 : way < 95 ? 2 : 3;
  if (config_.crash_again_at > 0 && !waits_for_crash) planned = session_ > 1 ? 0 : 1;
  std::string what = power ? "reopen after a power cut" : "reopen";
  int crashes = 0;
  const auto crashed_while_opening = [&] {
    const bool by_config = config_.crash_at > 0 && !crashed_;
    const bool power_now = by_config ? config_.crash == Fault::kPowerCut : dice.chance(50);
    crashed_ = crashed_ || by_config;
    counters_.add("crash during an open");
    if (++crashes == 3) counters_.add("three crashes in a row");
    note(std::string("== crash during the open: ") + (power_now ? "power cut" : "process killed"));
    cut(power_now);
    power = power || power_now;
    what = "reopen after a crash during the open";
  };
  for (int round = 0;; ++round) {
    require(round < 10, "the database does not open");
    const size_t events = fs_.event_count();
    const bool plan = round < planned;
    const uint64_t kind = config_.shape == Shape::kMixed ? dice.pick(12) : 0;
    if (folder_lost_ && session_ > 0) {
      counters_.add("database lost by three faults in a row");
      throw Finished{};
    }
    if (plan && kind < 8) {
      const uint64_t at = config_.crash_again_at > 0 ? config_.crash_again_at : 1 + dice.pick(20);
      disk_.crash_at(disk_.operations() + at);
    } else if (plan && kind == 8) {
      fs_.fail_sync_after(dice.pick(session_ == 0 ? 2 : 6));  // the very first sync has a rule of its own
    } else if (plan && kind < 10) {
      fs_.fail_read_after(dice.pick(12));
    } else if (plan) {
      fs_.set_free(dice.pick(24) << 10);
    }
    if (plan && config_.shape == Shape::kMixed && dice.chance(20)) {  // and a second fault in the same open
      if (dice.chance(50)) fs_.fail_sync_after(dice.pick(6));
      if (dice.chance(50)) fs_.fail_read_after(dice.pick(12));
      if (dice.chance(30)) fs_.fill_at_change_after(dice.pick(12));
      counters_.add("several faults in one open");
    }
    open_start_ = events;
    Result<std::shared_ptr<Database>> opened = Database::open(env_, kFolder, options_);
    judge_new_folder(events);
    if (disk_.stopped()) {
      if (opened.ok()) opened.value().reset();
      crashed_while_opening();
      continue;
    }
    if (plan && !waits_for_crash) disk_.crash_at(0);
    const bool faulty = fs_.full() || fs_.failed_since(events);
    if (opened.ok()) {
      db_ = std::move(opened).value();
      fs_.disarm();
      fs_.empty_disk();
      const uint64_t session = session_;
      try {
        return settle(crash_floor(power), false, what);
      } catch (const Mismatch&) {
        // A thread of the engine reached the planned crash before the state could be read.
        if (!config_.threads || !disk_.stopped() || session_ != session) throw;
      }
      db_.reset();
      crashed_while_opening();
      continue;
    }
    require(faulty, "open() refuses without damage: " + opened.status().to_string());
    const std::vector<DiskEvent> all = fs_.events_since(events);
    const bool only_read = std::all_of(all.begin(), all.end(), [](const DiskEvent& event) {
      return event.result == Code::kOk || event.verb == Verb::kRead;
    });
    counters_.add(fs_.full() ? "open failed on a full disk" : only_read ? "open failed after a failed read" : "open failed after a failed sync");
    fs_.disarm();
    fs_.empty_disk();
  }
}

void Runner::crash(Fault how, Dice& dice) {
  for (bool again = false;; again = true) {
    const bool power = again ? dice.chance(50) : how == Fault::kPowerCut;
    counters_.add(again ? "second recovery" : power ? "power cut" : "process killed");
    note(power ? "== power cut" : "== process killed");
    if (!disk_.stopped()) disk_.crash_at(disk_.operations() + 1);
    db_.reset();  // the disk has stopped, so the old engine can change nothing any more
    cut(power);
    open_through_faults(power, dice);
    if (again || !dice.chance(config_.shape == Shape::kShort ? 100 : 30)) return;
  }
}

Runner::Down Runner::shut_down(Dice& dice) {
  if (dice.chance(50) && !may_be_read_only_) {
    call_start_ = fs_.event_count();
    const Status closed = db_->close();
    check_events();
    if (closed.ok() && !disk_.stopped()) {
      confirm_all();
      db_.reset();
      disk_.crash_at(0);
      fs_.disarm();
      fs_.empty_disk();
      return {true, false};
    }
  }
  if (!disk_.stopped()) disk_.crash_at(disk_.operations() + 1);
  db_.reset();
  const bool power = dice.chance(50);
  cut(power);
  return {false, power};
}

void Runner::reopen(Dice& dice) {
  if (may_be_read_only_ && dice.chance(40)) return crash(dice.chance(50) ? Fault::kPowerCut : Fault::kKill, dice);
  call_start_ = fs_.event_count();
  const Status closed = db_->close();
  note("close: " + (closed.ok() ? "ok" : closed.to_string()));
  check_events();
  if (disk_.stopped()) {
    if (config_.crash_at > 0) crashed_ = true;
    return crash(crash_kind_, dice);
  }
  const bool clean = closed.ok() && !may_be_read_only_;
  require(closed.ok() || troubled() || may_be_read_only_, "close failed: " + closed.to_string());
  if (clean) confirm_all();
  for (const auto& [name, collection] : now().collections) {
    require(!db_->get(name, {"a"}, {}).ok(), "a closed database still answers");
  }
  db_.reset();
  const uint64_t cuts = counters_.of("crash during an open");
  open_through_faults(false, dice);
  if (clean && counters_.of("crash during an open") == cuts) {
    counters_.add("clean reopen");
    require(db_->stats().recovery.dropped_bytes == 0, "bytes were dropped after a clean close");
  }
}

std::vector<std::string> Runner::data_files() const {
  std::vector<std::string> files;
  for (const auto& [path, bytes] : files_in(kFolder)) {
    if (!bytes.empty()) files.push_back(path);
  }
  return files;
}

// The database is open. A read gives an error or the right answer.
void Runner::read_with_unreadable_file(Dice& dice) {
  const std::vector<std::string> files = data_files();
  if (files.empty() || may_be_read_only_) return;
  const std::string file = dice.from(files);
  disk_.set_unreadable(file, true);
  note("reads with an unreadable " + file);
  must_be_right([&] {
    require_same(difference_in_state(now(), read_state(*db_, true)), "the state with an unreadable " + file);
    verify_answers(true);
  });
  disk_.set_unreadable(file, false);
  must_be_right([&] {
    require_same(difference_in_state(now(), read_state(*db_, false)), "the state after " + file + " was unreadable");
  });
  counters_.add("reads with an unreadable file");
}

void Runner::one_unreadable_file(Dice& dice) {
  if (dice.chance(35)) return read_with_unreadable_file(dice);
  const Down down = shut_down(dice);
  const std::vector<std::string> files = data_files();
  if (!files.empty()) {
    const std::string file = dice.from(files);
    disk_.set_unreadable(file, true);
    const size_t events = fs_.event_count();
    Result<std::shared_ptr<Database>> opened = Database::open(env_, kFolder, options_);
    note("open with an unreadable " + file + ": " + opened.status().to_string());
    if (opened.ok()) {
      counters_.add("opened with an unreadable file");
      db_ = std::move(opened).value();
      settle(crash_floor(down.power), true, "open with an unreadable file");
      static_cast<void>(db_->close().ok());
      db_.reset();
    } else {
      counters_.add("refusal: unreadable file");
      require(kReadFaults.contains(opened.status().code()), "wrong code for an unreadable file: " + opened.status().to_string());
      require(!fs_.changed_since(events), "a refused open changed the disk");
    }
    disk_.set_unreadable(file, false);
  }
  open_through_faults(down.power, dice);
}

size_t Runner::damage_floor(bool power) const {
  const size_t sure = crash_floor(power);
  size_t floor = std::min(proven_, sure);
  for (size_t i = 0; i <= sure; ++i) floor = std::max(floor, points_[i].proof);
  return floor;
}

void Runner::damage_files(Dice& dice) {
  const Down down = shut_down(dice);
  const size_t floor = down.clean ? points_.size() - 1 : damage_floor(down.power);
  bool salvaged = false;
  for (int round = 0; round < 20; ++round) {
    const std::vector<std::string> files = data_files();
    if (files.empty()) break;
    const std::string file = dice.from(files);
    const Bytes before = *disk_.content(file);
    const uint64_t at = dice.pick(before.size());
    if (dice.chance(75)) {
      disk_.flip_bit(file, at * 8 + dice.pick(8));
    } else {  // one lost sector
      disk_.overwrite(file, at / 512 * 512, Bytes(std::min<uint64_t>(512, before.size() - at / 512 * 512), uint8_t{0}));
    }
    const Bytes after = *disk_.content(file);
    if (after == before) continue;
    const std::string what = "open with damage in " + file + " near byte " + std::to_string(at);
    const size_t events = fs_.event_count();
    Result<std::shared_ptr<Database>> opened = Database::open(env_, kFolder, options_);
    note(what + ": " + opened.status().to_string());
    if (opened.ok()) {
      counters_.add("opened despite damage");
      db_ = std::move(opened).value();
      settle(floor, true, what);
      const std::optional<Bytes> now_there = disk_.content(file);
      if (file.ends_with(".seg") && now_there == after) {
        require(!db_->check().ok(), "check() does not see the damage in " + file);
      }
      ended_ = true;
      return;
    }
    counters_.add("refusal: damage");
    require(opened.status().code() == Code::kDamaged, what + ": wrong code " + opened.status().to_string());
    require(!fs_.changed_since(events), "a refused open changed the disk");
    if (!salvaged) salvage_damaged();
    salvaged = true;
    disk_.overwrite(file, 0, before);
  }
  open_through_faults(down.power, dice);  // the damage is gone, so everything must be there again
}

void Runner::salvage_damaged() {
  const std::map<std::string, Bytes> before = files_in(kFolder);
  const std::string target = "salvaged";
  const Result<SalvageReport> report = salvage(env_, kFolder, target);
  if (!report.ok() && report.status().code() == Code::kInvalidArgument) return counters_.add("skipped: salvage");
  require(report.ok(), "salvage failed: " + report.status().to_string());
  require(files_in(kFolder) == before, "salvage changed the source");
  require(!report->problems.empty(), "salvage names no problem, but the database could not be opened");
  const Result<std::shared_ptr<Database>> copy = Database::open(env_, target, options_);
  require(copy.ok(), "the salvaged copy does not open: " + copy.status().to_string());
  uint64_t rows = 0;
  for (const auto& [name, part] : read_state(*copy.value(), false).collections) {
    for (const Row& row : part.rows) {
      ++rows;
      const auto is_version = [&](bool parts) {
        return std::any_of(versions_.begin(), versions_.end(), [&](const auto& version) {
          Row stored = *version.second;
          if (parts) {  // salvage leaves out what it cannot read, and its report says so
            std::erase_if(stored.vectors, [&](const auto& item) { return !row.vectors.contains(item.first); });
            std::erase_if(stored.texts, [&](const auto& item) { return !row.texts.contains(item.first); });
            std::erase_if(stored.metadata, [&](const auto& item) { return !row.metadata.contains(item.first); });
          }
          return difference_in_row(stored, version.first, {true, true, true}, row).empty();
        });
      };
      const bool whole = is_version(false);
      const bool known = whole || is_version(true);
      if (!whole && known) counters_.add("salvaged a part of a row");
      require(known, "salvage invented a row: " + describe(row));
    }
  }
  require(rows == report->rows, "salvage reports " + std::to_string(report->rows) + " rows, but the copy has " + std::to_string(rows));
  counters_.add("salvage");
  if (rows > 0) counters_.add("salvaged rows", rows);
}

}  // namespace vw::model

// A small engine around the log, for random and crash tests. It follows DESIGN.md sections 4 to 7
// as far as they concern the log: groups, syncs, seals, rotation, flushes and opens. It also keeps
// the reference: what was written where, and what was confirmed.
#pragma once

#include <algorithm>
#include <map>
#include <set>

#include "base/plant.h"
#include "wal_test_log.h"

namespace vw::test {

// What the manifest says about the log. A publish is one atomic step here.
struct LogState {
  uint64_t oldest = 0;
  uint64_t first_group = 1;
  uint64_t safe_group = 0;
  uint64_t epoch = 0;
  uint64_t next_file = 1;
};

struct WrittenGroup {
  uint64_t durable;
  uint64_t at;
  Bytes bytes;  // header and payload, without the zeros
};
struct WrittenHeader {
  uint64_t number;
  uint64_t epoch;
  uint64_t first_group;
  Bytes bytes;
};
struct WrittenFile {
  uint64_t epoch;
  uint64_t first_group;
  std::vector<WrittenGroup> groups;
};

inline uint64_t highest_log(SimFs& fs) {
  uint64_t highest = 0;
  for (const std::string& name : must(fs.list("db"))) highest = std::max(highest, wal::log_number(name));
  return highest;
}

class LogEngine {
 public:
  LogEngine(SimFs& disk, uint64_t seed) : fs(disk), random_(seed) {}

  SimFs& fs;
  LogState manifest;
  // By number. A number is used again only if a power cut took the name away, and then the file
  // before never held a group.
  std::map<uint64_t, WrittenFile> files;
  std::vector<WrittenHeader> headers;  // every header that was ever written, oldest first
  std::vector<Bytes> history;  // payload of group i + 1; a seal is empty
  uint64_t confirmed = 0;      // the highest group that a good sync has covered
  bool stopped = true;         // after an error the engine must be opened again
  uint64_t next_file = 1;

  uint64_t pick(uint64_t bound) { return random_() % bound; }

  void append() {
    if (stopped) return;
    const Bytes payload = make_payload();
    const uint64_t time = pick(1000);
    note_group({1, manifest_epoch_of_log(), log_->next_group(), history.size(), durable_, time}, payload);
    keep(log_->append(1, history.size() - 1, time, payload).status());
  }
  void sync() {
    if (stopped) return;
    const uint64_t complete = history.size();
    if (keep(log_->sync())) confirmed = durable_ = complete;
  }
  void seal() {
    if (stopped) return;
    const bool needed = !last_is_seal_;
    if (needed) note_group({0, manifest_epoch_of_log(), log_->next_group(), history.size() + 1, history.size(), 7}, {});
    if (keep(log_->seal(history.size(), 7)) && needed) confirmed = durable_ = history.size();
  }
  void rotate() {
    if (stopped) return;
    // Step 1 of a rotation. Sometimes the engine forgets it, and then the log must refuse.
    if (log_->has_unsynced() && pick(4) == 0) {
      auto refused = log_->rotate(fs, "db", next_file);
      if (refused.status().code() != Code::kInternal) FAIL("a new log started although groups were not synced");
    }
    sync();
    if (stopped) return;
    create_log(manifest_epoch_of_log(), history.size() + 1);
  }
  // Rotates and publishes a manifest that no longer needs the older logs.
  void flush() {
    rotate();
    if (stopped) return;
    sync();
    if (stopped) return;
    publish();
  }
  // The manifest learns what is safe, but it still needs the logs.
  void publish_without_flush() {
    sync();
    if (!stopped) manifest.safe_group = confirmed;
  }

  Read read() { return read_folder(fs, manifest.oldest, manifest.first_group, manifest.safe_group); }

  // Opens the database after a crash. `finish` false: the open stops before it publishes.
  // The caller has checked the result of read() and passes the number of groups that came back.
  void open(uint64_t groups_that_came_back, bool finish) {
    log_.reset();
    stopped = false;
    // Step 5 of the opening: a manifest with a new epoch is safe before there is any new file.
    ++manifest.epoch;
    manifest.next_file = std::max(manifest.next_file, highest_log(fs) + 1);
    // New segments take numbers too. Their names can be lost, and then the next open uses the
    // same numbers in another way.
    next_file = manifest.next_file + pick(3);
    create_log(manifest.epoch, groups_that_came_back + 1);
    if (stopped || !finish) {
      stopped = true;
      return;
    }
    history.resize(groups_that_came_back);
    confirmed = durable_ = history.size();
    publish();
  }
  void stop() { stopped = true; }

  // A disk that is harsher than the simulated one, for the time after a power cut. A log whose
  // create() did not report success shows a complete header from the past. It can have the same
  // number: a file whose name was lost had it before. Returns what the log shows now.
  std::string show_old_header(bool same_number) {
    const std::string path = "db/" + wal::log_name(unfinished_);
    if (unfinished_ == 0 || !fs.content(path).has_value()) return "no unfinished log";
    std::vector<const WrittenHeader*> choice;
    for (const WrittenHeader& old : headers) {
      if (&old != &headers.back() && (old.number == unfinished_) == same_number) choice.push_back(&old);
    }
    if (choice.empty()) return "no old header";
    const WrittenHeader& old = *choice[pick(choice.size())];
    fs.overwrite(path, 0, old.bytes);
    if (!same_number) return "header of another number";
    const uint64_t expected = headers.back().first_group;
    if (old.first_group == expected) return "same number, same group";
    return old.first_group < expected ? "same number, lower group" : "same number, higher group";
  }

 private:
  uint64_t manifest_epoch_of_log() const { return files.at(log_->number()).epoch; }

  bool keep(const Status& status) {
    if (!status.ok()) stopped = true;
    return status.ok();
  }

  void create_log(uint64_t epoch, uint64_t first_group) {
    const uint64_t number = next_file++;
    files[number] = {epoch, first_group, {}};
    headers.push_back({number, epoch, first_group, raw_header(number, epoch, first_group)});
    unfinished_ = number;
    auto created = log_.has_value() ? log_->rotate(fs, "db", number)
                                    : wal::LogWriter::create(fs, "db", sample_identity(), number, epoch, first_group);
    if (created.status().code() == Code::kResourceExhausted) unfinished_ = 0;  // the disk had no block for it
    if (unfinished_ == 0 && log_.has_value()) return;                          // go on with the old log
    if (!keep(created.status())) return;
    unfinished_ = 0;
    log_ = std::move(created).value();
    last_is_seal_ = false;
  }

  void publish() {
    manifest.oldest = log_->number();
    manifest.first_group = files.at(manifest.oldest).first_group;
    manifest.safe_group = confirmed;
    manifest.next_file = next_file;
    for (uint64_t number = 1; number < manifest.oldest && !stopped; ++number) {
      if (fs.content("db/" + wal::log_name(number)).has_value()) keep(fs.remove("db/" + wal::log_name(number)));
    }
    if (!stopped && pick(2) == 0) keep(fs.sync_folder("db"));
  }

  void note_group(const wal::GroupHeader& header, const Bytes& payload) {
    files.at(log_->number()).groups.push_back({header.durable_group, log_->size(), raw_group({log_->number(), log_->size()}, header, payload)});
    history.push_back(payload);
    last_is_seal_ = header.count == 0;
  }

  // Sometimes the payload holds the bytes of older groups on block boundaries, as a user would
  // store who puts an old log file into the database.
  Bytes make_payload() {
    Bytes payload = pattern(pick(4) == 0 ? pick(20000) : pick(300), random_());
    if (pick(3) != 0) return payload;
    const auto& groups = files.at(log_->number()).groups;
    for (uint64_t at = kBlock - 64; at + kBlock < payload.size() && !groups.empty(); at += kBlock) {
      const Bytes& old = groups[pick(groups.size())].bytes;
      std::copy_n(old.begin(), std::min<uint64_t>(old.size(), payload.size() - at),
                  payload.begin() + static_cast<std::ptrdiff_t>(at));
    }
    return payload;
  }

  std::mt19937_64 random_;
  std::optional<wal::LogWriter> log_;
  uint64_t durable_ = 0;     // the reference for durable_group
  uint64_t unfinished_ = 0;  // the last new log, if its create() reported an error or never ended
  bool last_is_seal_ = false;
};

// What the rules demand for the bytes that are on the disk now.
struct Expected {
  // Why the reader must refuse: parts of its messages. Empty: it must not refuse.
  std::vector<std::string> reasons;
  uint64_t last_group = 0;  // without a refusal, the groups end here
  bool torn = false;        // a group that was written is not complete
  bool explains(const Status& status) const {
    return status.code() == Code::kDamaged && std::ranges::any_of(reasons, [&](const std::string& reason) {
             return status.message().find(reason) != std::string::npos;
           });
  }
};

inline bool holds(const Bytes& file, uint64_t at, const Bytes& part) {
  return at + part.size() <= file.size() && std::equal(part.begin(), part.end(), file.begin() + static_cast<std::ptrdiff_t>(at));
}

// The header that the first block shows, out of all that were ever written.
inline const WrittenHeader* shown_header(const LogEngine& engine, const Bytes& content) {
  const auto it = std::ranges::find_if(engine.headers, [&](const WrittenHeader& h) { return holds(content, 0, h.bytes); });
  return it == engine.headers.end() ? nullptr : &*it;
}

// The simple reference. It parses nothing: it knows what was written where, and compares bytes.
inline Expected expect(const LogEngine& engine) {
  Expected out;
  bool oldest_seen = false;
  uint64_t next = engine.manifest.first_group;
  uint64_t epoch = 0;
  std::vector<std::pair<uint64_t, std::string>> proofs{{engine.manifest.safe_group, "the manifest says"}};
  for (const auto& [number, written] : engine.files) {
    const auto content = engine.fs.content("db/" + wal::log_name(number));
    if (number < engine.manifest.oldest || !content.has_value()) continue;
    const bool only_header = content->size() <= kBlock;  // such a file never held a group
    const WrittenHeader* header = shown_header(engine, *content);
    if (header != nullptr && header->number != number) header = nullptr;
    if (number == engine.manifest.oldest) {
      if (header == nullptr) return {{"the header of the oldest live log"}, 0, false};
      oldest_seen = true;
    }
    if (!oldest_seen) break;
    if (header == nullptr) {
      // The header was synced before the first group. A short file is only new.
      if (!only_header) out.reasons.push_back("It was complete once");
      continue;
    }
    if (header->first_group < next) {
      // Only an old header can say this. Without a group in the file it does not matter.
      if (!only_header) out.reasons.push_back("that number is already used");
      continue;
    }
    if (header->first_group != next) out.torn = true;
    if (!out.torn) epoch = header->epoch;
    if (out.torn && header->epoch == epoch) proofs.emplace_back(header->first_group - 1, "says that every group before");
    for (const WrittenGroup& g : written.groups) {
      if (!holds(*content, g.at, g.bytes)) {
        out.torn = true;
      } else if (out.torn) {
        proofs.emplace_back(g.durable, "was written when every group up to");
      } else {
        ++next;
      }
    }
  }
  if (!oldest_seen) return {{"the oldest live log"}, 0, false};
  for (const auto& [group, reason] : proofs) {
    if (group >= next) out.reasons.push_back(reason);
  }
  out.last_group = next - 1;
  return out;
}

// Compares an answer with the reference. Returns what is wrong; empty means nothing.
inline std::string compare(const LogEngine& engine, const Read& read) {
  const Expected expected = expect(engine);
  if (!expected.reasons.empty()) {
    if (expected.explains(read.status)) return "";
    return "expected a refusal with \"" + expected.reasons.front() + "\", got: " + read.status.to_string();
  }
  if (!read.status.ok()) return "refused without a reason: " + read.status.to_string();
  if (!read.report.dropped_file.empty() && !expected.torn) return "reports a torn end that does not exist";
  uint64_t next = engine.manifest.first_group;
  for (size_t i = 0; i < read.headers.size(); ++i, ++next) {
    if (read.headers[i].group != next) return "expected group " + std::to_string(next);
    if (next > engine.history.size()) return "group " + std::to_string(next) + " was never written";
    if (read.payloads[i] != engine.history[next - 1]) return "wrong content in group " + std::to_string(next);
  }
  if (next - 1 != expected.last_group) {
    return "ends at " + std::to_string(next - 1) + ", expected " + std::to_string(expected.last_group);
  }
  if (read.report.next_group != next) return "wrong next_group";
  if (read.report.last_number != highest_log(engine.fs)) return "wrong last_number";
  return "";
}

}  // namespace vw::test

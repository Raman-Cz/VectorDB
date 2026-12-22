// A second imitation of what the engine does with the log, from docs/DESIGN.md sections 4 to 8. A
// reviewer wrote it. It keeps the truth: what was sent, and what was confirmed. Unlike LogEngine, it
// writes a real manifest file, so that a crash can also hit the publishing. It compares each read
// with the second reader and with the truth.
#pragma once

#include <algorithm>
#include <deque>
#include <random>

#include "wal_second_reader.h"

namespace vw::second {

struct Counters {
  uint64_t opens = 0, reads = 0, crashes_in_open = 0, torn_ends = 0, went_on_with_old_log = 0, rotations = 0, flushes = 0,
           kills = 0, power_cuts = 0, reads_with_several_logs = 0, reads_after_a_kill = 0, changed_while_reading = 0;
};

struct Manifest {
  uint64_t epoch = 0, next_file = 1, durable = 0, oldest = 0, first = 1;
};

class Engine {
 public:
  Engine(uint64_t seed, Counters& counters) : fs(seed * 7919 + 13), rng(seed), c(counters) {
    for (uint8_t& b : id.database_id) b = static_cast<uint8_t>(rng());
    for (uint8_t& b : id.secret) b = static_cast<uint8_t>(rng());
  }

  uint64_t pick(uint64_t n) { return n <= 1 ? 0 : rng() % n; }
  bool chance(uint64_t percent) { return pick(100) < percent; }

  // Opens, works and crashes `lives` times. Returns "" or what went wrong.
  std::string run(uint64_t lives) {
    REQUIRE(fs.create_folder("db").ok());
    REQUIRE(fs.sync_folder(".").ok());
    for (uint64_t i = 0; i < lives && error.empty(); ++i) {
      arm();
      if (open()) work();
      die();
    }
    if (error.empty()) check_read();  // the last state, without a fault
    return error;
  }

  std::optional<Manifest> load() {
    const auto b = fs.content("db/MANIFEST");
    if (!b) return std::nullopt;
    if (b->size() != 44 || plain_crc(b->data(), 40) != peek<uint32_t>(*b, 40)) {
      error = "the manifest of the test is damaged";
      return std::nullopt;
    }
    return Manifest{peek<uint64_t>(*b, 0), peek<uint64_t>(*b, 8), peek<uint64_t>(*b, 16), peek<uint64_t>(*b, 24), peek<uint64_t>(*b, 32)};
  }

  SimFs fs;
  std::mt19937_64 rng;
  Counters& c;
  wal::Identity id{};
  std::map<uint64_t, Group> truth;  // every group that was sent
  uint64_t confirmed = 0;
  std::string error;

 private:
  void arm() {
    const uint64_t now = fs.operations();
    if (chance(75)) fs.crash_at(now + 1 + pick(chance(50) ? 14 : 60));
    if (chance(40)) fs.fail_sync_at(now + 1 + pick(chance(50) ? 14 : 60));
  }

  void die() {
    // Level `os`: a killed process loses nothing that was written, if no disk operation failed.
    if (writer && !fs.stopped() && !failed) must_have = std::max(must_have, writer->next_group() - 1);
    writer.reset();
    fs.set_capacity(UINT64_MAX);
    if (chance(30)) {
      fs.process_kill();
      ++c.kills;
      if (failed) {
        must_have = confirmed;
        // Opens that stop before they change anything. After a failed sync, the disk can go back to
        // the old bytes during one of these reads.
        for (int i = 0; i < 4 && error.empty(); ++i) check_read();
      }
    } else {
      fs.power_cut();
      ++c.power_cuts;
      must_have = confirmed;
    }
    failed = false;
  }

  Status publish(const Manifest& m) {
    Bytes b(44, 0);
    poke(b, 0, m.epoch);
    poke(b, 8, m.next_file);
    poke(b, 16, m.durable);
    poke(b, 24, m.oldest);
    poke(b, 32, m.first);
    poke(b, 40, plain_crc(b.data(), 40));
    VW_ASSIGN(auto f, fs.create_or_replace("db/MANIFEST.tmp"));
    VW_TRY(f->write_at(0, b));
    VW_TRY(f->sync(SyncKind::kFull));
    VW_TRY(fs.rename("db/MANIFEST.tmp", "db/MANIFEST"));
    return fs.sync_folder("db");
  }

  uint64_t free_number(uint64_t at_least) {
    for (const std::string& n : test::must(fs.list("db"))) {
      if (n.ends_with(".wal") || n.ends_with(".seg")) at_least = std::max<uint64_t>(at_least, std::stoull(n) + 1);
    }
    return at_least;
  }

  std::nullopt_t fail(std::string what) {
    error = std::move(what);
    return std::nullopt;
  }

  // Reads with src/wal and with the second reader, and compares both with the truth.
  std::optional<CodeAnswer> check_read() {
    const auto m = load();
    if (!m || m->oldest == 0) return std::nullopt;
    const Logs before = logs_of(fs, "db");
    CodeAnswer code = read_with_code(fs, "db", id, m->oldest, m->first, m->durable);
    const Logs after = logs_of(fs, "db");
    const Answer expected = read_logs(before, id, m->oldest, m->first, m->durable);
    ++c.reads;
    if (before.size() > 1) ++c.reads_with_several_logs;
    if (expected.bad_file != 0) ++c.torn_ends;
    if (must_have > confirmed) ++c.reads_after_a_kill;
    if (!code.status.ok()) return fail("refused after a pure crash: " + code.status.to_string() + " / second reader: " + expected.why);
    if (const std::string wrong = against_truth(code, m->first); !wrong.empty()) return fail(wrong);
    if (before == after) {
      if (const std::string wrong = difference(code, expected); !wrong.empty()) return fail(wrong);
      return code;
    }
    // After a failed sync, the disk can show the old bytes a few reads later. Then src/wal and the
    // copy for the second reader do not show the same disk. So both readers get a copy of each state.
    ++c.changed_while_reading;
    for (const Logs& state : {before, after}) {
      const CodeAnswer still = read_with_code(state, id, m->oldest, m->first, m->durable);
      if (!still.status.ok()) return fail("refused after a pure crash: " + still.status.to_string());
      std::string wrong = against_truth(still, m->first);
      if (wrong.empty()) wrong = difference(still, read_logs(state, id, m->oldest, m->first, m->durable));
      if (!wrong.empty()) return fail(wrong + " (copy of a disk that changed)");
    }
    return code;
  }

  // "" or what is missing or too much.
  std::string against_truth(const CodeAnswer& code, uint64_t first) const {
    const uint64_t last = code.report.next_group - 1;
    if (last < confirmed) return "confirmed group " + std::to_string(confirmed) + " is lost";
    if (last < must_have) return "a killed process lost group " + std::to_string(must_have);
    uint64_t next = first;
    for (const Group& g : code.groups) {
      const auto sent = truth.find(g.h.group);
      if (g.h.group != next++) return "a gap or a repeated group";
      if (sent == truth.end() || !(sent->second == g)) return "a group that nobody sent: " + std::to_string(g.h.group);
    }
    return next == code.report.next_group ? "" : "the next group does not follow the last one";
  }

  // --- Opening, section 7 ---

  bool open() {
    ++c.opens;
    live.clear();
    if (!fs.content("db/MANIFEST")) {
      truth.clear();
      if (confirmed != 0) return fail("the manifest is gone"), false;
      if (!publish(Manifest{}).ok()) return stop_open();
    }
    auto m = load();
    if (!m) return false;
    uint64_t next = m->first;
    if (m->oldest != 0) {
      const auto answer = check_read();
      if (!answer) return false;
      next = answer->report.next_group;
    }
    m->epoch += 1;
    m->next_file = free_number(m->next_file);
    if (!publish(*m).ok()) return stop_open();
    // Only now is this manifest surely on the disk. Before, it could be in the cache only.
    confirmed = std::max(confirmed, m->first - 1);
    for (const std::string& n : test::must(fs.list("db"))) {
      if (n.ends_with(".seg") && chance(50) && !fs.remove("db/" + n).ok()) return stop_open();
    }
    if (!write_segment(m->next_file++)) return stop_open();
    epoch = m->epoch;
    next_file = m->next_file;
    auto w = wal::LogWriter::create(fs, "db", id, next_file, epoch, next);
    if (!w.ok()) return stop_open();
    const uint64_t number = next_file++;
    if (!publish(Manifest{epoch, next_file, next - 1, number, next}).ok()) return stop_open();
    writer = std::move(w).value();
    truth.erase(truth.lower_bound(next), truth.end());
    confirmed = next - 1;
    live = {{number, next}};
    return delete_logs_before(number);
  }
  bool stop_open() {
    failed = !fs.stopped();
    if (fs.stopped()) ++c.crashes_in_open;
    return false;
  }
  bool write_segment(uint64_t number) {
    auto f = fs.create("db/" + wal::log_name(number).substr(0, 8) + ".seg");
    if (!f.ok()) return false;
    return f.value()->write_at(0, Bytes(100, 7)).ok() && f.value()->sync(SyncKind::kFull).ok() && fs.sync_folder("db").ok();
  }
  bool delete_logs_before(uint64_t oldest) {
    for (const std::string& n : test::must(fs.list("db"))) {
      if (n.ends_with(".wal") && std::stoull(n) < oldest && !fs.remove("db/" + n).ok()) return false;
    }
    return fs.sync_folder("db").ok();
  }

  // --- Serving ---

  void work() {
    for (uint64_t steps = 1 + pick(40); steps > 0; --steps) {
      const uint64_t what = pick(100);
      const bool goes_on = what < 60   ? append()
                           : what < 80 ? sync()
                           : what < 86 ? seal()
                           : what < 91 ? rotate(false)
                           : what < 95 ? flush()
                           : what < 98 ? publish_without_flush()
                                       : rotate(true);
      if (!goes_on) return;
    }
    if (chance(50)) seal();
  }

  Bytes make_payload() {
    const uint64_t kind = pick(12);
    const uint64_t size = kind < 5    ? pick(200)
                          : kind < 7  ? 4096 * (1 + pick(3)) - 64  // fills its last block
                          : kind < 9  ? pick(20000)
                          : kind < 10 ? 4096 * (1 + pick(3)) - 63
                                      : pick(3000);
    Bytes p(size);
    for (uint8_t& b : p) b = static_cast<uint8_t>(rng());
    // A client that stores copies of real log files, at every block boundary of its row.
    const auto log = chance(25) && size > 5000 ? fs.content("db/" + wal::log_name(writer->number())) : std::nullopt;
    if (!log) return p;
    for (uint64_t at = 4096 - 64; at < size; at += 4096) {
      const uint64_t from = pick(log->size() / 4096 + 1) * 4096;
      const uint64_t count = std::min({uint64_t{4096}, size - at, log->size() - from});
      std::copy_n(log->begin() + static_cast<std::ptrdiff_t>(from), count, p.begin() + static_cast<std::ptrdiff_t>(at));
    }
    return p;
  }

  bool append() {
    const uint64_t n = writer->next_group();
    const Group g{{static_cast<uint32_t>(1 + pick(5)), epoch, n, 1000 + n, writer->durable_group(), rng() >> 20U}, make_payload()};
    truth[n] = g;
    const auto written = writer->append(g.h.count, g.h.first_seq, g.h.time_ms, g.payload);
    if (!written.ok()) return check_stopped();
    return written.value() == n || (fail("append returned a wrong number"), false);
  }
  // After an error every call must fail, and nothing more may reach the disk.
  bool check_stopped() {
    failed = true;
    if (fs.stopped()) return false;
    const uint64_t before = fs.operations();
    const bool goes_on = writer->append(1, 1, 1, Bytes(3, 1)).ok() || writer->sync().ok() || writer->seal(1, 1).ok() ||
                         writer->rotate(fs, "db", next_file + 1).ok();
    if (goes_on) fail("the writer goes on after an error");
    if (fs.operations() != before) fail("the writer touches the disk after an error");
    return false;
  }
  bool sync() {
    if (!writer->sync().ok()) return check_stopped();
    confirmed = writer->next_group() - 1;
    if (writer->has_unsynced() || writer->durable_group() != confirmed) return fail("wrong durable group after a sync"), false;
    return true;
  }
  bool seal() {
    // A seal is a group too. The truth needs it before the call, because a crash can keep it.
    const uint64_t n = writer->next_group();
    truth.try_emplace(n, Group{{0, epoch, n, 5000 + n, n - 1, 77}, {}});
    if (!writer->seal(5000 + n, 77).ok()) return check_stopped();
    confirmed = writer->next_group() - 1;
    return true;
  }
  bool rotate(bool full_disk) {
    if (!sync()) return false;
    if (full_disk) fs.set_capacity(0);
    auto next = writer->rotate(fs, "db", next_file++);
    fs.set_capacity(UINT64_MAX);
    if (next.status().code() == Code::kResourceExhausted) {
      ++c.went_on_with_old_log;
      return true;
    }
    if (!next.ok()) return check_stopped();
    writer = std::move(next).value();
    live.emplace_back(writer->number(), writer->next_group());
    ++c.rotations;
    return true;
  }
  bool flush() {
    if (!rotate(false) || !write_segment(next_file++) || !sync()) return false;
    // Sometimes only the older memtable is flushed, and the manifest names a log in the middle.
    const auto [number, first] = live[1 + pick(live.size() - 1)];
    if (!publish(Manifest{epoch, next_file, writer->durable_group(), number, first}).ok()) return false;
    while (live.front().first < number) live.pop_front();
    ++c.flushes;
    return delete_logs_before(number);
  }
  bool publish_without_flush() {
    if (!sync()) return false;
    return publish(Manifest{epoch, next_file, writer->durable_group(), live.front().first, live.front().second}).ok();
  }

  std::optional<wal::LogWriter> writer;
  uint64_t must_have = 0;  // confirmed, or written before a process was killed
  bool failed = false;
  uint64_t epoch = 0;
  uint64_t next_file = 1;
  std::deque<std::pair<uint64_t, uint64_t>> live;  // number and first group of each live log
};

}  // namespace vw::second

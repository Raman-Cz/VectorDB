// Deleted bytes must leave the folder, and a backup must be complete.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "model/runner.h"
#include "model/words.h"

namespace vw::model {
namespace {

std::string bytes_of(const std::vector<float>& vector) {
  std::string bytes(vector.size() * sizeof(float), '\0');
  std::memcpy(bytes.data(), vector.data(), bytes.size());
  return bytes;
}

// A mark is one letter for its kind, and then the bytes to look for.
std::string kind_of(const std::string& mark) {
  switch (mark[0]) {
    case 'v': return "vector";
    case 'u': return "unit vector";
    case 't': return "text";
    case 'w': return "word";
    default: return "id";
  }
}

}  // namespace

std::map<std::string, Bytes> Runner::files_in(const std::string& folder) const {
  std::map<std::string, Bytes> files;
  const Result<std::vector<std::string>> names = const_cast<SimFs&>(disk_).list(folder);
  if (!names.ok()) return files;
  for (const std::string& name : names.value()) {
    const std::string path = join_path(folder, name);
    if (name != "LOCK") files[path] = disk_.content(path).value_or(Bytes{});
  }
  return files;
}

std::set<std::string> Runner::marks_of(const Row& row, const CollectionSpec& spec) const {
  std::set<std::string> marks;
  if (is_rare(row.id)) marks.insert("i" + row.id);
  for (const auto& [name, vector] : row.vectors) {
    if (!is_rare(vector)) continue;
    marks.insert("v" + bytes_of(vector));
    const VectorFieldSpec* field = find_vector(spec, name);
    if (field == nullptr || field->metric != index::Metric::kCosine) continue;
    marks.insert("u" + bytes_of(stored_vector(vector, field->metric)));
  }
  for (const auto& [name, text] : row.texts) {
    if (!is_rare(text)) continue;
    marks.insert("t" + text);
    for (const std::string& word : words_in(text)) {
      if (is_rare(word)) marks.insert("w" + word);
    }
  }
  return marks;
}

std::vector<std::string> Runner::died_between(const Model& before, const Model& after) const {
  std::vector<std::string> died;
  for (const auto& [name, old_collection] : before.collections) {
    const ModelCollection* fresh = after.find(name);
    for (const auto& [id, old_row] : old_collection.rows) {
      std::set<std::string> alive;
      if (fresh != nullptr) {
        const auto row = fresh->rows.find(id);
        if (row != fresh->rows.end() && row->second == old_row) continue;
        if (row != fresh->rows.end()) alive = marks_of(*row->second, fresh->spec);
      }
      for (const std::string& mark : marks_of(*old_row, old_collection.spec)) {
        if (!alive.contains(mark)) died.push_back(mark);
      }
    }
  }
  return died;
}

void Runner::remember_versions(const Model& before, const Model& after) {
  for (const auto& [name, collection] : after.collections) {
    const ModelCollection* old = before.find(name);
    for (const auto& [id, row] : collection.rows) {
      if (old != nullptr && old->rows.contains(id) && old->rows.at(id) == row) continue;
      versions_.emplace_back(collection.spec, row);
    }
  }
}

void Runner::check_purged(uint64_t up_to_seq, const std::string& why) {
  std::map<std::string, uint64_t> dead = dead_marks_;
  for (const Point& point : points_) {
    for (const std::string& mark : point.died) dead[mark] = point.state.seq;
  }
  const auto keep_marks_of = [&](const Model& state) {
    for (const auto& [name, collection] : state.collections) {
      for (const auto& [id, row] : collection.rows) {
        for (const std::string& mark : marks_of(*row, collection.spec)) dead.erase(mark);
      }
    }
  };
  keep_marks_of(now());
  if (unknown_) keep_marks_of(*unknown_);  // its bytes may be in the log, with a value of an old row
  const std::map<std::string, Bytes> files = files_in(kFolder);
  for (const auto& [mark, seq] : dead) {
    if (seq > up_to_seq) continue;
    counters_.add("purged " + kind_of(mark) + " looked for");
    for (const auto& [path, bytes] : files) {
      const size_t at = as_text(bytes).find(std::string_view(mark).substr(1));
      require(at == std::string_view::npos, why + ": " + path + " still holds the " + kind_of(mark) + " of a row that seq " +
                                                std::to_string(seq) + " deleted, at byte " + std::to_string(at) + ": " +
                                                describe(filter::Value{mark.substr(1)}));
    }
  }
}

// The search for bytes proves nothing if it cannot find the bytes of living rows either.
void Runner::count_live_marks() {
  const std::map<std::string, Bytes> files = files_in(kFolder);
  for (const auto& [name, collection] : now().collections) {
    for (const auto& [id, row] : collection.rows) {
      for (const std::string& mark : marks_of(*row, collection.spec)) {
        const bool found = std::any_of(files.begin(), files.end(), [&](const auto& file) {
          return as_text(file.second).find(std::string_view(mark).substr(1)) != std::string_view::npos;
        });
        if (found) counters_.add("living " + kind_of(mark) + " found in a file");
      }
    }
  }
}

void Runner::backup(const Op& op) {
  const std::string target = "backup-" + std::to_string(op.salt % 1'000'000);
  const Model at_start = now();
  const Status made = db_->backup(target);
  note("backup: " + made.to_string());
  if (made.code() == Code::kInvalidArgument) return counters_.add("skipped: backup");
  const bool cut_off = disk_.stopped();
  if (cut_off) after_call();  // a crash. The copy may be incomplete now
  if (!cut_off && !made.ok()) return judge_error(made, {}, "backup");
  if (cut_off) {
    const std::map<std::string, Bytes> files = files_in(target);
    const bool started = std::any_of(files.begin(), files.end(), [](const auto& file) { return !file.first.ends_with(".tmp"); });
    if (!started) return;  // an empty folder is a new database, and backup() did not return ok
  }
  Result<std::shared_ptr<Database>> copy = Database::open(env_, target, options_);
  if (disk_.stopped() || (!copy.ok() && failed_in_this_call())) return;
  if (cut_off) counters_.add(copy.ok() ? "backup cut off, copy complete" : "backup cut off, copy refused");
  if (cut_off && !copy.ok()) return;
  require(copy.ok(), "the backup does not open: " + copy.status().to_string());
  must_be_right([&] {
    const Dump dump = read_state(*copy.value(), false);
    require_same(difference_in_state(at_start, dump), "the backup differs from the original");
    require(dump.stats.seq == at_start.seq || cut_off, "the backup has another seq");
    fs_.pause(true);
    const Status checked = copy.value()->check();
    fs_.pause(false);
    require(checked.ok(), "check() of the backup: " + checked.to_string());
  });
  if (disk_.stopped()) return;
  counters_.add("backup compared");
}

}  // namespace vw::model

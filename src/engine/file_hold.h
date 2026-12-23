// Keeps files alive for a reader that is no search, for example a backup.
// Promise: from Committer::hold_files() until the FileHold ends, no flush, merge or purge deletes a
// file that it names, and a purge waits for its end. The files are one consistent set: the manifest
// with the logs up to their lengths gives every request up to seq().
// Design: docs/DESIGN.md section 12.
//
// It protects only against this database while it is open. After close(), the next open deletes the
// files that its own manifest does not name.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "store/manifest.h"

namespace vw {

// A set of file names. A name can be in it several times, for example for two holds.
class HeldNames {
 public:
  // Without memory, it adds none of them.
  void add(const std::vector<std::string>& names);
  void release(const std::vector<std::string>& names);
  void release(const std::string& name);
  bool contains(const std::string& name) const;

 private:
  mutable std::mutex mutex_;  // protects counts_
  std::map<std::string, uint64_t> counts_;  // 0: as if the name were not there
};

struct LogPart {
  uint64_t number = 0;
  // The newest log grows on, so a reader stops here.
  uint64_t bytes = 0;
};

// What a FileHold needs of the newest log.
enum class HoldLog {
  kSynced,   // for a copy, which must hold every request that survives a power cut. The manifest on
             // hold then names the last group as durable
  kAsItIs,   // for a check, which must not change the disk, and must work on a read-only database
};

// Any thread may read it and end it. It may live longer than the database.
class FileHold {
 public:
  FileHold(std::shared_ptr<HeldNames> held, store::Manifest manifest, std::vector<LogPart> logs, uint64_t seq);
  ~FileHold();
  FileHold(const FileHold&) = delete;
  FileHold& operator=(const FileHold&) = delete;

  // The file MANIFEST itself is replaced by each publish, so a copy is written from this one.
  const store::Manifest& manifest() const { return manifest_; }
  const std::vector<LogPart>& logs() const { return logs_; }     // from old to new
  const std::vector<std::string>& data_files() const { return data_files_; }  // segments and graphs
  uint64_t seq() const { return seq_; }

 private:
  const std::shared_ptr<HeldNames> held_;
  const store::Manifest manifest_;
  const std::vector<LogPart> logs_;
  const uint64_t seq_;
  std::vector<std::string> data_files_;
  std::vector<std::string> names_;  // data files and logs
};

}  // namespace vw

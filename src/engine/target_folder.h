// The new folder that a backup or a salvage fills.
// Promise: a folder with other content is never touched. After give_up(), nothing in the folder can
// be opened as a database, or the message tells the user to delete it.
// Design: docs/DESIGN.md section 12.
#pragma once

#include <memory>
#include <string>

#include "fs/fs.h"

namespace vw {

class TargetFolder {
 public:
  // Creates `target`, or takes an empty folder. `source` is the folder of the database.
  // kAlreadyExists: the folder has content. kInvalidArgument: another user owns it or can write to it
  // (docs/DESIGN.md section 6), or it lies inside of the source, where a failed sync could hide a
  // fault of the database itself.
  static Result<TargetFolder> claim(Fs& fs, const std::string& source, const std::string& target);

  const std::string& path() const { return path_; }
  // Before the first open of the new database, which takes the lock itself.
  void release_lock() { lock_.reset(); }

  // Deletes everything that was written, MANIFEST first, and returns `error` with the advice for the
  // user. The new database must be closed.
  Status give_up(const Status& error);

 private:
  TargetFolder(Fs& fs, std::string path) : fs_(&fs), path_(std::move(path)) {}
  Status remove_all();
  Fs* fs_;
  std::string path_;
  bool is_new_ = false;
  std::unique_ptr<FolderLock> lock_;  // so that two calls never fill one folder
};

std::string without_last_slashes(std::string folder);

}  // namespace vw

// Opening a folder.
// Promise: after open_folder() returned ok, the folder holds the state of the first k requests for
// some k that covers every confirmed one, in new files that are synced. After an error, the next
// open finds what this one has found.
// Design: docs/DESIGN.md section 7.
#pragma once

#include <functional>
#include <memory>

#include "engine/committer.h"
#include "engine/shared.h"
#include "engine/state.h"
#include "engine/types.h"

namespace vw {

struct Opened {
  std::unique_ptr<FolderLock> lock;
  std::unique_ptr<Committer> committer;
  RecoveryReport report;
};

// kLocked: somebody else owns the folder. kDamaged: confirmed data is damaged or missing, and
// nothing was written or deleted.
Result<Opened> open_folder(Shared& shared);

// The last run ended with a close, and its log is complete. Only a close names the last seal of the
// log in the manifest.
bool ended_with_a_close(const store::Manifest& manifest, const wal::LogReport& report);

// The steps of open_folder() that only read. An error is the one that open_folder() would give for
// these files. Writes nothing, also not in an empty folder. `look` sees the state twice: with the
// rows of the segments alone, and after all requests of the logs. After an error, it sees less.
Status try_open(Shared& shared, const std::function<void(const State&)>& look);

}  // namespace vw

// Reads the rows of one damaged segment for a salvage.
// Promise: visit() gets every row whose id can be read and that is not deleted, without the parts that
// cannot be read. Each damaged part of the file adds one line to the report, which says what was lost.
// Design: docs/DESIGN.md section 12.
#pragma once

#include <functional>
#include <string>

#include "base/status.h"
#include "engine/salvage_report.h"
#include "engine/salvage_source.h"
#include "engine/types.h"
#include "fs/fs.h"
#include "store/schema.h"

namespace vw {

// Returns only an error of visit().
Status salvage_segment(Fs& fs, const std::string& folder, const store::Id16& database_id, const SegmentSource& source,
                       const store::Schema& schema, Problems& problems, const std::function<Status(Row)>& visit);

}  // namespace vw

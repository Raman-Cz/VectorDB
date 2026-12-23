// The commands of the program vecwell (docs/API.md section 7). Each one returns an error, or ok if
// it did everything.
#pragma once

#include "base/status.h"
#include "cli/arguments.h"

namespace vw::cli {

Status serve(const Arguments& arguments);
Status check(const Arguments& arguments);
Status salvage(const Arguments& arguments);
Status export_rows(const Arguments& arguments);
Status import_rows(const Arguments& arguments);

}  // namespace vw::cli

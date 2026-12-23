// What the service does with a folder before a database is open, or without one.
#include <algorithm>

#include "base/plant.h"
#include "service/json_writer.h"
#include "service/service.h"

namespace vw::service {

Result<std::string> find_backup_folder(Env& env, const std::string& folder) {
  if (folder.empty()) return folder;
  VW_TRY(env.fs.list(folder).status().with_context("the folder for backups"));
  if (VW_PLANT("capi.backup_folder_stays_relative")) return folder;
  return env.fs.full_path(folder);
}

Result<CheckReport> check_database(Env& env, const std::string& folder) {
  if (folder.empty()) return invalid("a check needs a folder");
  VW_ASSIGN(CheckReport report, check_folder(env, folder));
  VW_ASSIGN(const std::vector<std::string> names, env.fs.list(folder));
  // If only MANIFEST is missing, the report has a fault.
  const bool empty = report.ok() && std::ranges::find(names, "MANIFEST") == names.end();
  if (empty && !VW_PLANT("cli.empty_folder_has_no_fault")) return Status(Code::kNotFound, "there is no database in " + folder);
  return report;
}

Result<std::string> check_database_json(Env& env, const std::string& folder) {
  VW_ASSIGN(const CheckReport report, check_database(env, folder));
  JsonWriter out;
  out.begin_object();
  out.member("ok", report.ok());
  out.key("open_error");
  if (report.open_error.empty()) {
    out.null();
  } else {
    out.value(report.open_error);
  }
  out.member("problems", report.problems);
  out.member("notes", report.notes);
  out.end_object();
  return out.take();
}

}  // namespace vw::service

// The commands that open the database themselves, without a server.
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <utility>

#include "base/plant.h"
#include "cli/commands.h"
#include "cli/line_reader.h"
#include "service/service.h"

namespace vw::cli {
namespace {

// Database::open would create a new database after a typing mistake in the folder.
Result<std::shared_ptr<Database>> open_existing(const std::string& folder) {
  Env& env = real_env();
  VW_ASSIGN(const std::vector<std::string> names, env.fs.list(folder));
  if (std::ranges::find(names, "MANIFEST") == names.end() && !VW_PLANT("cli.missing_database_is_created")) {
    return Status(Code::kNotFound, "there is no database in " + folder);
  }
  return Database::open(env, folder);
}

Status write_out(std::string_view text) {
  const bool ok = std::fwrite(text.data(), 1, text.size(), stdout) == text.size() && std::fflush(stdout) == 0;
  if (ok || VW_PLANT("cli.lost_output_is_ok")) return {};
  return {Code::kIoError, std::string("cannot write the output: ") + std::strerror(errno)};
}

}  // namespace

Status check(const Arguments& arguments) {
  const std::string& folder = arguments.values[0];
  VW_ASSIGN(const CheckReport report, service::check_database(real_env(), folder));
  std::string text;
  if (!report.open_error.empty()) text += "The database does not open: " + report.open_error + "\n";
  for (const std::string& problem : report.problems) text += problem + "\n";
  for (const std::string& note : report.notes) text += "Note: " + note + "\n";
  if (report.ok()) return write_out(text + "no fault found\n");
  VW_TRY(write_out(text + "Next step: vecwell salvage " + folder + " <new folder> writes all rows that are still valid to a new database\n"));
  const size_t count = report.problems.size();
  if (VW_PLANT("cli.fault_has_exit_code_0")) return {};
  return {Code::kDamaged, "the database has " + std::to_string(count) + (count == 1 ? " fault" : " faults")};
}

Status salvage(const Arguments& arguments) {
  VW_ASSIGN(const SalvageReport report, vw::salvage(real_env(), arguments.values[0], arguments.values[1]));
  std::string text;
  for (const std::string& problem : report.problems) text += problem + "\n";
  for (const std::string& note : report.notes) text += "Note: " + note + "\n";
  VW_TRY(write_out(text + std::to_string(report.rows) + " rows are in " + arguments.values[1] + "\n"));
  if (report.problems.empty() || VW_PLANT("cli.lost_rows_have_exit_code_0")) return {};
  return {Code::kDamaged, "a part of the database is lost. The lines above say which"};
}

Status export_rows(const Arguments& arguments) {
  VW_ASSIGN(const std::shared_ptr<Database> database, open_existing(arguments.values[0]));
  const service::Service service(real_env(), database);
  const std::string& collection = arguments.values[1];
  VW_ASSIGN(const std::string schema, service.schema_line(collection));
  VW_TRY(write_out(schema));
  uint64_t rows = 0;
  std::optional<std::string> after = "";
  while (after) {
    VW_ASSIGN(service::Service::Page page, service.list_lines(collection, *after));
    VW_TRY(write_out(page.lines));
    rows += page.rows;
    after = std::move(page.next);
  }
  VW_TRY(database->close());
  std::fprintf(stderr, "%llu rows\n", static_cast<unsigned long long>(rows));
  return {};
}

namespace {

// Lines that go to the database in one request.
struct Batch {
  static constexpr size_t kRows = 1'000;
  static constexpr size_t kBytes = size_t{8} << 20;
  std::vector<std::string> lines;
  std::vector<uint64_t> numbers;  // of the lines in the input. The first line has number 1
  size_t bytes = 0;
};

Status put_batch(service::Service& service, const std::string& collection, Batch& batch, uint64_t& stored) {
  if (batch.lines.empty()) return {};
  std::optional<uint64_t> wrong;
  const Status status = service.put_lines(collection, {batch.lines.begin(), batch.lines.end()}, wrong);
  if (!status.ok()) {
    const std::string place = wrong ? "line " + std::to_string(batch.numbers[*wrong])
                                    : "lines " + std::to_string(batch.numbers.front()) + " to " + std::to_string(batch.numbers.back());
    return status.with_context(place);
  }
  stored += batch.lines.size();
  batch = {};
  return {};
}

bool is_blank(std::string_view line) { return line.find_first_not_of(" \t\r") == std::string_view::npos; }

// `stored` is right after an error too.
Status import_lines(service::Service& service, const std::string& collection, uint64_t& stored) {
  LineReader input(stdin);
  Batch batch;
  bool is_first = true;
  while (true) {
    VW_ASSIGN(std::optional<std::string> line, input.next());
    if (!line) break;
    if (is_blank(*line)) continue;
    if (std::exchange(is_first, false)) {
      const Result<bool> was_schema = service.use_schema_line(collection, *line);
      if (!was_schema.ok()) return was_schema.status().with_context("line " + std::to_string(input.number()));
      if (was_schema.value()) continue;
    }
    batch.bytes += line->size();
    batch.numbers.push_back(input.number());
    batch.lines.push_back(std::move(*line));
    if (batch.lines.size() == Batch::kRows || batch.bytes >= Batch::kBytes) VW_TRY(put_batch(service, collection, batch, stored));
  }
  VW_TRY(put_batch(service, collection, batch, stored));
  // An empty input into a collection that is not there is more likely a mistake than a success.
  return service.schema_line(collection).status();
}

}  // namespace

Status import_rows(const Arguments& arguments) {
  VW_ASSIGN(const std::shared_ptr<Database> database, open_existing(arguments.values[0]));
  service::Service service(real_env(), database);
  uint64_t stored = 0;
  const Status status = import_lines(service, arguments.values[1], stored);
  const std::string count = std::to_string(stored) + " rows are stored";
  if (!status.ok()) return {status.code(), status.message() + ". " + count + ". You can start the same import again: it replaces them"};
  VW_TRY(database->close());
  std::fprintf(stderr, "%s\n", count.c_str());
  return {};
}

}  // namespace vw::cli

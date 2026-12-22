// The commands that open the database themselves, without a server.
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>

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
  VW_ASSIGN(const std::shared_ptr<Database> database, open_existing(arguments.values[0]));
  VW_TRY(database->check());
  VW_TRY(database->close());
  return write_out("no fault found\n");
}

Status salvage(const Arguments& arguments) {
  VW_ASSIGN(const SalvageReport report, vw::salvage(real_env(), arguments.values[0], arguments.values[1]));
  std::string text;
  for (const std::string& problem : report.problems) text += problem + "\n";
  VW_TRY(write_out(text + std::to_string(report.rows) + " rows are in " + arguments.values[1] + "\n"));
  if (report.problems.empty()) return {};
  return {Code::kDamaged, "a part of the database is lost. The lines above say which"};
}

Status export_rows(const Arguments& arguments) {
  // Rows can be small or have 4 MiB of text, so the size of the last page decides about the next.
  constexpr uint32_t kFirstPage = 10;
  constexpr uint32_t kLargestPage = 10'000;
  constexpr size_t kSmallPageBytes = size_t{4} << 20;
  constexpr size_t kLargePageBytes = size_t{32} << 20;
  VW_ASSIGN(const std::shared_ptr<Database> database, open_existing(arguments.values[0]));
  const service::Service service(database);
  std::string after;
  uint32_t limit = kFirstPage;
  uint64_t rows = 0;
  while (true) {
    VW_ASSIGN(const service::Service::Page page, service.list_lines(arguments.values[1], after, limit));
    VW_TRY(write_out(page.lines));
    rows += page.rows;
    if (!page.next) break;
    after = *page.next;
    if (page.lines.size() < kSmallPageBytes) limit = std::min(limit * 2, kLargestPage);
    if (page.lines.size() > kLargePageBytes) limit = std::max(limit / 2, 1U);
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
    return {status.code(), place + ": " + status.message() + ". " + std::to_string(stored) + " lines before are stored"};
  }
  stored += batch.lines.size();
  batch = {};
  return {};
}

bool is_blank(std::string_view line) { return line.find_first_not_of(" \t\r") == std::string_view::npos; }

}  // namespace

Status import_rows(const Arguments& arguments) {
  VW_ASSIGN(const std::shared_ptr<Database> database, open_existing(arguments.values[0]));
  service::Service service(database);
  const std::string& collection = arguments.values[1];
  if (!database->stats().collections.contains(collection)) return {Code::kNotFound, "there is no collection '" + collection + "'"};
  LineReader input(stdin);
  Batch batch;
  uint64_t stored = 0;
  while (true) {
    VW_ASSIGN(std::optional<std::string> line, input.next());
    if (!line) break;
    if (is_blank(*line)) continue;
    batch.bytes += line->size();
    batch.numbers.push_back(input.number());
    batch.lines.push_back(std::move(*line));
    if (batch.lines.size() == Batch::kRows || batch.bytes >= Batch::kBytes) VW_TRY(put_batch(service, collection, batch, stored));
  }
  VW_TRY(put_batch(service, collection, batch, stored));
  VW_TRY(database->close());
  std::fprintf(stderr, "%llu rows\n", static_cast<unsigned long long>(stored));
  return {};
}

}  // namespace vw::cli

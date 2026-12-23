#include <sys/resource.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "cli/commands.h"
#include "server/http_server.h"
#include "server/signals.h"

namespace vw::cli {
namespace {

// macOS allows 256 open files at first. The server gives half of them to connections. The database
// keeps only a few open, but each request that reads a text opens one more for a moment.
void allow_more_files() {
  constexpr rlim_t kWanted = 4096;
  rlimit limit{};
  if (getrlimit(RLIMIT_NOFILE, &limit) != 0 || limit.rlim_cur >= kWanted) return;
  limit.rlim_cur = std::min(kWanted, limit.rlim_max);
  (void)setrlimit(RLIMIT_NOFILE, &limit);  // without it, the server only takes fewer connections
}

void tell_about_recovery(const RecoveryReport& report) {
  if (report.dropped_bytes == 0) return;
  std::fprintf(stderr, "vecwell serve: the last run ended in the middle of a write. %llu bytes without a complete request were dropped (%s at %llu)\n",
               static_cast<unsigned long long>(report.dropped_bytes), report.dropped_file.c_str(),
               static_cast<unsigned long long>(report.dropped_at));
}

}  // namespace

Status serve(const Arguments& arguments) {
  server::ServerOptions options;
  if (const auto port = arguments.options.find("--port"); port != arguments.options.end()) {
    VW_ASSIGN(const uint64_t number, parse_number(port->second, 65535));
    options.port = static_cast<uint16_t>(number);
  }
  Env& env = real_env();
  if (const auto folder = arguments.options.find("--backup-dir"); folder != arguments.options.end()) {
    // Better now than at the first backup.
    VW_TRY(env.fs.list(folder->second).status().with_context("the folder for backups"));
    options.backup_folder = folder->second;
  }
  options.dashboard = arguments.flags.contains("--dashboard");
  if (const char* key = std::getenv("VECWELL_API_KEY"); key != nullptr) {
    // An empty key is a mistake in a script. The user believes that the server is protected.
    if (*key == '\0') return invalid("VECWELL_API_KEY is empty. Set a key, or remove the variable");
    options.api_key = key;
  }
  allow_more_files();
  server::StopSignals signals;
  VW_ASSIGN(const std::unique_ptr<server::HttpServer> server, server::HttpServer::start(env, arguments.values[0], options));
  tell_about_recovery(server->database().stats().recovery);
  std::printf("vecwell serves %s at %s\n", arguments.values[0].c_str(), server->address().c_str());
  std::fflush(stdout);
  signals.wait();
  return server->stop();
}

}  // namespace vw::cli

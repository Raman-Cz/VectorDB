// The HTTP server for one database folder.
// Promise: it listens on 127.0.0.1 and [::1] only, and every request passes the rules of access.h before
// anything else reads it. The number of connections, the size of a body and the time for a request
// and for an answer are limited. `health` and `stats` answer also when all places are taken.
// Design: docs/API.md sections 1 and 9.
#pragma once

#include <memory>
#include <string>

#include "engine/database.h"
#include "service/service.h"

namespace vw::server {

inline constexpr uint16_t kDefaultPort = 7431;

struct ServerOptions {
  uint16_t port = kDefaultPort;  // 0 takes any free port
  std::string api_key;           // empty: no key is needed
  std::string backup_folder;     // empty: backups are refused
  bool dashboard = false;        // shows the page of dashboard.h at `/`
  Options database = {};         // the server writes its address into lock_note
  // From the end of the head to the last byte of the body. The head has 5 s, and one more silence of
  // 5 s can follow the last check, so a request has 30 s in total.
  uint32_t body_time_limit_ms = 20'000;
  size_t max_in_work = 128;  // the next request gets resource_exhausted, but not `health` and `stats`
  uint64_t all_answers = service::kAllAnswers;  // the memory for the answers that exist at the same time
};

class HttpServer {
  class Impl;

 public:
  // Opens the database and returns when the server answers requests. If the port is taken, the
  // folder does not change.
  static Result<std::unique_ptr<HttpServer>> start(Env& env, const std::string& folder, ServerOptions options);
  explicit HttpServer(std::unique_ptr<Impl> impl);  // for start()
  ~HttpServer();                                    // the same as stop()
  HttpServer(const HttpServer&) = delete;
  HttpServer& operator=(const HttpServer&) = delete;

  const std::string& address() const;  // for example http://127.0.0.1:7431
  const Database& database() const;     // not after stop()

  // Takes no new requests, waits for the running ones and closes the database.
  Status stop();

 private:
  std::unique_ptr<Impl> impl_;
};

}  // namespace vw::server

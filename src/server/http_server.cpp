#include "server/http_server.h"

#include <algorithm>
#include <atomic>
#include <vector>

#include "base/plant.h"
#include "server/access.h"
#include "server/body.h"
#include "server/dashboard.h"
#include "server/listener.h"
#include "service/service.h"

namespace vw::server {
namespace {

constexpr const char* kJsonType = "application/json";
constexpr const char* kHealthPath = "/v1/health";
constexpr const char* kPagePath = "/";

constexpr uint32_t kAnswerLimitMs = 30'000;
constexpr int kPortAttempts = 20;
constexpr size_t kPiece = 16384;  // a new connection takes this much without waiting for the client

struct Route {
  const char* method;
  const char* path;
  const char* call;
  bool always_answers = false;  // also when all places for requests are taken
};
constexpr Route kRoutes[] = {
    {"GET", "/v1/collections", "collections/list"},
    {"POST", "/v1/collections", "collections/create"},
    {"GET", "/v1/collections/:name", "collections/show"},
    {"DELETE", "/v1/collections/:name", "collections/drop"},
    {"POST", "/v1/collections/:name/fields", "collections/fields"},
    {"POST", "/v1/collections/:name/rows/put", "rows/put"},
    {"POST", "/v1/collections/:name/rows/set", "rows/set"},
    {"POST", "/v1/collections/:name/rows/delete", "rows/delete"},
    {"POST", "/v1/collections/:name/rows/get", "rows/get"},
    {"POST", "/v1/collections/:name/rows/list", "rows/list"},
    {"POST", "/v1/collections/:name/search", "search"},
    {"POST", "/v1/collections/:name/quality", "quality"},
    {"GET", "/v1/stats", "stats", true},
    {"GET", kHealthPath, "health", true},
    {"POST", "/v1/admin/flush", "admin/flush"},
    {"POST", "/v1/admin/merge", "admin/merge"},
    {"POST", "/v1/admin/purge", "admin/purge"},
    {"POST", "/v1/admin/check", "admin/check"},
    {"POST", "/v1/admin/backup", "admin/backup"},
};

// The only address that leads to this call.
std::string address_of(const Route& route, const std::string& collection) {
  std::string address = route.path;
  if (const size_t at = address.find(":name"); at != std::string::npos) address.replace(at, 5, collection);
  return address;
}

// Every other request needs the key, also one for an address that does not exist. Else the answers would
// tell a stranger what this server is.
bool is_open_to_all(const httplib::Request& request) {
  if (request.method == "HEAD" && VW_PLANT("server.head_needs_no_key")) return true;
  if (!request.path.starts_with("/v1/") && VW_PLANT("server.other_paths_need_no_key")) return true;
  return request.path == kHealthPath;
}

// The library decodes escapes before it looks for the route, so "docs%2F" could become another name.
bool is_plain(std::string_view target) {
  const bool printable = std::ranges::all_of(target, [](char letter) { return letter > ' ' && letter < '\x7f' && letter != '%' && letter != '\\'; });
  return printable && target.find("//") == std::string_view::npos && target.find("..") == std::string_view::npos;
}

std::vector<std::string> values_of(const httplib::Request& request, const char* name) {
  std::vector<std::string> values;
  const auto [begin, end] = request.headers.equal_range(name);
  for (auto it = begin; it != end; ++it) values.push_back(it->second);
  return values;
}

void refuse(httplib::Response& response, const Refusal& refusal) {
  response.status = refusal.http_status;
  if (refusal.http_status == 401) response.set_header("WWW-Authenticate", "Bearer");
  response.set_content(service::error_json(refusal.code, refusal.message), kJsonType);
}

// The library refuses broken requests by itself, and then only sets the status.
Refusal refusal_of_library(const httplib::Request& request, int status) {
  switch (status) {
    case 404: return {404, "not_found", "there is no " + request.method.substr(0, 20) + " " + request.path.substr(0, 200)};
    case 413:
    case 414: return {413, "too_large", status == 413 ? "a request body has at most 64 MiB" : "the address of the request is too long"};
    case 415: return {415, "unsupported_media_type", "the body must be plain JSON without a content encoding"};
    case 500: return {500, "internal", "the server failed. If this was a write, nobody knows its outcome"};
    default: break;
  }
  return {400, "invalid_argument",
          "this is not a correct HTTP request. It must have exactly one Host header, at most " + std::to_string(CPPHTTPLIB_HEADER_MAX_COUNT) +
              " headers, and at most " + std::to_string(CPPHTTPLIB_HEADER_MAX_LENGTH) + " bytes in each of them"};
}

// One request in work. It ends when the last copy of the pointer is gone.
class Place {
 public:
  // Nothing if `limit` requests are in work.
  static std::shared_ptr<Place> take(std::atomic<size_t>& in_work, size_t limit) {
    if (in_work.fetch_add(1) < limit || VW_PLANT("server.no_reserved_threads")) return std::make_shared<Place>(in_work);
    --in_work;
    return nullptr;
  }
  explicit Place(std::atomic<size_t>& in_work) : in_work_(in_work) {}  // for take()
  ~Place() { --in_work_; }
  Place(const Place&) = delete;
  Place& operator=(const Place&) = delete;

 private:
  std::atomic<size_t>& in_work_;
};

}  // namespace

class HttpServer::Impl {
 public:
  Impl(Env& env, ServerOptions options) : env_(env), options_(std::move(options)) {}
  ~Impl() { (void)stop(); }

  Status start(const std::string& folder) {
    VW_TRY(take_ports());
    address_ = "http://127.0.0.1:" + std::to_string(port_);
    access_.emplace(port_, options_.api_key, options_.dashboard);

    VW_ASSIGN(options_.backup_folder, service::find_backup_folder(env_, options_.backup_folder));
    options_.database.lock_note = address_;
    VW_ASSIGN(database_, Database::open(env_, folder, options_.database));
    service_.emplace(env_, database_, options_.backup_folder, options_.all_answers);
    for (const std::unique_ptr<Listener>& listener : listeners_) add_handlers(*listener);
    for (const std::unique_ptr<Listener>& listener : listeners_) listener->start();
    return {};
  }

  // After a failed start, there can be a port without a database.
  Status stop() {
    stopping_ = true;
    if (service_ && !VW_PLANT("server.stop_waits_for_a_purge")) service_->stop();
    for (const std::unique_ptr<Listener>& listener : listeners_) listener->stop_and_wait();
    return database_ ? std::exchange(database_, nullptr)->close() : Status();
  }

  const std::string& address() const { return address_; }
  const Database& database() const { return *database_; }

 private:
  // A client that asks for "localhost" tries ::1 first. If another program had our port there, it
  // would get the requests and the key. So we take the port on both addresses, or on none.
  Status take_ports() {
    const bool two_addresses = has_ipv6_loopback() && !VW_PLANT("server.only_ipv4");
    for (int attempt = 1;; ++attempt) {
      listeners_.clear();
      const Result<uint16_t> port = add_listener("127.0.0.1", options_.port);
      if (!port.ok()) return {Code::kIoError, "cannot listen on 127.0.0.1:" + std::to_string(options_.port) + ". Is the port in use?"};
      port_ = port.value();
      if (!two_addresses || add_listener("::1", port_).ok()) return {};
      if (VW_PLANT("server.starts_beside_a_stranger")) return {};
      // The system chose a port that is free on 127.0.0.1 only. It chooses another one next time.
      if (options_.port == 0 && attempt < kPortAttempts) continue;
      return {Code::kIoError, "cannot listen on [::1]:" + std::to_string(port_) + ". Another program uses this port there. It would get the requests to http://localhost:" +
                                  std::to_string(port_) + " and the key in them. Take another port, or stop that program"};
    }
  }
  Result<uint16_t> add_listener(const std::string& address, uint16_t port) {
    listeners_.push_back(std::make_unique<Listener>(options_.max_in_work));
    return listeners_.back()->take_port(address, port);
  }

  void add_handlers(httplib::Server& http) {
    http.set_payload_max_length(kMaxBody);
    // No browser may guess another type for our answers, or keep them.
    http.set_default_headers({{"X-Content-Type-Options", "nosniff"}, {"Cache-Control", "no-store"}});
    // This handler sees every request before its body is read, also one without a route.
    http.set_pre_routing_handler([this](const httplib::Request& request, httplib::Response& response) {
      const bool only_reads = request.method == "GET" || request.method == "HEAD";
      const bool is_page = options_.dashboard && only_reads && request.path == kPagePath;
      std::optional<Refusal> refusal = access_->check(
          {values_of(request, "Host"), values_of(request, "Origin"), values_of(request, "Sec-Fetch-Site"), values_of(request, "Authorization")},
          {.key = !is_page && !is_open_to_all(request), .only_reads = only_reads});
      if (!refusal) refusal = check_shape(request);
      if (!refusal) return httplib::Server::HandlerResponse::Unhandled;
      refuse(response, *refusal);
      return httplib::Server::HandlerResponse::Handled;
    });
    http.set_error_handler([](const httplib::Request& request, httplib::Response& response) {
      if (response.body.empty()) refuse(response, refusal_of_library(request, response.status));
    });
    http.set_exception_handler([](const httplib::Request&, httplib::Response& response, const std::exception_ptr&) {
      response.status = 500;
      if (!VW_PLANT("server.answer_after_exception")) response.body.clear();  // the error handler adds the text
    });
    if (options_.dashboard) {
      http.Get(kPagePath, [this](const httplib::Request&, httplib::Response& response) { show_page(response); });
    }
    for (const Route& route : kRoutes) {
      const auto with_body = [this, &route](const httplib::Request& request, httplib::Response& response, const httplib::ContentReader& reader) {
        answer(route, request, response, &reader);
      };
      if (route.method == std::string_view("POST")) {
        http.Post(route.path, with_body);
      } else if (route.method == std::string_view("DELETE")) {
        http.Delete(route.path, with_body);
      } else {
        http.Get(route.path, [this, &route](const httplib::Request& request, httplib::Response& response) { answer(route, request, response, nullptr); });
      }
    }
  }

  // The page has no data in it. It asks the API for them, as every other client.
  void show_page(httplib::Response& response) {
    std::shared_ptr<Place> place = take_place(response);
    if (!place) return;
    response.set_header("Content-Security-Policy", std::string(dashboard_policy()));
    response.set_header("Referrer-Policy", "no-referrer");
    send(response, "text/html; charset=utf-8", dashboard_page(), std::move(place));
  }

  // Nothing means that all places are taken, and that the refusal is in `response`.
  std::shared_ptr<Place> take_place(httplib::Response& response) {
    std::shared_ptr<Place> place = Place::take(in_work_, options_.max_in_work);
    if (!place) refuse(response, {429, "resource_exhausted", "the server is busy. Nothing changed. Send the request again later"});
    return place;
  }

  void answer(const Route& route, const httplib::Request& request, httplib::Response& response, const httplib::ContentReader* reader) {
    std::optional<std::string> collection;
    if (const auto name = request.path_params.find("name"); name != request.path_params.end()) collection = name->second;
    // The library is generous: it also takes "docs/" for "docs". A DELETE could then hit the wrong one.
    if (request.target != address_of(route, collection.value_or("")) && !VW_PLANT("server.similar_address_accepted")) {
      return refuse(response, refusal_of_library(request, 404));
    }
    if (const std::optional<Refusal> refusal = check_body_headers(request)) return refuse(response, *refusal);
    std::shared_ptr<Place> place;
    if (!route.always_answers && !(place = take_place(response))) return;
    BodyBuffer body(all_bodies_, env_.clock, options_.body_time_limit_ms, stopping_);
    body.expect(request.get_header_value_u64("Content-Length"));
    if (reader != nullptr) {
      const bool complete = (*reader)([&](const char* bytes, size_t size) { return body.add({bytes, size}); });
      if (!complete) return refuse(response, body.refusal());
    }
    struct Finished {
      service::Answer answer;
      std::shared_ptr<Place> place;
    };
    const auto finished = std::make_shared<Finished>(service_->call(route.call, body.text(), collection), std::move(place));
    response.status = finished->answer.http_status;
    if (VW_PLANT("server.long_answer_without_place")) finished->place.reset();
    if (VW_PLANT("server.sent_answer_not_counted")) finished->answer.memory.clear();
    send(response, kJsonType, finished->answer.json, finished);
  }

  // The library sends the answer after our handler. A client that reads slowly would then hold a
  // thread and memory that nobody counts. So `owner`, which holds the text, its place and its part of
  // the memory, lives until the end, and that has a time limit.
  void send(httplib::Response& response, const char* type, std::string_view text, std::shared_ptr<const void> owner) {
    if (text.size() <= kPiece) return response.set_content(text.data(), text.size(), type);
    response.set_content_provider(text.size(), type, [this, text, owner = std::move(owner)](size_t, size_t, httplib::DataSink& sink) {
      const uint64_t end_ms = env_.clock.steady_ms() + kAnswerLimitMs;
      // All in one call: between two calls, the library would end the answer when the server stops.
      for (std::string_view rest = text; !rest.empty(); rest.remove_prefix(std::min(kPiece, rest.size()))) {
        if (env_.clock.steady_ms() >= end_ms && !VW_PLANT("server.slow_reader_keeps_its_place")) return false;
        if (!sink.write(rest.data(), std::min(kPiece, rest.size()))) return false;
      }
      return true;
    });
  }

  static bool has_body(const httplib::Request& request) { return request.get_header_value_u64("Content-Length") > 0; }

  // Rules for every request. The library reads the body of a GET before it calls our handler, so
  // without our time limit and without a place. This check runs before that.
  static std::optional<Refusal> check_shape(const httplib::Request& request) {
    if (request.target.find('?') != std::string::npos) return Refusal{400, "invalid_argument", "the address must not have a part behind '?'"};
    if (!is_plain(request.target) && !VW_PLANT("server.odd_address_accepted")) {
      return Refusal{400, "invalid_argument", "the address must have printable ASCII letters only, without '%', '\\', '//' and '..'. No name of a collection needs them"};
    }
    // The library would also read the sizes of the chunks without us.
    if (request.has_header("Transfer-Encoding") && !VW_PLANT("server.chunked_body_accepted")) {
      return Refusal{400, "invalid_argument", "the request must say the size of its body in 'Content-Length', without 'Transfer-Encoding'"};
    }
    const bool may_have_body = request.method == "POST" || request.method == "DELETE";
    if (has_body(request) && !may_have_body && !VW_PLANT("server.get_with_body_accepted")) {
      return Refusal{400, "invalid_argument", "a " + request.method.substr(0, 20) + " request must not have a body"};
    }
    return std::nullopt;
  }

  static std::optional<Refusal> check_body_headers(const httplib::Request& request) {
    if (request.method == "POST" || has_body(request)) {
      // A web form can only send other types, so the browser asks us first, and we never allow it.
      const std::vector<std::string> types = values_of(request, "Content-Type");
      if ((types.size() != 1 || !is_json_type(types.front())) && !VW_PLANT("server.content_type_not_checked")) {
        return Refusal{415, "unsupported_media_type", "the request needs exactly one header 'Content-Type: application/json'"};
      }
    }
    // The library would only say that it cannot read the body.
    if (request.has_header("Content-Encoding") && !VW_PLANT("server.encoding_not_named")) return refusal_of_library(request, 415);
    if (request.get_header_value_u64("Content-Length") > kMaxBody) return refusal_of_library(request, 413);
    return std::nullopt;
  }

  Env& env_;
  ServerOptions options_;
  std::string address_;
  std::optional<AccessRules> access_;
  const std::shared_ptr<service::MemoryLimit> all_bodies_ = std::make_shared<service::MemoryLimit>(kAllBodies);
  std::atomic<bool> stopping_ = false;
  std::atomic<size_t> in_work_ = 0;  // only a Place changes it
  std::shared_ptr<Database> database_;
  std::optional<service::Service> service_;
  uint16_t port_ = 0;
  std::vector<std::unique_ptr<Listener>> listeners_;  // for 127.0.0.1, and for ::1 if there is one
};

HttpServer::HttpServer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
HttpServer::~HttpServer() = default;

Result<std::unique_ptr<HttpServer>> HttpServer::start(Env& env, const std::string& folder, ServerOptions options) {
  if (!options.api_key.empty() && !is_usable_key(options.api_key)) {
    return invalid("the API key must have " + std::to_string(kShortestKey) + " to " + std::to_string(kLongestKey) + " printable ASCII letters, and no space");
  }
  auto impl = std::make_unique<Impl>(env, std::move(options));
  VW_TRY(impl->start(folder));
  return std::make_unique<HttpServer>(std::move(impl));
}

const std::string& HttpServer::address() const { return impl_->address(); }
const Database& HttpServer::database() const { return impl_->database(); }
Status HttpServer::stop() { return impl_->stop(); }

}  // namespace vw::server

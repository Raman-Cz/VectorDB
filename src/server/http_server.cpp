#include "server/http_server.h"

#include <atomic>
#include <thread>

#include "base/plant.h"
#include "httplib/httplib.h"
#include "server/access.h"
#include "server/body.h"
#include "service/service.h"

namespace vw::server {
namespace {

constexpr const char* kJsonType = "application/json";
constexpr const char* kHealthPath = "/v1/health";

// Each connection holds one thread for as long as it is open. Up to kMaxThreads are served, the next
// kMaxWaiting wait, and the server closes all others at once.
constexpr size_t kThreads = 8;
constexpr size_t kMaxThreads = 64;
constexpr size_t kMaxWaiting = 64;
constexpr size_t kRequestsPerConnection = 100'000;
constexpr time_t kSilenceSeconds = 5;  // for the whole head, for each read of a body, and between two requests

struct Route {
  const char* method;
  const char* path;
  const char* call;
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
    {"GET", "/v1/stats", "stats"},
    {"GET", kHealthPath, "health"},
    {"POST", "/v1/admin/flush", "admin/flush"},
    {"POST", "/v1/admin/merge", "admin/merge"},
    {"POST", "/v1/admin/purge", "admin/purge"},
    {"POST", "/v1/admin/check", "admin/check"},
    {"POST", "/v1/admin/backup", "admin/backup"},
};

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
    default: return {400, "invalid_argument", "this is not a correct HTTP request"};
  }
}

}  // namespace

class HttpServer::Impl {
 public:
  Impl(Env& env, ServerOptions options) : env_(env), options_(std::move(options)) {}
  ~Impl() { (void)stop(); }

  Status start(const std::string& folder) {
    set_limits();
    // The library also sets SO_REUSEPORT. With it, another program could take a part of our requests.
    http_.set_socket_options([](socket_t socket) {
      httplib::set_socket_opt(socket, SOL_SOCKET, VW_PLANT("server.port_is_shared") ? SO_REUSEPORT : SO_REUSEADDR, 1);
    });
    const bool any = options_.port == 0;
    const int port = any ? http_.bind_to_any_port("127.0.0.1") : (http_.bind_to_port("127.0.0.1", options_.port) ? options_.port : -1);
    if (port <= 0) return {Code::kIoError, "cannot listen on 127.0.0.1:" + std::to_string(options_.port) + ". Is the port in use?"};
    address_ = "http://127.0.0.1:" + std::to_string(port);
    access_.emplace(static_cast<uint16_t>(port), options_.api_key);

    options_.database.lock_note = address_;
    VW_ASSIGN(database_, Database::open(env_, folder, options_.database));
    service_.emplace(database_, options_.backup_folder);
    add_handlers();
    thread_ = std::thread([this] { http_.listen_after_bind(); });
    http_.wait_until_ready();
    return {};
  }

  // After a failed start, there can be a port without a database.
  Status stop() {
    stopping_ = true;
    if (service_) service_->stop();
    http_.stop();
    if (thread_.joinable()) thread_.join();  // it waits for the running requests
    return database_ ? std::exchange(database_, nullptr)->close() : Status();
  }

  const std::string& address() const { return address_; }
  const Database& database() const { return *database_; }

 private:
  void set_limits() {
    http_.new_task_queue = [] { return std::make_unique<httplib::ThreadPool>(kThreads, kMaxThreads, kMaxWaiting).release(); };
    http_.set_keep_alive_max_count(kRequestsPerConnection);
    http_.set_keep_alive_timeout(kSilenceSeconds);
    http_.set_read_timeout(kSilenceSeconds);
    http_.set_write_timeout(kSilenceSeconds);
    http_.set_payload_max_length(kMaxBody);
    http_.set_tcp_nodelay(true);
    // No browser may guess another type for our answers, or keep them.
    http_.set_default_headers({{"X-Content-Type-Options", "nosniff"}, {"Cache-Control", "no-store"}});
  }

  void add_handlers() {
    // This handler sees every request before its body is read, also one without a route.
    http_.set_pre_routing_handler([this](const httplib::Request& request, httplib::Response& response) {
      const std::optional<Refusal> refusal = access_->check(
          {values_of(request, "Host"), values_of(request, "Origin"), values_of(request, "Sec-Fetch-Site"), values_of(request, "Authorization")},
          request.path != kHealthPath);
      if (!refusal) return httplib::Server::HandlerResponse::Unhandled;
      refuse(response, *refusal);
      return httplib::Server::HandlerResponse::Handled;
    });
    http_.set_error_handler([](const httplib::Request& request, httplib::Response& response) {
      if (response.body.empty()) refuse(response, refusal_of_library(request, response.status));
    });
    http_.set_exception_handler([](const httplib::Request&, httplib::Response& response, const std::exception_ptr&) {
      response.status = 500;  // the error handler adds the text
    });
    for (const Route& route : kRoutes) {
      const auto with_body = [this, &route](const httplib::Request& request, httplib::Response& response, const httplib::ContentReader& reader) {
        answer(route, request, response, &reader);
      };
      if (route.method == std::string_view("POST")) {
        http_.Post(route.path, with_body);
      } else if (route.method == std::string_view("DELETE")) {
        http_.Delete(route.path, with_body);
      } else {
        http_.Get(route.path, [this, &route](const httplib::Request& request, httplib::Response& response) { answer(route, request, response, nullptr); });
      }
    }
  }

  void answer(const Route& route, const httplib::Request& request, httplib::Response& response, const httplib::ContentReader* reader) {
    if (const std::optional<Refusal> refusal = check_body_headers(request, route.method == std::string_view("POST"))) return refuse(response, *refusal);
    BodyBuffer body(all_bodies_, env_.clock, options_.body_time_limit_ms, stopping_);
    body.expect(request.get_header_value_u64("Content-Length"));
    if (reader != nullptr) {
      const bool complete = (*reader)([&](const char* bytes, size_t size) { return body.add({bytes, size}); });
      if (response.status == 413) return;  // the library counted too many bytes
      if (!complete) return refuse(response, body.refusal());
    }
    std::optional<std::string> collection;
    if (const auto name = request.path_params.find("name"); name != request.path_params.end()) collection = name->second;
    service::Answer result = service_->call(route.call, body.text(), collection);
    response.status = result.http_status;
    response.set_content(std::move(result.json), kJsonType);
  }

  // Everything that we can refuse before the body arrives.
  static std::optional<Refusal> check_body_headers(const httplib::Request& request, bool is_post) {
    if (request.target.find('?') != std::string::npos) return Refusal{400, "invalid_argument", "the address must not have a part behind '?'"};
    const bool has_body = request.get_header_value_u64("Content-Length") > 0 || request.has_header("Transfer-Encoding");
    if (has_body && request.method == "GET") return Refusal{400, "invalid_argument", "a GET request must not have a body"};
    if (is_post || has_body) {
      // A web form can only send other types, so the browser asks us first, and we never allow it.
      const std::vector<std::string> types = values_of(request, "Content-Type");
      if ((types.size() != 1 || !is_json_type(types.front())) && !VW_PLANT("server.content_type_not_checked")) {
        return Refusal{415, "unsupported_media_type", "the request needs exactly one header 'Content-Type: application/json'"};
      }
    }
    if (request.get_header_value_u64("Content-Length") > kMaxBody) return refusal_of_library(request, 413);
    return std::nullopt;
  }

  Env& env_;
  ServerOptions options_;
  std::string address_;
  std::optional<AccessRules> access_;
  BodyMemory all_bodies_;
  std::atomic<bool> stopping_ = false;
  std::shared_ptr<Database> database_;
  std::optional<service::Service> service_;
  httplib::Server http_;
  std::thread thread_;  // runs the loop that accepts connections
};

HttpServer::HttpServer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
HttpServer::~HttpServer() = default;

Result<std::unique_ptr<HttpServer>> HttpServer::start(Env& env, const std::string& folder, ServerOptions options) {
  if (!options.api_key.empty() && !is_usable_key(options.api_key)) {
    return invalid("the API key must have printable ASCII letters only, and no space");
  }
  auto impl = std::make_unique<Impl>(env, std::move(options));
  VW_TRY(impl->start(folder));
  return std::make_unique<HttpServer>(std::move(impl));
}

const std::string& HttpServer::address() const { return impl_->address(); }
const Database& HttpServer::database() const { return impl_->database(); }
Status HttpServer::stop() { return impl_->stop(); }

}  // namespace vw::server

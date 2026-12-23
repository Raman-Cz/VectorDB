// The page of `vecwell serve --dashboard`, and who may use the server while it is on.
#include <algorithm>
#include <regex>

#include "server/dashboard.h"
#include "unit/server_test_client.h"

using namespace vw;
using namespace vw::test;

namespace {

server::ServerOptions with_dashboard() {
  server::ServerOptions options;
  options.dashboard = true;
  return options;
}

// The status of a read and of a write with these headers.
std::pair<int, int> read_and_write(const ServerWorld& world, const std::string& headers) {
  const int read = world.get("/v1/stats", headers).status;
  const int write = world.post("/v1/admin/flush", "{}", headers).status;
  CHECK(world.get("/", headers).status == (read == 200 ? 200 : 403));  // the page follows the same rule
  return {read, write};
}
constexpr std::pair<int, int> kBoth{200, 200};
constexpr std::pair<int, int> kOnlyReads{200, 403};
constexpr std::pair<int, int> kNothing{403, 403};

// What the page must not have. A browser finds such a place only when it gets there, so this check
// reads the text of the whole page.
std::vector<std::string> problems_of(const std::string& page) {
  static const std::vector<std::pair<const char*, const char*>> kForbidden = {
      {"a style in an attribute", R"(<[^>]*\sstyle\s*=)"},
      {"a script in an attribute", R"(<[^>]*\son[a-z]+\s*=)"},
      {"an address outside of this server", R"(\b(https?|wss?|ftp|javascript):|["'(=]//|@import|\burl\()"},
      {"a part from another file", R"(<(link|iframe|img|object|embed|audio|video|base)\b|\bimport\b)"},
      {"text that becomes HTML", R"(innerHTML|outerHTML|insertAdjacentHTML|setHTML|document\.write|DOMParser|createContextualFragment|srcdoc)"},
      {"text that becomes a script", R"(\beval\b|\bFunction\(|set(Timeout|Interval)\(\s*["'`])"},
      {"a storage", R"(localStorage|sessionStorage|indexedDB|document\.cookie|caches\.)"},
      {"a long dash", "\xe2\x80\x93|\xe2\x80\x94|&[mn]dash;|u201[34]"},
      {"a button that drops or deletes", R"(rows/delete|"DELETE")"},
  };
  std::vector<std::string> problems;
  if (page.size() >= 60'000) problems.emplace_back("too large");
  // std::regex needs much stack for a long text, so it gets one line at a time.
  for (size_t at = 0; at < page.size();) {
    const size_t end = std::min(page.find('\n', at), page.size());
    const std::string line = page.substr(at, end - at);
    for (const auto& [name, pattern] : kForbidden) {
      if (std::regex_search(line, std::regex(pattern))) problems.push_back(std::string(name) + ": " + line);
    }
    at = end + 1;
  }
  return problems;
}

}  // namespace

TEST_CASE("the page holds nothing that is unsafe or that its policy blocks") {
  const std::string page(server::dashboard_page());
  for (const std::string& problem : problems_of(page)) FAIL_CHECK(problem);

  // The check itself notices each kind of problem.
  for (const char* bad : {R"(<p id="a" style="color: red">)", "<button onclick='run()'>", R"(<script src="https://evil.com/a.js">)", "fetch('//evil.com')",
                          "a { background: url(a.png); }", "new WebSocket('ws:' + place)", "<link rel=stylesheet href=a.css>", "<img src=a.png>", "import x from './a.js'", "box.innerHTML = row.id;",
                          "box.insertAdjacentHTML('beforeend', id)", "eval(text)", "setTimeout('run()', 1)", "localStorage.setItem('key', key)", "document.cookie = key",
                          "one \xe2\x80\x94 two", "one \\u2014 two", R"(call("DELETE", path))"}) {
    CAPTURE(bad);
    CHECK(problems_of(bad).size() >= 1);
  }
  CHECK(problems_of(std::string(60'000, 'a')).size() == 1);
  CHECK(problems_of(std::string(59'999, 'a')).empty());
}

TEST_CASE("without the option there is no page") {
  const ServerWorld world;
  CHECK(world.get("/").status == 404);
  CHECK(world.get("/").code() == "not_found");
  server::ServerOptions options;
  options.api_key = "a-key-with-enough-letters";
  CHECK(ServerWorld(options).get("/").status == 401);
}

TEST_CASE("the page has a policy that allows only itself") {
  const ServerWorld world(with_dashboard());
  const Reply page = world.get("/");
  CHECK(page.status == 200);
  CHECK(page.body.starts_with("<!doctype html>"));
  CHECK(page.body.ends_with("</html>\n"));
  CHECK(page.headers.at("content-type") == "text/html; charset=utf-8");
  CHECK(page.headers.at("x-content-type-options") == "nosniff");
  CHECK(page.headers.at("referrer-policy") == "no-referrer");
  CHECK(page.headers.at("cache-control") == "no-store");
  std::string policy = page.headers.at("content-security-policy");
  for (size_t at = 0; (at = policy.find("'sha256-", at)) != std::string::npos; ++at) {
    REQUIRE(policy.at(at + 52) == '\'');  // 32 bytes are 44 letters
    policy.replace(at, 53, "HASH");
  }
  CHECK(policy == "default-src 'none'; script-src HASH; style-src HASH; connect-src 'self'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'");
  for (const char* path : {"/index.html", "/dashboard.html", "/v1", "/v1/"}) CHECK(world.get(path).status == 404);
  CHECK(world.post("/", "{}").status == 404);
}

TEST_CASE("only the page of this server may use it from a browser") {
  const ServerWorld world(with_dashboard());
  const std::string port = std::to_string(world.port);
  const std::string origin = "Origin: http://" + world.host + "\r\n";
  const std::string same = "Sec-Fetch-Site: same-origin\r\n";
  CHECK(read_and_write(world, origin + same) == kBoth);
  CHECK(read_and_write(world, "") == kBoth);  // no browser
  CHECK(read_and_write(world, "Sec-Fetch-Site: none\r\n") == kBoth);
  // A browser names the origin with each write. With a read of the same origin it does not.
  CHECK(read_and_write(world, same) == kOnlyReads);

  CHECK(read_and_write(world, origin) == kNothing);  // no Sec-Fetch-Site
  for (const char* site : {"same-site", "cross-site", "none", "", "Same-Origin2", "same-origin, cross-site"}) {
    CAPTURE(site);
    CHECK(read_and_write(world, origin + "Sec-Fetch-Site: " + site + "\r\n") == kNothing);
  }
  CHECK(read_and_write(world, "Sec-Fetch-Site: same-site\r\n") == kNothing);
  CHECK(read_and_write(world, origin + same + "Sec-Fetch-Site: cross-site\r\n") == kNothing);
  CHECK(read_and_write(world, origin + origin + same) == kNothing);
  // The browser says same-origin, but the origin is not this server. It cannot happen, so we refuse.
  for (const std::string& other : {std::string("null"), std::string(""), std::string("https://evil.com"), "http://127.0.0.1:" + std::to_string(world.port + 1),
                                   std::string("http://127.0.0.1"), "https://127.0.0.1:" + port, "http://localhost:" + port, "http://[::1]:" + port,
                                   "http://127.0.0.1:" + port + "/", "http://127.0.0.1:" + port + ".evil.com", "HTTP://127.0.0.1:" + port}) {
    CAPTURE(other);
    CHECK(read_and_write(world, "Origin: " + other + "\r\n" + same) == kNothing);
  }
}

TEST_CASE("the page also works under the name localhost") {
  const ServerWorld world(with_dashboard());
  const std::string host = "localhost:" + std::to_string(world.port);
  const std::string text = "POST /v1/admin/flush HTTP/1.1\r\nHost: " + host + "\r\nContent-Type: application/json\r\nContent-Length: 2\r\nSec-Fetch-Site: same-origin\r\n";
  CHECK(world.raw(text + "Origin: http://" + host + "\r\n\r\n{}").status == 200);
  CHECK(world.raw(text + "Origin: http://" + world.host + "\r\n\r\n{}").status == 403);
  CHECK(world.raw("GET / HTTP/1.1\r\nHost: evil.com:" + std::to_string(world.port) + "\r\n\r\n").status == 403);
}

TEST_CASE("the page needs no key, and every call that it makes does") {
  server::ServerOptions options = with_dashboard();
  options.api_key = "a-key-with-enough-letters";
  const ServerWorld world(options);
  const std::string ours = "Origin: http://" + world.host + "\r\nSec-Fetch-Site: same-origin\r\n";
  CHECK(world.get("/").status == 200);
  CHECK(world.get("/v1/stats", ours).status == 401);
  CHECK(world.post("/v1/admin/flush", "{}", ours).status == 401);
  CHECK(world.post("/", "{}").status == 401);
  CHECK(world.get("/v1/stats", ours + "Authorization: Bearer a-key-with-enough-letters\r\n").status == 200);
}

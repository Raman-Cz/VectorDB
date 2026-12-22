// Who may talk to the server.
// Promise: a web page that the user visits can never read or change the database, although its
// requests reach this port. A key, if one is set, is needed for every call except health.
// Design: docs/API.md section 9.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vw::server {

struct Refusal {
  int http_status;
  std::string code;
  std::string message;
};

// All values of each header, in the order of the request. A second value is always suspicious: two
// readers of the request can then believe two different things.
struct AccessHeaders {
  std::vector<std::string> hosts;
  std::vector<std::string> origins;
  std::vector<std::string> fetch_sites;     // Sec-Fetch-Site
  std::vector<std::string> authorizations;  // Authorization
};

class AccessRules {
 public:
  // An empty key means that no key is needed.
  AccessRules(uint16_t port, std::string key);

  // Nothing means that the request may go on.
  std::optional<Refusal> check(const AccessHeaders& headers, bool needs_key) const;

 private:
  bool is_our_host(std::string_view host) const;

  std::vector<std::string> hosts_;  // the names of this server, in lower case
  std::string key_;
};

// The time depends on the length of `given` only. A normal comparison ends at the first wrong
// letter, so an attacker could find the key letter by letter with a clock.
bool same_secret(std::string_view given, std::string_view secret);

// A key goes into a header, so it must have 1 or more printable ASCII letters and no space.
bool is_usable_key(std::string_view key);

// True for application/json, with or without parameters like "; charset=utf-8".
bool is_json_type(std::string_view content_type);

}  // namespace vw::server

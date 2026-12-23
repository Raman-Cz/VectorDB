#include "server/access.h"

#include <algorithm>

#include "base/plant.h"

namespace vw::server {
namespace {

std::string lower_case(std::string_view text) {
  std::string out(text);
  for (char& letter : out) {
    if (letter >= 'A' && letter <= 'Z') letter = static_cast<char>(letter - 'A' + 'a');
  }
  return out;
}

Refusal forbidden(std::string message) { return {403, "forbidden", std::move(message)}; }

}  // namespace

AccessRules::AccessRules(uint16_t port, std::string key, bool has_page)
    : key_(std::move(key)), has_page_(has_page || VW_PLANT("server.page_rule_without_page")) {
  for (const std::string name : {"127.0.0.1", "localhost", "[::1]"}) {
    hosts_.push_back(name + ":" + std::to_string(port));
    if (port == 80 && !VW_PLANT("server.port_80_needs_its_number")) hosts_.push_back(name);  // a browser leaves the port 80 out
  }
}

bool AccessRules::is_our_host(std::string_view host) const { return std::ranges::find(hosts_, lower_case(host)) != hosts_.end(); }

// A browser says in Sec-Fetch-Site which page sent the request, and a page cannot change this. It
// also sends Origin, but not with a GET to the page's own server. Other programs send neither.
std::optional<Refusal> AccessRules::check_browser(const AccessHeaders& headers, bool only_reads) const {
  const Refusal refusal = forbidden(has_page_ ? "only the page of this server may use it from a browser" : "web pages may not use this server");
  if (headers.fetch_sites.size() > 1 || headers.origins.size() > 1) return refusal;
  const std::string site = headers.fetch_sites.empty() ? "" : lower_case(headers.fetch_sites.front());
  const bool from_our_page = has_page_ && site == "same-origin";
  // "none" means that the user typed the address. We refuse every value that we do not know.
  if (!headers.fetch_sites.empty() && site != "none" && !from_our_page && !VW_PLANT("server.fetch_site_not_checked")) return refusal;
  if (headers.origins.empty()) {
    if (from_our_page && !only_reads && !VW_PLANT("server.write_without_origin")) return refusal;
    return std::nullopt;
  }
  if (!from_our_page && !VW_PLANT("server.origin_without_fetch_site")) return refusal;
  // The caller has checked Host. The same text in Origin is the same name and the same port.
  if (headers.origins.front() != "http://" + headers.hosts.front() && !VW_PLANT("server.origin_not_checked")) return refusal;
  return std::nullopt;
}

std::optional<Refusal> AccessRules::check(const AccessHeaders& headers, const AccessNeeds& needs) const {
  // A page can point its own name to 127.0.0.1. For the browser, page and server then have the same
  // origin, and only the name in Host tells them apart.
  const bool host_ok = headers.hosts.size() == 1 && is_our_host(headers.hosts.front());
  if (!host_ok && !VW_PLANT("server.host_not_checked")) {
    return forbidden("the Host header must be 127.0.0.1, localhost or [::1] with the port of this server");
  }
  if (const std::optional<Refusal> refusal = check_browser(headers, needs.only_reads)) return refusal;
  if (key_.empty() || !needs.key) return std::nullopt;
  constexpr std::string_view kBearer = "bearer ";
  bool key_ok = headers.authorizations.size() == 1;
  if (key_ok) {
    const std::string& value = headers.authorizations.front();
    key_ok = lower_case(value.substr(0, kBearer.size())) == kBearer && same_secret(std::string_view(value).substr(kBearer.size()), key_);
  }
  if (key_ok || VW_PLANT("server.key_not_checked")) return std::nullopt;
  return Refusal{401, "unauthorized", "this server needs the header 'Authorization: Bearer <key>' with the right key"};
}

bool same_secret(std::string_view given, std::string_view secret) {
  if (secret.empty()) return given.empty();
  if (VW_PLANT("server.key_compare_stops_early")) return given == secret;
  // `volatile` keeps the compiler from leaving the loop early.
  volatile uint8_t difference = given.size() == secret.size() ? 0 : 1;
  for (size_t i = 0; i < given.size(); ++i) {
    difference = static_cast<uint8_t>(difference | static_cast<uint8_t>(given[i] ^ secret[i % secret.size()]));
  }
  return difference == 0;
}

bool is_usable_key(std::string_view key) {
  if ((key.size() < kShortestKey || key.size() > kLongestKey) && !VW_PLANT("server.key_of_any_length")) return false;
  return std::ranges::all_of(key, [](char letter) { return letter > ' ' && letter < '\x7f'; });
}

bool is_json_type(std::string_view content_type) {
  std::string_view type = content_type.substr(0, content_type.find(';'));
  while (!type.empty() && (type.back() == ' ' || type.back() == '\t')) type.remove_suffix(1);
  return lower_case(type) == "application/json";
}

}  // namespace vw::server

// The page that `vecwell serve --dashboard` shows at `/`.
// Promise: the page and its policy fit together, because the build makes both from the file
// src/server/dashboard.html (tools/embed_dashboard.cmake). The program reads no file for it.
// Design: docs/API.md section 9.
//
// The policy forbids everything that is not in the file. So the page has exactly one <script> and
// one <style>, both without attributes. A style="..." or an onclick="..." has no effect, and the
// page can load nothing from anywhere, also no image and no font. It may call only this server.
#pragma once

#include <string_view>

namespace vw::server {

std::string_view dashboard_page();
std::string_view dashboard_policy();  // the value of the header Content-Security-Policy

}  // namespace vw::server

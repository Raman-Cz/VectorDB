// Every example of docs/API.md, in the order of the file, against the real program.
// An example is a block that starts with ```http. It holds a request, a line "HTTP <status>" and the
// answer. All examples together tell one story: a server with an empty folder gives these answers.
#include <algorithm>
#include <cmath>
#include <sstream>

#include "unit/cli_test_program.h"

using namespace vw;
using namespace vw::test;

namespace {

struct Example {
  int line = 0;  // in API.md, of the request
  std::string request;
  std::string body;
  int status = 0;
  std::string answer;
};

std::vector<Example> read_examples(const std::string& document) {
  std::vector<Example> out;
  std::istringstream lines(document);
  bool inside = false;
  int number = 0;
  for (std::string line; std::getline(lines, line);) {
    ++number;
    if (line.starts_with("```")) {
      // JSON alone would be an example that nobody runs.
      CHECK_MESSAGE(line != "```json", "line ", number, " of API.md starts an example without its request");
      inside = line == "```http";
    } else if (inside && (line.starts_with("GET /") || line.starts_with("POST /") || line.starts_with("DELETE /"))) {
      out.push_back({number, line, "", 0, ""});
    } else if (inside && line.starts_with("HTTP ")) {
      out.back().status = std::stoi(line.substr(5));
    } else if (inside && !line.empty()) {
      (out.back().status == 0 ? out.back().body : out.back().answer) += line + "\n";
    }
  }
  return out;
}

// True if both are the same answer. These values are different on each machine, and API.md says so.
bool same(const json& real, const json& written, const std::string& key = "") {
  for (const char* varies : {"epoch", "used", "folder"}) {
    if (key == varies) return real.type_name() == std::string(written.type_name());
  }
  if (real.is_number() && written.is_number()) return std::abs(real.get<double>() - written.get<double>()) < 1e-6;
  if (real.type() != written.type() || real.size() != written.size()) return false;
  if (real.is_object()) {
    return std::ranges::all_of(real.items(), [&](const auto& item) {
      return written.contains(item.key()) && same(item.value(), written.at(item.key()), item.key());
    });
  }
  if (real.is_array()) {
    for (size_t i = 0; i < real.size(); ++i) {
      if (!same(real[i], written[i])) return false;
    }
    return true;
  }
  return real == written;
}

}  // namespace

TEST_CASE("the examples of API.md give the answers that API.md shows") {
  const std::vector<Example> examples = read_examples(read_file(VW_API_DOCUMENT));
  REQUIRE(examples.size() > 20);
  const TempFolder temp;
  REQUIRE_OK(real_env().fs.create_folder(temp.path() + "/backups"));
  Program program({"serve", temp.path() + "/db", "--port", "0", "--backup-dir", temp.path() + "/backups"});
  const int port = program.wait_for_port();
  REQUIRE_MESSAGE(port > 0, program.err());
  for (const Example& example : examples) {
    RawClient client(port);
    std::string head = example.request + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) + "\r\n";
    if (example.request.starts_with("POST ")) {
      head += "Content-Type: application/json\r\nContent-Length: " + std::to_string(example.body.size()) + "\r\n";
    } else {
      CHECK_MESSAGE(example.body.empty(), "API.md:", example.line);
    }
    client.send(head + "\r\n" + example.body);
    const Reply reply = client.read();
    CHECK_MESSAGE(reply.status == example.status, "API.md:", example.line, " ", example.request, " -> ", reply.body);
    const json written = json::parse(example.answer, nullptr, false);
    REQUIRE_MESSAGE(!written.is_discarded(), "API.md:", example.line, " has no JSON in its answer");
    CHECK_MESSAGE(same(json::parse(reply.body), written), "API.md:", example.line, " ", example.request, " -> ", reply.body);
  }
}

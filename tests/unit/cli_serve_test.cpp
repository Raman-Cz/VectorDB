// The server as a program: start, signals, kill -9 and a second owner.
#include <sys/resource.h>

#include <chrono>
#include <filesystem>

#include "unit/cli_test_program.h"

using namespace vw;
using namespace vw::test;

namespace {

constexpr const char* kPut = "/v1/collections/docs/rows/put";

json stats_of(int port) {
  RawClient client(port);
  client.send("GET /v1/stats HTTP/1.1\r\nHost: localhost:" + std::to_string(port) + "\r\n\r\n");
  return json::parse(client.read().body);
}

}  // namespace

TEST_CASE("serve prints one line, answers, and stops cleanly on both signals") {
  const TempFolder temp;
  const std::string folder = temp.path() + "/db";
  for (const int signal : {SIGINT, SIGTERM}) {
    Program program({"serve", folder, "--port", "0"});
    const int port = program.wait_for_port();
    REQUIRE_MESSAGE(port > 0, program.err());
    CHECK(program.out() == "vecwell serves " + folder + " at http://127.0.0.1:" + std::to_string(port) + "\n");
    CHECK(stats_of(port).at("state") == "ready");
    if (signal == SIGINT) CHECK(ask(port, "/v1/collections", R"({"name": "docs"})").status == 200);
    // The clean stop seals the log, and the next open repeats the one request in it.
    CHECK(stats_of(port).at("recovery").at("replayed_requests") == (signal == SIGINT ? 0 : 1));
    program.send_signal(signal);
    CHECK(program.wait() == 0);
    CHECK(program.err().empty());
    CHECK_FALSE(RawClient(port).connected());
  }
}

TEST_CASE("after kill -9, every confirmed write is there") {
  const TempFolder temp;
  const std::string folder = temp.path() + "/db";
  std::vector<std::string> confirmed;
  for (int round = 0; round < 5; ++round) {
    Program program({"serve", folder, "--port", "0"});
    const int port = program.wait_for_port();
    REQUIRE_MESSAGE(port > 0, program.err());
    if (round == 0) REQUIRE(ask(port, "/v1/collections", R"({"name": "docs"})").status == 200);
    if (!confirmed.empty()) {
      const Reply reply = ask(port, "/v1/collections/docs/rows/get", json{{"ids", confirmed}}.dump());
      CHECK(json::parse(reply.body).at("missing").empty());
    }
    CHECK(stats_of(port).at("collections").at("docs").at("rows").get<size_t>() >= confirmed.size());
    // The kill comes while this loop still sends.
    std::thread killer([&] {
      ::usleep(30'000 + static_cast<useconds_t>(round) * 20'000);
      program.send_signal(SIGKILL);
    });
    for (int i = 0; i < 10'000; ++i) {
      const std::string id = std::to_string(round) + "/" + std::to_string(i);
      RawClient client(port);
      if (!client.connected()) break;
      const std::string body = json{{"rows", {{{"id", id}}}}}.dump();
      client.send("POST " + std::string(kPut) + " HTTP/1.1\r\nHost: localhost:" + std::to_string(port) +
                  "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
      if (client.read().status != 200) break;
      confirmed.push_back(id);
    }
    killer.join();
    CHECK(program.wait() == -SIGKILL);
  }
  MESSAGE(confirmed.size(), " confirmed rows");
  CHECK(confirmed.size() > 5);
}

TEST_CASE("a second owner learns who has the folder") {
  const TempFolder temp;
  const std::string folder = temp.path() + "/db";
  Program first({"serve", folder, "--port", "0"});
  const int port = first.wait_for_port();
  REQUIRE(port > 0);
  for (const std::vector<std::string>& words : std::vector<std::vector<std::string>>{{"serve", folder, "--port", "0"}, {"export", folder, "docs"}, {"check", folder}}) {
    const Finished second = run(words);
    CHECK(second.code == 1);
    CHECK_MESSAGE(second.err.find("http://127.0.0.1:" + std::to_string(port)) != std::string::npos, second.err);
  }
  const Finished same_port = run({"serve", temp.path() + "/other", "--port", std::to_string(port)});
  CHECK(same_port.code == 1);
  CHECK(same_port.err.find("in use") != std::string::npos);
}

TEST_CASE("serve tells which bytes the end of a write has lost") {
  const TempFolder temp;
  const std::string folder = temp.path() + "/db";
  {
    Program program({"serve", folder, "--port", "0"});
    const int port = program.wait_for_port();
    REQUIRE(port > 0);
    REQUIRE(ask(port, "/v1/collections", R"({"name": "docs"})").status == 200);
    REQUIRE(ask(port, kPut, R"({"rows": [{"id": "the-last-row"}]})").status == 200);
    program.send_signal(SIGKILL);
    program.wait();
  }
  // The disk has only a part of the last write.
  bool cut = false;
  for (const auto& entry : std::filesystem::directory_iterator(folder)) {
    const size_t at = read_file(entry.path()).find("the-last-row");
    if (at == std::string::npos) continue;
    std::filesystem::resize_file(entry.path(), at + 4);
    cut = true;
  }
  REQUIRE(cut);
  Program program({"serve", folder, "--port", "0"});
  const int port = program.wait_for_port();
  REQUIRE(port > 0);
  const json found = stats_of(port).at("recovery");
  CHECK(found.at("dropped_bytes") > 0);
  CHECK_MESSAGE(program.err().find(std::to_string(found.at("dropped_bytes").get<uint64_t>()) + " bytes") != std::string::npos, program.err());
}

TEST_CASE("a second signal ends a stop that waits for a slow client") {
  const TempFolder temp;
  Program program({"serve", temp.path() + "/db", "--port", "0"});
  const int port = program.wait_for_port();
  REQUIRE(port > 0);
  REQUIRE(ask(port, "/v1/collections", R"({"name": "docs", "text": ["body"]})").status == 200);
  // Small requests, and a text without words: a checked build on a busy machine is slow.
  json ids = json::array();
  for (int i = 0; i < 20; ++i) {
    ids.push_back(std::to_string(i));
    REQUIRE(ask(port, kPut, json{{"rows", {{{"id", ids.back()}, {"text", std::string(1'000'000, ' ')}}}}, {"durability", "os"}}.dump()).status == 200);
  }
  const std::string body = json{{"ids", ids}, {"include", {"text"}}}.dump();
  RawClient slow(port);
  slow.send("POST /v1/collections/docs/rows/get HTTP/1.1\r\nHost: localhost:" + std::to_string(port) +
            "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
  REQUIRE(slow.sees_a_body());
  program.send_signal(SIGINT);
  ::usleep(500'000);
  REQUIRE_FALSE(program.has_ended());
  const auto start = std::chrono::steady_clock::now();
  program.send_signal(SIGINT);
  CHECK(program.wait() == -SIGINT);
  CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
}

TEST_CASE("serve raises a low limit of open files") {
  const TempFolder temp;
  rlimit before{};
  REQUIRE(::getrlimit(RLIMIT_NOFILE, &before) == 0);
  rlimit low = before;
  low.rlim_cur = 64;
  REQUIRE(::setrlimit(RLIMIT_NOFILE, &low) == 0);
  Program program({"serve", temp.path() + "/db", "--port", "0"});
  REQUIRE(::setrlimit(RLIMIT_NOFILE, &before) == 0);
  const int port = program.wait_for_port();
  REQUIRE(port > 0);
  // With 64 files, the server would keep half of them for the database, and close the connection that
  // needs one of these.
  std::vector<std::unique_ptr<RawClient>> clients;
  for (int i = 0; i < 60; ++i) {
    clients.push_back(std::make_unique<RawClient>(port));
    clients.back()->send("GET /v1/health HTTP/1.1\r\nHost: localhost:" + std::to_string(port) + "\r\n\r\n");
    REQUIRE(clients.back()->read().status == 200);
  }
}

TEST_CASE("the key comes from the environment") {
  const TempFolder temp;
  Program program({"serve", temp.path() + "/db", "--port=0"}, "", {{"VECWELL_API_KEY", "a-key-with-enough-letters"}});
  const int port = program.wait_for_port();
  REQUIRE(port > 0);
  CHECK(ask(port, "/v1/collections", R"({"name": "docs"})").status == 401);
  CHECK(ask(port, "/v1/collections", R"({"name": "docs"})", "Authorization: Bearer a-key-with-enough-letters\r\n").status == 200);
  CHECK(program.out().find("a-key") == std::string::npos);
}

TEST_CASE("the hashes in the policy of the dashboard are those of its script and its style") {
  const TempFolder temp;
  Program program({"serve", temp.path() + "/db", "--port", "0", "--dashboard"});
  const int port = program.wait_for_port();
  REQUIRE(port > 0);
  RawClient client(port);
  client.send("GET / HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) + "\r\n\r\n");
  const Reply page = client.read();
  REQUIRE(page.status == 200);
  const std::string policy = page.headers.at("content-security-policy");
  // Another program computes the hashes again, because a wrong one shows only in a browser.
  for (const std::string tag : {"script", "style"}) {
    CAPTURE(tag);
    const std::string file = temp.path() + "/" + tag;
    const size_t start = page.body.find("<" + tag + ">") + tag.size() + 2;
    REQUIRE_OK(must(real_env().fs.create(file))->write_at(0, as_bytes(page.body.substr(start, page.body.find("</" + tag + ">") - start))));
    const std::string command = "python3 -c 'import base64, hashlib, sys; "
                                "print(base64.b64encode(hashlib.sha256(open(sys.argv[1], \"rb\").read()).digest()).decode())' " + file;
    std::FILE* output = ::popen(command.c_str(), "r");
    REQUIRE(output != nullptr);
    char hash[100] = {};
    CHECK(std::fgets(hash, sizeof hash, output) != nullptr);
    CHECK(::pclose(output) == 0);
    const std::string wanted = tag + "-src 'sha256-" + std::string(hash).substr(0, 44) + "'";
    CHECK_MESSAGE(policy.find(wanted) != std::string::npos, wanted, " is not in ", policy);
  }
}

TEST_CASE("a backup goes below --backup-dir") {
  const TempFolder temp;
  REQUIRE_OK(real_env().fs.create_folder(temp.path() + "/backups"));
  Program program({"serve", temp.path() + "/db", "--port", "0", "--backup-dir", temp.path() + "/backups"});
  const int port = program.wait_for_port();
  REQUIRE(port > 0);
  REQUIRE(ask(port, "/v1/collections", R"({"name": "docs"})").status == 200);
  const Reply reply = ask(port, "/v1/admin/backup", R"({"name": "one"})");
  CHECK_MESSAGE(reply.status == 200, reply.body);
  CHECK(run({"export", temp.path() + "/backups/one", "docs"}).code == 0);
}

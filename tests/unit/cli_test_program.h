// Starts the real program vecwell, as a user does.
#pragma once

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <map>
#include <string>
#include <thread>
#include <vector>

#include "service/service.h"
#include "test_util.h"
#include "unit/server_test_client.h"

extern char** environ;

namespace vw::test {

inline std::string read_file(const std::string& path) {
  const auto file = must(real_env().fs.open_read(path));
  Bytes bytes(must(file->size()));
  REQUIRE_OK(read_exact(*file, 0, bytes));
  return std::string(as_text(bytes));
}
inline void write_file(const std::string& path, std::string_view text) {
  const auto file = must(real_env().fs.create_or_replace(path));
  REQUIRE_OK(file->write_at(0, as_bytes(text)));
}

// A running program. Its input and output are files in a temporary folder. With can_write = false,
// every write to its output fails.
class Program {
 public:
  Program(std::vector<std::string> words, const std::string& input = "", const std::map<std::string, std::string>& variables = {},
          bool can_write = true) {
    const std::string in = folder_.path() + "/in";
    write_file(in, input);
    out_ = folder_.path() + "/out";
    std::vector<std::string> environment;
    for (char** entry = environ; *entry != nullptr; ++entry) {
      if (!std::string_view(*entry).starts_with("VECWELL_")) environment.emplace_back(*entry);
    }
    for (const auto& [name, value] : variables) environment.push_back(name + "=" + value);
    words.insert(words.begin(), VW_PROGRAM);

    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_addopen(&files, 0, in.c_str(), O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&files, 1, out_.c_str(), (can_write ? O_WRONLY : O_RDONLY) | O_CREAT, 0600);
    posix_spawn_file_actions_addopen(&files, 2, (folder_.path() + "/err").c_str(), O_WRONLY | O_CREAT, 0600);
    const int error = ::posix_spawn(&process_, VW_PROGRAM, &files, nullptr, pointers(words).data(), pointers(environment).data());
    posix_spawn_file_actions_destroy(&files);
    REQUIRE(error == 0);
  }
  ~Program() {
    if (process_ == 0) return;
    ::kill(process_, SIGKILL);
    ::waitpid(process_, nullptr, 0);
  }
  Program(const Program&) = delete;
  Program& operator=(const Program&) = delete;

  void send_signal(int signal) const { ::kill(process_, signal); }
  // The exit code, or minus the number of the signal that ended the program.
  int wait() {
    int status = 0;
    REQUIRE(::waitpid(process_, &status, 0) == process_);
    process_ = 0;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
  }
  std::string out() const { return read_file(out_); }
  std::string err() const { return read_file(folder_.path() + "/err"); }

  // Waits until `serve` prints its line, and returns the port. 0 if the program ended before.
  int wait_for_port() {
    for (int i = 0; i < 2'000; ++i) {
      if (const std::string text = out(); text.ends_with("\n")) return std::stoi(text.substr(text.rfind(':') + 1));
      int status = 0;
      if (::waitpid(process_, &status, WNOHANG) == process_) {
        process_ = 0;
        return 0;
      }
      ::usleep(10'000);
    }
    return 0;
  }

 private:
  static std::vector<char*> pointers(std::vector<std::string>& texts) {
    std::vector<char*> out;
    for (std::string& text : texts) out.push_back(text.data());
    out.push_back(nullptr);
    return out;
  }

  TempFolder folder_;
  std::string out_;
  pid_t process_ = 0;
};

struct Finished {
  int code;
  std::string out;
  std::string err;
};
inline Finished run(std::vector<std::string> words, const std::string& input = "") {
  Program program(std::move(words), input);
  const int code = program.wait();
  return {code, program.out(), program.err()};
}

// One request to a server of another process.
inline Reply ask(int port, const std::string& path, const std::string& body, const std::string& more_headers = "") {
  RawClient client(port);
  REQUIRE(client.connected());
  client.send("POST " + path + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) + "\r\nContent-Type: application/json\r\nContent-Length: " +
              std::to_string(body.size()) + "\r\n" + more_headers + "\r\n" + body);
  return client.read();
}

}  // namespace vw::test

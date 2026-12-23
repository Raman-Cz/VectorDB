// Starts the real program vecwell, as a user does.
#pragma once

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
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
// The program ends with the test, also if the test fails. If the test program itself dies, an alarm
// ends the program after kLongestSeconds. A server that other machines can reach is killed at once.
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
    write_file(out_, "");
    write_file(folder_.path() + "/err", "");

    const FileNumber input_file(::open(in.c_str(), O_RDONLY | O_CLOEXEC));
    const FileNumber output_file(::open(out_.c_str(), (can_write ? O_WRONLY : O_RDONLY) | O_CLOEXEC));
    const FileNumber error_file(::open((folder_.path() + "/err").c_str(), O_WRONLY | O_CLOEXEC));
    const std::vector<char*> arguments = pointers(words);
    const std::vector<char*> variables_of_program = pointers(environment);
    process_ = ::fork();
    if (process_ == 0) {
      // Between fork and exec, only simple system calls are allowed. The alarm stays after the exec.
      ::alarm(kLongestSeconds);
      ::dup2(input_file.number, 0);
      ::dup2(output_file.number, 1);
      ::dup2(error_file.number, 2);
      ::execve(VW_PROGRAM, arguments.data(), variables_of_program.data());
      ::_exit(127);
    }
    REQUIRE(process_ > 0);
  }
  ~Program() { kill_now(); }
  Program(const Program&) = delete;
  Program& operator=(const Program&) = delete;

  void send_signal(int signal) const { ::kill(process_, signal); }
  void kill_now() {
    if (process_ == 0) return;
    ::kill(process_, SIGKILL);
    ::waitpid(process_, nullptr, 0);
    process_ = 0;
  }
  bool has_ended() const {
    siginfo_t info{};
    return ::waitid(P_PID, static_cast<id_t>(process_), &info, WEXITED | WNOHANG | WNOWAIT) == 0 && info.si_pid == process_;
  }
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
    while (!has_ended()) {
      if (const std::string text = out(); text.ends_with("\n")) {
        check_addresses();
        return std::stoi(text.substr(text.rfind(':') + 1));
      }
      ::usleep(10'000);
    }
    wait();
    return 0;
  }

 private:
  static constexpr unsigned kLongestSeconds = 60;

  struct FileNumber {
    explicit FileNumber(int value) : number(value) { REQUIRE(number >= 0); }
    ~FileNumber() { ::close(number); }
    FileNumber(const FileNumber&) = delete;
    FileNumber& operator=(const FileNumber&) = delete;
    int number;
  };

  // Asks the system, not the program, where the program listens.
  void check_addresses() {
    const std::string command = "lsof -nP -a -p " + std::to_string(process_) + " -iTCP -sTCP:LISTEN -Fn";
    std::FILE* output = ::popen(command.c_str(), "r");
    bool local = output != nullptr;
    int listeners = 0;
    char line[300];
    while (output != nullptr && std::fgets(line, sizeof line, output) != nullptr) {
      if (line[0] != 'n') continue;
      ++listeners;
      const std::string_view address = std::string_view(line).substr(1);
      local = local && (address.starts_with("127.0.0.1:") || address.starts_with("[::1]:"));
    }
    if (output != nullptr) ::pclose(output);
    if (!local || listeners == 0) kill_now();
    REQUIRE_MESSAGE(local, "the server listened on another address than 127.0.0.1 and [::1]");
    REQUIRE_MESSAGE(listeners > 0, "lsof does not show the address of the server");
  }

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
// Runs a program that must end by itself. A server does not, so it is killed at once.
inline Finished run(std::vector<std::string> words, const std::string& input = "") {
  Program program(std::move(words), input);
  while (!program.has_ended()) {
    const bool serves = program.out().starts_with("vecwell serves ");
    if (serves) program.kill_now();
    REQUIRE_MESSAGE(!serves, "the server started, but the test expected an error");
    ::usleep(2'000);
  }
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

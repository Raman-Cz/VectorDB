// Long runs of the checker, and the repetition of one failing run.
//   crash_runner --seeds 1..100000 --minutes 30 --jobs 4      many random runs
//   crash_runner --seed 17 --shape mixed                      one run
//   crash_runner --seed 17 --shape short --crash power --at 57 --keep 0,3,4
// The exit code is 0 only if no run failed. At the end it prints how often each fault and each
// interesting situation occurred. A zero is a hole in the test.
//
// Each job is a process of its own, so a crash of the engine ends one job only, and the parent
// can still name the seed.
#include <algorithm>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "model/checker.h"

namespace {

using namespace vw::model;

struct Arguments {
  uint64_t first = 1;
  uint64_t last = 100;
  double minutes = 1e9;
  unsigned jobs = 1;
  bool one = false;
  bool shrink = true;
  bool trace = false;
  bool only_shape = false;
  RunConfig config;
};

[[noreturn]] void usage(const std::string& problem) {
  std::cerr << problem << "\n"
            << "crash_runner --seeds A..B [--minutes M] [--jobs J] [--shape plain|short|mixed|damage] [--threads]\n"
            << "crash_runner --seed S [--shape ...] [--crash power|kill --at N] [--again-at N] [--disk-seed S]\n"
            << "             [--keep 0,3,4] [--threads] [--no-shrink] [--trace]\n";
  std::exit(2);
}

Shape shape_of(const std::string& name) {
  if (name == "plain") return Shape::kPlain;
  if (name == "short") return Shape::kShort;
  if (name == "mixed") return Shape::kMixed;
  if (name == "damage") return Shape::kDamage;
  usage("unknown shape " + name);
}

Arguments parse(int count, char** words) {
  Arguments arguments;
  for (int i = 1; i < count; ++i) {
    const std::string name = words[i];
    if (name == "--threads") {
      arguments.config.threads = true;
      continue;
    }
    if (name == "--trace") {
      arguments.trace = true;
      continue;
    }
    if (name == "--no-shrink") {
      arguments.shrink = false;
      continue;
    }
    if (++i == count) usage("a value is missing after " + name);
    const std::string value = words[i];
    const uint64_t number = std::strtoull(value.c_str(), nullptr, 10);
    if (name == "--seeds") {
      const size_t dots = value.find("..");
      if (dots == std::string::npos) usage("write --seeds as A..B");
      arguments.first = number;
      arguments.last = std::strtoull(value.c_str() + dots + 2, nullptr, 10);
    } else if (name == "--seed") {
      arguments.one = true;
      arguments.config.seed = number;
    } else if (name == "--minutes") {
      arguments.minutes = std::strtod(value.c_str(), nullptr);
    } else if (name == "--jobs") {
      arguments.jobs = static_cast<unsigned>(std::max<uint64_t>(1, number));
    } else if (name == "--shape") {
      arguments.config.shape = shape_of(value);
      arguments.only_shape = true;
    } else if (name == "--crash") {
      arguments.config.crash = value == "kill" ? Fault::kKill : Fault::kPowerCut;
    } else if (name == "--at") {
      arguments.config.crash_at = number;
    } else if (name == "--again-at") {
      arguments.config.crash_again_at = number;
    } else if (name == "--disk-seed") {
      arguments.config.disk_seed = number;
    } else if (name == "--keep") {
      std::stringstream list(value);
      for (std::string item; std::getline(list, item, ',');) {
        arguments.config.keep.push_back(static_cast<uint32_t>(std::strtoul(item.c_str(), nullptr, 10)));
      }
    } else {
      usage("unknown option " + name);
    }
  }
  return arguments;
}

// The runs that belong to one seed. False: one of them failed, and the text was printed.
class SeedRuns {
 public:
  SeedRuns(const Arguments& arguments, std::FILE* out) : arguments_(arguments), out_(out) {}

  bool all(uint64_t seed) {
    for (const Shape shape : {Shape::kPlain, Shape::kMixed, Shape::kDamage, Shape::kShort}) {
      if (arguments_.only_shape && arguments_.config.shape != shape) continue;
      RunConfig config = arguments_.config;
      config.seed = seed;
      config.shape = shape;
      if (shape != Shape::kShort) {
        if (!one(config).ok || (seed % 20 == 0 && !repeats(config))) return false;
        continue;
      }
      config.crash = seed % 2 == 0 ? Fault::kKill : Fault::kPowerCut;
      for (config.crash_at = 1 + seed % 3;; config.crash_at += 3) {  // the next seeds take the other operations
        const RunResult result = one(config);
        if (!result.ok) return false;
        if (!result.crashed) break;
      }
    }
    return true;
  }
  const Counters& counters() const { return counters_; }

 private:
  void print(const std::string& text) {
    std::istringstream lines(text);
    for (std::string line; std::getline(lines, line);) std::fprintf(out_, "!%s\n", line.c_str());
  }
  bool repeats(const RunConfig& config) {
    if (config.threads) return true;
    const std::string difference = difference_between_runs(config);
    counters_.add("runs compared with a second run");
    print(difference);
    return difference.empty();
  }
  RunResult one(const RunConfig& config) {
    std::fprintf(out_, "@%s\n", command_of(config).c_str());  // the parent needs it if this process dies
    std::fflush(out_);
    RunResult result = run(config);
    counters_.add_all(result.counters);
    counters_.add("runs");
    if (!result.ok) print(explain(config, result, arguments_.shrink ? 60 : 0));
    return result;
  }

  const Arguments& arguments_;
  std::FILE* out_;
  Counters counters_;
};

int child(const Arguments& arguments, unsigned job, std::FILE* out) {
  const auto start = std::chrono::steady_clock::now();
  SeedRuns runs(arguments, out);
  bool good = true;
  uint64_t seeds = 0;
  for (uint64_t seed = arguments.first + job; seed <= arguments.last && good; seed += arguments.jobs) {
    const std::chrono::duration<double> passed = std::chrono::steady_clock::now() - start;
    if (passed.count() > arguments.minutes * 60) break;
    good = runs.all(seed);
    ++seeds;
  }
  for (const auto& [name, count] : runs.counters().all()) {
    std::fprintf(out, "=%llu %s\n", static_cast<unsigned long long>(count), name.c_str());
  }
  std::fprintf(out, "=%llu seeds\n", static_cast<unsigned long long>(seeds));
  std::fclose(out);
  return good ? 0 : 1;
}

struct Job {
  pid_t process = 0;
  int in = -1;
  std::string waiting;  // the start of a line whose end has not arrived
  std::string current;  // the command of the run that the job works on
};

void take_line(Job& job, const std::string& line, Counters& counters) {
  if (line.starts_with("@")) job.current = line.substr(1);
  if (line.starts_with("!")) std::cout << line.substr(1) << "\n" << std::flush;
  if (line.starts_with("=")) {
    const size_t space = line.find(' ');
    counters.add(line.substr(space + 1), std::strtoull(line.c_str() + 1, nullptr, 10));
  }
}

// Reads from all jobs until every one of them has ended.
void listen(std::vector<Job>& jobs, Counters& counters) {
  size_t open = jobs.size();
  std::vector<char> buffer(1 << 16);
  while (open > 0) {
    std::vector<pollfd> waits;
    for (const Job& job : jobs) waits.push_back({job.in, POLLIN, 0});  // -1 is ignored
    if (poll(waits.data(), static_cast<nfds_t>(waits.size()), -1) < 0) continue;
    for (size_t i = 0; i < jobs.size(); ++i) {
      if (waits[i].revents == 0) continue;
      const ssize_t count = read(jobs[i].in, buffer.data(), buffer.size());
      if (count <= 0) {
        close(jobs[i].in);
        jobs[i].in = -1;
        --open;
        continue;
      }
      jobs[i].waiting.append(buffer.data(), static_cast<size_t>(count));
      for (size_t end = 0; (end = jobs[i].waiting.find('\n')) != std::string::npos;) {
        take_line(jobs[i], jobs[i].waiting.substr(0, end), counters);
        jobs[i].waiting.erase(0, end + 1);
      }
    }
  }
}

int many(const Arguments& arguments) {
  std::vector<Job> jobs;
  for (unsigned job = 0; job < arguments.jobs; ++job) {
    int ends[2];
    if (pipe(ends) != 0) usage("no pipe");
    const pid_t process = fork();
    if (process == 0) {
      close(ends[0]);
      std::_Exit(child(arguments, job, fdopen(ends[1], "w")));
    }
    close(ends[1]);
    jobs.push_back({process, ends[0], "", ""});
  }
  Counters counters;
  listen(jobs, counters);
  bool good = true;
  for (const Job& job : jobs) {
    int status = 0;
    waitpid(job.process, &status, 0);
    if (WIFSIGNALED(status)) {
      std::cout << "THE ENGINE CRASHED with signal " << WTERMSIG(status) << ". Run it again alone:\n  " << job.current << "\n";
    }
    good = good && status == 0;
  }
  std::cout << table_of(counters) << (good ? "all runs passed\n" : "SOME RUNS FAILED\n");
  return good ? 0 : 1;
}

}  // namespace

int main(int count, char** words) {
  runner_path = VW_RUNNER;
  const Arguments arguments = parse(count, words);
  if (!arguments.one) return many(arguments);
  const RunResult result = run(arguments.config);
  if (arguments.trace) {  // every disk operation, and then every request with its answer
    for (const std::string& line : result.trace) std::cout << line << "\n";
  }
  if (!result.ok) {
    std::cout << explain(arguments.config, result, arguments.shrink && arguments.config.keep.empty() ? 60 : 0);
    return 1;
  }
  std::cout << table_of(result.counters) << "the run passed, " << result.operations << " disk operations\n";
  return 0;
}

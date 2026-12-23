// The program vecwell: finds the command, prints help and errors, and sets the exit code.
#include <cstdio>
#include <exception>

#include "cli/commands.h"

namespace vw::cli {
namespace {

constexpr int kFailed = 1;
constexpr int kWrongUsage = 2;

struct Command {
  std::string_view name;
  Usage usage;
  Status (*run)(const Arguments&);
  const char* help;
};

const std::vector<Command>& commands() {
  static const std::vector<Command> kCommands = {
      {"serve", {{"<folder>"}, {"--port", "--backup-dir"}, {"--dashboard"}}, serve,
       "vecwell serve <folder> [--port <number>] [--backup-dir <folder>] [--dashboard]\n\n"
       "Opens the database in <folder> and answers HTTP requests on 127.0.0.1. It creates the folder\n"
       "if there is none. It prints one line with its address when it is ready. Stop it with Ctrl-C.\n\n"
       "  --port <number>        the port, 7431 if you name none. 0 takes any free port\n"
       "  --backup-dir <folder>  allows backups, and only below this folder\n"
       "  --dashboard            shows a page about the database at the address of the server\n\n"
       "If the environment variable VECWELL_API_KEY is set, every request except health needs this key.\n"
       "It has 16 to 4096 letters, digits or signs, and no space.\n"
       "Without it, every program on this machine can use the database.\n"},
      {"check", {{"<folder>"}, {}}, check,
       "vecwell check <folder>\n\n"
       "Reads and checks every file of the database, and never changes one. It prints one line for each\n"
       "fault. Then the exit code is 1. A line with \"Note:\" is no fault.\n"
       "No other program may have the database open.\n"},
      {"salvage", {{"<damaged folder>", "<new folder>"}, {}}, salvage,
       "vecwell salvage <damaged folder> <new folder>\n\n"
       "Reads what is still valid and writes it to a new database. The damaged folder does not change.\n"
       "It prints one line for each part that it could not read. Then the exit code is 1. A line with\n"
       "\"Note:\" is no fault: a killed program leaves such a state too.\n"},
      {"export", {{"<folder>", "<collection>"}, {}}, export_rows,
       "vecwell export <folder> <collection> > rows.jsonl\n\n"
       "Writes a collection as JSON Lines. The first line has the schema. Each other line is one row,\n"
       "in the shape of a put.\n"
       "No other program may have the database open.\n"},
      {"import", {{"<folder>", "<collection>"}, {}}, import_rows,
       "vecwell import <folder> <collection> < rows.jsonl\n\n"
       "Puts the rows from JSON Lines into a collection of an existing database. If the first line has\n"
       "a schema, as in an export, it creates the collection. If the collection exists, its schema must\n"
       "be the same. Without this line, the collection must exist.\n\n"
       "A row replaces the row with the same id. The rows go in many requests, so a part of them can be\n"
       "stored after an error. The program says how many. You can start the same import again.\n"},
  };
  return kCommands;
}

void print_overview(std::FILE* out) {
  std::fputs("vecwell: a vector database in one folder\n\n", out);
  for (const Command& command : commands()) {
    const std::string_view help = command.help;
    std::fprintf(out, "  %s\n", std::string(help.substr(0, help.find('\n'))).c_str());
  }
  std::fputs("\nvecwell <command> --help tells more about one command.\n", out);
}

int run(const std::vector<std::string>& words) {
  if (words.empty()) {
    print_overview(stderr);
    return kWrongUsage;
  }
  const std::vector<std::string> rest(words.begin() + 1, words.end());
  for (const Command& command : commands()) {
    if (words.front() != command.name) continue;
    if (asks_for_help(rest)) {
      std::fputs(command.help, stdout);
      return 0;
    }
    const Result<Arguments> arguments = parse_arguments(rest, command.usage);
    if (!arguments.ok()) {
      std::fprintf(stderr, "vecwell %s: %s\n\n%s", words.front().c_str(), arguments.status().message().c_str(), command.help);
      return kWrongUsage;
    }
    const Status status = command.run(arguments.value());
    if (status.ok()) return 0;
    std::fprintf(stderr, "vecwell %s: %s\n", words.front().c_str(), status.message().c_str());
    return kFailed;
  }
  if (asks_for_help(words)) {
    print_overview(stdout);
    return 0;
  }
  std::fprintf(stderr, "vecwell: there is no command '%s'\n\n", words.front().c_str());
  print_overview(stderr);
  return kWrongUsage;
}

}  // namespace
}  // namespace vw::cli

int main(int count, char** words) {
  try {
    return vw::cli::run(std::vector<std::string>(words + (count > 0 ? 1 : 0), words + count));
  } catch (const std::exception& error) {
    std::fprintf(stderr, "vecwell: %s\n", error.what());
    return vw::cli::kFailed;
  }
}

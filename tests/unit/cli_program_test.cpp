// The commands of the program, their errors and their exit codes.
#include <algorithm>
#include <sys/stat.h>

#include <filesystem>
#include <fstream>

#include "unit/cli_test_program.h"

using namespace vw;
using namespace vw::test;

namespace {

constexpr const char* kDocs = R"({"name": "docs", "vectors": {"v1": {"dim": 2, "metric": "dot"}}, "text": ["body"]})";

// The same as `collections/show` answers it.
constexpr const char* kShown = R"({"name": "docs", "vectors": {"v1": {"dim": 2, "metric": "dot"}}, "default_vector": "v1", "text": ["body"], "fields": {}})";

auto count_lines(const std::string& text) { return std::ranges::count(text, '\n'); }

// A database with the collection "docs" and some rows, made by the engine itself.
void make_database(const std::string& folder, int rows) {
  const auto database = must(Database::open(real_env(), folder));
  service::Service service(real_env(), database);
  REQUIRE(service.call("collections/create", kDocs).ok());
  json list = json::array();
  for (int i = 0; i < rows; ++i) {
    list.push_back({{"id", "row " + std::to_string(i)}, {"vector", {i, 0.1}}, {"text", "line\n" + std::to_string(i)}, {"metadata", {{"n", i}, {"f", i * 0.5}}}});
  }
  REQUIRE(service.call("rows/put", json{{"collection", "docs"}, {"rows", list}}.dump()).ok());
  REQUIRE_OK(database->close());
}

bool exists(const std::string& path) {
  struct stat info {};
  return ::stat(path.c_str(), &info) == 0;
}

}  // namespace

TEST_CASE("help is a success, and wrong words are not") {
  for (const char* command : {"serve", "check", "salvage", "export", "import"}) {
    const Finished help = run({command, "--help"});
    CHECK(help.code == 0);
    CHECK(help.out.starts_with("vecwell " + std::string(command)));
    CHECK(help.err.empty());
    const Finished missing = run({command});
    CHECK(missing.code == 2);
    CHECK(missing.err.find("missing <") != std::string::npos);
    CHECK(missing.out.empty());
    CHECK(run({command, "a", "b", "c"}).code == 2);
    CHECK(run({command, "--nope", "a"}).code == 2);
  }
  CHECK(run({"--help"}).code == 0);
  CHECK(run({}).code == 2);
  CHECK(run({"serv", "x"}).code == 2);
  CHECK(run({"serve", "x", "--port"}).code == 2);
  CHECK(run({"serve", "x", "--port", "1", "--port", "2"}).code == 2);
}

TEST_CASE("a mistake in the name of a folder never creates a database") {
  const TempFolder temp;
  const std::string folder = temp.path() + "/nothing";
  for (const std::vector<std::string>& words : std::vector<std::vector<std::string>>{
           {"check", folder}, {"export", folder, "docs"}, {"import", folder, "docs"}, {"salvage", folder, temp.path() + "/new"}}) {
    const Finished result = run(words);
    CAPTURE(words[0]);
    CHECK(result.code == 1);
    CHECK_FALSE(result.err.empty());
    CHECK_FALSE(exists(folder));
  }
  for (const std::vector<std::string>& words : std::vector<std::vector<std::string>>{
           {"check", temp.path()}, {"export", temp.path(), "docs"}, {"import", temp.path(), "docs"}}) {
    const Finished empty = run(words);
    CAPTURE(words[0]);
    CHECK(empty.code == 1);
    CHECK_MESSAGE(empty.err.find("there is no database") != std::string::npos, empty.err);
    CHECK_FALSE(exists(temp.path() + "/MANIFEST"));
  }
}

TEST_CASE("wrong settings of serve") {
  const TempFolder temp;
  CHECK(run({"serve", temp.path() + "/db", "--port", "65536"}).code == 1);
  CHECK(run({"serve", temp.path() + "/db", "--port", "12x"}).code == 1);
  CHECK(run({"serve", temp.path() + "/db", "--port", "0", "--backup-dir", temp.path() + "/nothing"}).code == 1);
  Program empty_key({"serve", temp.path() + "/db", "--port", "0"}, "", {{"VECWELL_API_KEY", ""}});
  CHECK(empty_key.wait() == 1);
  CHECK(empty_key.err().find("VECWELL_API_KEY is empty") != std::string::npos);
  CHECK_FALSE(exists(temp.path() + "/db"));
}

TEST_CASE("import after export gives the same collection and the same rows") {
  const TempFolder temp;
  make_database(temp.path() + "/one", 500);
  REQUIRE_OK(must(Database::open(real_env(), temp.path() + "/empty"))->close());
  const Finished exported = run({"export", temp.path() + "/one", "docs"});
  REQUIRE_MESSAGE(exported.code == 0, exported.err);
  CHECK(exported.err == "500 rows\n");
  CHECK(count_lines(exported.out) == 501);
  CHECK(json::parse(exported.out.substr(0, exported.out.find('\n'))).at("schema") == json::parse(kShown));
  // The second time, the collection exists with the same schema, and each row replaces itself.
  for (int i = 0; i < 2; ++i) {
    const Finished imported = run({"import", temp.path() + "/empty", "docs"}, exported.out);
    CHECK_MESSAGE(imported.code == 0, imported.err);
    CHECK(imported.err == "500 rows are stored\n");
    CHECK(imported.out.empty());
    CHECK(run({"export", temp.path() + "/empty", "docs"}).out == exported.out);
  }
}

TEST_CASE("an import refuses a collection with another schema") {
  const TempFolder temp;
  make_database(temp.path() + "/db", 0);
  const Finished other = run({"import", temp.path() + "/db", "docs"}, "\n{\"collection\": \"docs\", \"schema\": {\"name\": \"docs\"}}\n{\"id\": \"a\"}\n");
  CHECK(other.code == 1);
  CHECK_MESSAGE(other.err.find("line 2: ") != std::string::npos, other.err);
  CHECK_MESSAGE(other.err.find("another schema") != std::string::npos, other.err);
  CHECK_MESSAGE(other.err.find("0 rows are stored") != std::string::npos, other.err);
  CHECK(count_lines(run({"export", temp.path() + "/db", "docs"}).out) == 1);
}

TEST_CASE("an import names the wrong line and says what is stored") {
  const TempFolder temp;
  make_database(temp.path() + "/db", 0);
  std::string lines;
  for (int i = 0; i < 1'500; ++i) lines += "{\"id\": \"" + std::to_string(i) + "\"}\n";
  const Finished wrong = run({"import", temp.path() + "/db", "docs"}, lines + "\n{\"id\": \"x\", \"vectr\": [1, 2]}\n");
  CHECK(wrong.code == 1);
  CHECK_MESSAGE(wrong.err.find("line 1502: ") != std::string::npos, wrong.err);
  CHECK_MESSAGE(wrong.err.find("1000 rows are stored") != std::string::npos, wrong.err);
  CHECK(count_lines(run({"export", temp.path() + "/db", "docs"}).out) == 1'001);
  CHECK(run({"import", temp.path() + "/db", "docs"}, lines + "{\"id\": \"last\"}").code == 0);  // no line end
  CHECK(count_lines(run({"export", temp.path() + "/db", "docs"}).out) == 1'502);
}

TEST_CASE("without a schema line, the collection must exist") {
  const TempFolder temp;
  make_database(temp.path() + "/db", 0);
  for (const char* input : {"", "{\"id\": \"a\"}\n"}) {
    const Finished result = run({"import", temp.path() + "/db", "nope"}, input);
    CHECK(result.code == 1);
    CHECK_MESSAGE(result.err.find("there is no collection") != std::string::npos, result.err);
  }
  CHECK(run({"export", temp.path() + "/db", "nope"}).code == 1);
}

TEST_CASE("an export that cannot write its output is an error") {
  const TempFolder temp;
  make_database(temp.path() + "/db", 10);
  Program program({"export", temp.path() + "/db", "docs"}, "", {}, false);
  CHECK(program.wait() == 1);
  CHECK_MESSAGE(program.err().find("cannot write the output") != std::string::npos, program.err());
}

TEST_CASE("check says that there is no fault") {
  const TempFolder temp;
  make_database(temp.path() + "/db", 10);
  const Finished checked = run({"check", temp.path() + "/db"});
  CHECK_MESSAGE(checked.code == 0, checked.err);
  // The rows are still in the log. That is a note, and no fault.
  CHECK_MESSAGE(checked.out.starts_with("Note: The logs hold "), checked.out);
  CHECK_MESSAGE(checked.out.ends_with("\nno fault found\n"), checked.out);
}

TEST_CASE("check names every fault and the next step, and changes nothing") {
  const TempFolder temp;
  const std::string folder = temp.path() + "/db";
  make_database(folder, 10);
  std::filesystem::remove(folder + "/MANIFEST");
  const auto files = [&] {
    std::map<std::string, std::string> out;
    for (const auto& entry : std::filesystem::directory_iterator(folder)) {
      std::ifstream file(entry.path(), std::ios::binary);
      out[entry.path().filename()] = std::string(std::istreambuf_iterator<char>(file), {});
    }
    return out;
  };
  const auto before = files();
  const Finished checked = run({"check", folder});
  CHECK(checked.code == 1);
  CHECK_MESSAGE(checked.out.starts_with("The database does not open: "), checked.out);
  CHECK_MESSAGE(checked.out.find("\nMANIFEST: the file is missing") != std::string::npos, checked.out);
  CHECK_MESSAGE(checked.out.ends_with("Next step: vecwell salvage " + folder + " <new folder> writes all rows that are still valid to a new database\n"), checked.out);
  CHECK(checked.err.find("1 fault") != std::string::npos);
  CHECK(files() == before);
}

TEST_CASE("a note of check is no fault") {
  const TempFolder temp;
  const std::string folder = temp.path() + "/db";
  make_database(folder, 10);
  std::ofstream(folder + "/00009999.seg") << "nobody owns this file";
  const Finished checked = run({"check", folder});
  CHECK_MESSAGE(checked.code == 0, checked.err);
  CHECK_MESSAGE(checked.out.starts_with("Note: "), checked.out);
  CHECK_MESSAGE(checked.out.find("00009999.seg") != std::string::npos, checked.out);
  CHECK_MESSAGE(checked.out.ends_with("\nno fault found\n"), checked.out);
}

TEST_CASE("salvage of a healthy database gives the same rows") {
  const TempFolder temp;
  make_database(temp.path() + "/db", 10);
  const Finished saved = run({"salvage", temp.path() + "/db", temp.path() + "/new"});
  CHECK_MESSAGE(saved.code == 0, saved.err);
  CHECK(saved.out == "10 rows are in " + temp.path() + "/new\n");
  CHECK(run({"export", temp.path() + "/new", "docs"}).out == run({"export", temp.path() + "/db", "docs"}).out);
}

TEST_CASE("a salvage after a kill has a note, and one with losses is an error") {
  const TempFolder temp;
  const std::string folder = temp.path() + "/db";
  make_database(folder, 10);
  const std::string killed = temp.path() + "/killed";
  {
    // A copy of the files of an open database is what a kill leaves.
    const auto database = must(Database::open(real_env(), folder));
    must(database->flush());
    service::Service service(real_env(), database);
    REQUIRE(service.call("rows/put", R"({"collection": "docs", "rows": [{"id": "last", "text": "x"}]})").ok());
    std::filesystem::copy(folder, killed);
  }
  const Finished noted = run({"salvage", killed, temp.path() + "/new"});
  CHECK_MESSAGE(noted.code == 0, noted.err);
  CHECK_MESSAGE(noted.out.starts_with("Note: "), noted.out);
  CHECK_MESSAGE(noted.out.ends_with("\n11 rows are in " + temp.path() + "/new\n"), noted.out);

  for (const auto& entry : std::filesystem::directory_iterator(killed)) {
    if (entry.path().extension() != ".seg") continue;
    std::string bytes = read_file(entry.path());
    const size_t at = bytes.find("line\n5");
    REQUIRE(at != std::string::npos);
    bytes[at] = 'X';
    write_file(entry.path(), bytes);
  }
  const Finished lost = run({"salvage", killed, temp.path() + "/new2"});
  CHECK(lost.code == 1);
  CHECK_FALSE(lost.out.starts_with("Note: "));
  CHECK_MESSAGE(lost.err.find("a part of the database is lost") != std::string::npos, lost.err);
}

TEST_CASE("a line without an end stops an import before it fills the memory") {
  const TempFolder temp;
  make_database(temp.path() + "/db", 1);
  const Finished result = run({"import", temp.path() + "/db", "docs"}, std::string((size_t{64} << 20) + 2, 'a'));
  CHECK(result.code == 1);
  CHECK_MESSAGE(result.err.find("line 1 is longer than 64 MiB") != std::string::npos, result.err);
}

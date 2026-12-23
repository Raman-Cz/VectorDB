#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#include <cstring>
#include <filesystem>

#include "fs/fs.h"
#include "test_util.h"

using namespace vw;
using vw::test::bytes_of;
using vw::test::must;

TEST_CASE("the real disk writes, reads, renames and lists") {
  const test::TempFolder folder;
  Fs& fs = real_env().fs;
  const std::string path = join_path(folder.path(), "a");
  auto file = must(fs.create(path));
  REQUIRE_OK(file->write_at(5, bytes_of("hello")));
  REQUIRE_OK(file->sync(SyncKind::kData));
  REQUIRE_OK(fs.sync_folder(folder.path()));
  CHECK(must(file->size()) == 10);
  Bytes out(20);
  CHECK(must(file->read_at(0, out)) == 10);
  CHECK(out[4] == 0);
  CHECK(as_text(ByteSpan(out).subspan(5, 5)) == "hello");
  CHECK_CODE(read_exact(*file, 5, out), Code::kDamaged);
  REQUIRE_OK(fs.rename(path, join_path(folder.path(), "b")));
  CHECK(must(fs.list(folder.path())) == std::vector<std::string>{"b"});
  CHECK(must(fs.free_space(folder.path())) > 0);
  CHECK_CODE(fs.free_space(join_path(folder.path(), "gone")).status(), Code::kIoError);  // for a client, 404 would be wrong
}

TEST_CASE("files are private, and an existing name or a link is refused") {
  const test::TempFolder folder;
  Fs& fs = real_env().fs;
  const std::string path = join_path(folder.path(), "a");
  static_cast<void>(must(fs.create(path)));
  struct stat info {};
  REQUIRE(::stat(path.c_str(), &info) == 0);
  CHECK((info.st_mode & 0777) == 0600);
  CHECK_CODE(fs.create(path).status(), Code::kAlreadyExists);
  CHECK_CODE(fs.open_read(join_path(folder.path(), "zz")).status(), Code::kNotFound);
  // A link is never followed: create refuses it, and create_or_replace removes the link only.
  const std::string link = join_path(folder.path(), "MANIFEST.tmp");
  REQUIRE_OK(must(fs.create_or_replace(path))->write_at(0, bytes_of("target")));
  REQUIRE(::symlink(path.c_str(), link.c_str()) == 0);
  CHECK_CODE(fs.create(link).status(), Code::kAlreadyExists);
  REQUIRE_OK(must(fs.create_or_replace(link))->write_at(0, bytes_of("new")));
  CHECK(must(must(fs.open_read(path))->size()) == 6);
  CHECK(must(must(fs.open_read(link))->size()) == 3);
  const std::string sub = join_path(folder.path(), "sub");
  REQUIRE_OK(fs.create_folder(sub));
  REQUIRE_OK(fs.create_folder(sub));
  REQUIRE(::stat(sub.c_str(), &info) == 0);
  CHECK((info.st_mode & 0777) == 0700);
  CHECK_CODE(fs.create_folder(path), Code::kInvalidArgument);
}

TEST_CASE("something that is not a normal file is damage, and the call never waits for it") {
  const test::TempFolder folder;
  Fs& fs = real_env().fs;
  const auto path = [&](const char* name) { return join_path(folder.path(), name); };
  static_cast<void>(must(fs.create(path("file"))));
  REQUIRE(::mkfifo(path("pipe").c_str(), 0600) == 0);
  REQUIRE_OK(fs.create_folder(path("folder")));
  REQUIRE(::symlink(path("file").c_str(), path("link").c_str()) == 0);
  REQUIRE(::symlink(path("nothing").c_str(), path("dead link").c_str()) == 0);
  const int socket = ::socket(AF_UNIX, SOCK_STREAM, 0);
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  REQUIRE(path("socket").size() < sizeof address.sun_path);
  std::strcpy(address.sun_path, path("socket").c_str());
  REQUIRE(::bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof address) == 0);
  for (const std::string& name : {path("pipe"), path("folder"), path("link"), path("dead link"), path("socket"), std::string("/dev/null")}) {
    CAPTURE(name);
    const pid_t child = ::fork();  // a call that waits would stop the whole test program
    REQUIRE(child >= 0);
    if (child == 0) {
      ::signal(SIGALRM, SIG_DFL);
      ::alarm(5);
      ::_exit(fs.open_read(name).status().code() == Code::kDamaged ? 0 : 1);
    }
    int state = 0;
    REQUIRE(::waitpid(child, &state, 0) == child);
    CHECK(WIFEXITED(state));
    CHECK(WEXITSTATUS(state) == 0);
  }
  ::close(socket);
}

TEST_CASE("a LOCK that is no normal file is refused, and nothing is written to it") {
  const test::TempFolder folder;
  Fs& fs = real_env().fs;
  const auto path = [&](const char* name) { return join_path(folder.path(), name); };
  REQUIRE(::mkfifo(path("LOCK").c_str(), 0600) == 0);
  CHECK_CODE(fs.lock(folder.path(), "note").status(), Code::kIoError);
  REQUIRE_OK(fs.remove(path("LOCK")));
  REQUIRE(::symlink(path("other").c_str(), path("LOCK").c_str()) == 0);
  CHECK_FALSE(fs.lock(folder.path(), "note").ok());
  CHECK_CODE(fs.open_read(path("other")).status(), Code::kNotFound);
}

TEST_CASE("a rename between two names of one file does nothing and says ok") {
  const test::TempFolder folder;
  Fs& fs = real_env().fs;
  const auto path = [&](const char* name) { return join_path(folder.path(), name); };
  static_cast<void>(must(fs.create(path("a"))));
  REQUIRE(::link(path("a").c_str(), path("b").c_str()) == 0);
  REQUIRE_OK(fs.rename(path("a"), path("b")));
  CHECK(must(fs.list(folder.path())) == std::vector<std::string>{"a", "b"});
}

TEST_CASE("a file that was opened to read can not be written") {
  const test::TempFolder folder;
  Fs& fs = real_env().fs;
  const std::string path = join_path(folder.path(), "a");
  REQUIRE_OK(must(fs.create(path))->write_at(0, bytes_of("old")));
  auto file = must(fs.open_read(path));
  CHECK_CODE(file->write_at(0, bytes_of("new")), Code::kIoError);
  Bytes out(3);
  REQUIRE_OK(read_exact(*file, 0, out));
  CHECK(out == bytes_of("old"));
}

TEST_CASE("a folder that other users can change is refused, and its mode stays as it was") {
  const test::TempFolder folder;
  Fs& fs = real_env().fs;
  for (const mode_t mode : {mode_t{0720}, mode_t{0702}, mode_t{0777}}) {
    REQUIRE(::chmod(folder.path().c_str(), mode) == 0);
    CHECK_CODE(fs.create_folder(folder.path()), Code::kInvalidArgument);
    struct stat info {};
    REQUIRE(::stat(folder.path().c_str(), &info) == 0);
    CHECK((info.st_mode & 0777) == mode);
  }
  REQUIRE(::chmod(folder.path().c_str(), 0755) == 0);
  CHECK(fs.create_folder(folder.path()).ok());
}

TEST_CASE("a folder has one owner, inside a process and between processes") {
  const test::TempFolder folder;
  Fs& fs = real_env().fs;
  auto lock = must(fs.lock(folder.path(), "process 1"));
  CHECK_CODE(fs.lock(folder.path(), "again").status(), Code::kLocked);

  const auto child_can_lock = [&] {
    const pid_t child = ::fork();
    REQUIRE(child >= 0);
    if (child == 0) {
      const auto result = fs.lock(folder.path(), "child");
      const bool names_owner = result.status().message().find("process 1") != std::string::npos;
      ::_exit(result.ok() ? 0 : names_owner ? 1 : 2);
    }
    int state = 0;
    REQUIRE(::waitpid(child, &state, 0) == child);
    return WEXITSTATUS(state);
  };
  CHECK(child_can_lock() == 1);  // refused, and the message names the owner
  lock.reset();
  CHECK(child_can_lock() == 0);
  auto again = must(fs.lock(folder.path(), "process 1"));
  CHECK(child_can_lock() == 1);

  // The same folder under another name is refused, and the attempt must not drop the lock.
  const test::TempFolder other;
  const std::string link = join_path(other.path(), "link");
  REQUIRE(::symlink(folder.path().c_str(), link.c_str()) == 0);
  CHECK_CODE(fs.lock(link, "second path").status(), Code::kLocked);
  CHECK(child_can_lock() == 1);
}

TEST_CASE("paths are joined and split") {
  CHECK(join_path("a", "b") == "a/b");
  CHECK(join_path("a/", "b") == "a/b");
  CHECK(parent_folder("a/b") == "a");
  CHECK(parent_folder("a/b/") == "a");
  CHECK(parent_folder("a") == ".");
  CHECK(parent_folder("/a") == "/");
}

TEST_CASE("a full path stays right when the program changes its working folder") {
  const test::TempFolder folder;
  Fs& fs = real_env().fs;
  const std::string root = std::filesystem::canonical(folder.path()).string();
  std::filesystem::create_directory(root + "/a");
  std::filesystem::create_directory_symlink(root + "/a", root + "/link");
  const std::filesystem::path before = std::filesystem::current_path();
  std::filesystem::current_path(root);
  CHECK(must(fs.full_path("a")) == root + "/a");
  CHECK(must(fs.full_path("./a")) == root + "/a");
  CHECK(must(fs.full_path("link")) == root + "/a");  // one folder has one name
  CHECK(must(fs.full_path("new")) == root + "/new");
  CHECK(must(fs.full_path("link/new")) == root + "/a/new");
  CHECK(must(fs.full_path("/")) == "/");
  CHECK_CODE(fs.full_path("no/new").status(), Code::kNotFound);
  std::filesystem::current_path(before);
}

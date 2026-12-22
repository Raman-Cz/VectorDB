// The simulated disk without faults answers like the real one. If it accepted a call that the real
// disk refuses, every simulated test would pass and the program would fail on a real machine.
#include "base/checksum.h"
#include "fs/posix_calls.h"
#include "fs_test_disk.h"

using namespace vw;
using namespace vw::test;

namespace {

// The real disk, but no sync reaches the drive. This test is about answers, not about safety.
const PosixCalls& calls_without_sync() {
  static const PosixCalls calls = [] {
    PosixCalls quick = real_posix_calls();
#if defined(__APPLE__)
    quick.fcntl = [](int, int) { return 0; };
#else
    quick.fdatasync = [](int) { return 0; };
#endif
    quick.fsync = [](int) { return 0; };
    return quick;
  }();
  return calls;
}

struct Answer {
  std::string call;
  Status status;
  std::string more = {};  // what the call found
  std::string text() const { return call + " " + code_name(status.code()) + more; }
};

// One of the two disks with its open files. Paths are relative to its folder.
struct Side {
  Fs& fs;
  std::string folder;
  std::vector<std::unique_ptr<File>> files;
  std::unique_ptr<FolderLock> lock;

  std::string path(const std::string& name) const { return join_path(folder, name); }
  Status keep(Result<std::unique_ptr<File>> file) {
    if (file.ok()) files.push_back(std::move(file).value());
    return file.status();
  }
  Answer list(const std::string& path) {
    const auto names = fs.list(path);
    Answer answer{"list", names.status()};
    if (names.ok()) for (const std::string& name : names.value()) answer.more += " " + name;
    return answer;
  }
  Answer take_lock(const std::string& path) {
    auto result = fs.lock(path, "me");
    if (result.ok()) lock = std::move(result).value();
    return {"lock", result.status()};
  }
  static Answer read_all(File& file) {
    Bytes out(40000);
    const auto n = file.read_at(0, out);
    if (!n.ok()) return {"read", n.status()};
    return {"read", {}, " " + std::to_string(must(file.size())) + " " + std::to_string(crc32c(ByteSpan(out).first(n.value())))};
  }

  Answer step(uint64_t what, const std::string& a, const std::string& b, uint64_t number) {
    switch (what) {
      case 0: return {"create", keep(fs.create(path(a)))};
      case 1: return {"create_or_replace", keep(fs.create_or_replace(path(a)))};
      case 2: return {"open_read", keep(fs.open_read(path(a)))};
      case 3: return {"rename", fs.rename(path(a), path(b))};
      case 4: return {"remove", fs.remove(path(a))};
      case 5: return {"create_folder", fs.create_folder(path(a))};
      case 6: return {"sync_folder", fs.sync_folder(path(a))};
      case 14: return {"remove_folder", fs.remove_folder(path(a))};
      case 7: return list(a == "0" ? folder : path(a));
      case 8:
        if (number % 2 == 0) lock.reset();
        return take_lock(a == "0" || a == "no" ? path(a) : folder);
      default: break;
    }
    if (files.empty()) return {"nothing", {}};
    File& file = *files[number % files.size()];
    if (what == 9) return {"sync", file.sync(SyncKind::kFull)};
    if (what == 10) return read_all(file);
    return {"write", file.write_at(number % 9000, Bytes(number / 7 % 9000, static_cast<uint8_t>(number / 3)))};
  }
};

}  // namespace

TEST_CASE("without faults, the simulated disk gives the same answers as the real one") {
  std::set<std::string> answers;
  for (uint64_t seed = seed_or(1); seed < seed_or(1) + 60; ++seed) {
    CAPTURE(seed);
    std::mt19937_64 random(seed);
    const TempFolder folder;
    const auto real = make_posix_fs(calls_without_sync());
    SimFs simulated(seed);
    REQUIRE_OK(simulated.create_folder("db"));
    Side on_real{*real, folder.path(), {}, nullptr};
    Side on_simulated{simulated, "db", {}, nullptr};
    // Only "sub" can become a folder, because the simulated disk renames no folders.
    const std::vector<std::string> names = {"0", "1", "2", "sub/0", "sub/1", "sub", "no/0", "no", "LOCK"};
    for (int i = 0; i < 150; ++i) {
      const uint64_t what = random() % 15;
      std::string a = names[random() % names.size()];
      const std::string b = names[random() % names.size()];
      if (what == 3 && a == "sub") a = "0";
      if (what == 5 && !simulated.content("db/" + a).has_value() && a != "no/0") a = "sub";
      const uint64_t number = random();
      const Answer wanted = on_real.step(what, a, b, number);
      CAPTURE(a);
      CAPTURE(b);
      REQUIRE(on_simulated.step(what, a, b, number).text() == wanted.text());
      answers.insert(wanted.call + " " + code_name(wanted.status.code()));
    }
  }
  // The run met every kind of refusal, so the comparison above means something.
  for (const std::string answer :
       {"create ok", "create already_exists", "create not_found", "create io_error", "create_or_replace ok",
        "create_or_replace not_found", "create_or_replace io_error", "open_read ok", "open_read damaged", "open_read not_found",
        "open_read io_error", "rename ok", "rename not_found", "rename io_error", "remove ok", "remove not_found", "remove io_error",
        "remove_folder ok", "remove_folder not_found", "remove_folder io_error", "create_folder ok", "create_folder invalid_argument", "create_folder not_found", "create_folder io_error", "sync_folder ok",
        "sync_folder not_found", "sync_folder io_error", "list ok", "list not_found", "list io_error", "lock ok", "lock locked",
        "lock not_found", "lock io_error", "write ok", "write io_error", "sync ok", "read ok"}) {
    CAPTURE(answer);
    CHECK(answers.contains(answer));
  }
}

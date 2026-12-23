// Target "log": whole log files. The input is a small program that writes them, with correct
// proofs and checksums and with hostile numbers, lengths, cuts and damage.
// src/wal must give the same groups as the second reader of tests/unit, or refuse the same logs.
// That reader shares no code with src/wal.
#include <algorithm>

#include "base/check.h"
#include "fuzz_chooser.h"
#include "fuzz_files.h"
#include "fuzz_mutations.h"
#include "unit/wal_second_reader.h"

using namespace vw;
using namespace vw::fuzz;

namespace {

constexpr wal::Identity kIdentity = {{1, 2, 3}, {4, 5, 6}};
constexpr wal::Identity kStranger = {{1, 2, 3}, {4, 5, 7}};  // the same database id, but not its secret
constexpr size_t kMaxFile = 150'000;  // more bytes cost time and add no new case

// What a writer without faults would write next. Most steps follow it.
struct Next {
  uint64_t number = 3;
  uint64_t epoch = 5;
  uint64_t group = 1;
  uint64_t seq = 1;
};

class Writer {
 public:
  explicit Writer(Chooser& choose) : choose_(choose) {}

  second::Logs write() {
    start_file();
    for (int step = 0; step < 60 && choose_.more(); ++step) one_step();
    return std::move(logs_);
  }

 private:
  Bytes& file() { return logs_[next_.number]; }

  // Mostly `right`. Sometimes one beside it, and sometimes any number.
  uint64_t near(uint64_t right) {
    if (!choose_.one_in(8)) return right;
    const size_t choice = choose_.pick(8);
    return choice < 4 ? right + choice - 2 : (choice == 4 ? UINT64_MAX : (choice == 5 ? 0 : choose_.raw<uint64_t>()));
  }

  void start_file() {
    const uint64_t first = near(next_.group);
    file() = second::file_header(kIdentity, near(next_.number), next_.epoch, first, choose_.one_in(64) ? 2 : 1,
                                 choose_.one_in(64) ? 1 : 0);
  }

  void add_group() {
    if (file().size() > kMaxFile) return;
    wal::GroupHeader header;
    header.count = choose_.raw<uint8_t>();
    header.epoch = near(next_.epoch);
    header.group = near(next_.group);
    header.first_seq = near(next_.seq);
    header.durable_group = choose_.one_in(3) ? header.group : near(next_.group - 1);
    header.time_ms = choose_.raw<uint8_t>();
    size_t length = choose_.raw<uint8_t>();
    if (choose_.one_in(8)) length = 4096 - 64 - 2 + choose_.pick(5);  // around the end of a block
    if (choose_.one_in(16)) length = choose_.raw<uint16_t>();
    // A stranger can write a group where only the proof is wrong.
    const wal::Identity& author = choose_.one_in(16) ? kStranger : kIdentity;
    Bytes group = second::make_group(author, next_.number, file().size(), header, Bytes(length, 0x31));
    if (choose_.one_in(16)) hostile_length(group);
    group.resize(second::round_up(group.size()));
    file().insert(file().end(), group.begin(), group.end());
    next_.group = header.group + 1;
    next_.seq = header.first_seq + header.count;
  }

  // The proof and the checksum are correct for the bytes that are there.
  void hostile_length(Bytes& group) {
    constexpr std::array<uint32_t, 6> kLengths = {0, 64, 4096, 67108864, 68157440, UINT32_MAX};
    second::poke<uint32_t>(group, 8, choose_.one_in(3) ? choose_.raw<uint32_t>() : choose_.any_of(kLengths));
    second::finish_group(group, kIdentity, next_.number, file().size());
  }

  void damage() {
    Bytes& bytes = file();
    if (bytes.empty()) return;
    const size_t at = choose_.raw<uint32_t>() % bytes.size();
    switch (choose_.pick(5)) {
      case 0: bytes.resize(at); break;
      case 1: bytes[at] ^= choose_.raw<uint8_t>(); break;
      case 2: bytes.resize(at / 4096 * 4096); break;
      case 3: std::fill_n(bytes.begin() + static_cast<std::ptrdiff_t>(at / 4096 * 4096), std::min<size_t>(4096, bytes.size() - at / 4096 * 4096), uint8_t{0}); break;
      default: copy_block(bytes, at); break;
    }
  }
  // A group of this file or of another one, at a place where it was not written.
  void copy_block(Bytes& bytes, size_t at) {
    const Bytes source = choose_.one_in(2) ? logs_.begin()->second : bytes;
    const size_t from = choose_.raw<uint16_t>() * size_t{4096};
    if (from + 4096 > source.size()) return;
    bytes.resize(std::max(bytes.size(), at / 4096 * 4096 + 4096));
    std::copy_n(source.begin() + static_cast<std::ptrdiff_t>(from), 4096, bytes.begin() + static_cast<std::ptrdiff_t>(at / 4096 * 4096));
  }

  void next_file() {
    next_.number = std::max<uint64_t>(near(next_.number + 1), 1);
    if (choose_.one_in(3)) next_.epoch = near(next_.epoch + 1);
    start_file();
  }

  void one_step() {
    switch (choose_.pick(10)) {
      case 0: next_file(); break;
      case 1: damage(); break;
      case 2: file().resize(file().size() + 4096 * choose_.pick(4)); break;  // zeros behind the end
      case 3: next_.group = near(next_.group); break;  // an open that used other numbers
      default: add_group(); break;
    }
  }

  Chooser& choose_;
  Next next_;
  second::Logs logs_;
};

second::CodeAnswer read_with_code(const second::Logs& logs, uint64_t oldest, uint64_t first, uint64_t safe) {
  BytesFolder folder;
  for (const auto& [number, bytes] : logs) folder.add(wal::log_name(number), bytes);
  // Names that are no logs. Nobody may read them.
  for (const char* name : {"MANIFEST", ".wal", "3.wal", "00000003.wal2", "99999999999999999999.wal", "0000000x.wal"}) {
    folder.add(name, Bytes(10, 1));
  }
  second::CodeAnswer out;
  uint64_t expected = first;
  const auto result = wal::read_logs(folder, "db", kIdentity, oldest, first, safe, [&](const wal::GroupHeader& header, ByteSpan payload) {
    VW_CHECK(header.group == expected++);
    out.groups.push_back({header, Bytes(payload.begin(), payload.end())});
    return Status();
  });
  out.status = result.status();
  if (result.ok()) out.report = result.value();
  return out;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  Chooser choose({data, size});
  const uint64_t oldest = choose.one_in(16) ? choose.raw<uint8_t>() : 3;
  const uint64_t first = choose.one_in(16) ? choose.raw<uint64_t>() : 1;
  const uint64_t safe = choose.one_in(4) ? choose.raw<uint8_t>() : 0;
  const second::Logs logs = Writer(choose).write();
  const second::CodeAnswer code = read_with_code(logs, oldest, first, safe);
  if (oldest == 0 || first == 0) {
    VW_CHECK(code.status.code() == Code::kInvalidArgument);
    return 0;
  }
  const std::string difference = second::difference(code, second::read_logs(logs, kIdentity, oldest, first, safe));
  if (!difference.empty()) std::fprintf(stderr, "%s\n", difference.c_str());
  VW_CHECK(difference.empty());
  return 0;
}

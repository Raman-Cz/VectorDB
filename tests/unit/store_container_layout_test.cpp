// Files from the second writer: a wrong place, order or length of a section is refused although every
// checksum is right, and no byte can be added, removed or moved. Written by the reviewer.
#include <functional>
#include <limits>

#include "store_test_layout.h"

using namespace vw;
using namespace vw::store;
using namespace vw::test;

namespace {

constexpr uint64_t kMax64 = std::numeric_limits<uint64_t>::max();

Status open_and_check(const Bytes& bytes) {
  OneFile file(bytes);
  VW_ASSIGN(const auto reader, file.open());
  return reader.check_all();
}

}  // namespace

TEST_CASE("a second writer from the layout table gives the same file") {
  for (const Sections& s : {Sections{}, Sections{{"a", {}}}, Sections{{"a", pattern(70)}, {"b", {}}, {"c", pattern(64, 2)}},
                            Sections{{"x", pattern(65536 * 2 + 1)}, {"y", pattern(65536 - 64)}}}) {
    CHECK(raw_file(place(s)) == container_bytes(s));
  }
}

TEST_CASE("sections that overlap, share a name, leave a gap or stand in another order are refused") {
  const Sections sections = {{"aaaa", pattern(100)}, {"bbbb", pattern(200, 2)}, {"cccc", pattern(64, 3)}};
  const Raw good = place(sections);
  REQUIRE_OK(open_and_check(raw_file(good)));
  const auto refused = [&](const char* what, const std::function<void(Raw&)>& change) {
    CAPTURE(what);
    Raw bad = good;
    change(bad);
    OneFile file(raw_file(bad));
    check_refused_by_a_rule(file.open().status());
  };
  const auto zeros = [](Raw& r, uint64_t at) { r.body.insert(r.body.begin() + static_cast<std::ptrdiff_t>(at), 64, uint8_t{0}); };
  refused("the same bytes twice", [](Raw& r) { r.entries[1].offset = r.entries[0].offset; });
  refused("one inside of another", [](Raw& r) { r.entries[1].offset = 4096 + 64; });
  refused("every section is the whole body", [](Raw& r) { for (Entry& e : r.entries) e = {e.name, 4096, r.body.size()}; });
  refused("a long section in front of others", [](Raw& r) { r.entries[0].length = r.body.size(); });
  refused("one name twice", [](Raw& r) { r.entries[2].name = "aaaa"; });
  refused("an empty name", [](Raw& r) { r.entries[2].name.clear(); });
  refused("a gap before the first section", [&](Raw& r) { zeros(r, 0); for (Entry& e : r.entries) e.offset += 64; });
  refused("a gap between two sections", [&](Raw& r) { zeros(r, 128); r.entries[1].offset += 64; r.entries[2].offset += 64; });
  refused("a gap after the last section", [&](Raw& r) { zeros(r, r.body.size()); });
  refused("a section that is not listed", [](Raw& r) { r.entries.pop_back(); });
  refused("another order in the footer", [](Raw& r) { std::swap(r.entries[0], r.entries[2]); });
  refused("a body that is not a multiple of 64", [](Raw& r) { r.body.push_back(0); });
  for (const uint64_t huge : {kMax64, kMax64 - 63, kMax64 - 4095, kMax64 - 4159, uint64_t{1} << 63}) {
    CAPTURE(huge);
    for (size_t i = 0; i < 3; ++i) {
      refused("a huge offset", [&](Raw& r) { r.entries[i].offset = huge; });
      refused("a huge length", [&](Raw& r) { r.entries[i].length = huge; });
      refused("a sum that comes round to the right end", [&](Raw& r) { r.entries[i].length = kMax64 - r.entries[i].offset + 1 + 4096; });
    }
  }
}

TEST_CASE("extra bytes in or behind the end of a file are refused") {
  const Bytes good = raw_file(place({{"a", pattern(100)}, {"b", pattern(300, 2)}}));
  const Layout l = layout_of(good);
  const auto refused = [](const Bytes& bad) {
    OneFile file(bad);
    check_refused_by_a_rule(file.open().status());
  };
  for (const uint64_t from : {uint64_t{0}, kHeader, l.footer_at, l.tail_at}) {  // a copy of the end, or of everything
    Bytes bad = good;
    bad.insert(bad.end(), good.begin() + static_cast<std::ptrdiff_t>(from), good.end());
    refused(bad);
  }
  for (const size_t extra : {1U, 4U, 28U, 64U, 4096U}) {
    CAPTURE(extra);
    Bytes behind = good;
    behind.resize(good.size() + extra);
    refused(behind);
    // Between the footer and the tail: once outside of the footer, once as a part of it with a right checksum.
    Bytes between = good;
    between.insert(between.begin() + static_cast<std::ptrdiff_t>(l.tail_at), extra, uint8_t{0});
    refused(between);
    put_at(between, l.tail_at + extra + 8, l.footer_length + extra);
    put_at(between, l.tail_at + extra + 16, crc32c(ByteSpan(between).subspan(l.footer_at, l.footer_length + extra)));
    refused(between);
  }
}

TEST_CASE("a byte that is added, removed or moved anywhere is found") {
  const Bytes good = raw_file(place({{"a", pattern(100)}, {"zeros", Bytes(200, 0)}, {"b", pattern(30, 2)}}));
  for (size_t at = 0; at < good.size(); at += at < 4000 ? 7 : 1) {
    CAPTURE(at);
    const auto here = static_cast<std::ptrdiff_t>(at);
    Bytes added = good;
    added.insert(added.begin() + here, good[at]);  // the same byte twice
    CHECK_CODE(open_and_check(added), Code::kDamaged);
    Bytes removed = good;
    removed.erase(removed.begin() + here);
    CHECK_CODE(open_and_check(removed), Code::kDamaged);
    removed.insert(removed.end() - 28, 0);  // the size and the tail are right again
    if (removed != good) CHECK_CODE(open_and_check(removed), Code::kDamaged);
  }
}

TEST_CASE("chunks that change places are found") {
  Bytes bad = raw_file(place({{"a", pattern(3 * 65536)}}));
  const auto body = bad.begin() + 4096;
  std::swap_ranges(body, body + 65536, body + 65536);
  CHECK_CODE(open_and_check(bad), Code::kDamaged);
}

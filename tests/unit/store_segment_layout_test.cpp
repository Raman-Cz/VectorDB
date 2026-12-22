// The stored form of a segment, byte by byte: a change by accident is noticed here.
#include "store_test_layout.h"
#include "store_test_segments.h"

using namespace vw;
using namespace vw::store;
using namespace vw::test;

namespace {

// Made by a separate program from the tables in container.cpp and segment_format.h, and not by the code under
// test. If a test here fails, the stored form changed, and files of older versions are read wrongly.
// Then the format version must go up. Do not replace these bytes.
// 5320 bytes. What is not listed is zero.
const FixedBytes kSegmentBytes = {5320, {
    {0, "76656377656c6c46010000000000000000000000020000000102030405060708090a0b0c0d0e0f1022"},
    {4092, "8deabbf903000000010000000000000002000000020000000000000001000000020000000400000001"},
    {4168, "0100000000000000040000000000000004"},
    {4224, "61626364"},
    {4304, "020000000000000003"},
    {4352, "010203"},
    {4424, "0200000000000000020000000000000002"},
    {4480, "05"},
    {4544, "6869"},
    {4610, "803f000020c00000000000004040000080400000a040"},
    {4672, "01"},
    {4739, "3f"},
    {4800, "090807"},
    {4864, "0d00000004000000726f7773001000000000000028000000000000000a0000006964732e7374617274734010"},
    {4914, "2000000000000000090000006964732e6279746573801000000000000004000000000000000f0000006d657461646174"},
    {4962, "612e737461727473c01000000000000020000000000000000e0000006d657461646174612e62797465730011"},
    {5012, "03000000000000000d000000746578742e322e737461727473401100000000000020000000000000000e000000746578"},
    {5060, "742e322e70726573656e74801100000000000001000000000000000c000000746578742e322e6279746573c011"},
    {5111, "02000000000000000e000000766563746f72732e312e726f77730012"},
    {5153, "0e000000766563746f72732e312e64617461001200000000000018000000000000000e000000766563746f72732e342e"},
    {5201, "726f7773401200000000000004000000000000000e000000766563746f72732e342e64617461801200000000000004"},
    {5255, "0d00000065787472612e636f6465732e31c012000000000000030000000000000081136cec0013000000000000ac01"},
    {5308, "9ee7d30876656377656c6c45"},
}};

// The content of these bytes: an empty id, a row without a text, an empty text, a column with a
// vector for every row and one with a single vector.
SegmentContent fixed_segment() {
  SegmentContent c;
  c.ids = {"a", "bcd", ""};
  c.metadata = {{}, {1, 2}, {3}};
  c.texts[2] = {"hi", std::nullopt, ""};
  c.vectors[1] = {2, {}, {1, -2.5F, 0, 3, 4, 5}};
  c.vectors[4] = {1, {1}, {0.5F}};
  c.extra["codes.1"] = {9, 8, 7};
  return c;
}

}  // namespace

TEST_CASE("the stored form of a segment is exactly the one of format version 1") {
  const Bytes fixed = unpack(kSegmentBytes);
  const Bytes written = segment_bytes(fixed_segment());
  CHECK(first_difference(written, fixed) == fixed.size());
  CHECK(written.size() == fixed.size());
  OneFile disk(fixed);
  check_same_content(*must(open_sample(disk.fs())), fixed_segment());
}

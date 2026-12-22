// Turns a legal request into an illegal one.
#include <limits>

#include "model/workload.h"

namespace vw::model {

void spoil(Op& op, Dice& dice) {
  const std::vector<std::string> bad_ids = {"", std::string(513, 'x'), "line\nbreak", "\xFF\xFE", "\xED\xA0\x80"};
  if (op.kind == OpKind::kCreate) {
    op.spec.name = dice.from(std::vector<std::string>{"", "with space", std::string(65, 'n'), "docs/..", "caf\xC3\xA9"});
  } else if (op.kind == OpKind::kPut && !op.rows.empty()) {
    Row& row = op.rows.back();  // the rows before it are fine, and must not be stored
    const uint64_t way = dice.pick(6);
    if (way == 0) row.id = dice.from(bad_ids);
    if (way == 1) row.vectors["v9"] = {1, 2};
    if (way == 2) row.texts["none"] = "text";
    if (way == 3) row.metadata["year"] = {std::numeric_limits<double>::infinity()};
    if (way == 4) row.metadata["tenant"] = {std::string("\xC0\xAF")};
    if (way == 5 && !row.vectors.empty()) {
      std::vector<float>& vector = row.vectors.begin()->second;
      const uint64_t fault = dice.pick(4);
      if (fault == 0) vector.push_back(1);
      if (fault == 1) vector[0] = std::numeric_limits<float>::quiet_NaN();
      if (fault == 2) vector.assign(vector.size(), 0.0F);
      if (fault == 3) vector[0] = 3e18F;
    }
  } else if (op.kind == OpKind::kSearch) {
    const uint64_t way = dice.pick(7);
    if (way == 0) op.search.k = 0;
    if (way == 1) op.search.k = 1001;
    if (way == 2) op.search.effort = dice.chance(50) ? 9 : 4097;
    if (way == 3) op.search.text = " ?! ";
    if (way == 4) op.search.filter = filter::Filter{};
    if (way == 5) op.search.vector = std::vector<float>(17, 1.0F);
    if (way == 6) op.search.vector_field = "v9";
    if (way == 6 && !op.search.vector) op.search.vector = std::vector<float>{1};
  } else if (op.kind == OpKind::kList) {
    const uint64_t way = dice.pick(3);
    if (way == 0) op.list.limit = 0;
    if (way == 1) op.list.limit = 10'001;
    if (way == 2) op.list.missing_vector = "v9";
  } else if (op.kind == OpKind::kGet) {
    if (dice.chance(50)) op.ids.clear();
    if (!op.ids.empty()) op.ids.push_back(dice.from(bad_ids));
  } else if (op.kind == OpKind::kRemoveWhere) {
    op.filter = filter::Filter{};
    if (dice.chance(50)) *op.filter = {filter::Op::kExists, "no_such", {}, {}};
  } else if (op.kind == OpKind::kRemove) {
    op.ids.push_back(dice.from(bad_ids));
  }
}

}  // namespace vw::model

#include "engine/file_hold.h"

#include "base/check.h"
#include "wal/wal.h"

namespace vw {

void HeldNames::add(const std::vector<std::string>& names) {
  std::lock_guard guard(mutex_);
  for (const std::string& name : names) counts_.try_emplace(name, 0);  // all that can fail comes first
  for (const std::string& name : names) ++counts_.find(name)->second;
}

void HeldNames::release(const std::vector<std::string>& names) {
  for (const std::string& name : names) release(name);
}

void HeldNames::release(const std::string& name) {
  std::lock_guard guard(mutex_);
  const auto it = counts_.find(name);
  VW_CHECK(it != counts_.end() && it->second > 0);
  if (--it->second == 0) counts_.erase(it);
}

bool HeldNames::contains(const std::string& name) const {
  std::lock_guard guard(mutex_);
  const auto it = counts_.find(name);
  return it != counts_.end() && it->second > 0;
}

FileHold::FileHold(std::shared_ptr<HeldNames> held, store::Manifest manifest, std::vector<LogPart> logs, uint64_t seq)
    : held_(std::move(held)), manifest_(std::move(manifest)), logs_(std::move(logs)), seq_(seq) {
  for (const store::SegmentEntry& entry : manifest_.segments) {
    data_files_.push_back(store::file_name(store::FileKind::kSegment, entry.number));
    for (const auto& [field, number] : entry.graphs) data_files_.push_back(store::file_name(store::FileKind::kGraph, number));
  }
  names_ = data_files_;
  for (const LogPart& log : logs_) names_.push_back(wal::log_name(log.number));
  held_->add(names_);
}

FileHold::~FileHold() { held_->release(names_); }

}  // namespace vw

// An open file of the simulated disk. It only passes each call on to SimFs, which holds the lock.
// Design: docs/DESIGN.md section 16.
#pragma once

#include "fs/sim_fs.h"

namespace vw {

class SimFile final : public File {
 public:
  SimFile(SimFs& fs, SimFs::Handle handle) : fs_(fs), handle_(std::move(handle)) {}
  Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override { return fs_.file_read(handle_, offset, out); }
  Status write_at(uint64_t offset, ByteSpan bytes) override { return fs_.file_write(handle_, offset, bytes); }
  Status sync(SyncKind) override { return fs_.file_sync(handle_); }
  Result<uint64_t> size() override { return fs_.file_size(handle_); }

 private:
  SimFs& fs_;
  SimFs::Handle handle_;
};

}  // namespace vw

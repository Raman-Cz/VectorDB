#include "engine/salvage_fs.h"

#include <algorithm>

#include "base/plant.h"

namespace vw {
namespace {

// A dying disk can take seconds for each bad block. After so many, a piece that fails is given up as
// a whole, so the time stays limited.
constexpr uint32_t kMaxBadBlocks = 1024;

class SalvageFile final : public ReadOnlyFile {
 public:
  SalvageFile(std::unique_ptr<File> file, uint64_t size) : ReadOnlyFile(std::move(file)), size_(size) {}
  Result<uint64_t> size() override { return size_; }

  Result<size_t> read_at(uint64_t offset, std::span<uint8_t> out) override {
    if (offset >= size_) return size_t{0};
    out = out.first(std::min<uint64_t>(out.size(), size_ - offset));
    if (read_piece(offset, out) || VW_PLANT("engine.bad_block_costs_the_piece")) return out.size();
    for (uint64_t done = 0; done < out.size();) {
      const uint64_t at = offset + done;
      const std::span<uint8_t> block = out.subspan(done, std::min(out.size() - done, kBlockSize - (VW_PLANT("engine.bad_block_not_aligned") ? 0 : at % kBlockSize)));
      if (bad_blocks_ < kMaxBadBlocks && !read_piece(at, block)) ++bad_blocks_;
      done += block.size();
    }
    return out.size();
  }

 private:
  // Leaves zeros in `out` after an error.
  bool read_piece(uint64_t offset, std::span<uint8_t> out) {
    const Result<size_t> count = file_->read_at(offset, out);
    if (count.ok() && count.value() == out.size()) return true;
    std::ranges::fill(out, uint8_t{0});
    return false;
  }
  const uint64_t size_;
  uint32_t bad_blocks_ = 0;
};

}  // namespace

Result<std::unique_ptr<File>> SalvageFs::open_read(const std::string& path) {
  VW_ASSIGN(auto file, disk_.open_read(path));
  VW_ASSIGN(const uint64_t size, file->size());
  return std::unique_ptr<File>(std::make_unique<SalvageFile>(std::move(file), size));
}

}  // namespace vw

#include "fs/fs.h"

namespace vw {

std::string join_path(const std::string& folder, const std::string& name) {
  if (folder.empty() || folder.back() == '/') return folder + name;
  return folder + "/" + name;
}

std::string parent_folder(const std::string& path) {
  std::string trimmed = path;
  while (trimmed.size() > 1 && trimmed.back() == '/') trimmed.pop_back();
  const size_t slash = trimmed.rfind('/');
  if (slash == std::string::npos) return ".";
  return slash == 0 ? "/" : trimmed.substr(0, slash);
}

Status read_exact(File& file, uint64_t offset, std::span<uint8_t> out) {
  VW_ASSIGN(const size_t n, file.read_at(offset, out));
  if (n != out.size()) {
    return damaged("the file ends at byte " + std::to_string(offset + n) + ", but " +
                   std::to_string(offset + out.size()) + " bytes are needed");
  }
  return {};
}

}  // namespace vw

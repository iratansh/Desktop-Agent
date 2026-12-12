#include "sandbox.h"

#include <algorithm>
#include <system_error>

namespace da {

Sandbox::Sandbox(const fs::path& root) {
  std::error_code ec;
  root_ = fs::canonical(root, ec);  // resolves symlinks in the root itself, once - put error in ec, don't throw
  if (ec) {
    throw std::runtime_error("cannot open root '" + root.string() + "': " + ec.message());
  }
  if (!fs::is_directory(root_)) {
    throw std::runtime_error("root '" + root_.string() + "' is not a directory");
  }
}

bool Sandbox::is_hidden_name(const std::string& name) {
  return !name.empty() && name.front() == '.';
}

fs::path Sandbox::resolve(const std::string& rel) const {
  if (rel.find('\0') != std::string::npos) throw ToolError("path contains a NUL byte");
  if (rel.empty() || rel == "." || rel == "./") return root_;
  if (rel.front() == '~') {
    throw ToolError("'~' is not allowed; paths are relative to the desktop root");
  }

  const fs::path p(rel);
  if (p.is_absolute() || p.has_root_name() || p.has_root_directory()) {
    throw ToolError("absolute paths are not allowed; use a path relative to the desktop root");
  }

  // Walk one component at a time, checking each prefix on disk, so a symlink
  // anywhere along the way (not just at the end) is caught.
  fs::path out = root_;
  for (const auto& comp : p) {
    const std::string c = comp.string();
    if (c.empty() || c == ".") continue;  
    if (c == "..") throw ToolError("'..' is not allowed in paths");
    if (is_hidden_name(c)) throw ToolError("hidden files and folders are off-limits");
    out /= comp;
    std::error_code ec;
    if (fs::is_symlink(fs::symlink_status(out, ec))) {
      throw ToolError("'" + display(out) + "' is a symlink; symlinks are never followed or moved");
    }
  }

  // Belt and braces: the loop above already guarantees this.
  if (!is_within(out, root_)) throw ToolError("path escapes the desktop root");
  return out;
}

std::string Sandbox::display(const fs::path& abs) const {
  if (!is_within(abs, root_)) return abs.string();
  const fs::path r = abs.lexically_relative(root_);
  return r.empty() ? "." : r.generic_string();
}

bool is_within(const fs::path& p, const fs::path& base) {
  auto [bi, pi] = std::mismatch(base.begin(), base.end(), p.begin(), p.end());
  return bi == base.end();
}

}  // namespace da

#pragma once

#include <filesystem>
#include <stdexcept>
#include <string>

namespace da {

namespace fs = std::filesystem;

// Thrown whenever a tool refuses a request. The message is shown to the model,
// so it should explain what went wrong and what to do instead.
struct ToolError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// The only door between model-supplied paths and the real filesystem.
//
// Every path the model gives us is relative to `root`. resolve() rejects
// absolute paths, "..", hidden (dot) components, and any symlink along the way,
// so the resolved path is always a real location inside root.
class Sandbox {
 public:
  explicit Sandbox(const fs::path& root);

  const fs::path& root() const { return root_; }

  // Model path -> absolute path inside root. Throws ToolError on refusal.
  // "" and "." mean the root itself.
  fs::path resolve(const std::string& rel) const;

  // Absolute path inside root -> relative string for display ("." for root).
  std::string display(const fs::path& abs) const;

  static bool is_hidden_name(const std::string& name);

 private:
  fs::path root_;
};

// True if `p` is `base` or lies underneath it (lexical, component-wise).
bool is_within(const fs::path& p, const fs::path& base);

}  // namespace da

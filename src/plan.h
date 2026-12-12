#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "sandbox.h"

namespace da {

struct Op {
  enum class Kind { CreateDir, Move };
  Kind kind;
  fs::path src; // empty for CreateDir
  fs::path dst;
};

struct Entry {
  std::string name;
  std::string type; // "file" | "dir" | "symlink" | "other"
  std::uintmax_t size = 0;
  std::string extension;
  std::string modified; // YYYY-MM-DD, empty if unknown
  bool staged = false;  // appears here only because of the staged plan
};

// The model never touches the disk. Its mutating tool calls are validated and
// *staged* here against a virtual view of the folder (disk state + staged ops).
// Nothing happens until the user approves and execute_plan() runs.
//
// Overlay rules, kept simple on purpose so the virtual view stays exact:
//   * Directories can only be moved if they exist on disk and the plan hasn't
//     touched anything inside them.
//   * After a directory is moved, nothing inside it (old or new location) can
//   be
//     referenced again in the same plan.
// Execution re-validates everything and refuses to overwrite, so any gap in the
// overlay surfaces as a failed op, never as lost data.
class Plan {
public:
  Plan(const Sandbox &sb, std::size_t max_ops);

  // Each throws ToolError on refusal and returns a short message on success.
  std::string stage_create_dir(const std::string &rel);
  std::string stage_move(const std::string &src_rel,
                         const std::string &dst_folder_rel);

  // Folder contents as they will look after the staged plan is applied.
  std::vector<Entry> list(const std::string &rel, std::size_t limit,
                          bool &truncated) const;

  const std::vector<Op> &ops() const { return ops_; }
  bool empty() const { return ops_.empty(); }
  std::string describe() const;

private:
  enum class Kind { Missing, File, Dir };
  Kind kind_of(const fs::path &abs) const;
  bool vacated(const fs::path &abs) const;
  bool under_sealed(const fs::path &abs) const;
  void check_capacity() const;

  const Sandbox &sb_;
  std::size_t max_ops_;
  std::vector<Op> ops_;
  std::map<fs::path, fs::path>
      arrivals_;               // virtual path -> real origin (empty: new dir)
  std::set<fs::path> vacated_; // real paths moved away
  std::set<fs::path> sealed_;  // new locations of moved directories
};

} // namespace da

#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "plan.h"
#include "sandbox.h"

namespace da {

namespace fs = std::filesystem;

// Atomic rename that FAILS if `dst` already exists (never replaces).
//   macOS: renamex_np(src, dst, RENAME_EXCL)            <stdio.h>
//   Linux: renameat2(AT_FDCWD, src, AT_FDCWD, dst, RENAME_NOREPLACE)
//          (needs `#define _GNU_SOURCE` before any include)
// EXDEV (cross-device) must be refused, not emulated with copy+delete.
// Throws std::system_error.
void move_no_replace(const fs::path& src, const fs::path& dst);

struct ExecReport {
  std::size_t applied = 0;
  std::string error;  // empty on full success
  fs::path journal;
};

// Applies the plan in order. Before each op, re-resolve its paths through the
// sandbox (the disk may have changed since staging). Stop at the first failure;
// ops already applied stay applied.
//
// Journal format (JSON Lines, one object per line, flushed after every op):
//   {"root": "/Users/me/Desktop", "created_at": "2026-12-11T22:30:00"}
//   {"op": "mkdir", "path": "Images"}
//   {"op": "move", "from": "a.png", "to": "Images/a.png"}
// Paths are relative to root.
ExecReport execute_plan(const Plan& plan, const Sandbox& sb, const fs::path& journal_path);

struct UndoReport {
  std::size_t reverted = 0;
  std::string error;
  std::vector<std::string> leftover_dirs;  // created dirs; we never delete, the user can
};

// Replays a journal's moves in reverse (to -> from) using move_no_replace.
// Builds its own Sandbox from the journal's "root" line. Never deletes anything.
UndoReport undo_journal(const fs::path& journal_path);

// ~/.desktop-agent/journals/<YYYYmmdd-HHMMSS>.jsonl (creates the directory).
fs::path new_journal_path();

}  // namespace da

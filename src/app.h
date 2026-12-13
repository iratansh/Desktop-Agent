#pragma once

#include <filesystem>
#include <iosfwd>

#include "config.h"

namespace da {

namespace fs = std::filesystem;

// Streams are injected so the whole flow can be tested without a terminal.
struct AppIO {
  std::istream &in;
  std::ostream &out;     // the summary, the plan, prompts
  std::ostream &err;     // progress and errors
  bool interactive;      // is a person there to answer the confirmation prompt?
  bool verbose = true;   // show the model's tool calls as they happen
};

enum ExitCode { kExitOk = 0, kExitFailure = 1, kExitUsage = 2 };

// The normal run:
//   1. let the model stage changes into a Plan (nothing touches the disk),
//   2. show the summary and the plan,
//   3. stop there if cfg.dry_run, or if nothing was planned,
//   4. otherwise apply only after the user types y/yes, or if cfg.assume_yes.
//      Not interactive and no --yes: never apply.
//   5. apply with an undo journal and say how to undo.
// Returns an ExitCode. Never throws.
int run_app(const Config &cfg, const AppIO &io);

// `--undo JOURNAL`: put back everything that run moved. Never throws.
int run_undo(const fs::path &journal, const AppIO &io);

} // namespace da

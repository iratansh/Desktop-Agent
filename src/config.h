#pragma once

#include <cstddef>
#include <filesystem>
#include <string>

#include "vertex_client.h"

namespace da {

namespace fs = std::filesystem;

// desktop-agent [options] ["what you want done"]
//
//   --root PATH        folder to organize (default: $HOME/Desktop)
//   --project ID       GCP project      (env: GOOGLE_CLOUD_PROJECT)
//   --location LOC     Vertex location  (env: GOOGLE_CLOUD_LOCATION, default "global")
//   --model NAME       Gemini model     (env: VERTEX_MODEL)
//   --dry-run          show the plan, never apply it
//   --yes              apply without the confirmation prompt
//   --max-turns N      model round-trips (default 30)
//   --max-ops N        cap on staged operations (default 300)
//   --undo JOURNAL     revert a previous run from its journal and exit
//   -h, --help
//
// Flags override env. Missing goal -> kDefaultGoal.
struct Config {
  VertexConfig vertex;
  fs::path root;
  std::string goal;
  bool dry_run = false;
  bool assume_yes = false;
  int max_turns = 30;
  std::size_t max_ops = 300;
  fs::path undo_journal;  // non-empty => undo mode
  bool show_help = false;
};

// Throws std::invalid_argument with a message suitable for the user.
// Project id is required unless in undo/help mode.
Config parse_args(int argc, char** argv);

void print_usage(const char* argv0);

inline constexpr const char* kDefaultGoal =
    "Organize my desktop into a few sensible folders.";

}  // namespace da

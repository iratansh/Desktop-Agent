#include "config.h"

#include <pwd.h>
#include <unistd.h>

#include <charconv>
#include <iostream>
#include <optional>
#include <stdexcept>

namespace da {

namespace {

constexpr std::size_t kMaxGoalLength = 4000;

std::optional<std::string> env(const char *name) {
  const char *v = std::getenv(name);
  if (!v || !*v) return std::nullopt; // an empty variable counts as unset
  return std::string(v);
}

fs::path home_dir() {
  if (auto h = env("HOME")) return *h;
  if (const struct passwd *pw = ::getpwuid(::getuid()); pw && pw->pw_dir) return pw->pw_dir;
  throw std::invalid_argument("cannot find your home folder; pass --root");
}

// Resolves symlinks where it can, so `--root ~/link-to-home` is still caught by the guard.
fs::path resolved(const fs::path &p) {
  std::error_code ec;
  fs::path r = fs::weakly_canonical(p, ec);
  if (ec) r = p.lexically_normal();
  // "/home/me/" and "/home/me" are different paths to std::filesystem; make them the same.
  if (!r.has_filename() && r != r.root_path()) r = r.parent_path();
  return r;
}

int parse_number(const std::string &flag, const std::string &text, int lo, int hi) {
  int value = 0;
  const char *end = text.data() + text.size();
  const auto [ptr, ec] = std::from_chars(text.data(), end, value);
  if (text.empty() || ec != std::errc() || ptr != end || value < lo || value > hi) {
    throw std::invalid_argument(flag + " must be a whole number from " + std::to_string(lo) +
                                " to " + std::to_string(hi));
  }
  return value;
}

} // namespace

Config parse_args(int argc, char **argv) {
  std::vector<std::string> args;
  for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);

  // Help wins over everything else, even over other mistakes on the same line.
  for (const std::string &a : args) {
    if (a == "--") break;
    if (a == "-h" || a == "--help") {
      Config help;
      help.show_help = true;
      return help;
    }
  }

  Config cfg;
  if (auto v = env("GOOGLE_CLOUD_PROJECT")) cfg.vertex.project = *v;
  if (auto v = env("GOOGLE_CLOUD_LOCATION")) cfg.vertex.location = *v;
  if (auto v = env("VERTEX_MODEL")) cfg.vertex.model = *v;

  std::optional<fs::path> root_arg;
  std::vector<std::string> words;

  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string &arg = args[i];

    if (arg == "--") { // everything after is the goal, even if it starts with a dash
      words.insert(words.end(), args.begin() + static_cast<std::ptrdiff_t>(i) + 1, args.end());
      break;
    }
    if (arg.size() < 2 || arg[0] != '-') {
      words.push_back(arg);
      continue;
    }
    if (arg[1] != '-') throw std::invalid_argument("unknown option '" + arg + "'");

    std::string flag = arg;
    std::optional<std::string> inline_value;
    if (const auto eq = arg.find('='); eq != std::string::npos) {
      flag = arg.substr(0, eq);
      inline_value = arg.substr(eq + 1);
    }

    // The value for an option: `--flag=value` or `--flag value`.
    auto value = [&]() -> std::string {
      std::string v;
      if (inline_value) {
        v = *inline_value;
      } else if (i + 1 < args.size() && !(args[i + 1].size() > 1 && args[i + 1][0] == '-')) {
        v = args[++i];
      }
      if (v.empty()) throw std::invalid_argument(flag + " needs a value");
      return v;
    };
    auto no_value = [&] {
      if (inline_value) throw std::invalid_argument(flag + " does not take a value");
    };

    if (flag == "--root") {
      root_arg = value();
    } else if (flag == "--project") {
      cfg.vertex.project = value();
    } else if (flag == "--location") {
      cfg.vertex.location = value();
    } else if (flag == "--model") {
      cfg.vertex.model = value();
    } else if (flag == "--dry-run") {
      no_value();
      cfg.dry_run = true;
    } else if (flag == "--yes") {
      no_value();
      cfg.assume_yes = true;
    } else if (flag == "--max-turns") {
      cfg.max_turns = parse_number(flag, value(), 1, 1000);
    } else if (flag == "--max-ops") {
      cfg.max_ops = static_cast<std::size_t>(parse_number(flag, value(), 1, 100000));
    } else if (flag == "--undo") {
      cfg.undo_journal = value();
    } else {
      throw std::invalid_argument("unknown option '" + flag + "'");
    }
  }

  // The goal: all the loose words, or the default.
  for (const std::string &w : words) {
    if (!cfg.goal.empty()) cfg.goal += ' ';
    cfg.goal += w;
  }
  const auto first = cfg.goal.find_first_not_of(" \t\r\n");
  cfg.goal = first == std::string::npos ? std::string() : cfg.goal.substr(first, cfg.goal.find_last_not_of(" \t\r\n") - first + 1);
  if (cfg.goal.size() > kMaxGoalLength) {
    throw std::invalid_argument("the goal is too long (over " + std::to_string(kMaxGoalLength) + " characters)");
  }

  if (!cfg.undo_journal.empty()) {
    if (!cfg.goal.empty()) throw std::invalid_argument("--undo can't be combined with a goal");
    return cfg; // undo needs no project, model or root: the journal knows its root
  }

  if (cfg.dry_run && cfg.assume_yes) {
    throw std::invalid_argument("--dry-run and --yes contradict each other");
  }
  if (cfg.goal.empty()) cfg.goal = kDefaultGoal;
  if (cfg.vertex.project.empty()) {
    throw std::invalid_argument("no GCP project: pass --project or set GOOGLE_CLOUD_PROJECT");
  }

  const fs::path home = home_dir();
  cfg.root = root_arg ? *root_arg : home / "Desktop";

  // A tidy-up tool has no business reorganizing the whole machine or a whole home folder.
  const fs::path where = resolved(cfg.root);
  if (where == resolved("/") || where == resolved(home)) {
    throw std::invalid_argument("refusing to organize '" + where.string() +
                                "'; choose a folder inside it, such as ~/Desktop or ~/Downloads");
  }
  return cfg;
}

void print_usage(const char *argv0) {
  const std::string name = argv0 && *argv0 ? fs::path(argv0).filename().string() : "desktop-agent";
  std::cout <<
      "Usage: " << name << " [options] [\"what you want done\"]\n"
      "\n"
      "Tidies a folder by moving its files into sensible subfolders, using Gemini on\n"
      "Vertex AI. It can only list folders, create folders and move items: it can never\n"
      "delete, rename, overwrite or read your files. Every change is shown to you first.\n"
      "\n"
      "Options:\n"
      "  --root PATH        folder to organize (default: ~/Desktop)\n"
      "  --project ID       GCP project            (env: GOOGLE_CLOUD_PROJECT)\n"
      "  --location LOC     Vertex AI location     (env: GOOGLE_CLOUD_LOCATION, default: global)\n"
      "  --model NAME       Gemini model           (env: VERTEX_MODEL)\n"
      "  --dry-run          show the plan and exit without changing anything\n"
      "  --yes              apply the plan without asking first\n"
      "  --max-turns N      most model round-trips (default: 30)\n"
      "  --max-ops N        most changes in one plan (default: 300)\n"
      "  --undo JOURNAL     put back everything a previous run moved, then exit\n"
      "  -h, --help         show this help\n"
      "\n"
      "Options override environment variables. Use `--` before a goal that starts with a dash.\n"
      "Authentication: `gcloud auth application-default login`, or set VERTEX_ACCESS_TOKEN.\n"
      "Each run that changes anything writes an undo journal to ~/.desktop-agent/journals/.\n"
      "\n"
      "Examples:\n"
      "  " << name << " --dry-run\n"
      "  " << name << " --root ~/Downloads \"group installers and PDFs separately\"\n"
      "  " << name << " --undo ~/.desktop-agent/journals/20261212-101500.jsonl\n";
}

} // namespace da

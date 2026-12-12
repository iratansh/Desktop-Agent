#ifndef _GNU_SOURCE
#define _GNU_SOURCE // renameat2 on Linux
#endif

#include "fs_ops.h"

#include <fcntl.h>
#include <pwd.h>
#include <stdio.h> // renamex_np (macOS), renameat2 (Linux)
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <ctime>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <system_error>

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif

namespace da {

using json = nlohmann::json;

namespace {

std::string timestamp(const char *format) {
  const std::time_t now = std::time(nullptr);
  std::tm tm{};
  char buf[32];
  ::localtime_r(&now, &tm);
  std::strftime(buf, sizeof buf, format, &tm);
  return buf;
}

// True if something (even a dangling symlink) exists at `p`.
bool lexists(const fs::path &p) {
  struct stat st;
  return ::lstat(p.c_str(), &st) == 0;
}

std::string reason(const std::exception &e) {
  if (const auto *se = dynamic_cast<const std::system_error *>(&e)) {
    if (se->code().value() == EEXIST) return "the destination already exists";
    if (se->code().value() == EXDEV) return "the destination is on a different drive";
  }
  return e.what();
}

// An append-only journal that never overwrites an existing file and is flushed
// to disk after every line.
class Journal {
public:
  explicit Journal(const fs::path &path) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) throw std::system_error(errno, std::generic_category(), "open journal");
    f_ = ::fdopen(fd, "w");
    if (!f_) {
      const int err = errno;
      ::close(fd);
      throw std::system_error(err, std::generic_category(), "open journal");
    }
  }
  ~Journal() {
    if (f_) std::fclose(f_);
  }
  Journal(const Journal &) = delete;
  Journal &operator=(const Journal &) = delete;

  void write(const std::string &line) {
    if (std::fputs(line.c_str(), f_) < 0 || std::fputc('\n', f_) == EOF || std::fflush(f_) != 0 ||
        ::fsync(::fileno(f_)) != 0) {
      throw std::runtime_error("could not write the undo journal");
    }
  }

private:
  std::FILE *f_ = nullptr;
};

} // namespace

// ---- move ------------------------------------------------------------------

void move_no_replace(const fs::path &src, const fs::path &dst) {
#if defined(__APPLE__)
  const int rc = ::renamex_np(src.c_str(), dst.c_str(), RENAME_EXCL);
#elif defined(__linux__)
  const int rc = ::renameat2(AT_FDCWD, src.c_str(), AT_FDCWD, dst.c_str(), RENAME_NOREPLACE);
#else
#error "move_no_replace needs an atomic no-replace rename for this platform"
#endif
  if (rc != 0) throw std::system_error(errno, std::generic_category(), "rename");
}

// ---- execute ----------------------------------------------------------------

ExecReport execute_plan(const Plan &plan, const Sandbox &sb, const fs::path &journal_path) {
  ExecReport rep;
  if (plan.empty()) return rep;
  rep.journal = journal_path;

  // No journal, no changes: undo must always be possible.
  std::unique_ptr<Journal> journal;
  try {
    fs::create_directories(journal_path.parent_path());
    journal = std::make_unique<Journal>(journal_path);
    journal->write(json{{"root", sb.root().string()}, {"created_at", timestamp("%Y-%m-%dT%H:%M:%S")}}.dump());
  } catch (const std::exception &e) {
    rep.error = std::string("cannot create the undo journal, so nothing was changed: ") + e.what();
    return rep;
  }

  for (const Op &op : plan.ops()) {
    std::string line;
    std::string what;
    try {
      if (op.kind == Op::Kind::CreateDir) {
        // Re-validate: the disk may have changed since the plan was staged.
        const fs::path dst = sb.resolve(sb.display(op.dst));
        what = "create folder '" + sb.display(dst) + "'";
        line = json{{"op", "mkdir"}, {"path", sb.display(dst)}}.dump();
        if (::mkdir(dst.c_str(), 0777) != 0) {
          throw std::system_error(errno, std::generic_category(), "mkdir");
        }
      } else {
        const fs::path src = sb.resolve(sb.display(op.src));
        const fs::path dst = sb.resolve(sb.display(op.dst));
        what = "move '" + sb.display(src) + "' -> '" + sb.display(dst) + "'";

        struct stat st;
        if (::lstat(src.c_str(), &st) != 0) {
          throw std::system_error(errno, std::generic_category(), "source");
        }
        if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) {
          throw std::runtime_error("the source is not a regular file or folder");
        }
        // Built before the move, so an unrecordable name fails before anything changes.
        line = json{{"op", "move"}, {"from", sb.display(src)}, {"to", sb.display(dst)}}.dump();
        move_no_replace(src, dst);
      }
    } catch (const std::exception &e) {
      rep.error = what.empty() ? std::string(e.what()) : what + ": " + reason(e);
      return rep;
    }

    ++rep.applied; // the change happened, whether or not it gets recorded
    try {
      journal->write(line);
    } catch (const std::exception &e) {
      rep.error = what + " was done, but " + e.what() + "; stopped";
      return rep;
    }
  }
  return rep;
}

// ---- undo -------------------------------------------------------------------

UndoReport undo_journal(const fs::path &journal_path) {
  UndoReport rep;

  std::ifstream in(journal_path);
  if (!in) {
    rep.error = "cannot open the journal '" + journal_path.string() + "'";
    return rep;
  }

  // Parse and validate EVERYTHING before moving anything, so a damaged or
  // tampered journal can't leave things half-undone.
  std::vector<json> entries;
  std::string line;
  for (std::size_t n = 1; std::getline(in, line); ++n) {
    if (line.empty()) continue;
    try {
      entries.push_back(json::parse(line));
    } catch (const std::exception &) {
      rep.error = "journal line " + std::to_string(n) + " is not valid JSON";
      return rep;
    }
  }
  if (entries.empty() || !entries[0].is_object() || !entries[0].contains("root") ||
      !entries[0]["root"].is_string()) {
    rep.error = "the journal has no valid 'root' line";
    return rep;
  }

  std::unique_ptr<Sandbox> sb;
  try {
    sb = std::make_unique<Sandbox>(entries[0]["root"].get<std::string>());
  } catch (const std::exception &e) {
    rep.error = e.what();
    return rep;
  }

  struct Move {
    fs::path from, to;
  };
  std::vector<Move> moves;
  std::vector<fs::path> dirs;
  try {
    for (std::size_t i = 1; i < entries.size(); ++i) {
      const json &e = entries[i];
      const std::string op = e.is_object() ? e.value("op", "") : "";
      auto str = [&](const char *key) {
        if (!e.contains(key) || !e[key].is_string()) {
          throw std::runtime_error("journal entry " + std::to_string(i) + " is missing '" + key + "'");
        }
        return e[key].get<std::string>();
      };
      if (op == "mkdir") {
        dirs.push_back(sb->resolve(str("path")));
      } else if (op == "move") {
        // resolve() refuses anything outside the root, hidden, or symlinked.
        moves.push_back({sb->resolve(str("from")), sb->resolve(str("to"))});
      } else {
        throw std::runtime_error("journal entry " + std::to_string(i) + " has an unknown operation");
      }
    }
  } catch (const std::exception &e) {
    rep.error = std::string("the journal is not valid: ") + e.what();
    return rep;
  }

  // Newest first. Safe to re-run: moves already put back are skipped.
  for (auto it = moves.rbegin(); it != moves.rend(); ++it) {
    const std::string name = "'" + sb->display(it->to) + "' -> '" + sb->display(it->from) + "'";
    const bool to_exists = lexists(it->to);
    const bool from_exists = lexists(it->from);
    if (!to_exists && from_exists) continue; // already back in place
    if (!to_exists) {
      rep.error = "cannot put back " + name + ": the item is gone from where it was moved";
      return rep;
    }
    if (from_exists) {
      rep.error = "cannot put back " + name + ": something is already at the original location";
      return rep;
    }
    try {
      move_no_replace(it->to, it->from);
    } catch (const std::exception &e) {
      rep.error = "cannot put back " + name + ": " + reason(e);
      return rep;
    }
    ++rep.reverted;
  }

  // Folders we created are left for the user to remove, deepest first.
  for (auto it = dirs.rbegin(); it != dirs.rend(); ++it) {
    if (lexists(*it)) rep.leftover_dirs.push_back(sb->display(*it));
  }
  return rep;
}

// ---- journal location ---------------------------------------------------------

fs::path new_journal_path() {
  fs::path home;
  if (const char *h = std::getenv("HOME"); h && *h) {
    home = h;
  } else if (const struct passwd *pw = ::getpwuid(::getuid()); pw && pw->pw_dir) {
    home = pw->pw_dir;
  } else {
    throw std::runtime_error("cannot find the home directory for the undo journal");
  }

  const fs::path dir = home / ".desktop-agent" / "journals";
  fs::create_directories(dir);

  const std::string stamp = timestamp("%Y%m%d-%H%M%S");
  fs::path p = dir / (stamp + ".jsonl");
  for (int i = 1; lexists(p); ++i) p = dir / (stamp + "-" + std::to_string(i) + ".jsonl");
  return p;
}

} // namespace da

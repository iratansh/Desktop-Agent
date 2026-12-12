#include "plan.h"

#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <ctime>

namespace da {

namespace {

std::string quote(const Sandbox &sb, const fs::path &p) {
  return "'" + sb.display(p) + "'";
}

// Describes a real on-disk item. `staged` marks items that are only here
// because of the plan.
Entry make_entry(const fs::path &real, const std::string &name, bool staged) {
  Entry e;
  e.name = name;
  e.staged = staged;

  struct stat st;
  if (::lstat(real.c_str(), &st) != 0) {
    e.type = "other";
    return e;
  }
  if (S_ISLNK(st.st_mode)) {
    e.type = "symlink";
  } else if (S_ISDIR(st.st_mode)) {
    e.type = "dir";
  } else if (S_ISREG(st.st_mode)) {
    e.type = "file";
    e.size = static_cast<std::uintmax_t>(st.st_size);
    e.extension = real.extension().string();
    std::transform(e.extension.begin(), e.extension.end(), e.extension.begin(),
                   [](unsigned char c) { return std::tolower(c); });
  } else {
    e.type = "other";
  }

  const std::time_t mtime = st.st_mtime;
  std::tm tm{};
  char buf[16];
  if (::localtime_r(&mtime, &tm) && std::strftime(buf, sizeof buf, "%Y-%m-%d", &tm) > 0) {
    e.modified = buf;
  }
  return e;
}

} // namespace

Plan::Plan(const Sandbox &sb, std::size_t max_ops) : sb_(sb), max_ops_(max_ops) {}

// ---- the virtual view -------------------------------------------------------

Plan::Kind Plan::kind_of(const fs::path &abs) const {
  auto on_disk = [](const fs::path &p) {
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(p, ec);
    if (ec || st.type() == fs::file_type::not_found) return Kind::Missing;
    return st.type() == fs::file_type::directory ? Kind::Dir : Kind::File;
  };

  // Something the plan put here wins over whatever is on disk.
  if (auto it = arrivals_.find(abs); it != arrivals_.end()) {
    return it->second.empty() ? Kind::Dir : on_disk(it->second);
  }
  if (vacated(abs)) return Kind::Missing;
  return on_disk(abs);
}

// True if `abs`, or any folder above it, was moved away by the plan.
bool Plan::vacated(const fs::path &abs) const {
  const fs::path &root = sb_.root();
  for (fs::path p = abs; is_within(p, root); p = p.parent_path()) {
    if (vacated_.count(p)) return true;
    if (p == root) break;
  }
  return false;
}

// True if `abs` is a moved folder's new location, or anything inside it.
bool Plan::under_sealed(const fs::path &abs) const {
  return std::any_of(sealed_.begin(), sealed_.end(),
                     [&](const fs::path &s) { return is_within(abs, s); });
}

void Plan::check_capacity() const {
  if (ops_.size() >= max_ops_) {
    throw ToolError("the plan is full (" + std::to_string(max_ops_) +
                    " operations); stop here and summarize what you did");
  }
}

// ---- staging ----------------------------------------------------------------

std::string Plan::stage_create_dir(const std::string &rel) {
  const fs::path abs = sb_.resolve(rel);
  if (abs == sb_.root()) throw ToolError("the desktop root already exists");

  check_capacity();

  const fs::path parent = abs.parent_path();
  if (under_sealed(abs) || under_sealed(parent)) {
    throw ToolError(quote(sb_, abs) +
                    " is inside a folder that was moved earlier in this plan; "
                    "it can't be used again in this plan");
  }
  switch (kind_of(parent)) {
  case Kind::Missing:
    throw ToolError("the parent folder " + quote(sb_, parent) +
                    " does not exist; create it first");
  case Kind::File:
    throw ToolError("the parent " + quote(sb_, parent) + " is a file, not a folder");
  case Kind::Dir:
    break;
  }
  if (kind_of(abs) != Kind::Missing) {
    throw ToolError(quote(sb_, abs) + " already exists");
  }

  ops_.push_back(Op{Op::Kind::CreateDir, fs::path(), abs});
  arrivals_[abs] = fs::path(); // empty origin: a brand-new folder
  return "staged: create folder " + quote(sb_, abs);
}

std::string Plan::stage_move(const std::string &src_rel,
                             const std::string &dst_folder_rel) {
  const fs::path src = sb_.resolve(src_rel);
  const fs::path dst_folder = sb_.resolve(dst_folder_rel);
  if (src == sb_.root()) throw ToolError("the desktop root itself can't be moved");

  check_capacity();

  // -- the source
  if (under_sealed(src)) {
    throw ToolError(quote(sb_, src) +
                    " is inside a folder that was moved earlier in this plan; "
                    "it can't be used again in this plan");
  }
  const Kind src_kind = kind_of(src);
  if (src_kind == Kind::Missing) {
    throw ToolError(quote(sb_, src) + (vacated(src)
                                           ? " was moved earlier in this plan"
                                           : " does not exist"));
  }

  const auto arrival = arrivals_.find(src);
  const bool is_arrival = arrival != arrivals_.end();
  if (is_arrival && arrival->second.empty()) {
    throw ToolError(quote(sb_, src) +
                    " was created in this plan and can't be moved; create it "
                    "where you want it instead");
  }
  if (!is_arrival) {
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(src, ec);
    if (ec || !(fs::is_regular_file(st) || fs::is_directory(st))) {
      throw ToolError(quote(sb_, src) + " is not a regular file or folder, so it can't be moved");
    }
  }

  // -- the destination folder
  if (under_sealed(dst_folder)) {
    throw ToolError(quote(sb_, dst_folder) +
                    " is a folder that was moved in this plan (or is inside "
                    "one); it can't be used as a destination");
  }
  switch (kind_of(dst_folder)) {
  case Kind::Missing:
    throw ToolError("the destination folder " + quote(sb_, dst_folder) +
                    " does not exist; create it first");
  case Kind::File:
    throw ToolError("the destination " + quote(sb_, dst_folder) + " is a file, not a folder");
  case Kind::Dir:
    break;
  }

  const fs::path target = dst_folder / src.filename();
  if (target == src) {
    throw ToolError(quote(sb_, src) + " is already in that folder");
  }
  if (src_kind == Kind::Dir && is_within(dst_folder, src)) {
    throw ToolError("a folder can't be moved into itself");
  }
  if (kind_of(target) != Kind::Missing) {
    throw ToolError("the name " + quote(sb_, target) +
                    " is already taken; moves never overwrite or rename");
  }

  // -- folders are only moved whole, and only if the plan hasn't touched them
  if (src_kind == Kind::Dir) {
    const bool touched =
        std::any_of(arrivals_.begin(), arrivals_.end(),
                    [&](const auto &kv) { return kv.first != src && is_within(kv.first, src); }) ||
        std::any_of(vacated_.begin(), vacated_.end(),
                    [&](const fs::path &v) { return v != src && is_within(v, src); });
    if (touched) {
      throw ToolError(quote(sb_, src) +
                      " already has staged changes inside it; move the folder "
                      "first, or leave it where it is");
    }
  }

  // -- apply to the overlay
  fs::path origin;
  if (is_arrival) {
    origin = arrival->second;
    arrivals_.erase(arrival);
  } else {
    origin = src;
    vacated_.insert(src);
  }
  arrivals_[target] = origin;
  if (src_kind == Kind::Dir) sealed_.insert(target);
  ops_.push_back(Op{Op::Kind::Move, src, target});

  return "staged: move " + quote(sb_, src) + " -> " + quote(sb_, target);
}

// ---- reading ----------------------------------------------------------------

std::vector<Entry> Plan::list(const std::string &rel, std::size_t limit,
                              bool &truncated) const {
  truncated = false;
  const fs::path dir = sb_.resolve(rel);

  if (under_sealed(dir)) {
    throw ToolError(quote(sb_, dir) +
                    " was moved earlier in this plan; it can't be inspected "
                    "any more");
  }
  switch (kind_of(dir)) {
  case Kind::Missing:
    throw ToolError(quote(sb_, dir) + (vacated(dir)
                                           ? " was moved earlier in this plan"
                                           : " does not exist"));
  case Kind::File:
    throw ToolError(quote(sb_, dir) + " is a file, not a folder");
  case Kind::Dir:
    break;
  }

  std::vector<Entry> out;

  // A folder created by the plan has nothing on disk to read.
  const auto self = arrivals_.find(dir);
  const bool fresh = self != arrivals_.end() && self->second.empty();
  if (!fresh) {
    std::error_code ec;
    fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
    if (ec) throw ToolError("cannot read " + quote(sb_, dir) + ": " + ec.message());
    for (; it != fs::directory_iterator(); it.increment(ec)) {
      if (ec) break;
      const std::string name = it->path().filename().string();
      if (Sandbox::is_hidden_name(name)) continue;
      if (vacated_.count(it->path())) continue; // moved away by the plan
      out.push_back(make_entry(it->path(), name, false));
    }
  }

  // Things the plan moves or creates here.
  for (const auto &[virt, origin] : arrivals_) {
    if (virt.parent_path() != dir) continue;
    const std::string name = virt.filename().string();
    if (origin.empty()) {
      Entry e;
      e.name = name;
      e.type = "dir";
      e.staged = true;
      out.push_back(std::move(e));
    } else {
      out.push_back(make_entry(origin, name, true));
    }
  }

  std::sort(out.begin(), out.end(),
            [](const Entry &a, const Entry &b) { return a.name < b.name; });
  if (out.size() > limit) {
    out.resize(limit);
    truncated = true;
  }
  return out;
}

std::string Plan::describe() const {
  if (ops_.empty()) return "No changes.";
  std::string s = std::to_string(ops_.size()) + (ops_.size() == 1 ? " change:\n" : " changes:\n");
  for (const Op &op : ops_) {
    if (op.kind == Op::Kind::CreateDir) {
      s += "  new folder  " + sb_.display(op.dst) + "/\n";
    } else {
      s += "  move        " + sb_.display(op.src) + "  ->  " + sb_.display(op.dst) + "\n";
    }
  }
  return s;
}

} // namespace da

// Unit tests for the no-network core (sandbox, plan, fs_ops).
// Tiny self-contained harness: add a test with TEST(name) { ... } and CHECK(...).

#include <unistd.h>

#include <fstream>
#include <algorithm>
#include <functional>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iterator>
#include <thread>
#include <nlohmann/json.hpp>
#include <sys/stat.h>

#include "fs_ops.h"
#include "http.h"
#include "plan.h"
#include "sandbox.h"

using namespace da;

// ---- harness ----------------------------------------------------------------

namespace {

struct TestCase {
  const char* name;
  std::function<void()> fn;
};

std::vector<TestCase>& registry() {
  static std::vector<TestCase> r;
  return r;
}

struct Registrar {
  Registrar(const char* name, std::function<void()> fn) { registry().push_back({name, std::move(fn)}); }
};

int g_checks = 0;
int g_failed_checks = 0;

}  // namespace

#define TEST(name)                                  \
  static void name();                               \
  static Registrar registrar_##name(#name, name);   \
  static void name()

#define CHECK(cond)                                                          \
  do {                                                                       \
    ++g_checks;                                                              \
    if (!(cond)) {                                                           \
      ++g_failed_checks;                                                     \
      std::cout << "  FAIL " << __FILE__ << ":" << __LINE__ << ": " #cond "\n"; \
    }                                                                        \
  } while (0)

// True if f() throws exactly a ToolError (a refusal the model sees).
template <class F>
bool throws_tool_error(F f) {
  try {
    f();
  } catch (const ToolError&) {
    return true;
  } catch (...) {
  }
  return false;
}

// True if f() throws a runtime_error that is NOT a ToolError (setup failure).
template <class F>
bool throws_runtime_error(F f) {
  try {
    f();
  } catch (const ToolError&) {
    return false;
  } catch (const std::runtime_error&) {
    return true;
  }
  return false;
}

// ---- fixtures ---------------------------------------------------------------

namespace {

void touch(const fs::path& p) { std::ofstream(p) << "x"; }

// Unique temp directory, removed on destruction.
struct TempDir {
  fs::path path;
  TempDir() {
    static int counter = 0;
    path = fs::temp_directory_path() /
           ("desktop-agent-test-" + std::to_string(::getpid()) + "-" + std::to_string(counter++));
    fs::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

// tmp/
//   root/       a.txt  Docs/b.txt  .hidden  link_out -> outside/  link_in -> Docs
//               Docs/nested_link -> outside/
//   outside/    secret.txt
//   rootX/      (sibling whose name starts with "root")
struct SandboxFixture {
  TempDir tmp;
  fs::path root = tmp.path / "root";
  fs::path outside = tmp.path / "outside";

  SandboxFixture() {
    fs::create_directories(root / "Docs");
    fs::create_directories(outside);
    fs::create_directory(tmp.path / "rootX");
    touch(root / "a.txt");
    touch(root / "Docs" / "b.txt");
    touch(root / ".hidden");
    touch(outside / "secret.txt");
    fs::create_directory_symlink(outside, root / "link_out");
    fs::create_directory_symlink(root / "Docs", root / "link_in");
    fs::create_directory_symlink(outside, root / "Docs" / "nested_link");
  }
};

}  // namespace

// ---- sandbox: constructor ---------------------------------------------------

TEST(sandbox_root_is_canonical) {
  SandboxFixture f;
  Sandbox sb(f.root);
  CHECK(sb.root() == fs::canonical(f.root));
}

TEST(sandbox_root_given_through_symlink) {
  // On macOS the temp dir itself sits behind a symlink (/var -> /private/var).
  SandboxFixture f;
  fs::create_directory_symlink(f.root, f.tmp.path / "rootlink");
  Sandbox sb(f.tmp.path / "rootlink");
  CHECK(sb.root() == fs::canonical(f.root));
  CHECK(sb.resolve("a.txt") == fs::canonical(f.root) / "a.txt");
}

TEST(sandbox_rejects_bad_roots) {
  SandboxFixture f;
  CHECK(throws_runtime_error([&] { Sandbox sb(f.tmp.path / "does-not-exist"); }));
  CHECK(throws_runtime_error([&] { Sandbox sb(f.root / "a.txt"); }));  // a file, not a directory
}

// ---- sandbox: resolve, accepted ---------------------------------------------

TEST(sandbox_resolve_root_forms) {
  SandboxFixture f;
  Sandbox sb(f.root);
  for (const char* s : {"", ".", "./"}) CHECK(sb.resolve(s) == sb.root());
}

TEST(sandbox_resolve_normal_paths) {
  SandboxFixture f;
  Sandbox sb(f.root);
  const fs::path R = sb.root();
  CHECK(sb.resolve("a.txt") == R / "a.txt");
  CHECK(sb.resolve("Docs/b.txt") == R / "Docs" / "b.txt");
  CHECK(sb.resolve("Docs/") == R / "Docs");   // trailing slash
  CHECK(sb.resolve("./Docs") == R / "Docs");  // leading ./
}

TEST(sandbox_resolve_allows_nonexistent_and_unicode) {
  // create_directory needs paths that don't exist yet.
  SandboxFixture f;
  Sandbox sb(f.root);
  CHECK(sb.resolve("Images") == sb.root() / "Images");
  CHECK(sb.resolve("My Résumé 2026.pdf") == sb.root() / "My Résumé 2026.pdf");
}

// ---- sandbox: resolve, refused ----------------------------------------------

TEST(sandbox_refuses_parent_traversal) {
  SandboxFixture f;
  Sandbox sb(f.root);
  // Any ".." is refused, even when it would stay inside the root.
  for (const char* s : {"../outside", "Docs/../../x", "Docs/..", ".."})
    CHECK(throws_tool_error([&] { sb.resolve(s); }));
}

TEST(sandbox_refuses_absolute_and_tilde) {
  SandboxFixture f;
  Sandbox sb(f.root);
  for (const char* s : {"/etc/passwd", "~", "~/x"}) CHECK(throws_tool_error([&] { sb.resolve(s); }));
  // Even the absolute path of a real file inside the root.
  CHECK(throws_tool_error([&] { sb.resolve((sb.root() / "a.txt").string()); }));
}

TEST(sandbox_refuses_hidden_components) {
  SandboxFixture f;
  Sandbox sb(f.root);
  for (const char* s : {".hidden", ".git/config", "Docs/.x"})
    CHECK(throws_tool_error([&] { sb.resolve(s); }));
}

TEST(sandbox_refuses_symlinks_anywhere) {
  SandboxFixture f;
  Sandbox sb(f.root);
  for (const char* s : {"link_out", "link_out/secret.txt", "link_in", "link_in/b.txt",
                        "Docs/nested_link", "Docs/nested_link/secret.txt"})
    CHECK(throws_tool_error([&] { sb.resolve(s); }));
}

TEST(sandbox_refuses_nul_byte) {
  SandboxFixture f;
  Sandbox sb(f.root);
  CHECK(throws_tool_error([&] { sb.resolve(std::string("a\0b", 3)); }));
}

TEST(sandbox_errors_do_not_leak_root_path) {
  // The model sees these messages; they must not reveal the absolute location.
  SandboxFixture f;
  Sandbox sb(f.root);
  const std::string root = sb.root().string();
  for (const char* s : {"link_out/secret.txt", "../x", "/etc/passwd", ".hidden", "Docs/nested_link"}) {
    try {
      sb.resolve(s);
      CHECK(false);  // should have thrown
    } catch (const ToolError& e) {
      const std::string msg = e.what();
      CHECK(!msg.empty());
      CHECK(msg.find(root) == std::string::npos);
    }
  }
}

TEST(sandbox_resolve_rechecks_symlink_swapped_in_later) {
  // execute_plan re-resolves paths, because the disk can change after staging.
  SandboxFixture f;
  Sandbox sb(f.root);
  CHECK(sb.resolve("Docs/b.txt") == sb.root() / "Docs" / "b.txt");
  fs::remove(f.root / "Docs" / "b.txt");
  fs::create_symlink(f.outside / "secret.txt", f.root / "Docs" / "b.txt");
  CHECK(throws_tool_error([&] { sb.resolve("Docs/b.txt"); }));
}

// ---- sandbox: helpers -------------------------------------------------------

TEST(is_within_is_component_wise) {
  SandboxFixture f;
  CHECK(is_within(f.root / "a", f.root));
  CHECK(is_within(f.root, f.root));
  CHECK(!is_within(f.tmp.path / "rootX", f.root));  // string prefix, not a child
  CHECK(!is_within("/etc", f.root));
  CHECK(!is_within(f.root.parent_path(), f.root));
}

TEST(sandbox_display) {
  SandboxFixture f;
  Sandbox sb(f.root);
  CHECK(sb.display(sb.root() / "Docs" / "b.txt") == "Docs/b.txt");
  CHECK(sb.display(sb.root()) == ".");
  for (const char* s : {"a.txt", "Docs/b.txt", "Docs"}) CHECK(sb.display(sb.resolve(s)) == s);
}

TEST(sandbox_is_hidden_name) {
  CHECK(Sandbox::is_hidden_name(".a"));
  CHECK(!Sandbox::is_hidden_name("a"));
  CHECK(!Sandbox::is_hidden_name(""));
  CHECK(!Sandbox::is_hidden_name("a.b"));
}

// ---- plan -------------------------------------------------------------------

namespace {

// tmp/
//   root/    a.txt b.png c.txt .hidden  App.app/  link -> outside/
//            Docs/ c.txt d.txt Sub/
//   outside/
struct PlanFixture {
  TempDir tmp;
  fs::path root = tmp.path / "root";
  fs::path outside = tmp.path / "outside";

  PlanFixture() {
    fs::create_directories(root / "Docs" / "Sub");
    fs::create_directories(root / "App.app");
    fs::create_directories(outside);
    for (const char* f : {"a.txt", "b.png", "c.txt", ".hidden", "Docs/c.txt", "Docs/d.txt"}) touch(root / f);
    fs::create_directory_symlink(outside, root / "link");
  }
};

std::vector<Entry> ls(const Plan& p, const std::string& rel) {
  bool truncated = false;
  return p.list(rel, 1000, truncated);
}

const Entry* find_entry(const std::vector<Entry>& v, const std::string& name) {
  auto it = std::find_if(v.begin(), v.end(), [&](const Entry& e) { return e.name == name; });
  return it == v.end() ? nullptr : &*it;
}

bool has(const Plan& p, const std::string& dir, const std::string& name) {
  return find_entry(ls(p, dir), name) != nullptr;
}

// Every path under root (symlinks not followed), to prove the disk is untouched.
std::set<std::string> snapshot(const fs::path& root) {
  std::set<std::string> s;
  for (const auto& e : fs::recursive_directory_iterator(root)) s.insert(e.path().lexically_relative(root).string());
  return s;
}

}  // namespace

TEST(plan_list_shows_disk_contents) {
  PlanFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  const auto v = ls(p, "");
  std::vector<std::string> names;
  for (const auto& e : v) names.push_back(e.name);
  CHECK((names == std::vector<std::string>{"App.app", "Docs", "a.txt", "b.png", "c.txt", "link"}));  // no .hidden
  CHECK(find_entry(v, "Docs")->type == "dir");
  CHECK(find_entry(v, "link")->type == "symlink");
  CHECK(find_entry(v, "a.txt")->type == "file");
  CHECK(find_entry(v, "a.txt")->size == 1);
  CHECK(find_entry(v, "b.png")->extension == ".png");
  CHECK(find_entry(v, "a.txt")->modified.size() == 10);  // YYYY-MM-DD
  CHECK(!find_entry(v, "a.txt")->staged);
}

TEST(plan_list_refuses_bad_targets) {
  PlanFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  CHECK(throws_tool_error([&] { ls(p, "nope"); }));
  CHECK(throws_tool_error([&] { ls(p, "a.txt"); }));  // a file
  CHECK(throws_tool_error([&] { ls(p, ".."); }));
  CHECK(throws_tool_error([&] { ls(p, "link"); }));  // symlink
}

TEST(plan_list_truncates) {
  PlanFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  bool truncated = false;
  CHECK(p.list("", 2, truncated).size() == 2);
  CHECK(truncated);
  CHECK(p.list("", 100, truncated).size() == 6);
  CHECK(!truncated);
}

TEST(plan_create_dir_is_staged_not_applied) {
  PlanFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  CHECK(!p.stage_create_dir("Images").empty());
  CHECK(p.ops().size() == 1);
  CHECK(p.ops()[0].kind == Op::Kind::CreateDir);
  CHECK(p.ops()[0].dst == sb.root() / "Images");
  const auto root_list = ls(p, "");
  const Entry* e = find_entry(root_list, "Images");
  CHECK(e && e->type == "dir" && e->staged);
  CHECK(ls(p, "Images").empty());  // a new folder starts empty
  CHECK(!fs::exists(f.root / "Images"));
}

TEST(plan_create_dir_refusals) {
  PlanFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  for (const char* s : {"Docs", "a.txt", "Missing/Child", "", ".x", "../x", "link"})
    CHECK(throws_tool_error([&] { p.stage_create_dir(s); }));
  p.stage_create_dir("Images");
  CHECK(throws_tool_error([&] { p.stage_create_dir("Images"); }));  // twice
  CHECK(p.ops().size() == 1);                                       // refusals add nothing
}

TEST(plan_create_nested_after_parent) {
  PlanFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  p.stage_create_dir("Projects");
  p.stage_create_dir("Projects/2026");
  CHECK(has(p, "Projects", "2026"));
  CHECK(p.ops().size() == 2);
}

TEST(plan_move_file) {
  PlanFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  CHECK(!p.stage_move("a.txt", "Docs").empty());
  CHECK(!has(p, "", "a.txt"));
  const auto docs_list = ls(p, "Docs");
  const Entry* e = find_entry(docs_list, "a.txt");
  CHECK(e && e->staged && e->type == "file" && e->size == 1);
  CHECK(p.ops().size() == 1);
  CHECK(p.ops()[0].kind == Op::Kind::Move);
  CHECK(p.ops()[0].src == sb.root() / "a.txt");
  CHECK(p.ops()[0].dst == sb.root() / "Docs" / "a.txt");
  CHECK(fs::exists(f.root / "a.txt") && !fs::exists(f.root / "Docs" / "a.txt"));
}

TEST(plan_move_into_new_folder) {
  PlanFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  p.stage_create_dir("Images");
  p.stage_move("b.png", "Images");
  CHECK(has(p, "Images", "b.png"));
  CHECK(!has(p, "", "b.png"));
}

TEST(plan_move_refusals) {
  PlanFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  CHECK(throws_tool_error([&] { p.stage_move("nope", "Docs"); }));       // source missing
  CHECK(throws_tool_error([&] { p.stage_move("a.txt", "Nope"); }));      // destination missing
  CHECK(throws_tool_error([&] { p.stage_move("a.txt", "b.png"); }));     // destination is a file
  CHECK(throws_tool_error([&] { p.stage_move("c.txt", "Docs"); }));      // Docs/c.txt exists: never overwrite
  CHECK(throws_tool_error([&] { p.stage_move("Docs/c.txt", "Docs"); })); // already there
  CHECK(throws_tool_error([&] { p.stage_move("", "Docs"); }));           // the root itself
  CHECK(throws_tool_error([&] { p.stage_move(".hidden", "Docs"); }));
  CHECK(throws_tool_error([&] { p.stage_move("link", "Docs"); }));       // symlink
  CHECK(throws_tool_error([&] { p.stage_move("../x", "Docs"); }));
  CHECK(throws_tool_error([&] { p.stage_move("a.txt", "../outside"); }));
  CHECK(p.empty());  // none of the refusals was recorded
}

TEST(plan_move_name_collision_with_staged_arrival) {
  PlanFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  p.stage_create_dir("Archive");
  p.stage_move("c.txt", "Archive");
  p.stage_move("Docs/c.txt", "");  // c.txt is free at the root now: allowed
  CHECK(throws_tool_error([&] { p.stage_move("c.txt", "Archive"); }));  // Archive/c.txt is taken
  CHECK(p.ops().size() == 3);
}

TEST(plan_moved_file_leaves_its_old_path) {
  PlanFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  p.stage_move("a.txt", "Docs");
  CHECK(throws_tool_error([&] { p.stage_move("a.txt", "Docs/Sub"); }));  // gone from the root
  CHECK(p.ops().size() == 1);
}

TEST(plan_move_chain_and_back_home) {
  PlanFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  p.stage_create_dir("Archive");
  p.stage_move("a.txt", "Docs");
  p.stage_move("Docs/a.txt", "Archive");  // moved again from where it now is
  CHECK(p.ops()[2].src == sb.root() / "Docs" / "a.txt");
  CHECK(has(p, "Archive", "a.txt") && !has(p, "Docs", "a.txt") && !has(p, "", "a.txt"));
  p.stage_move("Archive/a.txt", "");  // all the way back
  const auto root = ls(p, "");
  CHECK(std::count_if(root.begin(), root.end(), [](const Entry& e) { return e.name == "a.txt"; }) == 1);
  CHECK(!has(p, "Archive", "a.txt"));
}

TEST(plan_move_folder_whole) {
  PlanFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  p.stage_create_dir("Archive");
  p.stage_move("Docs", "Archive");
  CHECK(!has(p, "", "Docs"));
  const auto archive_list = ls(p, "Archive");
  const Entry* e = find_entry(archive_list, "Docs");
  CHECK(e && e->type == "dir" && e->staged);
  CHECK(p.ops().back().dst == sb.root() / "Archive" / "Docs");
}

TEST(plan_folder_with_staged_changes_inside_cannot_move) {
  PlanFixture f;
  Sandbox sb(f.root);
  {
    Plan p(sb, 100);  // something moved INTO the folder
    p.stage_create_dir("Archive");
    p.stage_move("a.txt", "Docs");
    CHECK(throws_tool_error([&] { p.stage_move("Docs", "Archive"); }));
  }
  {
    Plan p(sb, 100);  // something moved OUT of the folder
    p.stage_move("Docs/d.txt", "");
    p.stage_create_dir("Archive");
    CHECK(throws_tool_error([&] { p.stage_move("Docs", "Archive"); }));
  }
  {
    Plan p(sb, 100);  // a new folder created inside it
    p.stage_create_dir("Docs/New");
    p.stage_create_dir("Archive");
    CHECK(throws_tool_error([&] { p.stage_move("Docs", "Archive"); }));
  }
}

TEST(plan_folder_cannot_move_into_itself) {
  PlanFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  CHECK(throws_tool_error([&] { p.stage_move("Docs", "Docs"); }));
  CHECK(throws_tool_error([&] { p.stage_move("Docs", "Docs/Sub"); }));
  CHECK(p.empty());
}

TEST(plan_nothing_inside_a_moved_folder_can_be_referenced) {
  PlanFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  p.stage_create_dir("Archive");
  p.stage_move("Docs", "Archive");
  const std::size_t before = p.ops().size();
  CHECK(throws_tool_error([&] { ls(p, "Docs"); }));                      // old location
  CHECK(throws_tool_error([&] { ls(p, "Archive/Docs"); }));              // new location
  CHECK(throws_tool_error([&] { p.stage_move("Docs/d.txt", ""); }));
  CHECK(throws_tool_error([&] { p.stage_move("Archive/Docs/d.txt", ""); }));
  CHECK(throws_tool_error([&] { p.stage_move("a.txt", "Archive/Docs"); }));
  CHECK(throws_tool_error([&] { p.stage_create_dir("Archive/Docs/Z"); }));
  CHECK(throws_tool_error([&] { p.stage_move("Archive/Docs", ""); }));   // can't move it twice
  CHECK(p.ops().size() == before);
}

TEST(plan_folder_created_by_the_plan_cannot_be_moved) {
  PlanFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  p.stage_create_dir("Images");
  p.stage_create_dir("Archive");
  CHECK(throws_tool_error([&] { p.stage_move("Images", "Archive"); }));
}

TEST(plan_recreating_a_moved_folders_path) {
  PlanFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  p.stage_create_dir("Archive");
  p.stage_move("Docs", "Archive");
  p.stage_create_dir("Docs");  // the old path is free again
  CHECK(ls(p, "Docs").empty());  // not the old contents
  p.stage_move("a.txt", "Docs");
  const auto docs = ls(p, "Docs");
  CHECK(docs.size() == 1 && docs[0].name == "a.txt");
}

TEST(plan_is_capped) {
  PlanFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 2);
  p.stage_create_dir("A");
  p.stage_create_dir("B");
  CHECK(throws_tool_error([&] { p.stage_create_dir("C"); }));
  CHECK(throws_tool_error([&] { p.stage_move("a.txt", "A"); }));
  CHECK(p.ops().size() == 2);
}

TEST(plan_never_touches_the_disk) {
  PlanFixture f;
  Sandbox sb(f.root);
  const auto before = snapshot(f.root);
  Plan p(sb, 100);
  p.stage_create_dir("Images");
  p.stage_create_dir("Archive");
  p.stage_move("b.png", "Images");
  p.stage_move("Docs", "Archive");
  ls(p, "");
  ls(p, "Images");
  CHECK(p.ops().size() == 4);
  CHECK(snapshot(f.root) == before);
}

TEST(plan_describe) {
  PlanFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  CHECK(!p.describe().empty());
  p.stage_create_dir("Images");
  p.stage_move("b.png", "Images");
  const std::string d = p.describe();
  CHECK(d.find("Images") != std::string::npos && d.find("b.png") != std::string::npos);
  CHECK(d.find(sb.root().string()) == std::string::npos);  // relative paths only
}

// ---- fs_ops -----------------------------------------------------------------

namespace {

using json = nlohmann::json;

std::string slurp(const fs::path& p) {
  std::ifstream f(p);
  return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

void write_text(const fs::path& p, const std::string& s) { std::ofstream(p) << s; }

std::vector<json> read_journal(const fs::path& p) {
  std::vector<json> out;
  std::ifstream f(p);
  for (std::string line; std::getline(f, line);) out.push_back(json::parse(line));
  return out;
}

template <class F>
bool throws_system_error(F f) {
  try {
    f();
  } catch (const std::system_error&) {
    return true;
  }
  return false;
}

// PlanFixture, but every file has distinct content so overwrites are detectable,
// plus a place for the journal.
struct FsFixture : PlanFixture {
  fs::path journal = tmp.path / "journal.jsonl";
  FsFixture() {
    write_text(root / "a.txt", "A");
    write_text(root / "b.png", "B");
    write_text(root / "c.txt", "C-root");
    write_text(root / "Docs" / "c.txt", "C-docs");
  }
};

}  // namespace

TEST(move_no_replace_moves_a_file) {
  FsFixture f;
  move_no_replace(f.root / "a.txt", f.root / "Docs" / "a.txt");
  CHECK(!fs::exists(f.root / "a.txt"));
  CHECK(slurp(f.root / "Docs" / "a.txt") == "A");
}

TEST(move_no_replace_moves_a_folder_with_contents) {
  FsFixture f;
  move_no_replace(f.root / "Docs", f.root / "Moved");
  CHECK(!fs::exists(f.root / "Docs"));
  CHECK(slurp(f.root / "Moved" / "c.txt") == "C-docs");
}

TEST(move_no_replace_never_overwrites) {
  FsFixture f;
  CHECK(throws_system_error([&] { move_no_replace(f.root / "c.txt", f.root / "Docs" / "c.txt"); }));
  CHECK(slurp(f.root / "c.txt") == "C-root");
  CHECK(slurp(f.root / "Docs" / "c.txt") == "C-docs");
  // Not even an empty folder, which a plain rename() would silently replace.
  fs::create_directory(f.root / "Empty");
  CHECK(throws_system_error([&] { move_no_replace(f.root / "Docs" / "Sub", f.root / "Empty"); }));
  CHECK(fs::exists(f.root / "Docs" / "Sub") && fs::exists(f.root / "Empty"));
}

TEST(move_no_replace_reports_other_failures) {
  FsFixture f;
  CHECK(throws_system_error([&] { move_no_replace(f.root / "nope", f.root / "x"); }));
  CHECK(throws_system_error([&] { move_no_replace(f.root / "a.txt", f.root / "NoDir" / "a.txt"); }));
  CHECK(slurp(f.root / "a.txt") == "A");
}

TEST(execute_applies_in_order_and_journals) {
  FsFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  p.stage_create_dir("Images");
  p.stage_move("b.png", "Images");
  p.stage_move("a.txt", "Docs");
  const ExecReport r = execute_plan(p, sb, f.journal);
  CHECK(r.error.empty());
  CHECK(r.applied == 3);
  CHECK(r.journal == f.journal);
  CHECK(slurp(f.root / "Images" / "b.png") == "B");
  CHECK(slurp(f.root / "Docs" / "a.txt") == "A");
  CHECK(!fs::exists(f.root / "b.png") && !fs::exists(f.root / "a.txt"));

  const auto j = read_journal(f.journal);
  CHECK(j.size() == 4);
  CHECK(j.at(0).at("root") == sb.root().string());
  CHECK(j.at(0).contains("created_at"));
  CHECK((j.at(1) == json{{"op", "mkdir"}, {"path", "Images"}}));
  CHECK((j.at(2) == json{{"op", "move"}, {"from", "b.png"}, {"to", "Images/b.png"}}));
  CHECK((j.at(3) == json{{"op", "move"}, {"from", "a.txt"}, {"to", "Docs/a.txt"}}));
  struct stat st;
  CHECK(::stat(f.journal.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);  // private to the user
}

TEST(execute_empty_plan_does_nothing) {
  FsFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  const ExecReport r = execute_plan(p, sb, f.journal);
  CHECK(r.error.empty() && r.applied == 0);
  CHECK(!fs::exists(f.journal));
}

TEST(execute_moves_a_folder_with_its_contents) {
  FsFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  p.stage_create_dir("Archive");
  p.stage_move("Docs", "Archive");
  const ExecReport r = execute_plan(p, sb, f.journal);
  CHECK(r.error.empty() && r.applied == 2);
  CHECK(slurp(f.root / "Archive" / "Docs" / "c.txt") == "C-docs");
  CHECK(fs::is_directory(f.root / "Archive" / "Docs" / "Sub"));
}

TEST(execute_refuses_to_overwrite_a_file_that_appeared_later) {
  FsFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  p.stage_move("a.txt", "Docs");
  write_text(f.root / "Docs" / "a.txt", "SOMEONE ELSE'S");  // appears after staging
  const ExecReport r = execute_plan(p, sb, f.journal);
  CHECK(!r.error.empty() && r.applied == 0);
  CHECK(slurp(f.root / "Docs" / "a.txt") == "SOMEONE ELSE'S");
  CHECK(slurp(f.root / "a.txt") == "A");
  CHECK(read_journal(f.journal).size() == 1);  // header only
}

TEST(execute_stops_at_the_first_failure_and_keeps_earlier_work) {
  FsFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  p.stage_move("a.txt", "Docs");
  p.stage_move("b.png", "Docs");
  p.stage_create_dir("Later");
  write_text(f.root / "Docs" / "b.png", "BLOCKER");
  const ExecReport r = execute_plan(p, sb, f.journal);
  CHECK(r.applied == 1);
  CHECK(!r.error.empty());
  CHECK(r.error.find("b.png") != std::string::npos);
  CHECK(r.error.find(sb.root().string()) == std::string::npos);  // relative paths only
  CHECK(fs::exists(f.root / "Docs" / "a.txt"));                  // the first move stays done
  CHECK(!fs::exists(f.root / "Later"));                          // nothing after the failure ran
  CHECK(read_journal(f.journal).size() == 2);                    // header + the one applied op
}

TEST(execute_rechecks_paths_a_symlink_swapped_in_after_staging) {
  FsFixture f;
  Sandbox sb(f.root);
  write_text(f.outside / "secret.txt", "SECRET");
  Plan p(sb, 100);
  p.stage_move("a.txt", "Docs");
  fs::remove(f.root / "a.txt");
  fs::create_symlink(f.outside / "secret.txt", f.root / "a.txt");
  const ExecReport r = execute_plan(p, sb, f.journal);
  CHECK(!r.error.empty() && r.applied == 0);
  CHECK(slurp(f.outside / "secret.txt") == "SECRET");
  CHECK(fs::is_symlink(f.root / "a.txt"));
  CHECK(!fs::exists(f.root / "Docs" / "a.txt"));
}

TEST(execute_rechecks_a_destination_folder_swapped_for_a_symlink) {
  FsFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  p.stage_create_dir("Images");
  p.stage_move("b.png", "Images");
  fs::create_directory_symlink(f.outside, f.root / "Images");  // takes the name before we do
  const ExecReport r = execute_plan(p, sb, f.journal);
  CHECK(!r.error.empty() && r.applied == 0);
  CHECK(fs::is_empty(f.outside));  // nothing was written through the link
  CHECK(fs::exists(f.root / "b.png"));
}

TEST(execute_never_follows_a_folder_swapped_for_a_symlink_to_outside) {
  // The leaf isn't a symlink, an intermediate folder is: only the sandbox
  // re-check catches this.
  {
    FsFixture f;  // a file would be pulled IN from outside
    Sandbox sb(f.root);
    Plan p(sb, 100);
    p.stage_move("Docs/d.txt", "");
    write_text(f.outside / "d.txt", "OUTSIDE");
    fs::rename(f.root / "Docs", f.tmp.path / "Docs-original");
    fs::create_directory_symlink(f.outside, f.root / "Docs");
    const ExecReport r = execute_plan(p, sb, f.journal);
    CHECK(!r.error.empty() && r.applied == 0);
    CHECK(slurp(f.outside / "d.txt") == "OUTSIDE");
    CHECK(!fs::exists(f.root / "d.txt"));
  }
  {
    FsFixture f;  // a file would be pushed OUT of the root
    Sandbox sb(f.root);
    Plan p(sb, 100);
    p.stage_move("a.txt", "Docs");
    fs::rename(f.root / "Docs", f.tmp.path / "Docs-original");
    fs::create_directory_symlink(f.outside, f.root / "Docs");
    const ExecReport r = execute_plan(p, sb, f.journal);
    CHECK(!r.error.empty() && r.applied == 0);
    CHECK(fs::is_empty(f.outside));
    CHECK(slurp(f.root / "a.txt") == "A");
  }
  {
    FsFixture f;  // a folder would be created OUTSIDE
    Sandbox sb(f.root);
    Plan p(sb, 100);
    p.stage_create_dir("Docs/New");
    fs::rename(f.root / "Docs", f.tmp.path / "Docs-original");
    fs::create_directory_symlink(f.outside, f.root / "Docs");
    const ExecReport r = execute_plan(p, sb, f.journal);
    CHECK(!r.error.empty() && r.applied == 0);
    CHECK(fs::is_empty(f.outside));
  }
}

TEST(execute_fails_cleanly_when_the_source_vanished_or_the_folder_exists) {
  {
    FsFixture f;
    Sandbox sb(f.root);
    Plan p(sb, 100);
    p.stage_move("a.txt", "Docs");
    fs::remove(f.root / "a.txt");
    const ExecReport r = execute_plan(p, sb, f.journal);
    CHECK(!r.error.empty() && r.applied == 0);
  }
  {
    FsFixture f;
    Sandbox sb(f.root);
    Plan p(sb, 100);
    p.stage_create_dir("Images");
    fs::create_directory(f.root / "Images");  // someone made it first: not silently "fine"
    const ExecReport r = execute_plan(p, sb, f.journal);
    CHECK(!r.error.empty() && r.applied == 0);
  }
}

TEST(execute_will_not_run_without_a_journal) {
  FsFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  p.stage_move("a.txt", "Docs");
  write_text(f.journal, "an existing journal");  // never overwritten
  const ExecReport r = execute_plan(p, sb, f.journal);
  CHECK(!r.error.empty() && r.applied == 0);
  CHECK(slurp(f.journal) == "an existing journal");
  CHECK(fs::exists(f.root / "a.txt"));  // nothing moved
}

TEST(undo_restores_everything_and_never_deletes) {
  FsFixture f;
  Sandbox sb(f.root);
  const auto before = snapshot(f.root);
  Plan p(sb, 100);
  p.stage_create_dir("Images");
  p.stage_create_dir("Archive");
  p.stage_move("b.png", "Images");
  p.stage_move("a.txt", "Images");
  p.stage_move("Docs", "Archive");
  CHECK(execute_plan(p, sb, f.journal).error.empty());
  CHECK(snapshot(f.root) != before);

  const UndoReport u = undo_journal(f.journal);
  CHECK(u.error.empty());
  CHECK(u.reverted == 3);
  CHECK((u.leftover_dirs == std::vector<std::string>{"Archive", "Images"}));  // newest first
  auto expected = before;
  expected.insert("Images");
  expected.insert("Archive");
  CHECK(snapshot(f.root) == expected);  // originals back; created folders left in place
  CHECK(slurp(f.root / "a.txt") == "A" && slurp(f.root / "Docs" / "c.txt") == "C-docs");
}

TEST(undo_handles_a_file_moved_twice) {
  // Only works if moves are undone newest-first.
  FsFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  p.stage_create_dir("Archive");
  p.stage_move("a.txt", "Docs");
  p.stage_move("Docs/a.txt", "Archive");
  CHECK(execute_plan(p, sb, f.journal).error.empty());
  CHECK(slurp(f.root / "Archive" / "a.txt") == "A");
  const UndoReport u = undo_journal(f.journal);
  CHECK(u.error.empty() && u.reverted == 2);
  CHECK(slurp(f.root / "a.txt") == "A");
  CHECK(!fs::exists(f.root / "Docs" / "a.txt") && !fs::exists(f.root / "Archive" / "a.txt"));
}

TEST(undo_is_safe_to_run_twice) {
  FsFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  p.stage_move("a.txt", "Docs");
  p.stage_move("b.png", "Docs");
  CHECK(execute_plan(p, sb, f.journal).error.empty());
  fs::rename(f.root / "Docs" / "b.png", f.root / "b.png");  // the user already put one back
  const UndoReport u = undo_journal(f.journal);
  CHECK(u.error.empty() && u.reverted == 1);
  const UndoReport again = undo_journal(f.journal);
  CHECK(again.error.empty() && again.reverted == 0);
  CHECK(slurp(f.root / "a.txt") == "A" && slurp(f.root / "b.png") == "B");
}

TEST(undo_never_overwrites) {
  FsFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  p.stage_move("a.txt", "Docs");
  CHECK(execute_plan(p, sb, f.journal).error.empty());
  write_text(f.root / "a.txt", "NEW FILE");  // the original spot is taken again
  const UndoReport u = undo_journal(f.journal);
  CHECK(!u.error.empty() && u.reverted == 0);
  CHECK(slurp(f.root / "a.txt") == "NEW FILE");
  CHECK(slurp(f.root / "Docs" / "a.txt") == "A");
}

TEST(undo_reports_an_item_that_is_gone) {
  FsFixture f;
  Sandbox sb(f.root);
  Plan p(sb, 100);
  p.stage_move("a.txt", "Docs");
  CHECK(execute_plan(p, sb, f.journal).error.empty());
  fs::remove(f.root / "Docs" / "a.txt");
  const UndoReport u = undo_journal(f.journal);
  CHECK(!u.error.empty() && u.reverted == 0);
}

TEST(undo_rejects_damaged_or_tampered_journals_before_moving_anything) {
  FsFixture f;
  Sandbox sb(f.root);
  const std::string root = json(sb.root().string()).dump();
  auto run = [&](const std::string& body) {
    write_text(f.journal, body);
    return undo_journal(f.journal);
  };
  write_text(f.outside / "victim", "OUTSIDE");

  // Paths that try to leave the root. Undo moves `to` back to `from`, so these
  // would push a.txt out of the root, or pull an outside file in.
  CHECK(!run("{\"root\":" + root + "}\n{\"op\":\"move\",\"from\":\"../outside/new.txt\",\"to\":\"a.txt\"}\n").error.empty());
  CHECK(!fs::exists(f.outside / "new.txt") && fs::exists(f.root / "a.txt"));
  const std::string victim = json((f.outside / "victim").string()).dump();
  CHECK(!run("{\"root\":" + root + "}\n{\"op\":\"move\",\"from\":\"stolen.txt\",\"to\":" + victim + "}\n").error.empty());
  CHECK(slurp(f.outside / "victim") == "OUTSIDE" && !fs::exists(f.root / "stolen.txt"));
  // Garbage.
  CHECK(!run("not json\n").error.empty());
  CHECK(!run("{\"nope\":1}\n").error.empty());
  CHECK(!run("{\"root\":" + root + "}\n{\"op\":\"bogus\"}\n").error.empty());
  CHECK(!run("{\"root\":" + root + "}\n{\"op\":\"move\",\"from\":\"a.txt\"}\n").error.empty());
  CHECK(!run("").error.empty());
  CHECK(!undo_journal(f.tmp.path / "missing.jsonl").error.empty());
  // Root that no longer exists.
  CHECK(!run("{\"root\":\"/definitely/not/here\"}\n").error.empty());

  // A good move followed by a bad line: the good one must NOT be applied.
  Plan p(sb, 100);
  p.stage_move("a.txt", "Docs");
  fs::remove(f.journal);
  CHECK(execute_plan(p, sb, f.journal).error.empty());
  { std::ofstream(f.journal, std::ios::app) << "{\"op\":\"bogus\"}\n"; }
  const UndoReport u = undo_journal(f.journal);
  CHECK(!u.error.empty() && u.reverted == 0);
  CHECK(fs::exists(f.root / "Docs" / "a.txt") && !fs::exists(f.root / "a.txt"));
}

TEST(new_journal_path_lives_under_home_and_is_unique) {
  TempDir home;
  const char* old = std::getenv("HOME");
  const std::string saved = old ? old : "";
  ::setenv("HOME", home.path.c_str(), 1);

  const fs::path a = new_journal_path();
  CHECK(a.parent_path() == home.path / ".desktop-agent" / "journals");
  CHECK(fs::is_directory(a.parent_path()));
  CHECK(a.extension() == ".jsonl");
  CHECK(!fs::exists(a));
  write_text(a, "taken");
  const fs::path b = new_journal_path();
  CHECK(a != b && b.parent_path() == a.parent_path());

  if (old) {
    ::setenv("HOME", saved.c_str(), 1);
  } else {
    ::unsetenv("HOME");
  }
}

// ---- http (against a fake server on 127.0.0.1) ------------------------------

namespace {

std::string http_reply(int status, const std::string& body, const std::string& extra = "") {
  return "HTTP/1.1 " + std::to_string(status) + " X\r\nContent-Length: " + std::to_string(body.size()) +
         "\r\n" + extra + "Connection: close\r\n\r\n" + body;
}

// Accepts ONE connection, records the request, sends a canned reply (or hangs).
class FakeServer {
 public:
  explicit FakeServer(std::string reply, int hang_ms = 0) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a);
    ::listen(fd_, 1);
    socklen_t len = sizeof a;
    ::getsockname(fd_, reinterpret_cast<sockaddr*>(&a), &len);
    port_ = ntohs(a.sin_port);

    thread_ = std::thread([this, reply = std::move(reply), hang_ms] {
      const int c = ::accept(fd_, nullptr, nullptr);
      accepted_ = true;
      if (c < 0) return;
      timeval tv{5, 0};
      ::setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
      std::string req;
      char buf[65536];
      std::size_t body_at = std::string::npos, want = 0;
      while (true) {
        const ssize_t n = ::recv(c, buf, sizeof buf, 0);
        if (n <= 0) break;
        req.append(buf, static_cast<std::size_t>(n));
        if (body_at == std::string::npos) {
          const auto end = req.find("\r\n\r\n");
          if (end == std::string::npos) continue;
          body_at = end + 4;
          std::string head = req.substr(0, end);
          std::transform(head.begin(), head.end(), head.begin(), [](unsigned char ch) { return std::tolower(ch); });
          const auto cl = head.find("content-length:");
          want = cl == std::string::npos ? 0 : std::stoul(head.substr(cl + 15));
        }
        if (req.size() >= body_at + want) break;
      }
      request_ = req;
      if (hang_ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(hang_ms));
      } else {
        ::send(c, reply.data(), reply.size(), 0);
      }
      ::close(c);
    });
  }
  ~FakeServer() {
    if (!accepted_) {  // wake a thread still waiting in accept()
      const int c = ::socket(AF_INET, SOCK_STREAM, 0);
      sockaddr_in a{};
      a.sin_family = AF_INET;
      a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      a.sin_port = htons(static_cast<uint16_t>(port_));
      ::connect(c, reinterpret_cast<sockaddr*>(&a), sizeof a);
      ::close(c);
    }
    if (thread_.joinable()) thread_.join();
    ::close(fd_);
  }
  std::string url(const std::string& path = "/") const { return "http://127.0.0.1:" + std::to_string(port_) + path; }
  int port() const { return port_; }
  bool was_contacted() const { return accepted_; }
  // Valid once the client call has returned.
  std::string request() {
    if (thread_.joinable()) thread_.join();
    return request_;
  }

 private:
  int fd_ = -1;
  int port_ = 0;
  std::atomic<bool> accepted_{false};
  std::string request_;
  std::thread thread_;
};

template <class F>
std::string runtime_error_message(F f) {
  try {
    f();
  } catch (const std::runtime_error& e) {
    return e.what();
  }
  return "<did not throw>";
}

const std::vector<std::string> kHeaders = {"Authorization: Bearer test-token", "Content-Type: application/json"};

}  // namespace

TEST(http_post_sends_the_right_request_and_returns_the_reply) {
  FakeServer s(http_reply(200, "hello"));
  const HttpResponse r = http_post(s.url("/v1/x?y=1"), kHeaders, "{\"a\":1}");
  CHECK(r.status == 200 && r.body == "hello");
  const std::string req = s.request();
  CHECK(req.rfind("POST /v1/x?y=1 HTTP/1.1\r\n", 0) == 0);
  CHECK(req.find("Authorization: Bearer test-token\r\n") != std::string::npos);
  CHECK(req.find("Content-Type: application/json\r\n") != std::string::npos);
  CHECK(req.find("User-Agent: desktop-agent\r\n") != std::string::npos);
  CHECK(req.find("Expect:") == std::string::npos);
  CHECK(req.size() >= 7 && req.compare(req.size() - 7, 7, "{\"a\":1}") == 0);
}

TEST(http_post_handles_a_large_body_without_stalling) {
  FakeServer s(http_reply(200, "ok"));
  const std::string big(2 << 20, 'x');  // curl only adds "Expect: 100-continue" above 1 MiB
  const auto t0 = std::chrono::steady_clock::now();
  const HttpResponse r = http_post(s.url(), kHeaders, big);
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  CHECK(r.status == 200 && r.body == "ok");
  CHECK(s.request().size() > big.size());
  CHECK(ms < 900);  // no "Expect: 100-continue" pause
}

TEST(http_error_statuses_are_returned_not_thrown) {
  FakeServer s(http_reply(429, "{\"error\":\"slow down\"}"));
  const HttpResponse r = http_post(s.url(), kHeaders, "{}");
  CHECK(r.status == 429 && r.body == "{\"error\":\"slow down\"}");
}

TEST(http_empty_reply_body_is_fine) {
  FakeServer s("HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n");
  const HttpResponse r = http_post(s.url(), kHeaders, "{}");
  CHECK(r.status == 204 && r.body.empty());
}

TEST(http_never_follows_redirects) {
  // The token must not be forwarded to wherever a server points us.
  FakeServer target(http_reply(200, "elsewhere"));
  FakeServer s(http_reply(302, "", "Location: " + target.url("/steal") + "\r\n"));
  const HttpResponse r = http_post(s.url(), kHeaders, "{}");
  CHECK(r.status == 302);
  CHECK(!target.was_contacted());
}

TEST(http_only_allows_https_or_loopback) {
  FakeServer s(http_reply(200, "should never be reached"));
  const std::string port = std::to_string(s.port());
  for (const std::string& url : std::vector<std::string>{
           "http://example.com/x", "http://127.0.0.1.evil.com/", "http://localhost.evil.com/",
           "http://127.0.0.1@evil.com/", "http://127.0.0.1:" + port + "@evil.com/", "ftp://example.com/x",
           "file:///etc/passwd", "", "example.com/x", "//example.com/x"}) {
    const std::string msg = runtime_error_message([&] { http_post(url, kHeaders, "{}"); });
    // Refused by the URL policy itself, not by a later DNS or connection failure.
    CHECK(msg.find("refusing plain http") != std::string::npos || msg.find("only https") != std::string::npos);
    CHECK(msg.find("test-token") == std::string::npos);
  }
  CHECK(!s.was_contacted());
}

TEST(http_refuses_header_injection) {
  FakeServer s(http_reply(200, "x"));
  for (const std::string& h : {std::string("X: a\r\nEvil: 1"), std::string("X: a\nEvil: 1"), std::string("")}) {
    const std::string msg = runtime_error_message([&] { http_post(s.url(), {h}, "{}"); });
    CHECK(msg.find("invalid header") != std::string::npos);
  }
  CHECK(!s.was_contacted());
}

TEST(http_connection_refused_throws_without_leaking_the_token) {
  int port;
  {
    FakeServer closed(http_reply(200, ""));  // grab a free port, then release it
    port = closed.port();
  }
  const std::string msg =
      runtime_error_message([&] { http_post("http://127.0.0.1:" + std::to_string(port) + "/", kHeaders, "{}"); });
  CHECK(msg != "<did not throw>" && msg.find("test-token") == std::string::npos);
}

TEST(http_times_out) {
  FakeServer s("", /*hang_ms=*/2500);
  const auto t0 = std::chrono::steady_clock::now();
  const std::string msg = runtime_error_message([&] { http_post(s.url(), kHeaders, "{}", /*timeout_seconds=*/1); });
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  CHECK(msg != "<did not throw>" && msg.find("test-token") == std::string::npos);
  CHECK(ms >= 900 && ms < 2300);
}

TEST(http_a_truncated_reply_is_an_error_not_a_short_success) {
  FakeServer s("HTTP/1.1 200 OK\r\nContent-Length: 100\r\nConnection: close\r\n\r\nonly a bit");
  CHECK(runtime_error_message([&] { http_post(s.url(), kHeaders, "{}"); }) != "<did not throw>");
}

// ---- runner -----------------------------------------------------------------

int main(int argc, char** argv) {
  const std::string filter = argc > 1 ? argv[1] : "";  // ./core_tests sandbox_
  int ran = 0, failed_tests = 0;
  for (const auto& t : registry()) {
    if (!filter.empty() && std::string(t.name).find(filter) == std::string::npos) continue;
    const int before = g_failed_checks;
    try {
      t.fn();
    } catch (const std::exception& e) {
      ++g_failed_checks;
      std::cout << "  EXCEPTION in " << t.name << ": " << e.what() << "\n";
    }
    ++ran;
    if (g_failed_checks != before) {
      ++failed_tests;
      std::cout << "FAILED " << t.name << "\n";
    }
  }
  std::cout << ran - failed_tests << "/" << ran << " tests passed (" << g_checks << " checks)\n";
  return g_failed_checks == 0 ? 0 : 1;
}

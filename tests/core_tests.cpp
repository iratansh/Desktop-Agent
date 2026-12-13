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
#include <csignal>
#include <cstdlib>
#include <iterator>
#include <mutex>
#include <optional>
#include <sstream>
#include <thread>
#include <nlohmann/json.hpp>
#include <sys/stat.h>

#include "agent.h"
#include "app.h"
#include "config.h"
#include "fs_ops.h"
#include "http.h"
#include "plan.h"
#include "prompts.h"
#include "sandbox.h"
#include "vertex_client.h"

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

// Reads one full HTTP request (headers plus Content-Length body) from `c`.
std::string read_http_request(int c) {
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
  return req;
}

int listen_on_loopback(int& port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
  ::listen(fd, 8);
  socklen_t len = sizeof a;
  ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
  port = ntohs(a.sin_port);
  return fd;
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
      request_ = read_http_request(c);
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

// ---- vertex client ----------------------------------------------------------

namespace {

// Serves one canned reply per connection, in order, and records every request.
class ScriptedServer {
 public:
  explicit ScriptedServer(std::vector<std::string> replies) : total_(replies.size()) {
    fd_ = listen_on_loopback(port_);
    thread_ = std::thread([this, replies = std::move(replies)] {
      for (const std::string& reply : replies) {
        const int c = ::accept(fd_, nullptr, nullptr);
        if (c < 0) break;
        std::string req = read_http_request(c);
        {
          std::lock_guard<std::mutex> lock(mu_);
          requests_.push_back(std::move(req));
        }
        ::send(c, reply.data(), reply.size(), 0);
        ::close(c);
      }
      done_ = true;
    });
  }
  ~ScriptedServer() {
    while (!done_) {  // unused replies: poke accept() until the thread finishes
      const int c = ::socket(AF_INET, SOCK_STREAM, 0);
      sockaddr_in a{};
      a.sin_family = AF_INET;
      a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      a.sin_port = htons(static_cast<uint16_t>(port_));
      ::connect(c, reinterpret_cast<sockaddr*>(&a), sizeof a);
      ::close(c);
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    thread_.join();
    ::close(fd_);
  }
  std::string base_url() const { return "http://127.0.0.1:" + std::to_string(port_); }
  std::vector<std::string> requests() {
    std::lock_guard<std::mutex> lock(mu_);
    return requests_;
  }

 private:
  int fd_ = -1;
  int port_ = 0;
  std::size_t total_;
  std::atomic<bool> done_{false};
  std::mutex mu_;
  std::vector<std::string> requests_;
  std::thread thread_;
};

// Hands out tokens[0]; every invalidate() moves on to the next one.
struct FakeTokens : AccessTokenProvider {
  std::vector<std::string> tokens;
  std::size_t at = 0;
  int invalidations = 0;
  explicit FakeTokens(std::vector<std::string> t) : tokens(std::move(t)) {}
  std::string token() override { return tokens[std::min(at, tokens.size() - 1)]; }
  void invalidate() override {
    ++invalidations;
    ++at;
  }
};

VertexConfig test_config(const ScriptedServer& s) {
  VertexConfig c;
  c.project = "my-proj";
  c.model = "gemini-test";
  c.base_url = s.base_url();
  c.backoff_ms = 1;
  return c;
}

const std::string kOk = http_reply(200, "{\"candidates\":[{\"ok\":true}]}");
const json kRequest = {{"contents", json::array({{{"role", "user"}, {"parts", json::array({{{"text", "hi"}}})}}})}};

// Temporarily replaces PATH (and clears VERTEX_ACCESS_TOKEN) so `gcloud` is a script we control.
struct FakeGcloud {
  TempDir dir;
  fs::path counter = dir.path / "calls";
  std::string saved_path, saved_token;
  bool had_path = false, had_token = false;

  explicit FakeGcloud(const std::string& script_body) {
    if (const char* p = std::getenv("PATH")) { had_path = true; saved_path = p; }
    if (const char* t = std::getenv("VERTEX_ACCESS_TOKEN")) { had_token = true; saved_token = t; }
    ::unsetenv("VERTEX_ACCESS_TOKEN");
    const fs::path script = dir.path / "gcloud";
    write_text(script, "#!/bin/sh\n[ \"$*\" = \"auth application-default print-access-token\" ] || exit 3\n"
                       "echo x >> '" + counter.string() + "'\n" + script_body + "\n");
    fs::permissions(script, fs::perms::owner_all);
    ::setenv("PATH", (dir.path.string() + ":/usr/bin:/bin").c_str(), 1);
  }
  ~FakeGcloud() {
    if (had_path) ::setenv("PATH", saved_path.c_str(), 1);
    if (had_token) ::setenv("VERTEX_ACCESS_TOKEN", saved_token.c_str(), 1);
    else ::unsetenv("VERTEX_ACCESS_TOKEN");
  }
  int calls() const {
    std::ifstream f(counter);
    int n = 0;
    for (std::string line; std::getline(f, line);) ++n;
    return n;
  }
};

}  // namespace

TEST(vertex_builds_the_endpoint) {
  FakeTokens t({"tok"});
  VertexConfig c;
  c.project = "my-proj";
  c.model = "gemini-3.8-flash";
  CHECK(VertexClient(c, t).endpoint() ==
        "https://aiplatform.googleapis.com/v1/projects/my-proj/locations/global/publishers/google/models/"
        "gemini-3.8-flash:generateContent");
  c.location = "us-central1";
  CHECK(VertexClient(c, t).endpoint() ==
        "https://us-central1-aiplatform.googleapis.com/v1/projects/my-proj/locations/us-central1/publishers/"
        "google/models/gemini-3.8-flash:generateContent");
  c.base_url = "http://127.0.0.1:9/";  // trailing slash tolerated
  CHECK(VertexClient(c, t).endpoint().rfind("http://127.0.0.1:9/v1/projects/", 0) == 0);
}

TEST(vertex_rejects_values_that_could_change_the_url) {
  FakeTokens t({"tok"});
  auto bad = [&](std::string project, std::string location, std::string model) {
    VertexConfig c;
    c.project = std::move(project);
    c.location = std::move(location);
    c.model = std::move(model);
    try {
      VertexClient client(c, t);
    } catch (const std::invalid_argument&) {
      return true;
    }
    return false;
  };
  CHECK(!bad("p", "global", "m"));
  for (const char* project : {"", "a/b", "a?x=1", "a#b", "a b", "a@b", "a:b", "a\nb", "../x"})
    CHECK(bad(project, "global", "m"));
  for (const char* location : {"", "evil.com/x", "evil.com", "US_CENTRAL", "a b", "a/b", "a@b", "-x.y"})
    CHECK(bad("p", location, "m"));
  for (const char* model : {"", "a:b", "a/b", "..", ".", "a?b", "a b", "m:generateContent/../x"})
    CHECK(bad("p", "global", model));
}

TEST(vertex_sends_the_request_and_parses_the_reply) {
  ScriptedServer s({kOk});
  FakeTokens t({"tok-1"});
  VertexClient client(test_config(s), t);
  const json r = client.generate_content(kRequest);
  CHECK(r.at("candidates").at(0).at("ok") == true);
  const auto reqs = s.requests();
  CHECK(reqs.size() == 1);
  CHECK(reqs[0].rfind("POST /v1/projects/my-proj/locations/global/publishers/google/models/"
                      "gemini-test:generateContent HTTP/1.1\r\n", 0) == 0);
  CHECK(reqs[0].find("Authorization: Bearer tok-1\r\n") != std::string::npos);
  CHECK(reqs[0].find("x-goog-user-project: my-proj\r\n") != std::string::npos);  // bills/quotas OUR project
  CHECK(reqs[0].find("Content-Type: application/json\r\n") != std::string::npos);
  CHECK(json::parse(reqs[0].substr(reqs[0].find("\r\n\r\n") + 4)) == kRequest);
}

TEST(vertex_retries_throttling_and_server_errors_then_succeeds) {
  ScriptedServer s({http_reply(429, "slow"), http_reply(503, "busy"), http_reply(500, "oops"), kOk});
  FakeTokens t({"tok"});
  VertexClient client(test_config(s), t);
  CHECK(client.generate_content(kRequest).contains("candidates"));
  CHECK(s.requests().size() == 4);
  CHECK(t.invalidations == 0);
}

TEST(vertex_gives_up_after_three_retries) {
  ScriptedServer s({http_reply(429, "a"), http_reply(429, "b"), http_reply(429, "c"), http_reply(429, "d")});
  FakeTokens t({"tok"});
  VertexClient client(test_config(s), t);
  const std::string msg = runtime_error_message([&] { client.generate_content(kRequest); });
  CHECK(msg.find("429") != std::string::npos);
  CHECK(s.requests().size() == 4);  // the first try plus three retries
}

TEST(vertex_backs_off_exponentially) {
  ScriptedServer s({http_reply(503, ""), http_reply(503, ""), http_reply(503, ""), kOk});
  FakeTokens t({"tok"});
  VertexConfig c = test_config(s);
  c.backoff_ms = 100;  // waits 100 + 200 + 400 ms
  VertexClient client(c, t);
  const auto t0 = std::chrono::steady_clock::now();
  client.generate_content(kRequest);
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  CHECK(ms >= 650 && ms < 1500);
}

TEST(vertex_refreshes_the_token_once_on_401) {
  ScriptedServer s({http_reply(401, "expired"), kOk});
  FakeTokens t({"old", "new"});
  VertexClient client(test_config(s), t);
  CHECK(client.generate_content(kRequest).contains("candidates"));
  const auto reqs = s.requests();
  CHECK(reqs.size() == 2);
  CHECK(reqs[0].find("Bearer old\r\n") != std::string::npos);
  CHECK(reqs[1].find("Bearer new\r\n") != std::string::npos);
  CHECK(t.invalidations == 1);
}

TEST(vertex_does_not_loop_on_repeated_401) {
  ScriptedServer s({http_reply(401, "no"), http_reply(401, "still no")});
  FakeTokens t({"old", "new", "newer"});
  VertexClient client(test_config(s), t);
  const std::string msg = runtime_error_message([&] { client.generate_content(kRequest); });
  CHECK(msg.find("401") != std::string::npos && msg.find("gcloud auth application-default login") != std::string::npos);
  CHECK(s.requests().size() == 2);
  CHECK(t.invalidations == 1);
}

TEST(vertex_stops_at_once_when_a_401_token_cannot_be_refreshed) {
  ScriptedServer s({http_reply(401, "no")});
  FakeTokens t({"fixed"});  // invalidate() hands back the same token
  VertexClient client(test_config(s), t);
  CHECK(runtime_error_message([&] { client.generate_content(kRequest); }).find("401") != std::string::npos);
  CHECK(s.requests().size() == 1);
}

TEST(vertex_other_errors_are_not_retried_and_show_the_reason) {
  for (int status : {400, 403, 404}) {
    ScriptedServer s({http_reply(status, "{\"error\":{\"message\":\"the real reason\"}}")});
    FakeTokens t({"tok"});
    VertexClient client(test_config(s), t);
    const std::string msg = runtime_error_message([&] { client.generate_content(kRequest); });
    CHECK(msg.find(std::to_string(status)) != std::string::npos);
    CHECK(msg.find("the real reason") != std::string::npos);
    CHECK(msg.find("tok") == std::string::npos);
    CHECK(s.requests().size() == 1);
  }
  ScriptedServer s({http_reply(403, "x")});
  FakeTokens t({"tok"});
  CHECK(runtime_error_message([&] { VertexClient(test_config(s), t).generate_content(kRequest); }).find("not enabled") !=
        std::string::npos);
}

TEST(vertex_truncates_huge_error_bodies) {
  ScriptedServer s({http_reply(400, std::string(100000, 'x'))});
  FakeTokens t({"tok"});
  VertexClient client(test_config(s), t);
  const std::string msg = runtime_error_message([&] { client.generate_content(kRequest); });
  CHECK(msg.size() < 700);
}

TEST(vertex_a_200_that_is_not_json_is_an_error) {
  ScriptedServer s({http_reply(200, "<html>captive portal</html>")});
  FakeTokens t({"tok"});
  VertexClient client(test_config(s), t);
  CHECK(runtime_error_message([&] { client.generate_content(kRequest); }).find("not valid JSON") != std::string::npos);
}

TEST(vertex_survives_file_names_that_are_not_utf8) {
  ScriptedServer s({kOk});
  FakeTokens t({"tok"});
  VertexClient client(test_config(s), t);
  const json req = {{"name", std::string("bad\xff\xfe.txt")}};
  CHECK(client.generate_content(req).contains("candidates"));
  const auto reqs = s.requests();
  CHECK(reqs.size() == 1 && json::parse(reqs[0].substr(reqs[0].find("\r\n\r\n") + 4)).contains("name"));
}

// ---- gcloud token provider (a fake `gcloud` script on PATH) -------------------

TEST(gcloud_provider_runs_the_right_command_and_caches) {
  FakeGcloud g("");  // the script needs its own counter path, so it is rewritten below
  write_text(g.dir.path / "gcloud",
             "#!/bin/sh\n[ \"$*\" = \"auth application-default print-access-token\" ] || exit 3\n"
             "echo x >> '" + g.counter.string() + "'\n"
             "echo \"ya29.token-$(wc -l < '" + g.counter.string() + "' | tr -d ' ')\"\n");
  GcloudTokenProvider p;
  CHECK(p.token() == "ya29.token-1");
  CHECK(p.token() == "ya29.token-1");  // cached
  CHECK(g.calls() == 1);
  p.invalidate();
  CHECK(p.token() == "ya29.token-2");  // refreshed
  CHECK(g.calls() == 2);
}

TEST(gcloud_provider_prefers_the_environment_variable) {
  FakeGcloud g("echo from-gcloud");
  ::setenv("VERTEX_ACCESS_TOKEN", "  env.token-123 \n", 1);
  GcloudTokenProvider p;
  CHECK(p.token() == "env.token-123");  // trimmed
  p.invalidate();
  CHECK(p.token() == "env.token-123");
  CHECK(g.calls() == 0);
}

TEST(gcloud_provider_failure_says_how_to_log_in) {
  FakeGcloud g("exit 1");
  GcloudTokenProvider p;
  const std::string msg = runtime_error_message([&] { p.token(); });
  CHECK(msg.find("gcloud auth application-default login") != std::string::npos);
}

TEST(gcloud_provider_missing_gcloud_says_how_to_log_in) {
  TempDir empty;
  FakeGcloud g("exit 0");
  fs::remove(g.dir.path / "gcloud");
  GcloudTokenProvider p;
  CHECK(runtime_error_message([&] { p.token(); }).find("gcloud auth application-default login") != std::string::npos);
}

TEST(gcloud_provider_rejects_unusable_output_without_echoing_it) {
  for (const char* body : {"echo SECRET-first; echo SECRET-second", "echo 'SECRET with spaces'", "true", "echo; echo",
                           "printf 'SECRET\\001ctrl'"}) {
    FakeGcloud g(body);
    GcloudTokenProvider p;
    const std::string msg = runtime_error_message([&] { p.token(); });
    CHECK(msg != "<did not throw>");
    CHECK(msg.find("SECRET") == std::string::npos);
  }
  FakeGcloud g("head -c 20000 /dev/zero | tr '\\0' 'a'");  // absurdly long
  GcloudTokenProvider p;
  CHECK(runtime_error_message([&] { p.token(); }) != "<did not throw>");
}

// ---- agent (real VertexClient + Plan, scripted model) -----------------------

namespace {

json fn_call(const std::string& name, json args = json::object(), const std::string& id = "") {
  json fc = json::object();
  fc["name"] = name;
  fc["args"] = std::move(args);
  if (!id.empty()) fc["id"] = id;
  return json{{"functionCall", fc}};
}

json text_part(const std::string& t, bool thought = false) {
  json p = json{{"text", t}};
  if (thought) p["thought"] = true;
  return p;
}

// What the model "says": a generateContent reply with these parts.
std::string model_says(const json& parts, const std::string& finish = "STOP") {
  json cand = json::object();
  cand["content"] = json{{"role", "model"}, {"parts", parts}};
  cand["finishReason"] = finish;
  json body = json::object();
  body["candidates"] = json::array({cand});
  return http_reply(200, body.dump());
}

json request_body(const std::string& raw) { return json::parse(raw.substr(raw.find("\r\n\r\n") + 4)); }

struct AgentRig : PlanFixture {
  Sandbox sb{root};
  Plan plan{sb, 100};
  FakeTokens tokens{std::vector<std::string>{"tok"}};
  AgentOptions opts = [] {
    AgentOptions o;
    o.verbose = false;
    return o;
  }();
};

}  // namespace

TEST(agent_runs_the_tool_loop_and_returns_the_summary) {
  AgentRig r;
  const auto before = snapshot(r.root);
  ScriptedServer s({model_says(json::array({fn_call("create_directory", {{"path", "Images"}}),
                                            fn_call("move_item", {{"source", "b.png"}, {"destination_folder", "Images"}})})),
                    model_says(json::array({text_part("All done.\n")}))});
  VertexClient client(test_config(s), r.tokens);
  const AgentResult res = Agent(client, r.plan, r.opts).run("tidy up");

  CHECK(res.summary == "All done.");
  CHECK(res.turns == 2 && !res.hit_turn_limit);
  CHECK(r.plan.ops().size() == 2);
  CHECK(snapshot(r.root) == before);  // staged only

  const auto reqs = s.requests();
  CHECK(reqs.size() == 2);
  const json first = request_body(reqs.at(0));
  CHECK(first.at("contents").size() == 1);
  CHECK(first.at("contents").at(0).at("role") == "user");
  CHECK(first.at("contents").at(0).at("parts").at(0).at("text") == "tidy up");
  CHECK(first.at("systemInstruction").at("parts").at(0).at("text") == kSystemPrompt);
  std::set<std::string> tools;
  for (const auto& d : first.at("tools").at(0).at("functionDeclarations")) tools.insert(d.at("name"));
  CHECK((tools == std::set<std::string>{"list_directory", "create_directory", "move_item"}));
  CHECK(first.at("toolConfig").at("functionCallingConfig").at("mode") == "AUTO");
  CHECK(!first.contains("generationConfig"));  // the model's default temperature

  const json second = request_body(reqs.at(1));
  const json& hist = second.at("contents");
  CHECK(hist.size() == 3);
  CHECK(hist.at(1).at("role") == "model");
  CHECK(hist.at(2).at("role") == "user");
  const json& answers = hist.at(2).at("parts");
  CHECK(answers.size() == 2);
  CHECK(answers.at(0).at("functionResponse").at("name") == "create_directory");
  CHECK(answers.at(0).at("functionResponse").at("response").contains("result"));
  CHECK(answers.at(1).at("functionResponse").at("name") == "move_item");
  CHECK(answers.at(1).at("functionResponse").at("response").at("result").get<std::string>().find("b.png") !=
        std::string::npos);
}

TEST(agent_keeps_the_models_reply_exactly_including_thought_signatures) {
  AgentRig r;
  json call = fn_call("list_directory");
  call["thoughtSignature"] = "sig-abc==";
  ScriptedServer s({model_says(json::array({call})), model_says(json::array({text_part("ok")}))});
  VertexClient client(test_config(s), r.tokens);
  Agent(client, r.plan, r.opts).run("go");
  const json sent_back = request_body(s.requests().at(1)).at("contents").at(1);
  CHECK(sent_back.at("role") == "model");
  CHECK(sent_back.at("parts").at(0) == call);
}

TEST(agent_gives_a_reply_without_a_role_the_model_role) {
  AgentRig r;
  const std::string no_role =
      http_reply(200, "{\"candidates\":[{\"content\":{\"parts\":[{\"functionCall\":{\"name\":\"list_directory\"}}]}}]}");
  ScriptedServer s({no_role, model_says(json::array({text_part("ok")}))});
  VertexClient client(test_config(s), r.tokens);
  Agent(client, r.plan, r.opts).run("go");
  CHECK(request_body(s.requests().at(1)).at("contents").at(1).at("role") == "model");
}

TEST(agent_echoes_function_call_ids) {
  AgentRig r;
  ScriptedServer s({model_says(json::array({fn_call("list_directory", json::object(), "call-7")})),
                    model_says(json::array({text_part("ok")}))});
  VertexClient client(test_config(s), r.tokens);
  Agent(client, r.plan, r.opts).run("go");
  const json answer = request_body(s.requests().at(1)).at("contents").at(2).at("parts").at(0).at("functionResponse");
  CHECK(answer.at("id") == "call-7");
}

TEST(agent_summary_skips_thought_parts) {
  AgentRig r;
  ScriptedServer s({model_says(json::array({text_part("secret reasoning", true), text_part("Moved "), text_part("two files.")}))});
  VertexClient client(test_config(s), r.tokens);
  CHECK(Agent(client, r.plan, r.opts).run("go").summary == "Moved two files.");
}

TEST(agent_tool_errors_go_back_to_the_model_instead_of_aborting) {
  AgentRig r;
  ScriptedServer s({model_says(json::array({fn_call("move_item", {{"source", "../etc/passwd"}, {"destination_folder", "Docs"}}),
                                            fn_call("rm", {{"path", "a.txt"}}),
                                            fn_call("move_item", {{"source", 5}}),
                                            fn_call("list_directory", {{"path", "nope"}})})),
                    model_says(json::array({text_part("gave up on those")}))});
  VertexClient client(test_config(s), r.tokens);
  const AgentResult res = Agent(client, r.plan, r.opts).run("go");
  CHECK(res.summary == "gave up on those" && res.turns == 2);
  CHECK(r.plan.empty());
  const json second = request_body(s.requests().at(1));
  const json& answers = second.at("contents").at(2).at("parts");
  CHECK(answers.size() == 4);
  for (const auto& a : answers) CHECK(a.at("functionResponse").at("response").contains("error"));
  CHECK(answers.at(1).at("functionResponse").at("response").at("error").get<std::string>().find("unknown tool") !=
        std::string::npos);
}

TEST(agent_accepts_a_call_without_args) {
  AgentRig r;
  json call = json{{"functionCall", {{"name", "list_directory"}}}};
  ScriptedServer s({model_says(json::array({call})), model_says(json::array({text_part("ok")}))});
  VertexClient client(test_config(s), r.tokens);
  Agent(client, r.plan, r.opts).run("go");
  const json response = request_body(s.requests().at(1)).at("contents").at(2).at("parts").at(0).at("functionResponse").at("response");
  CHECK(response.at("entries").size() == 6);
}

TEST(agent_stops_at_the_turn_limit_and_keeps_the_plan) {
  AgentRig r;
  r.opts.max_turns = 3;
  ScriptedServer s({model_says(json::array({fn_call("create_directory", {{"path", "A"}})})),
                    model_says(json::array({fn_call("create_directory", {{"path", "B"}})})),
                    model_says(json::array({fn_call("create_directory", {{"path", "C"}})}))});
  VertexClient client(test_config(s), r.tokens);
  const AgentResult res = Agent(client, r.plan, r.opts).run("go");
  CHECK(res.hit_turn_limit && res.turns == 3);
  CHECK(res.summary.find("3 turns") != std::string::npos);
  CHECK(r.plan.ops().size() == 3);
  CHECK(s.requests().size() == 3);
}

TEST(agent_skips_calls_beyond_the_per_turn_cap) {
  AgentRig r;
  json calls = json::array();
  for (int i = 0; i < 55; ++i) calls.push_back(fn_call("list_directory"));
  ScriptedServer s({model_says(calls), model_says(json::array({text_part("ok")}))});
  VertexClient client(test_config(s), r.tokens);
  Agent(client, r.plan, r.opts).run("go");
  const json second = request_body(s.requests().at(1));
  const json& answers = second.at("contents").at(2).at("parts");
  CHECK(answers.size() == 55);  // every call still gets an answer
  CHECK(answers.at(49).at("functionResponse").at("response").contains("entries"));
  for (int i = 50; i < 55; ++i) {
    CHECK(answers.at(i).at("functionResponse").at("response").at("error").get<std::string>().find("too many") !=
          std::string::npos);
  }
}

TEST(agent_passes_the_temperature_only_when_set) {
  AgentRig r;
  r.opts.temperature = 0.3;
  ScriptedServer s({model_says(json::array({text_part("ok")}))});
  VertexClient client(test_config(s), r.tokens);
  Agent(client, r.plan, r.opts).run("go");
  CHECK(request_body(s.requests().at(0)).at("generationConfig").at("temperature") == 0.3);
}

TEST(agent_explains_an_empty_or_blocked_reply) {
  auto run_with = [](const std::string& reply) {
    AgentRig r;
    ScriptedServer s({reply});
    VertexClient client(test_config(s), r.tokens);
    return runtime_error_message([&] { Agent(client, r.plan, r.opts).run("go"); });
  };
  CHECK(run_with(http_reply(200, "{\"promptFeedback\":{\"blockReason\":\"SAFETY\"}}")).find("blocked (SAFETY)") != std::string::npos);
  CHECK(run_with(http_reply(200, "{\"candidates\":[{\"finishReason\":\"MALFORMED_FUNCTION_CALL\"}]}")).find("MALFORMED_FUNCTION_CALL") !=
        std::string::npos);
  CHECK(run_with(http_reply(200, "{\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[]},\"finishReason\":\"STOP\"}]}")).find("STOP") !=
        std::string::npos);
  CHECK(run_with(http_reply(200, "{}")).find("no candidates") != std::string::npos);
}

TEST(agent_surfaces_model_errors_and_keeps_work_staged_so_far) {
  AgentRig r;
  ScriptedServer s({model_says(json::array({fn_call("create_directory", {{"path", "Images"}})})), http_reply(400, "bad request")});
  VertexClient client(test_config(s), r.tokens);
  CHECK(runtime_error_message([&] { Agent(client, r.plan, r.opts).run("go"); }).find("400") != std::string::npos);
  CHECK(r.plan.ops().size() == 1);  // the caller can still show what was staged
}

TEST(agent_builds_up_the_history_turn_by_turn) {
  AgentRig r;
  ScriptedServer s({model_says(json::array({fn_call("list_directory")})), model_says(json::array({fn_call("list_directory", {{"path", "Docs"}})})),
                    model_says(json::array({text_part("done")}))});
  VertexClient client(test_config(s), r.tokens);
  Agent(client, r.plan, r.opts).run("go");
  const auto reqs = s.requests();
  CHECK(reqs.size() == 3);
  CHECK(request_body(reqs[0]).at("contents").size() == 1);
  CHECK(request_body(reqs[1]).at("contents").size() == 3);
  const json last = request_body(reqs[2]).at("contents");
  CHECK(last.size() == 5);
  const std::vector<std::string> roles = {"user", "model", "user", "model", "user"};
  for (std::size_t i = 0; i < roles.size(); ++i) CHECK(last.at(i).at("role") == roles[i]);
}

// ---- config -----------------------------------------------------------------

namespace {

// Saves the named environment variables and restores them afterwards.
struct EnvGuard {
  std::vector<std::pair<std::string, std::optional<std::string>>> saved;
  explicit EnvGuard(const std::vector<std::string>& names) {
    for (const auto& n : names) {
      const char* v = std::getenv(n.c_str());
      saved.emplace_back(n, v ? std::optional<std::string>(v) : std::nullopt);
      ::unsetenv(n.c_str());
    }
  }
  ~EnvGuard() {
    for (const auto& [n, v] : saved) {
      if (v) ::setenv(n.c_str(), v->c_str(), 1);
      else ::unsetenv(n.c_str());
    }
  }
};

// A clean environment with a fake $HOME.
struct ConfigRig {
  TempDir home;
  EnvGuard guard{{"HOME", "GOOGLE_CLOUD_PROJECT", "GOOGLE_CLOUD_LOCATION", "VERTEX_MODEL"}};
  ConfigRig() { ::setenv("HOME", home.path.c_str(), 1); }
};

Config parse(std::vector<std::string> args) {
  args.insert(args.begin(), "desktop-agent");
  std::vector<char*> argv;
  for (auto& a : args) argv.push_back(a.data());
  return parse_args(static_cast<int>(argv.size()), argv.data());
}

template <class F>
std::string config_error(F f) {
  try {
    f();
  } catch (const std::invalid_argument& e) {
    return e.what();
  }
  return "<did not throw>";
}

}  // namespace

TEST(config_defaults) {
  ConfigRig r;
  const Config c = parse({"--project", "my-proj"});
  CHECK(c.vertex.project == "my-proj" && c.vertex.location == "global" && c.vertex.model == VertexConfig().model);
  CHECK(c.root == r.home.path / "Desktop");
  CHECK(c.goal == kDefaultGoal);
  CHECK(!c.dry_run && !c.assume_yes && !c.show_help && c.undo_journal.empty());
  CHECK(c.max_turns == 30 && c.max_ops == 300);
}

TEST(config_reads_the_environment) {
  ConfigRig r;
  ::setenv("GOOGLE_CLOUD_PROJECT", "env-proj", 1);
  ::setenv("GOOGLE_CLOUD_LOCATION", "us-central1", 1);
  ::setenv("VERTEX_MODEL", "gemini-env", 1);
  const Config c = parse({});
  CHECK(c.vertex.project == "env-proj" && c.vertex.location == "us-central1" && c.vertex.model == "gemini-env");
}

TEST(config_flags_beat_the_environment_and_empty_variables_count_as_unset) {
  ConfigRig r;
  ::setenv("GOOGLE_CLOUD_PROJECT", "env-proj", 1);
  ::setenv("GOOGLE_CLOUD_LOCATION", "", 1);
  ::setenv("VERTEX_MODEL", "gemini-env", 1);
  const Config c = parse({"--project", "flag-proj", "--model=flag-model"});
  CHECK(c.vertex.project == "flag-proj" && c.vertex.model == "flag-model");
  CHECK(c.vertex.location == "global");  // the empty variable was ignored
}

TEST(config_parses_every_option) {
  ConfigRig r;
  fs::create_directories(r.home.path / "Downloads");
  const Config c = parse({"--project", "p", "--location", "europe-west4", "--model", "m", "--root",
                          (r.home.path / "Downloads").string(), "--dry-run", "--max-turns", "7", "--max-ops=12"});
  CHECK(c.vertex.location == "europe-west4" && c.vertex.model == "m");
  CHECK(c.root == r.home.path / "Downloads");
  CHECK(c.dry_run && !c.assume_yes && c.max_turns == 7 && c.max_ops == 12);
  CHECK(parse({"--project", "p", "--yes"}).assume_yes);
}

TEST(config_builds_the_goal_from_loose_words) {
  ConfigRig r;
  CHECK(parse({"--project", "p", "put pdfs together"}).goal == "put pdfs together");
  CHECK(parse({"--project", "p", "put", "pdfs", "together"}).goal == "put pdfs together");  // unquoted
  CHECK(parse({"--project", "p", "--dry-run", "tidy", "up"}).goal == "tidy up");           // options may come anywhere
  CHECK(parse({"--project", "p", "--", "--weird", "goal"}).goal == "--weird goal");         // after `--`
  CHECK(parse({"--project", "p", "   "}).goal == kDefaultGoal);
  CHECK(parse({"--project", "p", ""}).goal == kDefaultGoal);
  CHECK(parse({"--project", "p", "  padded  "}).goal == "padded");
  CHECK(config_error([&] { parse({"--project", "p", std::string(5000, 'x')}); }).find("too long") != std::string::npos);
}

TEST(config_numbers_must_be_whole_and_in_range) {
  ConfigRig r;
  for (const char* bad : {"abc", "5x", "-1", "0", "", "1.5", " 5", "99999999999999999999", "1001"}) {
    const std::string msg = config_error([&] { parse({"--project", "p", std::string("--max-turns=") + bad}); });
    CHECK(msg.find("--max-turns") != std::string::npos);
  }
  CHECK(config_error([&] { parse({"--project", "p", "--max-ops", "0"}); }).find("--max-ops") != std::string::npos);
  CHECK(config_error([&] { parse({"--project", "p", "--max-ops", "100001"}); }).find("--max-ops") != std::string::npos);
  CHECK(parse({"--project", "p", "--max-turns", "1000"}).max_turns == 1000);
  CHECK(parse({"--project", "p", "--max-turns", "1"}).max_turns == 1);
}

TEST(config_reports_option_mistakes) {
  ConfigRig r;
  auto err = [&](std::vector<std::string> a) {
    a.insert(a.begin(), {"--project", "p"});
    return config_error([&] { parse(a); });
  };
  CHECK(err({"--bogus"}).find("unknown option '--bogus'") != std::string::npos);
  CHECK(err({"--bogus=1"}).find("unknown option '--bogus'") != std::string::npos);
  CHECK(err({"-x"}).find("unknown option '-x'") != std::string::npos);
  CHECK(err({"--root"}).find("--root needs a value") != std::string::npos);
  CHECK(err({"--model", "--dry-run"}).find("--model needs a value") != std::string::npos);
  CHECK(err({"--model="}).find("--model needs a value") != std::string::npos);
  CHECK(err({"--dry-run=1"}).find("does not take a value") != std::string::npos);
  CHECK(err({"--dry-run", "--yes"}).find("contradict") != std::string::npos);
}

TEST(config_help_wins_over_everything) {
  ConfigRig r;  // no project set, and a bad option too
  CHECK(parse({"-h"}).show_help);
  CHECK(parse({"--help"}).show_help);
  CHECK(parse({"--bogus", "--max-turns", "x", "--help"}).show_help);
  CHECK(!parse({"--project", "p", "--", "-h"}).show_help);  // after `--` it is just goal text
  CHECK(parse({"--project", "p", "--", "-h"}).goal == "-h");
}

TEST(config_requires_a_project_except_for_help_and_undo) {
  ConfigRig r;
  const std::string msg = config_error([&] { parse({}); });
  CHECK(msg.find("--project") != std::string::npos && msg.find("GOOGLE_CLOUD_PROJECT") != std::string::npos);
  CHECK(parse({"--undo", "/some/journal.jsonl"}).undo_journal == "/some/journal.jsonl");
}

TEST(config_undo_is_exclusive) {
  ConfigRig r;
  CHECK(config_error([&] { parse({"--undo", "j.jsonl", "tidy up"}); }).find("--undo") != std::string::npos);
  CHECK(config_error([&] { parse({"--undo"}); }).find("--undo needs a value") != std::string::npos);
}

TEST(config_refuses_to_organize_the_whole_machine_or_the_home_folder) {
  ConfigRig r;
  for (const std::string& root : {std::string("/"), r.home.path.string(), r.home.path.string() + "/", r.home.path.string() + "/Desktop/.."}) {
    const std::string msg = config_error([&] { parse({"--project", "p", "--root", root}); });
    CHECK(msg.find("refusing") != std::string::npos);
  }
  fs::create_directory_symlink(r.home.path, r.home.path / "sneaky");  // a link that points at home
  CHECK(config_error([&] { parse({"--project", "p", "--root", (r.home.path / "sneaky").string()}); }).find("refusing") !=
        std::string::npos);
  CHECK(parse({"--project", "p", "--root", (r.home.path / "Desktop").string()}).root == r.home.path / "Desktop");
  CHECK(parse({"--project", "p", "--root", "/tmp"}).root == "/tmp");  // other folders are fine
}

TEST(config_needs_a_home_folder_only_for_the_default_root) {
  ConfigRig r;
  ::unsetenv("HOME");
  // getpwuid() may still find one; either way an explicit root must work.
  CHECK(parse({"--project", "p", "--root", "/tmp"}).root == "/tmp");
}

TEST(config_usage_text_mentions_every_option_and_variable) {
  std::ostringstream captured;
  std::streambuf* old = std::cout.rdbuf(captured.rdbuf());
  print_usage("/usr/local/bin/desktop-agent");
  print_usage(nullptr);
  std::cout.rdbuf(old);
  const std::string text = captured.str();
  for (const char* needle : {"--root", "--project", "--location", "--model", "--dry-run", "--yes", "--max-turns", "--max-ops",
                             "--undo", "--help", "GOOGLE_CLOUD_PROJECT", "GOOGLE_CLOUD_LOCATION", "VERTEX_MODEL",
                             "VERTEX_ACCESS_TOKEN", "Usage: desktop-agent"})
    CHECK(text.find(needle) != std::string::npos);
  CHECK(text.find("/usr/local/bin") == std::string::npos);  // just the program name
}

// ---- app: the whole flow, with a scripted model ----------------------------------

namespace {

// Real files, a fake $HOME for the undo journals, and a token that needs no gcloud.
struct AppRig : FsFixture {  // files hold distinct contents, so a wrong move is visible
  EnvGuard guard{{"HOME", "VERTEX_ACCESS_TOKEN"}};
  fs::path home = tmp.path / "home";
  AppRig() {
    fs::create_directories(home);
    ::setenv("HOME", home.c_str(), 1);
    ::setenv("VERTEX_ACCESS_TOKEN", "tok", 1);
  }
  Config config(const ScriptedServer& s) const {
    Config c;
    c.vertex = test_config(s);
    c.root = root;
    c.goal = "tidy up";
    return c;
  }
  std::vector<fs::path> journals() const {
    std::vector<fs::path> out;
    const fs::path dir = home / ".desktop-agent" / "journals";
    if (fs::exists(dir)) for (const auto& e : fs::directory_iterator(dir)) out.push_back(e.path());
    return out;
  }
};

struct Terminal {
  std::istringstream in;
  std::ostringstream out, err;
  bool interactive;
  explicit Terminal(std::string input = "", bool tty = true) : in(std::move(input)), interactive(tty) {}
  AppIO io() { return AppIO{in, out, err, interactive, /*verbose=*/false}; }
};

// Creates Images, moves b.png into it, then says it is done.
std::vector<std::string> organize_script() {
  return {model_says(json::array({fn_call("create_directory", {{"path", "Images"}}),
                                  fn_call("move_item", {{"source", "b.png"}, {"destination_folder", "Images"}})})),
          model_says(json::array({text_part("Moved b.png into Images.")}))};
}

// An input stream that runs `hook` the moment the program first reads from it,
// i.e. while it is waiting for the user's answer.
class HookedInput : public std::streambuf {
 public:
  HookedInput(std::function<void()> hook, std::string text) : hook_(std::move(hook)), text_(std::move(text)) {}

 protected:
  int_type underflow() override {
    if (!ran_) {
      ran_ = true;
      hook_();
      setg(text_.data(), text_.data(), text_.data() + text_.size());
    }
    return gptr() == egptr() ? traits_type::eof() : traits_type::to_int_type(*gptr());
  }

 private:
  std::function<void()> hook_;
  std::string text_;
  bool ran_ = false;
};

}  // namespace

TEST(app_dry_run_shows_the_plan_and_changes_nothing) {
  AppRig r;
  const auto before = snapshot(r.root);
  ScriptedServer s(organize_script());
  Config c = r.config(s);
  c.dry_run = true;
  Terminal t("y\n");
  CHECK(run_app(c, t.io()) == kExitOk);
  CHECK(t.out.str().find("Moved b.png into Images.") != std::string::npos);
  CHECK(t.out.str().find("new folder  Images/") != std::string::npos);
  CHECK(t.out.str().find("b.png  ->  Images/b.png") != std::string::npos);
  CHECK(t.out.str().find("Dry run") != std::string::npos);
  CHECK(t.out.str().find("[y/N]") == std::string::npos);  // never asks
  CHECK(snapshot(r.root) == before);
  CHECK(r.journals().empty());
  CHECK(t.in.peek() == 'y');  // the input was never read
}

TEST(app_asks_first_then_applies_on_yes) {
  for (const char* answer : {"y\n", "yes\n", "  YES  \n", "Y"}) {
    AppRig r;
    ScriptedServer s(organize_script());
    Terminal t(answer);
    CHECK(run_app(r.config(s), t.io()) == kExitOk);
    CHECK(t.out.str().find("Apply these 2 changes? [y/N]") != std::string::npos);
    CHECK(t.out.str().find("Done: applied 2 changes") != std::string::npos);
    CHECK(slurp(r.root / "Images" / "b.png") == "B" && !fs::exists(r.root / "b.png"));
    CHECK(r.journals().size() == 1);
    CHECK(t.out.str().find("--undo " + r.journals().at(0).string()) != std::string::npos);
    CHECK(read_journal(r.journals().at(0)).size() == 3);  // header + 2 operations
  }
}

TEST(app_applies_nothing_unless_the_answer_is_yes) {
  for (const char* answer : {"n\n", "\n", "", "maybe\n", "yess\n", "yes please\n", "no\n", "y e s\n"}) {
    AppRig r;
    const auto before = snapshot(r.root);
    ScriptedServer s(organize_script());
    Terminal t(answer);
    CHECK(run_app(r.config(s), t.io()) == kExitOk);
    CHECK(t.out.str().find("Cancelled. Nothing was changed.") != std::string::npos);
    CHECK(snapshot(r.root) == before);
    CHECK(r.journals().empty());
  }
}

TEST(app_never_applies_without_a_terminal_unless_told_to) {
  AppRig r;
  const auto before = snapshot(r.root);
  ScriptedServer s(organize_script());
  Terminal t("y\n", /*tty=*/false);  // a "y" is waiting, but nobody is there to mean it
  CHECK(run_app(r.config(s), t.io()) == kExitFailure);
  CHECK(t.err.str().find("--yes") != std::string::npos);
  CHECK(snapshot(r.root) == before);
  CHECK(r.journals().empty());
}

TEST(app_yes_applies_without_asking) {
  AppRig r;
  ScriptedServer s(organize_script());
  Config c = r.config(s);
  c.assume_yes = true;
  Terminal t("n\n", /*tty=*/false);
  CHECK(run_app(c, t.io()) == kExitOk);
  CHECK(slurp(r.root / "Images" / "b.png") == "B");
  CHECK(t.out.str().find("[y/N]") == std::string::npos);
  CHECK(t.in.peek() == 'n');  // never read
}

TEST(app_nothing_planned_means_nothing_to_confirm) {
  AppRig r;
  ScriptedServer s({model_says(json::array({text_part("Your desktop is already tidy.")}))});
  Terminal t("y\n");
  CHECK(run_app(r.config(s), t.io()) == kExitOk);
  CHECK(t.out.str().find("Your desktop is already tidy.") != std::string::npos);
  CHECK(t.out.str().find("Nothing to change.") != std::string::npos);
  CHECK(t.out.str().find("[y/N]") == std::string::npos);
  CHECK(r.journals().empty());
}

TEST(app_a_model_failure_applies_nothing_even_with_yes) {
  AppRig r;
  const auto before = snapshot(r.root);
  ScriptedServer s({model_says(json::array({fn_call("create_directory", {{"path", "Images"}})})), http_reply(400, "bad")});
  Config c = r.config(s);
  c.assume_yes = true;
  Terminal t;
  CHECK(run_app(c, t.io()) == kExitFailure);
  CHECK(t.err.str().find("400") != std::string::npos);
  CHECK(t.err.str().find("nothing was applied") != std::string::npos);
  CHECK(snapshot(r.root) == before);
  CHECK(r.journals().empty());
}

TEST(app_a_plan_cut_short_by_the_turn_limit_is_still_reviewed) {
  AppRig r;
  const auto before = snapshot(r.root);
  ScriptedServer s({model_says(json::array({fn_call("create_directory", {{"path", "Images"}})}))});
  Config c = r.config(s);
  c.max_turns = 1;
  Terminal t("n\n");
  CHECK(run_app(c, t.io()) == kExitOk);
  CHECK(t.out.str().find("Stopped after 1 turn") != std::string::npos);
  CHECK(t.out.str().find("new folder  Images/") != std::string::npos);
  CHECK(t.out.str().find("[y/N]") != std::string::npos);
  CHECK(snapshot(r.root) == before);
}

TEST(app_reports_configuration_problems_without_calling_the_model) {
  AppRig r;
  Config c;
  c.vertex.project = "p";
  c.root = r.tmp.path / "does-not-exist";
  {
    Terminal t;
    CHECK(run_app(c, t.io()) == kExitFailure);
    CHECK(t.err.str().find("error:") != std::string::npos);
  }
  c.root = r.root;
  c.vertex.project = "bad/project";
  {
    Terminal t;
    CHECK(run_app(c, t.io()) == kExitUsage);
    CHECK(t.err.str().find("invalid project id") != std::string::npos);
  }
}

TEST(app_a_change_that_appears_while_you_decide_stops_the_apply_and_can_be_undone) {
  AppRig r;
  ScriptedServer s({model_says(json::array({fn_call("move_item", {{"source", "a.txt"}, {"destination_folder", "Docs"}}),
                                            fn_call("move_item", {{"source", "b.png"}, {"destination_folder", "Docs"}})})),
                    model_says(json::array({text_part("ok")}))});
  Config c = r.config(s);
  // While the user is "thinking", something else takes the name b.png in Docs.
  HookedInput hooked([&] { write_text(r.root / "Docs" / "b.png", "SOMEONE ELSE'S"); }, "y\n");
  std::istream in(&hooked);
  std::ostringstream out, err;
  std::signal(SIGINT, SIG_DFL);
  CHECK(run_app(c, AppIO{in, out, err, true, false}) == kExitFailure);
  CHECK(std::signal(SIGINT, SIG_DFL) == SIG_DFL);  // Ctrl-C works again afterwards

  CHECK(err.str().find("Applied 1 of 2") != std::string::npos);
  CHECK(slurp(r.root / "Docs" / "b.png") == "SOMEONE ELSE'S");  // never overwritten
  CHECK(slurp(r.root / "b.png") == "B");                         // the second move did not happen
  CHECK(slurp(r.root / "Docs" / "a.txt") == "A");                // the first one stays done
  CHECK(r.journals().size() == 1);
  CHECK(err.str().find("--undo " + r.journals().at(0).string()) != std::string::npos);

  Terminal t;
  CHECK(run_undo(r.journals().at(0), t.io()) == kExitOk);
  CHECK(t.out.str().find("Put back 1 item.") != std::string::npos);
  CHECK(slurp(r.root / "a.txt") == "A" && !fs::exists(r.root / "Docs" / "a.txt"));
  CHECK(slurp(r.root / "Docs" / "b.png") == "SOMEONE ELSE'S");
}

TEST(app_undo_round_trip) {
  AppRig r;
  const auto before = snapshot(r.root);
  ScriptedServer s(organize_script());
  Config c = r.config(s);
  c.assume_yes = true;
  Terminal t;
  CHECK(run_app(c, t.io()) == kExitOk);
  CHECK(snapshot(r.root) != before);

  Terminal u;
  CHECK(run_undo(r.journals().at(0), u.io()) == kExitOk);
  CHECK(u.out.str().find("Put back 1 item.") != std::string::npos);
  CHECK(u.out.str().find("  Images/") != std::string::npos);  // the folder it made is left for the user
  auto expected = before;
  expected.insert("Images");
  CHECK(snapshot(r.root) == expected);
  CHECK(slurp(r.root / "b.png") == "B");
}

TEST(app_passes_the_operation_cap_to_the_plan) {
  AppRig r;
  ScriptedServer s(organize_script());  // the model tries for 2 operations
  Config c = r.config(s);
  c.dry_run = true;
  c.max_ops = 1;
  Terminal t;
  CHECK(run_app(c, t.io()) == kExitOk);
  CHECK(t.out.str().find("1 change:") != std::string::npos);
  CHECK(t.out.str().find("b.png  ->") == std::string::npos);  // the second operation was refused
}

TEST(app_undo_reports_errors) {
  AppRig r;
  Terminal t;
  CHECK(run_undo(r.tmp.path / "missing.jsonl", t.io()) == kExitFailure);
  CHECK(t.err.str().find("error:") != std::string::npos);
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

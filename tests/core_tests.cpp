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

// ---- TODO: fs_ops tests (move_no_replace, execute_plan, undo) ---------------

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

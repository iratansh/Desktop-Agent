// Unit tests for the no-network core (sandbox, plan, fs_ops).
// Tiny self-contained harness: add a test with TEST(name) { ... } and CHECK(...).

#include <unistd.h>

#include <fstream>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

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

// ---- TODO: plan tests, fs_ops tests (move_no_replace, execute_plan, undo) -----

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

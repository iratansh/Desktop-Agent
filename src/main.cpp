#include <curl/curl.h>
#include <unistd.h>

#include <filesystem>
#include <iostream>
#include <stdexcept>

#include "app.h"
#include "config.h"

namespace {

// curl_global_init must run once, before any other thread could use libcurl.
struct CurlGlobal {
  CurlGlobal() { curl_global_init(CURL_GLOBAL_DEFAULT); }
  ~CurlGlobal() { curl_global_cleanup(); }
};

} // namespace

int main(int argc, char **argv) {
  const char *program = argc > 0 && argv[0] ? argv[0] : "desktop-agent";

  da::Config cfg;
  try {
    cfg = da::parse_args(argc, argv);
  } catch (const std::invalid_argument &e) {
    std::cerr << "error: " << e.what() << "\nTry '" << std::filesystem::path(program).filename().string() << " --help'.\n";
    return da::kExitUsage;
  }

  if (cfg.show_help) {
    da::print_usage(program);
    return da::kExitOk;
  }

  CurlGlobal curl;
  const da::AppIO io{std::cin, std::cout, std::cerr, /*interactive=*/::isatty(STDIN_FILENO) != 0};
  if (!cfg.undo_journal.empty()) return da::run_undo(cfg.undo_journal, io);
  return da::run_app(cfg, io);
}

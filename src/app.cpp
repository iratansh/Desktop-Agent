#include "app.h"

#include <csignal>

#include <algorithm>
#include <iostream>

#include "agent.h"
#include "fs_ops.h"
#include "plan.h"
#include "sandbox.h"
#include "vertex_client.h"

namespace da {

namespace {

std::string changes(std::size_t n) { return std::to_string(n) + (n == 1 ? " change" : " changes"); }

bool said_yes(std::string answer) {
  const auto not_space = [](unsigned char c) { return !std::isspace(c); };
  answer.erase(answer.begin(), std::find_if(answer.begin(), answer.end(), not_space));
  answer.erase(std::find_if(answer.rbegin(), answer.rend(), not_space).base(), answer.end());
  std::transform(answer.begin(), answer.end(), answer.begin(), [](unsigned char c) { return std::tolower(c); });
  return answer == "y" || answer == "yes";
}

// While the plan is being applied, Ctrl-C must not cut it off between a move
// and its journal entry.
class SignalShield {
public:
  SignalShield()
      : int_(std::signal(SIGINT, SIG_IGN)), term_(std::signal(SIGTERM, SIG_IGN)), hup_(std::signal(SIGHUP, SIG_IGN)) {}
  ~SignalShield() {
    std::signal(SIGINT, int_);
    std::signal(SIGTERM, term_);
    std::signal(SIGHUP, hup_);
  }
  SignalShield(const SignalShield &) = delete;
  SignalShield &operator=(const SignalShield &) = delete;

private:
  using Handler = void (*)(int);
  Handler int_, term_, hup_;
};

int apply(const Plan &plan, const Sandbox &sb, const AppIO &io) {
  fs::path journal;
  try {
    journal = new_journal_path();
  } catch (const std::exception &e) {
    io.err << "error: cannot set up the undo journal, so nothing was changed: " << e.what() << "\n";
    return kExitFailure;
  }

  ExecReport report;
  {
    SignalShield shield;
    report = execute_plan(plan, sb, journal);
  }

  if (!report.error.empty()) {
    io.err << "error: " << report.error << "\n"
           << "Applied " << report.applied << " of " << plan.ops().size() << " changes before stopping.\n";
    if (report.applied > 0) io.err << "To put those back: desktop-agent --undo " << journal.string() << "\n";
    return kExitFailure;
  }
  io.out << "Done: applied " << changes(report.applied) << ".\n"
         << "To undo: desktop-agent --undo " << journal.string() << "\n";
  return kExitOk;
}

} // namespace

int run_app(const Config &cfg, const AppIO &io) {
  try {
    Sandbox sb(cfg.root);
    Plan plan(sb, cfg.max_ops);
    GcloudTokenProvider tokens;
    VertexClient client(cfg.vertex, tokens);

    AgentOptions opts;
    opts.max_turns = cfg.max_turns;
    opts.verbose = io.verbose;
    Agent agent(client, plan, opts);

    io.err << "Looking at " << sb.root().string() << " with " << cfg.vertex.model << "...\n";
    AgentResult result;
    try {
      result = agent.run(cfg.goal);
    } catch (const std::exception &e) {
      io.err << "error: " << e.what() << "\n";
      if (!plan.empty()) {
        io.err << changes(plan.ops().size()) << " had been planned, but the plan is incomplete, so nothing was applied.\n";
      }
      return kExitFailure;
    }

    if (!result.summary.empty()) io.out << "\n" << result.summary << "\n";
    if (plan.empty()) {
      io.out << "\nNothing to change.\n";
      return kExitOk;
    }
    io.out << "\n" << plan.describe();

    if (cfg.dry_run) {
      io.out << "\nDry run: nothing was changed.\n";
      return kExitOk;
    }

    if (!cfg.assume_yes) {
      if (!io.interactive) {
        io.err << "\nNothing was applied: there is no terminal to ask you. Re-run with --yes to apply, or --dry-run to preview.\n";
        return kExitFailure;
      }
      io.out << "\nApply " << (plan.ops().size() == 1 ? "this change" : "these " + changes(plan.ops().size())) << "? [y/N] "
             << std::flush;
      std::string answer;
      if (!std::getline(io.in, answer) || !said_yes(answer)) {
        io.out << "Cancelled. Nothing was changed.\n";
        return kExitOk;
      }
    }

    return apply(plan, sb, io);
  } catch (const std::invalid_argument &e) {
    io.err << "error: " << e.what() << "\n";
    return kExitUsage;
  } catch (const std::exception &e) {
    io.err << "error: " << e.what() << "\n";
    return kExitFailure;
  }
}

int run_undo(const fs::path &journal, const AppIO &io) {
  try {
    const UndoReport report = undo_journal(journal);
    if (!report.error.empty()) {
      io.err << "error: " << report.error << "\n";
      if (report.reverted > 0) io.err << "Put back " << report.reverted << " before stopping.\n";
      return kExitFailure;
    }
    io.out << "Put back " << report.reverted << (report.reverted == 1 ? " item" : " items") << ".\n";
    if (!report.leftover_dirs.empty()) {
      io.out << "These folders were created by that run and have been left in place. Delete them yourself if you like:\n";
      for (const std::string &d : report.leftover_dirs) io.out << "  " << d << "/\n";
    }
    return kExitOk;
  } catch (const std::exception &e) {
    io.err << "error: " << e.what() << "\n";
    return kExitFailure;
  }
}

} // namespace da

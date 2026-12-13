# Desktop Agent

An agent that tidies your macOS Desktop (or any folder) using Gemini on Vertex AI, written in C++20.

You describe what you want ("group screenshots and installers"). The model looks at the folder and
proposes a plan, and nothing on disk changes until you've seen every change and typed `y`.

```text
$ desktop-agent "organize by type"
Looking at /Users/you/Desktop with gemini-3.8-flash...
  > list_directory {"path":""}
  > create_directory {"path":"Screenshots"}
  > move_item {"source":"Screenshot 2026-01-21 at 8.14.42 PM.png","destination_folder":"Screenshots"}
  ...
23 changes:
  new folder  Screenshots/
  move        Screenshot 2026-01-21 at 8.14.42 PM.png  ->  Screenshots/Screenshot 2026-01-21 at 8.14.42 PM.png
  ...
Apply these 23 changes? [y/N] y
Done: applied 23 changes.
To undo: desktop-agent --undo ~/.desktop-agent/journals/20261212-202301.jsonl
```

## What it can and can't do

The model gets exactly three tools: **list a folder, create a folder, move an item into a folder.**
That is the whole surface, so by construction it can never:

- delete, rename, edit or overwrite anything
- read file contents (it sees names, sizes, extensions and dates only)
- reach outside the folder you point it at, follow a symlink, or touch hidden files

Every run that changes something writes an undo journal, and `--undo` puts everything back.

## Quick start

**Requirements:** macOS or Linux, CMake ≥ 3.20, a C++20 compiler, libcurl, [nlohmann/json]
(`brew install nlohmann-json`; CMake downloads it if it's missing), and the [gcloud CLI].

```sh
make gcp-setup                 # dedicated Google Cloud project, billing linked, Vertex AI enabled
make gcp-probe                 # one tiny request to check your credentials work
make run ARGS='--dry-run'      # show what it would do to ~/Desktop; changes nothing
make run                       # same, then asks before applying anything
```

> **Billing:** Gemini on Vertex AI needs a *paid* Google Cloud billing account. Free-trial
> accounts are refused ("Access requires an eligible paid billing account"), and trial credits
> don't cover Vertex AI for accounts created or upgraded on or after 2026-11-16. A typical run is
> a handful of short requests to a Flash model.

`make run` loads `.env` (see [`.env.example`](.env.example)). Credentials are your own gcloud login
(`gcloud auth application-default login`); no service accounts or key files are involved.

## Usage

```text
desktop-agent [options] ["what you want done"]

  --root PATH        folder to organize (default: ~/Desktop)
  --project ID       GCP project            (env: GOOGLE_CLOUD_PROJECT)
  --location LOC     Vertex AI location     (env: GOOGLE_CLOUD_LOCATION, default: global)
  --model NAME       Gemini model           (env: VERTEX_MODEL, default: gemini-3.8-flash)
  --dry-run          show the plan and exit without changing anything
  --yes              apply the plan without asking first
  --max-turns N      most model round-trips (default: 30)
  --max-ops N        most changes in one plan (default: 300)
  --undo JOURNAL     put back everything a previous run moved, then exit
```

```sh
desktop-agent --dry-run
desktop-agent --root ~/Downloads "group installers and PDFs separately"
desktop-agent --undo ~/.desktop-agent/journals/20261212-202301.jsonl
```

It refuses to run on `/` or on your home folder itself. Without a terminal to ask you (and
without `--yes`), it shows the plan but never applies it.

## Architecture

```mermaid
flowchart TB
    you(["You"]) -->|"goal + flags"| cli["main.cpp · config.cpp<br/>parse flags and env"]
    cli --> app["app.cpp<br/>preview → confirm → apply"]

    subgraph llm["da_llm (talks to the network)"]
        app
        agent["agent.cpp<br/>tool-calling loop"]
        vertex["vertex_client.cpp<br/>auth, retries, backoff"]
        http["http.cpp<br/>libcurl · HTTPS only · no redirects"]
    end

    subgraph core["da_core (never touches the network)"]
        tools["tools.cpp<br/>list · create · move"]
        plan["plan.cpp<br/>staged changes + virtual view"]
        sandbox["sandbox.cpp<br/>path checks"]
        fsops["fs_ops.cpp<br/>no-overwrite moves · journal · undo"]
    end

    app --> agent
    agent <-->|"generateContent"| vertex
    vertex --> http
    http <-->|"HTTPS"| gemini[("Vertex AI<br/>Gemini")]
    vertex -.->|"access token"| gcloud[["gcloud<br/>application-default login"]]

    agent -->|"tool calls"| tools
    tools --> plan
    plan --> sandbox
    plan -.->|"reads only"| disk[("Your folder")]

    app -->|"only after you approve"| fsops
    fsops --> sandbox
    fsops --> disk
    fsops --> journal[("~/.desktop-agent/journals")]
```

The two libraries are the trust boundary: everything that decides *what is allowed* on disk lives
in `da_core`, which has no network code at all.

### One run, step by step

```mermaid
sequenceDiagram
    actor You
    participant App as app.cpp
    participant Agent as agent.cpp
    participant Gemini as Vertex AI (Gemini)
    participant Plan as plan.cpp
    participant FS as fs_ops.cpp

    You->>App: desktop-agent "tidy up"
    App->>Agent: run(goal)
    loop until the model stops calling tools (at most --max-turns)
        Agent->>Gemini: conversation so far + the three tool declarations
        Gemini-->>Agent: one or more function calls
        Agent->>Plan: list_directory / create_directory / move_item
        Plan-->>Agent: result, or {"error": ...} the model can react to
    end
    Agent-->>App: model's summary
    App->>You: every planned change
    Note over App,You: --dry-run stops here. Nothing on disk has changed yet.
    You->>App: y
    App->>FS: execute_plan
    FS->>FS: per change: re-check the path, move without overwriting, journal it
    FS-->>You: done + the exact --undo command
```

### Modules

| File | Responsibility |
|---|---|
| [`src/sandbox.*`](src/sandbox.h) | Turns model-supplied paths into real ones inside the root. Rejects absolute paths, `..`, `~`, hidden names, and a symlink anywhere along the path. |
| [`src/plan.*`](src/plan.h) | Stages changes without touching the disk and keeps a *virtual view*, so `list_directory` shows the folder as it will look afterwards. Refuses name collisions and unsafe folder moves. |
| [`src/tools.*`](src/tools.h) | The three tool declarations sent to the model, and argument validation. Tool errors go back to the model instead of aborting. |
| [`src/fs_ops.*`](src/fs_ops.h) | Applies an approved plan: re-checks every path, moves with an atomic no-overwrite rename (`renamex_np` / `renameat2`), fsyncs a journal entry per change, and undoes from that journal. |
| [`src/agent.*`](src/agent.h) · [`src/prompts.h`](src/prompts.h) | The tool-calling loop and the system prompt. Keeps the model's replies (including thought signatures) intact between turns. |
| [`src/vertex_client.*`](src/vertex_client.h) | Vertex AI `generateContent` client: gcloud tokens, `x-goog-user-project`, refresh on 401, backoff on 429/5xx. |
| [`src/http.*`](src/http.h) | Thin libcurl wrapper: HTTPS only (plain HTTP to localhost for tests), no redirects, response size cap. |
| [`src/config.*`](src/config.h) · [`src/app.*`](src/app.h) · [`src/main.cpp`](src/main.cpp) | Flags and environment; the preview → confirm → apply flow; entry point. |

## Safety design

- **Staged, then approved.** The model only ever edits a `Plan` in memory. The disk is touched by
  `fs_ops` alone, and only after you type `y` (or pass `--yes`).
- **Checked twice.** Paths are validated when the model stages a change and again just before
  it's applied, so a folder swapped for a symlink in between is caught.
- **Never overwrites.** Moves use an atomic rename that fails if the destination exists, even an
  empty folder. If a name is taken by the time you approve, the run stops there and keeps what it
  had already done.
- **Undoable.** Each change is written to `~/.desktop-agent/journals/<timestamp>.jsonl` (mode 600)
  as it happens. `--undo` validates the whole journal first, then moves things back newest-first.
  It never deletes anything, so folders the run created are left for you to remove.
- **Interruption-safe.** Ctrl-C is ignored while changes are being applied, so a move can't be
  separated from its journal entry.

## Google Cloud setup and teardown

[`infra/gcp.sh`](infra/gcp.sh), wrapped by `make`:

| Command | What it does |
|---|---|
| `make gcp-setup` | Creates a dedicated project labelled `app=desktop-agent`, links your billing account, enables Vertex AI, writes `GOOGLE_CLOUD_PROJECT` to `.env` |
| `make gcp-status` | Shows the project, billing, API and credential state |
| `make gcp-probe` | Sends one tiny request (no personal data) to confirm everything works |
| `make gcp-teardown` | Unlinks billing and deletes the project (restorable for 30 days) |

Add `DA_DRY_RUN=1` to preview any of them without changing anything. Setup never touches your
other projects or your default gcloud project, and teardown refuses any project that lacks the
`app=desktop-agent` label.

## Development

```sh
make test            # build and run the test suite
make BUILD_TYPE=Release
make docker-build    # Linux image; make docker-run ARGS='--dry-run' mounts ~/Desktop at /data
```

The suite (`tests/core_tests.cpp`, 125 tests) needs no network or Google account. It runs against
real temporary folders, and a fake HTTP server on `127.0.0.1` plays the part of Vertex AI. It
covers sandbox escapes (`..`, symlinks swapped in mid-run, tampered journals), the staging rules,
apply and undo, HTTP and retry behaviour, the agent loop, flag parsing, and the full
confirm-and-apply flow. CI (`.github/workflows/ci.yml`) builds and tests on Ubuntu and macOS.

```text
.
├── src/            the program (see Modules above)
├── tests/          core_tests.cpp: the whole test suite
├── infra/gcp.sh    Google Cloud setup / status / probe / teardown
├── CMakeLists.txt  da_core + da_llm libraries, the desktop-agent binary, the tests
├── Makefile        short commands for all of the above
└── Dockerfile      multi-stage Linux build
```

[nlohmann/json]: https://github.com/nlohmann/json
[gcloud CLI]: https://cloud.google.com/sdk/docs/install

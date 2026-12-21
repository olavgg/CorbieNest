# Corbie Nest

[![CI](https://github.com/olavgg/CorbieNest/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/olavgg/CorbieNest/actions/workflows/ci.yml)

A Claude-Code-style terminal coding agent written in plain C. It runs **local models** through
Ollama, and **hosted models** from Anthropic, xAI, OpenAI, Google (Gemini), DeepSeek and Kimi. It streams responses,
reads, writes and edits files, searches the codebase, and runs shell and git commands. Every mutating action is shown to you and
confirmed before it runs.

![corbienest on the notcurses screen: the banner with the block-letter title, the input field pinned to the bottom, and the status bar with the model, the tokens, and the folder and git branch.](docs/demo.svg)

## Features

- **Local or hosted models.** Ollama models, or Anthropic's Claude as the model that does the work
  (`--model anthropic:claude-haiku-5-5`).
- **An advisor for cheaper models.** A stronger model can be consulted as an *advisor* (`--advisor`),
  locally, on Ollama's cloud, or through xAI, OpenAI or Anthropic. The advisor lets a weaker, much
  cheaper model do the work and get close to the performance of the frontier models: the stronger
  one is asked only for advice on the hard decisions and for reviews.
- **Tools with confirmation.** Read, write and edit files, grep, run shell and git commands,
  and look documentation up on the web. Four permission modes, from `manual` to `auto`.
- **Repository intelligence (`codeindex`).** Built-in zero-new-tools smart `read_file` (compact
  structural outlines for `>800`-line code files, capped reads for huge lock/data files, 250-line
  offset windows, and session read deduplication), smart `list_dir` (auto-descending wrapper chains,
  file/test counts, and manifest highlights), and `git grep`-backed grouped/symbol-annotated `grep`
  (`/index`, `--no-index`). The full cross-file call-graph, PageRank, BM25, and optional dense-embedding
  engine is also shipped as a standalone zero-dependency C11 library (`libcodeindex.a`) and CLI/MCP
  server (`codeindex`) for Claude Code, Antigravity, pi, and other agents — see
  [docs/codeindex.md](docs/codeindex.md) and [`codeindex` Summary & Benchmark Conclusion](#codeindex-summary--benchmark-conclusion).
- **Sub-agents.** A read-only agent investigates a question in its own context and reports
  back. With `isolation=worktree` one makes a change instead, in a git copy of the project of its
  own, which is applied to your working tree when it reports (kept as a branch when it does not fit). A strip above the status bar lists the running ones; when they do not fit, "show all"
  opens the rest. `↓` moves into the strip and Enter opens a log.
- **Orchestration and goals.** `/orchestrate` plans a request as tasks that the advisor reviews, and
  with a `.agents/workflow.md` it also runs tests, QA and code, product and UX reviews by the roles you
  name, with the product owner reporting to you; `/goal` races candidates in git worktrees against a metric.
- **Sessions, memory, skills.** Sessions resume with `--continue` or `/resume`. The project keeps
  a memory file, and skills are reusable `SKILL.md` instructions.
- **Hooks, permission rules and a sandbox.** `/hooks` runs your shell commands before and after
  tool calls and at start and stop. `deny` and `ask` rules guard bash, edit and fetch calls, and
  `sandbox=bwrap` runs the model's shell commands inside bubblewrap. Hooks are guardrails, not a sandbox.
- **More tools.** MCP servers over stdio (`/mcp`), background bash commands you can read or stop
  later, a `todo_write` task list the model keeps for a request, and stream-json input and output.
- **Providers.** Anthropic, xAI, OpenAI, Google (Gemini), DeepSeek and Kimi, and your own OpenAI-compatible hosts
  (`/model add`). Request bodies can be gzipped for the providers that accept them (`/gzip`). Gemini calls use the half-price Flex tier by default (`service_tier.google=standard` turns it off).
- **Quiet transcript.** `/config bash hide` leaves the model's bash commands and their output out of the transcript
  (a command you are asked about still shows in the question); `/config read|grep|list|fetch|search|edit|write hide` drop the
  results of `read_file`, `grep`, `list_dir`, `web_fetch` and `web_search`, the diff of `edit_file` and the preview of `write_file`, and keep their call
  lines (an edit or write you are asked about still shows it in the question). `show` brings each
  back; `/config` lists them.
- **Colour themes.** `/ui theme` picks a palette, shared by the terminal screen and the notcurses screen.
- **Suggested next message.** After each reply the model proposes what you would type next, as a
  muted placeholder in the field: Tab takes it, typing anything clears it (`/suggest off` turns it off).
- **Full-screen terminal UI.** A rounded input field, a status bar with the model, tokens, context
  and git branch, and a conversation with folded tool output. It also has an optional notcurses
  screen.

The complete reference is in [DOCUMENTATION.md](DOCUMENTATION.md).

## Build from source

Dependencies: a C11 compiler, `make`, [cJSON](https://github.com/DaveGamble/cJSON) and
[libcurl](https://curl.se/libcurl/) 7.66 or newer. That is all. The optional
[notcurses](https://github.com/dankamongmen/notcurses) screen is compiled in when libunistring,
zlib and terminfo (ncurses) are installed: the notcurses core is built from `vendor/notcurses`, so
no notcurses package is needed (see `vendor/notcurses/README.md`).
`make NOTCURSES=0` leaves it out in any case.

```sh
# Debian 13 (trixie) / Ubuntu 26.04 (resolute)
sudo apt install build-essential libcjson-dev libcurl4-openssl-dev

# Fedora 44
sudo dnf install gcc make cjson-devel libcurl-devel

# RHEL 10 / AlmaLinux 10 / Rocky Linux 10 (cjson comes from EPEL)
sudo dnf install epel-release
sudo dnf install gcc make cjson-devel libcurl-devel

# macOS (Homebrew; libcurl, zlib and ncurses come with macOS)
brew install cjson libunistring        # libunistring is for the notcurses screen
```

```sh
make                  # builds ./corbie
make codeindex        # builds standalone ./codeindex CLI + MCP server and libcodeindex.a
make release          # optimized, stripped binary
sudo make install     # optional: installs to /usr/local/bin
make test             # the unit tests: no model or network needed
```

Build options:
- The notcurses screen is built when libunistring, zlib and terminfo are installed. On Debian and
  Ubuntu: `sudo apt install libunistring-dev zlib1g-dev libncurses-dev` (Fedora: `libunistring-devel
  zlib-devel ncurses-devel`).
- `make NOTCURSES=0` leaves the notcurses screen out even when those libraries are installed.
- `make NOTCURSES=1` requires them and fails without them.
- On macOS, the notcurses screen is built with the steps in
  [Building with notcurses on macOS](#building-with-notcurses-on-macos).

### Building with notcurses on macOS

The notcurses screen builds on macOS as it does on Linux. Only cJSON and libunistring come from
Homebrew: libncurses (terminfo) and zlib are part of macOS.

1. Make sure the command line tools are installed (`xcode-select -p` prints their path; if it fails,
   run `xcode-select --install`).

2. Install the two Homebrew libraries:

   ```sh
   brew install cjson libunistring
   ```

3. Build with the notcurses screen required. `make NOTCURSES=1` fails when a library is missing,
   so the build does not quietly leave the screen out:

   ```sh
   make NOTCURSES=1
   ```

   The Makefile finds Homebrew through `brew --prefix` (`/opt/homebrew` on Apple silicon,
   `/usr/local` on Intel), so no flags are needed. The notcurses core in `vendor/notcurses` is
   compiled too, which takes a while the first time.

4. Start corbienest on the notcurses screen, for one run or by default:

   ```sh
   ./corbie --ui notcurses
   ```

   `/ui notcurses` switches to it during a session and saves the choice; `ui=notcurses` in the config
   makes it the default. `/ui ansi` goes back.

5. Run the unit tests on both builds, the notcurses one and the one without the screen:

   ```sh
   make NOTCURSES=1 test
   make NOTCURSES=0 test
   ```

The screen is left out when `NOTCURSES=0` is given, and `make` alone builds it whenever libunistring
and cJSON are installed.

## Quick start

1. Choose a model. Either install [Ollama](https://ollama.com), start it and pull a model with tool
   support:

   ```sh
   ollama serve
   ollama pull qwen3-coder:30b
   ```

   or export `ANTHROPIC_API_KEY` (see below). Without either, corbienest still starts: it says there is
   no model yet, and `/model` picks one once Ollama or a key is there.

2. Run corbienest in a project directory:

   ```sh
   cd your-project
   ./corbie                       # or: ./corbie --model qwen3-coder:30b
   ```

3. Type a request and press Enter. Approve each file change or command when asked.
   Type `/help` for the commands, `/mode` to change the permission mode, and `/quit` (or Ctrl-D)
   to leave.

To use Claude, export `ANTHROPIC_API_KEY`. With no model in the config and none on Ollama, corbienest
uses `anthropic:claude-opus-5` for that run (it is not saved; `/model` chooses another). To pick a cheaper
one from the start: `./corbie --model anthropic:claude-haiku-5-5`.

## Documentation

- [Usage and options](DOCUMENTATION.md#usage)
- [Slash commands](DOCUMENTATION.md#slash-commands) and [input tricks](DOCUMENTATION.md#input-tricks)
- [Permission modes and tools](DOCUMENTATION.md#permission-modes)
- [The advisor](DOCUMENTATION.md#the-advisor), [sub-agents](DOCUMENTATION.md#sub-agents),
  [orchestrating](DOCUMENTATION.md#orchestrating) and [goals](DOCUMENTATION.md#goals)
- [Skills](DOCUMENTATION.md#skills), [sessions](DOCUMENTATION.md#sessions) and
  [project memory](DOCUMENTATION.md#project-memory)
- [Configuration](DOCUMENTATION.md#config), [tests](DOCUMENTATION.md#tests) and
  [layout](DOCUMENTATION.md#layout)
- [Standalone `codeindex` library, CLI and MCP server](docs/codeindex.md) (for Claude Code, Antigravity, pi, and other agents)

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) for the build, test and style rules, and
[AGENTS.md](AGENTS.md) for how the code is laid out. In short: no new dependencies,
`make test` must pass, and the build must be warning-free.

## License

Apache License 2.0. See [LICENSE](LICENSE).

Copyright 2026 The Corbie Nest authors, Olav Gjerde.

---

## `codeindex` Summary & Benchmark Conclusion

`codeindex` (`lib/codeindex/codeindex.[ch]`) is a standalone, zero-dependency C11 repository indexing engine (`libcodeindex.a`) plus a tiny CLI and stdio MCP server (`codeindex`) usable by Corbie Nest, Claude Code, Antigravity, pi, and other coding agents — with no Node, Python, tree-sitter grammars, or language servers required.

### What `codeindex` Provides

- **Language & manifest scanners:** extracts symbols, exact line spans, signatures, doc comments, and imports across C/C++, Python, JavaScript/TypeScript, Rust, Go, Java/C#/Kotlin/Swift, Shell, Makefile, Markdown, and build manifests (`package.json`, `Cargo.toml`, `pyproject.toml`, `go.mod`, `CMakeLists.txt`, `meson.build`, `pom.xml`, `build.gradle(.kts)`, `settings.gradle(.kts)`, `gradle.properties`, `libs.versions.toml`, `requirements*.txt`).
- **Import-aware call graph & PageRank centrality:** resolves cross-file call sites with priority (same file → imported file → same directory/package → same language), tracks exact caller/callee line numbers, maps tested vs. untested production files (`code_outline("tests")`), blocks prod→test dependency/edge leaks, strips inline Java parameter annotations while indexing Spring/Micronaut HTTP routes, and ranks files/symbols by centrality.
- **Identifier-split BM25 + optional hybrid embeddings:** splits `camelCase`/`snake_case`, skips minified JS bundles, auto-inlines short top hits (`<=16` lines, `<=1.2 KB` UTF-8-safe cap), and optionally fuses dense embeddings (`--embed MODEL` via Ollama or OpenAI/Google) via Reciprocal Rank Fusion.
- **Fast incremental cache & two integration modes:** atomic local cache (`~/.cache/codeindex`, ~50–100 ms cold on ~25k LOC / ~460 ms cold & ~60 ms warm on a 1,250-file Java monorepo), exposed as:
  1. **Standalone CLI & MCP server (`codeindex mcp`):** `code_map`, `code_outline` (up to 6 paths or `"tests"`), `code_search`, batched `code_symbol` (up to 10 symbols with `±N`-line `call_context`), `code_deps`, `code_trace`, and `code_impact`. Ready-to-install Antigravity plugin in [plugins/codeindex/](plugins/codeindex/); full setup in [docs/codeindex.md](docs/codeindex.md).
  2. **Zero-new-tools built-in mode in `./corbie` (`/index`, on by default):** extends `read_file`, `list_dir`, and `grep` in place — adding **zero new tools, zero system-prompt bloat, and zero startup delay** (optional `symbol`/`mode` params are gated under `g_cfg.index`, so they add no schema tokens under `--no-index`):
     - **Smart `read_file`:** normal files (`<=800` lines) read verbatim; `>800`-line code files return lines 1–80 + a compact structural outline (up to 400 symbols / 14 KB); `>800`-line lock/data files cap un-ranged reads to 160 lines / 12 KB; offset-only reads default to a 250-line window; optional `read_file(symbol)` slices named symbols (comma-separated, `Parent.name`, capped at 8 KB total and 55 lines / 2.5 KB per symbol when batching 3+); identical `>=1 KB` reads (including outlines), and contained sub-ranges of non-outline reads, are deduplicated per session (`rf_cache`) with per-path eviction on edit/write.
     - **Smart `list_dir`:** auto-descends single-child wrapper chains (`src/main/java` → package root), reports per-subdir file/test counts, inlines small dirs (`<=6` files), highlights manifests/child dirs, marks build/VCS/worktree dirs `(ignored)`, and stays lean on mega-directories (`>80` subdirs).
     - **Smart `grep`:** uses `git grep --untracked -nIE` inside git repos (respecting `.gitignore`, skipping submodules, 5–20x faster on mega-repos, with GNU `grep` fallback), keeps inline `path:line:` format for 1–3 matches/file, groups `>=4` matches under one header with deduplicated `[Symbol Lstart-Lend]` tags on focused results (`<=150` lines), trims indentation, caps 220-char minified lines and runaway files, and adds `mode="matches|count|files|impact|trace"` (descending per-file `count`, directory-grouped `files`, single-path guard on space-separated args, and lazy repo-indexed `impact`/`trace`).

### Benchmark Results & Conclusion

Across paired `no-index` vs. `indexed` benchmarks (6 generic analysis tasks per repo, deterministic `path:line` + nearby-symbol verification, randomized blind A/B judging with `Gemini 4 Hydrogen (Low)`):

- **External MCP plugin (`codeindex mcp` in Antigravity, `Gemini 4 Hydrogen (Low)` on CorbieNest):** cut effective input tokens by **`-25.6%`**, tool calls by **`-33.3%`**, and wall time by **`-10.4%`**, while raising verified citation accuracy **`+3.5pp`** (`94% → 97%`).
- **Built-in `./corbie` (`anthropic:claude-haiku-5-5`, `--effort low`, `--ctx 256k`, v6 across 5 repos / 30 paired tasks):**

| Repository (scale / language) | `prompt_tok` | `eff_in_tok` (`no-idx → idx`) | `calls` / `tools` | Wall time | Verified Citations / Files | Blind Judge (`idx` vs `no-idx`) |
|---|---:|---:|---:|---:|---:|---|
| **ClickHouse** (mega C++, 20k+ files) | `+13.9%` | **`-33.6%`** (`552k → 367k`) | `+42.9%` / `+26.9%` | `+25.4%` | `94.4%/61f → 93.3%/55f` | `3–3` (`4.17` vs `4.33/5`) |
| **Apache Pulsar** (100+ module Gradle/Java) | **`-37.9%`** | **`-27.5%`** (`562k → 407k`) | **`-23.3%`** / **`-31.5%`** | **`-17.3%`** | `97.1%/52f → 87.5%/74f` | `1–5` (`4.17` vs `4.67/5`) |
| **Java web service** (Micronaut/Maven) | **`-33.0%`** | **`-32.0%`** (`435k → 296k`) | **`-10.0%`** / **`-15.1%`** | **`-5.2%`** | `88.7%/57f → 95.1%/59f` | **`4–2`** (`4.67` vs `4.33/5`) |
| **Multi-language DB** (C/Rust/Py/Java, 5–9.6kL C) | **`-25.6%`** | **`-27.1%`** (`597k → 435k`) | **`-11.9%`** / **`-5.5%`** | **`-19.0%`** | `96.3%/90f → 90.0%/75f` | `1–4–1` (`4.17` vs `4.67/5`) |
| **CorbieNest** (C11, ~20 files, 8.3kL `main.c`) | `-6.4%` | **`-19.6%`** (`435k → 350k`) | `+2.3%` / `0.0%` | `+8.7%` | `94.3%/45f → 92.8%/46f` | `3–3` (`4.33` vs `4.50/5`) |
| **Total (30 tasks)** | **`-20.4%`** (`9.74M → 7.76M`) | **`-28.1%`** (`2.58M → 1.85M`) | **`-4.0%`** / **`-7.7%`** | **`-3.7%`** | `94.1%/305f → 91.5%/309f` | `12–17–1` (`4.30` vs `4.50/5`) |

*(An earlier v3 run on a 22-module Java monorepo similarly delivered `-30.2%` prompt tokens, `-21.6%` `eff_in`, `+4.5pp` verified citations, and a `4–2` blind-judge win at `4.67` vs `4.33/5`.)*

#### Recent Paired Benchmarks (`d66ea96–5d78551`: Haiku 5.5 low & Sonnet 5.5 medium)

All runs compare `no-index` → `indexed` with `--ctx 256k --no-agents-md` using `anthropic:claude-haiku-5-5` or `anthropic:claude-sonnet-5-5` (repositories anonymised; rows span `d66ea96–5d78551`, so Haiku-vs-Sonnet comparisons mix model and code changes, notably `1a653bf`'s directory-grouped `mode="files"` and `5d78551`'s minified-JS/body-cap/prod→test/route fixes):

| Repository / Suite | Model (`effort`, commit) | `prompt_tok` | `eff_in_tok` | `calls` / `tools` | Wall time | Key Outcome |
|---|---|---:|---:|---:|---:|---|
| **CorbieNest `generic`** (6 tasks) | Haiku 5.5 (`low`, `d66ea96`) | `-6.2%` | **`-11.0%`** | `+1.8%` / **`-8.7%`** | **`-6.6%`** | Verified cites `124/131 → 114/117` (`94.7% → 97.4%`, `+2.8pp` unrounded); blind judge **`4–2`** (`4.67` vs `4.33/5`) |
| **CorbieNest `corbienest`** (5 code-path tasks) | Haiku 5.5 (`low`, `d66ea96`) | `-8.8%` | **`-24.6%`** | `+15.4%` / `0.0%` | `-1.7%` | Tool bytes **`-32.7%`** (`grep -46.8%`); `17/17` expected hits |
| **CorbieNest `corbienest`** (5 code-path tasks) | Sonnet 5.5 (`medium`, `5d78551`) | `-2.7%` | **`-12.0%`** | `+7.4%` / `-2.2%` | `+4.0%` | `eval -6.9%`, `grep` bytes **`-48.2%`**, **`17/17`** hits (vs `16/17` raw), judge `0–0–5` (`4.00` vs `5.00/5`)* |
| **Java web service** (Micronaut/Maven, 780 files, 6 tasks) | Haiku 5.5 (`low`, `d66ea96`) | **`-35.6%`** | **`-28.1%`** | **`-17.3%`** / **`-16.4%`** | **`-11.3%`** | `grep` bytes **`-54.6%`**, `list_dir -66.7%` |
| **Java web service** (Micronaut/Maven, 780 files, 6 tasks) | Sonnet 5.5 (`medium`, `5d78551`) | **`-29.9%`** | **`-32.6%`** | `-6.1%` / **`-12.5%`** | **`-14.9%`** | `grep` bytes **`-75.7%`**, verified cites **`95.5% → 96.1%`** (`+0.6pp`) |
| **Java monorepo** (13-module Spring/Gradle, 1,649 files, 6 tasks) | Haiku 5.5 (`low`, `1a653bf`) | **`-22.0%`** | **`-28.2%`** | **`-11.3%`** / **`-17.4%`** | `+3.2%` | Tool bytes **`-31.7%`** (`grep -54.1%`, `list_dir -73.1%`, dir-grouped `mode="files" -45.2%`) |

*\*On the Sonnet 5.5 `corbienest` run, the citation checker's line window and backtick parsing wrongly rejected 10 indexed citations (all exist on disk), skewing the blind judge; first-turn `grep` calls in `files`/`count` mode also added extra round-trips on T1–T4.*

- **Where the win is largest:** savings are much larger on the tested Java repos than on CorbieNest — **`~22–36%` prompt** and **`~28–33%` effective input token** reductions, holding up and running **even faster (`-14.9%` wall time, `-75.7%` `grep` bytes)** on Sonnet 5.5 medium.
- **What actually drives it (candidly):** passive enrichments inside existing tools — `[Symbol Lstart-Lend]` grep annotations, directory-grouped `mode="files"` output, `>800`-line outlines, and smart `list_dir` — cut `grep` bytes by **`47–76%`** and deliver almost all organic savings. Active call-graph queries in `./corbie` (`grep(mode="impact"|"trace")`; there is no `deps` mode in `./corbie`) saw no organic calls in these runs; those and the MCP server's `code_trace`, `code_impact`, and `code_deps` are aimed at external agents and explicit call-path/impact workflows.

**Key takeaway:** In Corbie Nest's own agent loop, adding extra `code_*` schemas and a system-prompt Repo Map did not reliably beat raw tools because of fixed prompt tax and double-exploration, whereas embedding `codeindex`'s structural intelligence directly inside `read_file`, `list_dir`, and `grep` cut **effective input tokens by `11–34%`** (v6 total `-28.1%`, Java repos `28–33%` across Haiku 5.5 low and Sonnet 5.5 medium) and **`grep` bytes by `47–76%`**, with faster wall times on most Java runs (up to `-14.9%` on Sonnet 5.5 medium). Meanwhile, `codeindex mcp` remains a strong standalone accelerator (`-25.6%` `eff_in`, `-33.3%` tools, `+3.5pp` citation accuracy) for external MCP-capable agents. Pass `--no-index` (or `/index off`) in `./corbie` whenever verbatim raw tool output is preferred.

# Corbie Nest

[![CI](https://github.com/olavgg/CorbieNest/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/olavgg/CorbieNest/actions/workflows/ci.yml)

A Claude-Code-style terminal coding agent written in plain C. It runs **local models** through
Ollama and **hosted models** from Anthropic, xAI, OpenAI, Google (Gemini), DeepSeek and Kimi.
It streams responses, reads, writes and edits files, searches code, and runs shell and git
commands — showing each change for confirmation before it runs.

![corbienest on the notcurses screen: the banner with the block-letter title, the input field pinned to the bottom, and the status bar with the model, the tokens, and the folder and git branch.](docs/demo.svg)

## Highlights

- **Local and hosted models.** Use Ollama locally or hosted models from Anthropic, OpenAI, xAI
  and Google (Gemini), with DeepSeek, Kimi and custom OpenAI-compatible endpoints available as
  advisors and `/goal` workers.
- **Advisor mode for cheaper models.** Pair a fast, low-cost main model with a stronger
  advisor that weighs in only on hard decisions and reviews, bringing quality closer to frontier
  models at a fraction of the cost.
- **Tools with guardrails.** Read, write and edit files, search code, run shell and git
  commands, and fetch web documentation. Choose from four permission modes (`manual` to `auto`),
  add deny/ask rules, and optionally sandbox shell commands with bubblewrap.
- **Built-in code index.** Smarter file, search and directory output with no extra tools — see
  [below](#built-in-code-index-codeindex).
- **Sub-agents, orchestration and goals.** Let the model hand read-only research, or edits in an
  isolated git worktree, to sub-agents; coordinate multi-task plans and reviews with
  `/orchestrate`; and race metric-driven candidates in worktrees with `/goal`.
- **Sessions, memory and extensibility.** Resume sessions (`--continue`, `/resume`), keep
  project memory and reusable `SKILL.md` skills, connect stdio MCP servers (`/mcp`), and run
  before/after shell hooks (`/hooks`).
- **Terminal UI.** Full-screen interface with folded tool output, suggested next messages,
  colour themes, quiet transcript options, and an optional notcurses screen.

See [DOCUMENTATION.md](DOCUMENTATION.md) for the full feature and command reference.

## Built-in Code Index (`codeindex`)

Corbie Nest includes `codeindex`, a fast zero-dependency C library that makes the built-in file,
directory and search tools smarter out of the box. Huge code files return a compact outline
instead of flooding context, search results group matches under enclosing function names and
directories, and directory listings step through single-folder wrapper chains — with zero extra
tools or setup.
Pass `--no-index` for one run (or `/index off` to save it) for raw tool output. It also ships as a
standalone CLI and MCP server for Claude Code, Antigravity and other coding agents; see
[docs/codeindex.md](docs/codeindex.md).

Across paired before/after benchmarks (generic analysis tasks; blind quality judging on the
5-repo suite):

| Benchmark | Result with `codeindex` |
|---|---|
| **5-repo suite** (30 tasks, Haiku 5.5) | **20% fewer prompt tokens**, **28% fewer effective input tokens**, 4% faster; slightly lower quality (judge 4.3 vs 4.5/5, verified citations 94% → 92%) |
| **Java web service** (780 files, Haiku 5.5 & Sonnet 5.5) | **30–36% fewer prompt tokens**, **28–33% fewer effective input tokens**, **55–76% smaller search output**, **11–15% faster** |
| **Java monorepo** (1,649 files, Haiku 5.5) | **22% fewer prompt tokens**, **28% fewer effective input tokens**, **17% fewer tool calls** (wall time +3%) |
| **Standalone MCP server** (`codeindex mcp` in Antigravity, Gemini 4 Hydrogen, on Corbie Nest) | **26% fewer effective input tokens**, **33% fewer tool calls**, **10% faster**, **3.5 percentage points better citation accuracy (94% → 97%)** |

*Effective input tokens weight cached reads at 0.1× and cache writes at 1.25× (Anthropic's cache rates, applied uniformly in the benchmark harness).*

**Takeaway:** Savings were largest on the Java repositories (**22–36% fewer prompt tokens**, up
to **33% fewer effective input tokens**), and came mostly from smarter search output and file
outlines inside existing tools rather than adding extra tool schemas.

## Build & Quick Start

Requires a C11 compiler (Xcode Command Line Tools on macOS), `make`,
[cJSON](https://github.com/DaveGamble/cJSON) and [libcurl](https://curl.se/libcurl/) 7.66+.
Install `libunistring`, `zlib` and `ncurses` to enable the optional
[notcurses](https://github.com/dankamongmen/notcurses) screen (built from `vendor/notcurses`;
pass `NOTCURSES=0` to skip it or `NOTCURSES=1` to require it).

```sh
# Debian 13 / Ubuntu 26.04 (optional notcurses: libunistring-dev zlib1g-dev libncurses-dev)
sudo apt install build-essential libcjson-dev libcurl4-openssl-dev

# Fedora 44 (optional notcurses: libunistring-devel zlib-devel ncurses-devel)
sudo dnf install gcc make cjson-devel libcurl-devel

# RHEL 10 / AlmaLinux 10 / Rocky 10 (cjson is in EPEL)
sudo dnf install epel-release && sudo dnf install gcc make cjson-devel libcurl-devel

# macOS (Homebrew; curl, zlib and ncurses are built in)
brew install cjson libunistring
```

Build and test:

```sh
make                  # builds ./corbie (builds with notcurses when its libs are found)
make codeindex        # optional: builds standalone ./codeindex CLI/MCP server and libcodeindex.a
make test             # runs unit tests (no model or network needed)
sudo make install           # optional: corbie + bundled skills under /usr/local
sudo make install-codeindex # optional: standalone codeindex under /usr/local
```

To use the notcurses screen, run `./corbie --ui notcurses` (or switch anytime with
`/ui notcurses` / `/ui ansi`).

Run it in three steps:

1. **Pick a model:** start [Ollama](https://ollama.com) (`ollama serve`, or the desktop app) and
   run `ollama pull qwen3-coder:30b`, or export `ANTHROPIC_API_KEY` (with no model configured and
   none on Ollama, it uses `anthropic:claude-opus-5` for that run; pass
   `--model anthropic:claude-haiku-5-5` for a cheaper model). Without either, it still starts and
   `/model` picks one later.
2. **Launch in your project:** `cd your-project && ./corbie`
3. **Ask away:** press Enter to send a request, approve changes as prompted, and use `/help` for
   commands, `/mode` for permissions, or `/quit` (Ctrl-D) to exit.

## Documentation

- [Usage and options](DOCUMENTATION.md#usage) · [Slash commands](DOCUMENTATION.md#slash-commands) · [Input tricks](DOCUMENTATION.md#input-tricks)
- [Permission modes](DOCUMENTATION.md#permission-modes) · [Configuration](DOCUMENTATION.md#config) · [Tests](DOCUMENTATION.md#tests) · [Layout](DOCUMENTATION.md#layout)
- [The advisor](DOCUMENTATION.md#the-advisor) · [Sub-agents](DOCUMENTATION.md#sub-agents) · [Orchestrating](DOCUMENTATION.md#orchestrating) · [Goals](DOCUMENTATION.md#goals)
- [Skills](DOCUMENTATION.md#skills) · [Sessions](DOCUMENTATION.md#sessions) · [Project memory](DOCUMENTATION.md#project-memory)
- [Standalone `codeindex` library, CLI and MCP server](docs/codeindex.md)

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) for build, test and style rules, and
[AGENTS.md](AGENTS.md) for the code layout. In short: no new dependencies, `make test` must pass,
and the build must be warning-free.

## License

Apache License 2.0. See [LICENSE](LICENSE).

Copyright 2026 The Corbie Nest authors, Olav Gjerde.

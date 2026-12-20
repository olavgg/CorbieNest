# `codeindex` — Standalone Pure-C11 Repository Indexer (Library, CLI & MCP Server)

`codeindex` is Corbie Nest's semantic repository intelligence engine factored out as a standalone, zero-dependency C11 library (`libcodeindex.a`) plus a tiny CLI and MCP stdio server (`codeindex`).

Any coding agent — **Claude Code**, **Antigravity**, **pi**, Cursor, Codex, OpenCode, or custom C/Rust/Go/Python tooling — can use it to navigate repositories with fewer turns and fewer tokens, without installing Node, Python, tree-sitter grammars, or language servers.

## What it does

- **Zero external dependencies in the core library** (`lib/codeindex/codeindex.c` + `lib/codeindex/codeindex.h`): plain C11 + POSIX + `-lm`.
- **Language-aware structural scanners**: strips comments/strings and extracts symbols, line spans, full signatures, doc comments (including multi-line Javadoc/Doxygen above annotations), and imports for C/C++ (including `extern "C"`, function-pointer `typedef`s, multi-line prototypes, file-scope tables/globals, and `static` internal-linkage isolation), Python, JavaScript/TypeScript, Rust, Go, Java/C#/Kotlin/Swift (including nested classes, interfaces, `record`/`enum` methods, multi-line `throws`, `import static` and wildcard imports), Shell, Makefile (targets + key build vars), Markdown, and build/dependency manifests (`package.json`, `Cargo.toml`, `pyproject.toml`, `go.mod`, `CMakeLists.txt`, `meson.build`, `pom.xml`, `build.gradle(.kts)`, `settings.gradle(.kts)`, `requirements*.txt`).
- **Import-aware cross-file call/reference graph & PageRank centrality**: resolves call targets by priority (same file → imported file → same directory/package → same language; respecting C `static` linkage and Java `import static`/wildcard imports), tracks exact call-site line numbers with qualified `Parent.method` callers and callable-only callees, folds test callers separately, and ranks files/symbols by centrality.
- **Identifier-split BM25 search**: splits `camelCase` and `snake_case`, demotes tests/docs/manifests/forward declarations unless asked for, and auto-inlines exact line-numbered source for short top hits (`<= 8` lines).
- **Batched symbol inspection & outlines**: fetch up to **10** comma-separated symbols in one `code_symbol` call (14 KB batch cap, optional `call_context` `±N`-line call-site snippets) or up to **6** comma-separated paths in one `code_outline` call.
- **Incremental atomic local cache & O(1) file lookup**: stores `<project-hash>.idx` locally (default `$XDG_CACHE_HOME/codeindex` or `~/.cache/codeindex`; Corbie Nest uses `~/.config/corbienest/index`), re-scanning only modified files on subsequent calls (~50–100 ms cold build on ~25k LOC, <5 ms warm).
- **Optional Phase 2 hybrid embeddings**: built into `codeindex` CLI & MCP (`--embed MODEL` or `CODEINDEX_EMBED` for Ollama `/api/embed` and OpenAI/Google `/embeddings`) and pluggable via `ci_embed_fn` in `libcodeindex.a`, fused with BM25 via Reciprocal Rank Fusion and cached in `<hash>.emb`.

---

## Build and install

From the Corbie Nest repository root:

```sh
# Build the standalone C11 static library (needs only a C11 compiler and -lm)
make libcodeindex.a

# Build the standalone CLI + MCP stdio server (links libcodeindex.a, cJSON, libcurl for --embed, and -lm)
make codeindex

# Optional: install ./codeindex to /usr/local/bin/codeindex
sudo make install-codeindex
```

To share one warm cache across multiple agents (e.g. Corbie Nest, Claude Code, Antigravity, and pi), pass the same `--cache-dir` (or let all external agents use the default `~/.cache/codeindex`).

---

## Using with coding agents (MCP & CLI)

`codeindex mcp` runs a JSON-RPC 2.0 MCP server over stdio exposing seven read-only tools:

| Tool | Purpose |
|---|---|
| `code_map` | Centrality-ranked compact Repository Map (files + top symbols with line numbers) |
| `code_outline` | File symbol outline (imports + all symbols with line ranges) or directory map |
| `code_search` | BM25 + centrality search across symbols/comments/bodies (auto-inlines `<= 16`L bodies) |
| `code_symbol` | Inspect up to 10 comma-separated symbols in one call (exact bodies + call-site lines + callees) |
| `code_deps` | Show resolved file-level dependencies (imports) and/or reverse dependents (`dir`: `deps`, `rdeps`, `both`) |
| `code_trace` | Trace shortest call path(s) from `from` to `to`, or print a BFS call tree from `from` |
| `code_impact` | Transitive caller blast radius, subtype/trait implementors, affected files (`rdeps`), and affected tests |

In Corbie Nest itself, `libcodeindex` also upgrades the built-in tools in place (gated under `g_cfg.index`, so `--no-index` stays a pure baseline with zero extra schema tokens):
- `read_file(path, symbol="...")` slices comma-separated symbols (supports `Parent.name`) directly from a file without scanning line offsets (8 KB total cap; when 3+ symbols are batched, each body is capped at 55 lines / 2.5 KB); un-ranged reads on `>800`-line code files return lines 1–80 plus a compact symbol outline.
- `grep` adds `mode="count"` (`path:count` sorted descending, for broad frequency sweeps), `mode="files"` (matching paths only, when matches would be huge), `mode="impact"` (transitive callers and affected files for a symbol name in `pattern`), and `mode="trace"` (multi-hop call path for `from->to` in `pattern`). Call-graph modes open the index lazily on first use.

The index is opened lazily on the first tool call (so MCP `initialize` responds in <1 ms) and refreshed incrementally before each query. By default, `codeindex mcp` is strictly local, offline, read-only, skips symlinks, respects `.gitignore`, and confines all `root` arguments to `--root` (default: cwd). For global plugin installs where the host launches the MCP server in the plugin directory (such as Antigravity's `plugins/codeindex/mcp_config.json`), `--allow-project-roots` permits project directories passed via `root` while still blocking system directories (`/`, `/etc`, `/proc`, `/sys`, `/usr`, `/var`, bare `$HOME`) and sensitive dot-directories (`/.ssh`, `/.gnupg`, `/.aws`, `/.config`, etc.).

### Claude Code

Register the MCP server globally (or per project with `--scope project`):

```sh
claude mcp add --transport stdio codeindex -- /usr/local/bin/codeindex mcp
```

Or add it directly to your project's `.mcp.json` (or user Claude Code MCP configuration):

```json
{
  "mcpServers": {
    "codeindex": {
      "command": "/usr/local/bin/codeindex",
      "args": ["mcp"]
    }
  }
}
```

### Antigravity

A ready-to-use Antigravity plugin is shipped in [plugins/codeindex/](../plugins/codeindex/) (bundling `plugin.json`, `mcp_config.json`, `rules/AGENTS.md`, and `skills/codeindex/SKILL.md`):

```sh
# 1. Build and install the codeindex binary onto PATH
make codeindex
sudo make install-codeindex

# 2. Install the Antigravity plugin (globally via CLI, or copy into a project's .agents/plugins/)
agy plugin install ./plugins/codeindex
# or per-project:
mkdir -p /path/to/your-project/.agents/plugins
cp -R plugins/codeindex /path/to/your-project/.agents/plugins/codeindex
```

Alternatively, if you prefer configuring only the MCP server without the plugin bundle, add `codeindex` to your Antigravity `mcp_config.json`:

```json
{
  "mcpServers": {
    "codeindex": {
      "command": "/usr/local/bin/codeindex",
      "args": ["mcp"]
    }
  }
}
```

### pi (and shell-based agents)

**Via MCP** (if using an MCP adapter/extension in pi): point it at `/usr/local/bin/codeindex mcp`.

**Via direct CLI** (zero MCP overhead — ideal for pi extensions or bash-driven workflows):

```sh
codeindex map --budget 2000
codeindex search "rate limit retry" --limit 8
codeindex symbol "provider_service_tier,flex_refused,retry_delay_s"
codeindex outline src/provider.c
```

### Plugins (Antigravity & Claude Code)

Both **Antigravity** and **Claude Code** support **plugins** — installable bundles that package the `codeindex mcp` server **and** the steering rules below into a single directory (so you don't have to configure MCP and copy-paste rules separately):

- **Antigravity plugin** (ready-to-use in [plugins/codeindex/](../plugins/codeindex/)):
  ```text
  plugins/codeindex/
  ├── plugin.json             # plugin manifest
  ├── mcp_config.json         # launches `codeindex mcp` over stdio
  ├── rules/
  │   └── AGENTS.md           # token-efficient steering rules
  └── skills/
      └── codeindex/
          └── SKILL.md        # on-demand navigation & CLI runbook
  ```
- **Claude Code plugin** (`.claude-plugin/plugin.json` + `.mcp.json` + `skills/codeindex/SKILL.md`):
  - Installable via `claude plugin install`, and Antigravity's `agy plugin install` can also import Claude Code plugin bundles directly.

### Recommended steering rule (important for saving tokens)

In benchmarks, exposing index tools *without* brief guidance can cause models to call both `code_search`/`code_symbol` **and** `grep`/`read_file` on the same code, wasting turns. Add a short rule to your `CLAUDE.md`, `AGENTS.md`, Antigravity rules, or pi system prompt:

```markdown
## Code navigation with codeindex
- When you already know symbol names, skip search/grep and call `code_symbol(name="fn1,fn2,...")`
  directly (batch up to 10 comma-separated names in one call).
- For unfamiliar code, start with `code_map` or `code_search` (which already inlines short <=10-line
  bodies), then batch-fetch only the longer functions you need with `code_symbol`.
- Do NOT follow up with `read_file`/`Read` or `grep`/`Grep` on functions already returned by
  `code_symbol` or `code_search`.
- For build and dependency manifests (`Makefile`, `package.json`, `Cargo.toml`, `pyproject.toml`,
  `go.mod`), read the file directly instead of calling `code_search`.
```

---

## CLI reference

```sh
codeindex [GLOBAL OPTIONS] <command> [args...]
```

Global options (may appear before the command; `--root`, `--cache-dir`, and `--embed` also work after `mcp`):
- `-r, --root DIR` — workspace root (default `.`)
- `--cache-dir DIR` — cache directory (default `$XDG_CACHE_HOME/codeindex` or `~/.cache/codeindex`)
- `--embed MODEL` — enable Phase 2 hybrid BM25 + dense vector search (Ollama model like `nomic-embed-text`, `openai:text-embedding-3-small`, or `google:gemini-embedding-001`; can also be set via `CODEINDEX_EMBED` env var in MCP configs)

Commands:
- `codeindex map [SUBPATH] [--budget N]` — compact centrality-ranked repo map (default 2000 bytes)
- `codeindex outline [PATH[,PATH2...]] [--max-lines N]` — file symbol outline or directory map (comma-separated, up to 6; default 120 lines)
- `codeindex search QUERY [--kind K] [--path P] [--limit N]` — ranked structural/BM25 search (auto-inlines `<= 16`-line top bodies)
- `codeindex symbol NAME[,NAME2...] [--file F] [--no-body] [--no-refs] [--call-context N]` — batch inspect up to 10 symbols (with optional `±N`-line call-site snippets)
- `codeindex deps PATH [--dir deps|rdeps|both]` — resolved file-level imports and reverse dependents
- `codeindex trace FROM [TO] [--max-depth N] [--max-nodes N] [--include-tests]` — shortest call path(s) or BFS call tree over callees
- `codeindex impact NAME [--max-depth N] [--max-nodes N] [--include-tests]` — transitive caller blast radius, affected files, and tests
- `codeindex stats` — show indexed files, symbols, edges, terms, build time, and cache path/size
- `codeindex refresh [--force]` — incrementally refresh (or force rebuild) the cache on disk
- `codeindex embed-sync` — compute and persist `.emb` embeddings for `--embed MODEL`
- `codeindex clear-cache` — remove cached `.idx` / `.emb` files for `--root`
- `codeindex mcp [--allow-project-roots | --allow-any-root] [--embed MODEL]` — run the JSON-RPC 2.0 MCP stdio server

---

## Embedding `libcodeindex.a` in C / C++

Include [lib/codeindex/codeindex.h](../lib/codeindex/codeindex.h) and link `libcodeindex.a -lm`.

### Minimal C example

```c
#include "codeindex.h"
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    /* Pass NULL opts to use defaults (~/.cache/codeindex, BM25 + graph mode) */
    codeindex *idx = codeindex_open(".", NULL);
    if (!idx) return 1;

    char *map = codeindex_map(idx, NULL, 2000);
    if (map) { puts(map); free(map); }

    char *hits = codeindex_search(idx, "authentication middleware", NULL, NULL, 8);
    if (hits) { puts(hits); free(hits); }

    char *syms = codeindex_symbol(idx, "verifyToken,loadSession", NULL, true, true);
    if (syms) { puts(syms); free(syms); }

    codeindex_free(idx);
    return 0;
}
```

Compile with:

```sh
cc -O2 -Ilib/codeindex example.c libcodeindex.a -lm -o example
```

### Public API summary

- **Lifecycle:** `codeindex_open(root, opts)`, `codeindex_free(idx)`, `codeindex_refresh(idx, force)`, `codeindex_mark_dirty(idx, path)`, `codeindex_clear_cache(root, cache_dir)`
- **Queries** (all return a `malloc`'d UTF-8 string; caller `free()`s): `codeindex_map()`, `codeindex_outline()`, `codeindex_search()`, `codeindex_symbol()`, `codeindex_symbol_ex()`, `codeindex_deps()`, `codeindex_trace()`, `codeindex_impact()`, `codeindex_enclosing()`, `codeindex_symbol_at()`, `codeindex_stats()`
- **Incremental single-file refresh:** `codeindex_refresh_file(idx, rel)`
- **Optional Phase 2 embeddings:** pass `embed_model`, `embed_fn`, and `embed_ud` in `ci_options` (or call `codeindex_set_embed()`), then run `codeindex_embed_sync()` to compute and cache L2-normalized symbol vectors. `codeindex_search()` automatically fuses BM25 + vector results with Reciprocal Rank Fusion and falls back to BM25 if the callback fails.
- **Pure / single-file helpers:** `ci_sym_kind_name()`, `ci_sym_kind_parse()`, `ci_tokenize_code()`, `ci_gitignore_match()`, `ci_scan_summary()`, `ci_file_outline()`, `ci_read_symbols()`, `ci_annotate_grep()`, `ci_rrf_merge()`

See [src/repo_index.c](../src/repo_index.c) for a complete ~100-line example of wiring `libcodeindex` into a host agent with a custom embedding callback.

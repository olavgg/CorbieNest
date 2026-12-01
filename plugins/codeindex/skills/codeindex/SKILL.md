---
name: codeindex
description: >-
  Use this skill when navigating large or unfamiliar repositories with the codeindex
  MCP tools or CLI (code_map, code_outline, code_search, code_symbol), tracing cross-file
  call chains, or inspecting and refreshing the local repository index cache.
---

# `codeindex` Repository Navigation Workflow

`codeindex` indexes source files (C/C++, Python, JS/TS, Rust, Go, Java/C#/Kotlin/Swift, Shell, Makefile, Markdown) and build/dependency manifests (`package.json`, `Cargo.toml`, `pyproject.toml`, `go.mod`, `CMakeLists.txt`, `meson.build`, `pom.xml`, `build.gradle(.kts)`, `settings.gradle(.kts)`, `requirements*.txt`), builds an import-aware call/reference graph with PageRank centrality, and serves incremental queries over MCP or CLI.

## Choosing the right tool

1. **Orient in an unfamiliar repo or folder**: call `code_map(subpath="...", budget=2000)` once to see the highest-centrality files and symbols.
2. **Locate a concept or unknown symbol**: call `code_search(query="...", path="src/", limit=10)`. Short bodies (`<= 8` lines) for the top 3 hits are inlined automatically; tests, docs, and `.h` forward declarations are demoted unless requested.
3. **Trace a call chain or inspect known symbols**: batch up to 10 comma-separated names into one `code_symbol(name="fn1,fn2,fn3")` call.
   - Output is capped at 14 KB total (100 lines / 6 KB per symbol) so large batches never flood context.
   - `callers:` reports exact call-site line numbers (`caller (file:line)`); test callers are folded into `(N in tests)`.
   - Pass `call_context=2` (0–5) to also inline ±N lines of source around up to 5 top call sites so you don't need follow-up `read_file` calls.
   - `callees:` lists same-language functions/methods only.
   - Pass `include_body=false` when you only need the call graph.
4. **Inspect files or compare source vs tests**: call `code_outline(path="src/,tests/test_unit.c")` (batch up to 6 comma-separated files/directories in one call) before reading arbitrary line ranges.
5. **Always pass `root`**: Antigravity launches plugin MCP servers in the plugin directory, so pass `"root": "<active workspace absolute path>"` on every `code_*` call. `codeindex mcp --allow-project-roots` is strictly local, offline, read-only, skips symlinks, respects `.gitignore`, and blocks system directories (`/`, `/etc`, `/proc`, `/sys`, bare `$HOME`, `/.ssh`, `/.config`, etc.).

## CLI & cache diagnostics

If the MCP server is unavailable or you need index stats/cache maintenance:

```sh
codeindex stats                 # files, symbols, edges, terms, build time, cache path
codeindex refresh --force       # force full re-scan of the current repository
codeindex clear-cache           # delete cached .idx / .emb files for this repo
codeindex search "query"        # direct CLI search
codeindex symbol "fn1,fn2"      # direct CLI batched symbol lookup
```

# Code Navigation with `codeindex`

You have the `codeindex_codeindex` MCP server (`code_map`, `code_outline`, `code_search`, `code_symbol`) backed by a fast local structural symbol and call-graph index. Use it via `call_mcp_tool` instead of blind `grep`/`run_command` loops or reading whole files.

**Important:** ALWAYS pass `"root": "<absolute path to the active workspace>"` in `Arguments` (plugin MCP servers start in the plugin directory, not the workspace). You do NOT need to read tool schema files first — use these exact signatures:
- `call_mcp_tool(ServerName="codeindex_codeindex", ToolName="code_map", Arguments={"root": "<ws>", "budget": 2000})` (includes top-level `Dirs:` + test count + highest-centrality files/symbols; optional `"subpath"`)
- `call_mcp_tool(ServerName="codeindex_codeindex", ToolName="code_outline", Arguments={"root": "<ws>", "path": "src/a.c,src/b.c", "max_lines": 120})` (batch up to 6 comma-separated paths, OR pass `"path": "tests"` for a one-shot list of all test files + tested vs. untested production files)
- `call_mcp_tool(ServerName="codeindex_codeindex", ToolName="code_search", Arguments={"root": "<ws>", "query": "...", "path": "src/", "limit": 10})` (auto-inlines `<= 16`-line bodies for top 3 hits)
- `call_mcp_tool(ServerName="codeindex_codeindex", ToolName="code_symbol", Arguments={"root": "<ws>", "name": "fn1,fn2,fn3,fn4,fn5", "include_body": true, "include_refs": true, "call_context": 2})` (batch up to 10 comma-separated names; fair-shared 14 KB batch cap so every symbol returns body + callers + `±N`-line call-site snippets)

Workflow rules (keep latency and token usage low):
- **Call in parallel & stay within 2–4 turns (<= 6 MCP calls total)**: issue independent `call_mcp_tool` calls **in parallel in the same turn** (e.g. Turn 1: `code_map` + 1–2 `code_search`; Turn 2: 1–2 batched `code_symbol` calls with 4–8 symbols each), then write your answer. Never make 10+ one-by-one sequential `call_mcp_tool` probes.
- **Test coverage audits**: call `code_outline(path="tests")` + `read_file` on the build manifest (`Makefile`, `pom.xml`, `go.mod`, `Cargo.toml`, `package.json`) **in parallel on Turn 1** — `code_outline(path="tests")` already lists all test files (including co-located `*_test.go` / `*Test.java`) and maps tested vs. untested production files from the call graph. Avoid falling back to `find`/`grep` shell loops.
- **Known symbol names**: skip `code_search`/`grep` and batch them directly in `code_symbol` (add `"call_context": 2` when tracing callers).
- **No double-reading**: do NOT follow up with `read_file` or `run_command` on functions whose line-numbered bodies were already returned by `code_symbol` or `code_search`.
- **Build & dependency manifests**: for `Makefile`, `package.json`, `Cargo.toml`, `pyproject.toml`, `go.mod`, `pom.xml`, `build.gradle(.kts)`, or lockfiles, call `read_file` directly (in parallel with `code_map` when needed).

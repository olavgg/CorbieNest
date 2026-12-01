# Code Navigation with `codeindex`

You have the `codeindex_codeindex` MCP server (`code_map`, `code_outline`, `code_search`, `code_symbol`) backed by a fast local structural symbol and call-graph index. Use it via `call_mcp_tool` instead of blind `grep`/`run_command` loops or reading whole files.

**Important:** ALWAYS pass `"root": "<absolute path to the active workspace>"` in `Arguments` (plugin MCP servers start in the plugin directory, not the workspace). You do NOT need to read tool schema files first — use these exact signatures:
- `call_mcp_tool(ServerName="codeindex_codeindex", ToolName="code_map", Arguments={"root": "<ws>", "budget": 2000})` (optional `"subpath": "src"` or `"tests"`)
- `call_mcp_tool(ServerName="codeindex_codeindex", ToolName="code_outline", Arguments={"root": "<ws>", "path": "src/a.c,tests/test_unit.c", "max_lines": 120})` (batch up to 6 comma-separated files/dirs in one call)
- `call_mcp_tool(ServerName="codeindex_codeindex", ToolName="code_search", Arguments={"root": "<ws>", "query": "...", "path": "src/", "limit": 10})` (auto-inlines short `<= 8`-line bodies for top 3 hits)
- `call_mcp_tool(ServerName="codeindex_codeindex", ToolName="code_symbol", Arguments={"root": "<ws>", "name": "fn1,fn2,fn3", "include_body": true, "include_refs": true, "call_context": 2})` (batch up to 10 comma-separated names; `call_context` 2-3 inlines ±N lines around top call sites to avoid follow-up `read_file` calls)

Guidelines:
- **Batch aggressively (aim for 2–5 MCP calls total, not 10+ one-by-one calls)**: group multiple files into one `code_outline` and multiple related symbols into one `code_symbol`.
- **Known symbol names** (from docs, stack traces, or prompt): skip `code_search`/`grep` and call `code_symbol` directly (batched; add `"call_context": 2` when tracing callers).
- **Unfamiliar code, test coverage, or broad reviews** (performance, coverage, architecture): start with `code_map` or batched `code_outline(path="src/,tests/")`, then inspect 3–5 targeted symbols via batched `code_symbol` instead of running shell `grep` or reading whole files.
- **No double-reading**: do NOT follow up with `read_file` or shell `grep` on functions whose line-numbered bodies were already returned by `code_symbol` or `code_search`.
- **Build & dependency manifests**: for `Makefile`, `package.json`, `Cargo.toml`, `pyproject.toml`, `go.mod`, or lockfiles, use `read_file` directly instead of `code_search`.

# Code Navigation with `codeindex`

You have the `codeindex` MCP server (`code_map`, `code_outline`, `code_search`, `code_symbol`) backed by a fast local structural symbol and call-graph index. Use it to cut exploration turns and token usage:

- **Known symbol names** (from docs, stack traces, or the user's prompt): skip `code_search`/grep and call `code_symbol(name="fn1,fn2,...")` directly (batch up to 10 comma-separated names in one call) to get exact line-numbered source bodies, exact call-site lines for callers, and same-language callees in a single turn.
- **Unfamiliar codebase or feature**: start with `code_map` (once per repo or subdirectory) or `code_search` (which automatically inlines short `<= 8`-line bodies for the top 3 hits), then batch-fetch only the longer functions you need with `code_symbol`. Use `code_outline` on unfamiliar large files before reading them.
- **No double-reading**: do NOT follow up with file reads or grep for functions whose line-numbered bodies were already returned by `code_symbol` or `code_search`.
- **Build and dependency manifests**: for `Makefile`, `package.json`, `Cargo.toml`, `pyproject.toml`, `go.mod`, or lockfiles, read the file directly instead of calling `code_search`.
- **Broad reviews** (performance, test coverage, architecture): inspect 3–5 targeted symbols or outlines rather than dumping many large functions into context.
- **Workspace scope**: `codeindex mcp` is strictly local, offline, read-only, respects `.gitignore`, and stays confined to the active workspace root (or subdirectories inside it).

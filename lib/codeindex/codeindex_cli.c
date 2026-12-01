/* codeindex CLI & MCP stdio server — standalone binary built on libcodeindex.
 *
 * Exposes CorbieNest's pure-C11 semantic repository index to any coding agent
 * (Claude Code, Antigravity, pi, Cursor, Codex, shell scripts) over either:
 *   - Direct CLI:  codeindex map | outline | search | symbol | stats | refresh | clear-cache
 *   - MCP stdio:   codeindex mcp [--root DIR] [--cache-dir DIR]
 *
 * Copyright 2026 The Corbie Nest authors, Olav Gjerde.
 * Licensed under the Apache License, Version 2.0.
 */
#define _GNU_SOURCE
#include "codeindex.h"
#include <cjson/cJSON.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CODEINDEX_VERSION "0.1.0"

static void usage(FILE *f) {
    fprintf(f,
        "codeindex %s — pure-C11 semantic repository indexer (CLI + MCP server)\n\n"
        "Usage:\n"
        "  codeindex [GLOBAL OPTIONS] <command> [args...]\n\n"
        "Global options:\n"
        "  -r, --root DIR        Repository root directory (default: .)\n"
        "      --cache-dir DIR   Cache directory (default: $XDG_CACHE_HOME/codeindex or ~/.cache/codeindex)\n"
        "  -h, --help            Show this help\n\n"
        "Commands:\n"
        "  map [SUBPATH] [--budget N]                           Centrality-ranked compact repo map (default budget 2000)\n"
        "  outline [PATH[,PATH2...]] [--max-lines N]            File outline or directory map (comma-separated, up to 6; default 120)\n"
        "  search QUERY [--kind K] [--path P] [--limit N]       Ranked structural + BM25 search (auto-inlines <=8L bodies)\n"
        "  symbol NAME[,NAME2...] [--file F] [--no-body] [--no-refs] [--call-context N]\n"
        "                                                       Batch-inspect up to 10 symbols (bodies + call-site lines/snippets + callees)\n"
        "  stats                                                Print index statistics and cache path\n"
        "  refresh [--force]                                    Refresh index cache on disk\n"
        "  clear-cache                                          Delete cached index files for --root\n"
        "  mcp [--allow-project-roots | --allow-any-root]       Run JSON-RPC 2.0 MCP server over stdio\n",
        CODEINDEX_VERSION);
}

/* ---------- MCP stdio server (JSON-RPC 2.0 over newline-delimited stdin/stdout) ---------- */
static void mcp_prop(cJSON *props, const char *name, const char *type, const char *desc) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "type", type);
    cJSON_AddStringToObject(o, "description", desc);
    cJSON_AddItemToObject(props, name, o);
}

static cJSON *mcp_tool_def(const char *name, const char *desc, cJSON *props, const char *const *req) {
    cJSON *t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "name", name);
    cJSON_AddStringToObject(t, "description", desc);
    cJSON *schema = cJSON_CreateObject();
    cJSON_AddStringToObject(schema, "type", "object");
    cJSON_AddItemToObject(schema, "properties", props);
    if (req && req[0]) {
        cJSON *ra = cJSON_CreateArray();
        for (int i = 0; req[i]; i++) cJSON_AddItemToArray(ra, cJSON_CreateString(req[i]));
        cJSON_AddItemToObject(schema, "required", ra);
    }
    cJSON_AddItemToObject(t, "inputSchema", schema);
    return t;
}

static cJSON *mcp_tools_list(void) {
    cJSON *arr = cJSON_CreateArray();
    cJSON *p;

    p = cJSON_CreateObject();
    mcp_prop(p, "subpath", "string", "Optional relative subdirectory to restrict the map to.");
    mcp_prop(p, "budget", "integer", "Approximate output byte budget (default 2000, max 8000).");
    mcp_prop(p, "root", "string", "Optional workspace root directory (defaults to server --root / cwd).");
    cJSON_AddItemToArray(arr, mcp_tool_def("code_map",
        "Return a compact centrality-ranked Repository Map of the most important files and symbols. Call once on an unfamiliar repo instead of listing every directory.",
        p, NULL));

    p = cJSON_CreateObject();
    mcp_prop(p, "path", "string", "File or directory to outline (relative to repo root), or a comma-separated list of up to 6 paths (e.g. \"src/,tests/test_unit.c\"). Defaults to \".\".");
    mcp_prop(p, "max_lines", "integer", "Maximum symbol lines to return across all paths (default 120, max 400).");
    mcp_prop(p, "root", "string", "Optional workspace root directory.");
    cJSON_AddItemToArray(arr, mcp_tool_def("code_outline",
        "Show the structure of one or more files/directories (comma-separated, up to 6) with imports and exact line ranges.",
        p, NULL));

    p = cJSON_CreateObject();
    mcp_prop(p, "query", "string", "Concept, natural-language terms, or symbol name. Skip this if you already know exact symbol names — call code_symbol directly.");
    mcp_prop(p, "kind", "string", "Optional symbol kind filter: func, method, type, enum, macro, var, section.");
    mcp_prop(p, "path", "string", "Optional file or directory prefix filter (e.g. \"src/\").");
    mcp_prop(p, "limit", "integer", "Maximum matches to return (default 10, max 30).");
    mcp_prop(p, "root", "string", "Optional workspace root directory.");
    cJSON_AddItemToArray(arr, mcp_tool_def("code_search",
        "Ranked structural + BM25 search across indexed symbols, signatures, comments, and bodies; automatically inlines exact line-numbered source for short top hits (<=8 lines).",
        p, (const char *[]){"query", NULL}));

    p = cJSON_CreateObject();
    mcp_prop(p, "name", "string", "Symbol name (or Parent.name / Parent::name), or a comma-separated list of up to 10 names to fetch an entire call chain in one call.");
    mcp_prop(p, "file", "string", "Optional file path substring to disambiguate duplicate symbol names.");
    mcp_prop(p, "include_body", "boolean", "Include exact line-numbered source slice of each symbol (default true — do not re-read the same function with Read/read_file).");
    mcp_prop(p, "include_refs", "boolean", "Include exact call-site lines for callers and same-language function callees (default true).");
    mcp_prop(p, "call_context", "integer", "Optional +/- lines of source context around up to 5 top call sites (0-5, default 0). Use 2-3 when tracing callers to avoid follow-up read_file calls.");
    mcp_prop(p, "root", "string", "Optional workspace root directory.");
    cJSON_AddItemToArray(arr, mcp_tool_def("code_symbol",
        "Inspect one or more symbols (comma-separated, up to 10) in one call: returns exact line-numbered source bodies (14 KB batch cap), exact call-site lines (plus optional call_context snippets), and callees.",
        p, (const char *[]){"name", NULL}));

    return arr;
}

static const char *jstr(const cJSON *o, const char *k, const char *def) {
    const cJSON *v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : def;
}

static int jint(const cJSON *o, const char *k, int def) {
    const cJSON *v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    return (v && cJSON_IsNumber(v)) ? v->valueint : def;
}

static bool jbool(const cJSON *o, const char *k, bool def) {
    const cJSON *v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    return (v && cJSON_IsBool(v)) ? cJSON_IsTrue(v) : def;
}

static void mcp_send(cJSON *msg) {
    char *s = cJSON_PrintUnformatted(msg);
    if (s) {
        fputs(s, stdout);
        fputc('\n', stdout);
        fflush(stdout);
        free(s);
    }
}

static void mcp_send_result(const cJSON *id, cJSON *result) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "jsonrpc", "2.0");
    if (id) cJSON_AddItemToObject(r, "id", cJSON_Duplicate(id, 1));
    else cJSON_AddNullToObject(r, "id");
    cJSON_AddItemToObject(r, "result", result);
    mcp_send(r);
    cJSON_Delete(r);
}

static void mcp_send_error(const cJSON *id, int code, const char *message) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "jsonrpc", "2.0");
    if (id) cJSON_AddItemToObject(r, "id", cJSON_Duplicate(id, 1));
    else cJSON_AddNullToObject(r, "id");
    cJSON *e = cJSON_CreateObject();
    cJSON_AddNumberToObject(e, "code", code);
    cJSON_AddStringToObject(e, "message", message);
    cJSON_AddItemToObject(r, "error", e);
    mcp_send(r);
    cJSON_Delete(r);
}

typedef struct {
    char        base_root[PATH_MAX];
    const char *cache_dir;
    bool        allow_project_roots;
    bool        allow_any_root;
    bool        base_is_plugin_dir;
    codeindex  *idx;
    char        open_root[PATH_MAX];
    time_t      last_refresh;
} mcp_state;

static bool path_within_base(const char *path, const char *base) {
    if (!path || !base || !*base) return false;
    size_t bl = strlen(base);
    if (bl == 1 && base[0] == '/') return path[0] == '/';
    if (strncmp(path, base, bl) != 0) return false;
    return path[bl] == 0 || path[bl] == '/';
}

static bool file_exists_in(const char *dir, const char *name) {
    char p[PATH_MAX];
    if (snprintf(p, sizeof p, "%s/%s", dir, name) >= (int)sizeof p) return false;
    return access(p, F_OK) == 0;
}

static bool is_safe_project_root(const char *abs) {
    if (!abs || abs[0] != '/' || abs[1] == 0) return false;
    static const char *const BLOCKED_PREFIXES[] = {
        "/etc", "/proc", "/sys", "/dev", "/boot", "/root", "/bin", "/sbin", "/lib", "/lib64", "/usr", "/var", NULL
    };
    for (int i = 0; BLOCKED_PREFIXES[i]; i++) {
        if (path_within_base(abs, BLOCKED_PREFIXES[i])) return false;
    }
    const char *home = getenv("HOME");
    if (home && *home) {
        char *ah = realpath(home, NULL);
        if (ah) {
            bool same = strcmp(abs, ah) == 0;
            free(ah);
            if (same) return false;   /* never index bare $HOME */
        }
    }
    /* Reject hidden/sensitive dot-directories like /.ssh, /.gnupg, /.aws, /.config */
    for (const char *p = abs; *p; p++) {
        if (p[0] == '/' && p[1] == '.') {
            if (!strncmp(p, "/.ssh", 5) || !strncmp(p, "/.gnupg", 7) || !strncmp(p, "/.aws", 5) ||
                !strncmp(p, "/.kube", 6) || !strncmp(p, "/.config", 8) || !strncmp(p, "/.docker", 8) ||
                !strncmp(p, "/.local", 7) || !strncmp(p, "/.cache", 7))
                return false;
        }
    }
    return true;
}

static void maybe_set_root_from_uri(mcp_state *st, const char *uri) {
    if (!uri || !*uri) return;
    if (!strncmp(uri, "file://", 7)) uri += 7;
    char *abs = realpath(uri, NULL);
    if (!abs) return;
    snprintf(st->base_root, sizeof st->base_root, "%s", abs);
    st->base_is_plugin_dir = file_exists_in(st->base_root, "plugin.json") && file_exists_in(st->base_root, "mcp_config.json");
    free(abs);
}

static codeindex *mcp_get_index(mcp_state *st, const char *req_root, char *err, size_t err_n) {
    if ((!req_root || !*req_root) && st->base_is_plugin_dir) {
        snprintf(err, err_n, "error: pass 'root' (absolute path to your workspace directory) because codeindex mcp started in its plugin directory");
        return NULL;
    }
    const char *want = (req_root && *req_root) ? req_root : st->base_root;
    char *abs = realpath(want && *want ? want : ".", NULL);
    if (!abs) {
        snprintf(err, err_n, "error: could not resolve repository root");
        return NULL;
    }
    if (!st->allow_any_root && !path_within_base(abs, st->base_root)) {
        if (!st->allow_project_roots || !is_safe_project_root(abs)) {
            snprintf(err, err_n, "error: requested root is outside the allowed workspace (%s)", st->base_root);
            free(abs);
            return NULL;
        }
    }
    if (st->idx && strcmp(st->open_root, abs) == 0) {
        free(abs);
        time_t now = time(NULL);
        if (now - st->last_refresh >= 2) {
            codeindex_refresh(st->idx, false);
            st->last_refresh = now;
        }
        return st->idx;
    }
    codeindex_free(st->idx);
    ci_options opts = { .cache_dir = st->cache_dir };
    st->idx = codeindex_open(abs, &opts);
    if (st->idx) { snprintf(st->open_root, sizeof st->open_root, "%s", abs); st->last_refresh = time(NULL); }
    else { st->open_root[0] = 0; snprintf(err, err_n, "error: could not open repository root"); }
    free(abs);
    return st->idx;
}

static int run_mcp(const char *root, const char *cache_dir, bool allow_project_roots, bool allow_any_root) {
    mcp_state st;
    memset(&st, 0, sizeof st);
    char *abs_base = realpath(root && *root ? root : ".", NULL);
    if (!abs_base) { fprintf(stderr, "codeindex mcp: cannot resolve root '%s'\n", root ? root : "."); return 1; }
    snprintf(st.base_root, sizeof st.base_root, "%s", abs_base);
    free(abs_base);
    st.cache_dir = cache_dir;
    st.allow_project_roots = allow_project_roots;
    st.allow_any_root = allow_any_root;
    st.base_is_plugin_dir = file_exists_in(st.base_root, "plugin.json") && file_exists_in(st.base_root, "mcp_config.json");

    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, stdin)) >= 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (n == 0) continue;

        cJSON *req = cJSON_Parse(line);
        if (!req || !cJSON_IsObject(req)) {
            if (req) cJSON_Delete(req);
            mcp_send_error(NULL, -32700, "Parse error");
            continue;
        }
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(req, "id");
        const char *method = jstr(req, "method", "");
        const cJSON *params = cJSON_GetObjectItemCaseSensitive(req, "params");

        /* Notifications have no id and expect no reply */
        if (!id || !strncmp(method, "notifications/", 12)) {
            cJSON_Delete(req);
            continue;
        }

        if (!strcmp(method, "initialize")) {
            /* Pick up workspace root if the client supplies rootPath / rootUri / workspaceFolders */
            const char *rp = jstr(params, "rootPath", NULL);
            if (!rp) rp = jstr(params, "rootUri", NULL);
            if (!rp && params) {
                const cJSON *wf = cJSON_GetObjectItemCaseSensitive(params, "workspaceFolders");
                if (wf && cJSON_IsArray(wf) && cJSON_GetArraySize(wf) > 0)
                    rp = jstr(cJSON_GetArrayItem(wf, 0), "uri", NULL);
            }
            if (rp) maybe_set_root_from_uri(&st, rp);
            const char *pv = jstr(params, "protocolVersion", "2024-11-05");
            cJSON *res = cJSON_CreateObject();
            cJSON_AddStringToObject(res, "protocolVersion", pv);
            cJSON *caps = cJSON_CreateObject();
            cJSON_AddItemToObject(caps, "tools", cJSON_CreateObject());
            cJSON_AddItemToObject(res, "capabilities", caps);
            cJSON *info = cJSON_CreateObject();
            cJSON_AddStringToObject(info, "name", "codeindex");
            cJSON_AddStringToObject(info, "version", CODEINDEX_VERSION);
            cJSON_AddItemToObject(res, "serverInfo", info);
            mcp_send_result(id, res);
        } else if (!strcmp(method, "ping")) {
            mcp_send_result(id, cJSON_CreateObject());
        } else if (!strcmp(method, "tools/list")) {
            cJSON *res = cJSON_CreateObject();
            cJSON_AddItemToObject(res, "tools", mcp_tools_list());
            mcp_send_result(id, res);
        } else if (!strcmp(method, "tools/call")) {
            const char *tname = jstr(params, "name", "");
            const cJSON *args = params ? cJSON_GetObjectItemCaseSensitive(params, "arguments") : NULL;
            char ierr[256] = "error: could not open repository root";
            codeindex *idx = mcp_get_index(&st, jstr(args, "root", NULL), ierr, sizeof ierr);
            char *text = NULL;
            bool is_err = false;
            if (!idx) {
                text = strdup(ierr);
                is_err = true;
            } else if (!strcmp(tname, "code_map")) {
                int budget = jint(args, "budget", 2000);
                if (budget < 200) budget = 200;
                if (budget > 8000) budget = 8000;
                text = codeindex_map(idx, jstr(args, "subpath", NULL), (size_t)budget);
                if (!text) text = strdup("(no indexed files)");
            } else if (!strcmp(tname, "code_outline")) {
                text = codeindex_outline(idx, jstr(args, "path", "."), jint(args, "max_lines", 120));
            } else if (!strcmp(tname, "code_search")) {
                const char *q = jstr(args, "query", NULL);
                if (!q || !*q) { text = strdup("error: missing 'query'"); is_err = true; }
                else text = codeindex_search(idx, q, jstr(args, "kind", NULL), jstr(args, "path", NULL), jint(args, "limit", 10));
            } else if (!strcmp(tname, "code_symbol")) {
                const char *nm = jstr(args, "name", NULL);
                if (!nm || !*nm) { text = strdup("error: missing 'name'"); is_err = true; }
                else text = codeindex_symbol_ex(idx, nm, jstr(args, "file", NULL),
                                                jbool(args, "include_body", true), jbool(args, "include_refs", true),
                                                jint(args, "call_context", 0));
            } else {
                char msg[160];
                snprintf(msg, sizeof msg, "Unknown tool: %s", tname);
                mcp_send_error(id, -32602, msg);
                cJSON_Delete(req);
                continue;
            }
            cJSON *res = cJSON_CreateObject();
            cJSON *content = cJSON_CreateArray();
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "type", "text");
            cJSON_AddStringToObject(item, "text", text ? text : "");
            cJSON_AddItemToArray(content, item);
            cJSON_AddItemToObject(res, "content", content);
            cJSON_AddBoolToObject(res, "isError", is_err);
            free(text);
            mcp_send_result(id, res);
        } else {
            mcp_send_error(id, -32601, "Method not found");
        }
        cJSON_Delete(req);
    }

    free(line);
    codeindex_free(st.idx);
    return 0;
}

/* ---------- Direct CLI ---------- */
int main(int argc, char **argv) {
    const char *root = ".";
    const char *cache_dir = NULL;
    int i = 1;
    while (i < argc) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(stdout); return 0; }
        if ((!strcmp(argv[i], "-r") || !strcmp(argv[i], "--root")) && i + 1 < argc) { root = argv[++i]; i++; continue; }
        if (!strcmp(argv[i], "--cache-dir") && i + 1 < argc) { cache_dir = argv[++i]; i++; continue; }
        break;
    }
    if (i >= argc) { usage(stderr); return 2; }
    const char *cmd = argv[i++];

    /* Allow --root / --cache-dir / --allow-project-roots / --allow-any-root after mcp */
    if (!strcmp(cmd, "mcp")) {
        bool allow_project_roots = false;
        bool allow_any_root = false;
        while (i < argc) {
            if ((!strcmp(argv[i], "-r") || !strcmp(argv[i], "--root")) && i + 1 < argc) { root = argv[++i]; i++; continue; }
            if (!strcmp(argv[i], "--cache-dir") && i + 1 < argc) { cache_dir = argv[++i]; i++; continue; }
            if (!strcmp(argv[i], "--allow-project-roots")) { allow_project_roots = true; i++; continue; }
            if (!strcmp(argv[i], "--allow-any-root")) { allow_any_root = true; i++; continue; }
            if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(stdout); return 0; }
            fprintf(stderr, "codeindex mcp: unknown option '%s'\n", argv[i]);
            return 2;
        }
        return run_mcp(root, cache_dir, allow_project_roots, allow_any_root);
    }

    if (!strcmp(cmd, "clear-cache")) {
        codeindex_clear_cache(root, cache_dir);
        return 0;
    }

    ci_options opts = { .cache_dir = cache_dir };
    codeindex *idx = codeindex_open(root, &opts);
    if (!idx) {
        fprintf(stderr, "codeindex: cannot open root '%s'\n", root);
        return 1;
    }

    int rc = 0;
    if (!strcmp(cmd, "map")) {
        const char *sub = NULL;
        int budget = 2000;
        while (i < argc) {
            if (!strcmp(argv[i], "--budget") && i + 1 < argc) { budget = atoi(argv[++i]); i++; }
            else if (argv[i][0] != '-' && !sub) { sub = argv[i++]; }
            else { fprintf(stderr, "codeindex map: unknown arg '%s'\n", argv[i]); rc = 2; break; }
        }
        if (rc == 0) {
            char *s = codeindex_map(idx, sub, budget > 0 ? (size_t)budget : 2000);
            if (s) { fputs(s, stdout); free(s); }
        }
    } else if (!strcmp(cmd, "outline")) {
        const char *path = ".";
        int max_lines = 120;
        bool got_path = false;
        while (i < argc) {
            if (!strcmp(argv[i], "--max-lines") && i + 1 < argc) { max_lines = atoi(argv[++i]); i++; }
            else if (argv[i][0] != '-' && !got_path) { path = argv[i++]; got_path = true; }
            else { fprintf(stderr, "codeindex outline: unknown arg '%s'\n", argv[i]); rc = 2; break; }
        }
        if (rc == 0) {
            char *s = codeindex_outline(idx, path, max_lines);
            if (s) { fputs(s, stdout); free(s); }
        }
    } else if (!strcmp(cmd, "search")) {
        const char *query = NULL, *kind = NULL, *path = NULL;
        int limit = 10;
        while (i < argc) {
            if (!strcmp(argv[i], "--kind") && i + 1 < argc) { kind = argv[++i]; i++; }
            else if (!strcmp(argv[i], "--path") && i + 1 < argc) { path = argv[++i]; i++; }
            else if (!strcmp(argv[i], "--limit") && i + 1 < argc) { limit = atoi(argv[++i]); i++; }
            else if (argv[i][0] != '-' && !query) { query = argv[i++]; }
            else { fprintf(stderr, "codeindex search: unknown arg '%s'\n", argv[i]); rc = 2; break; }
        }
        if (rc == 0 && !query) { fprintf(stderr, "codeindex search: missing QUERY\n"); rc = 2; }
        if (rc == 0) {
            char *s = codeindex_search(idx, query, kind, path, limit);
            if (s) { fputs(s, stdout); if (*s && s[strlen(s) - 1] != '\n') fputc('\n', stdout); free(s); }
        }
    } else if (!strcmp(cmd, "symbol")) {
        const char *name = NULL, *file = NULL;
        bool body = true, refs = true;
        int call_ctx = 0;
        while (i < argc) {
            if (!strcmp(argv[i], "--file") && i + 1 < argc) { file = argv[++i]; i++; }
            else if (!strcmp(argv[i], "--no-body")) { body = false; i++; }
            else if (!strcmp(argv[i], "--no-refs")) { refs = false; i++; }
            else if (!strcmp(argv[i], "--call-context") && i + 1 < argc) { call_ctx = atoi(argv[++i]); i++; }
            else if (argv[i][0] != '-' && !name) { name = argv[i++]; }
            else { fprintf(stderr, "codeindex symbol: unknown arg '%s'\n", argv[i]); rc = 2; break; }
        }
        if (rc == 0 && !name) { fprintf(stderr, "codeindex symbol: missing NAME\n"); rc = 2; }
        if (rc == 0) {
            char *s = codeindex_symbol_ex(idx, name, file, body, refs, call_ctx);
            if (s) { fputs(s, stdout); if (*s && s[strlen(s) - 1] != '\n') fputc('\n', stdout); free(s); }
        }
    } else if (!strcmp(cmd, "stats")) {
        ci_stats st;
        codeindex_stats(idx, &st);
        printf("files:      %d\nsymbols:    %d\nedges:      %d\nterms:      %d\nbuild_ms:   %.1f\ncache:      %s (%lld bytes)\n",
               st.files, st.symbols, st.edges, st.terms, st.build_ms, st.cache_path, st.cache_bytes);
        if (st.embed_count > 0)
            printf("embeddings: %d (%d dim, %s, %lld bytes)\n", st.embed_count, st.embed_dim, st.embed_model, st.embed_bytes);
    } else if (!strcmp(cmd, "refresh")) {
        bool force = false;
        while (i < argc) {
            if (!strcmp(argv[i], "--force")) { force = true; i++; }
            else { fprintf(stderr, "codeindex refresh: unknown arg '%s'\n", argv[i]); rc = 2; break; }
        }
        if (rc == 0) {
            int n = codeindex_refresh(idx, force);
            if (n < 0) { fprintf(stderr, "codeindex refresh: failed\n"); rc = 1; }
            else printf("refreshed (%d files rescanned)\n", n);
        }
    } else {
        fprintf(stderr, "codeindex: unknown command '%s'\n", cmd);
        usage(stderr);
        rc = 2;
    }

    codeindex_free(idx);
    return rc;
}

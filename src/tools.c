/* Agent tools: read_file, write_file, edit_file, list_dir, grep, bash, web_search, web_fetch, task (sub-agent).
 * Mutating / shell / network tools ask the user for confirmation depending on the permission mode. */
#define _GNU_SOURCE
#include "common.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

/* ---------- shared low-level helpers (used by tools.c, mcp.c, worktree.c) ---------- */
unsigned long long fnv1a_64(const char *s) {
    unsigned long long h = 1469598103934665603ULL;
    for (; s && *s; s++) { h ^= (unsigned char)*s; h *= 1099511628211ULL; }
    return h;
}

bool cloexec_pipe(int p[2]) {
#ifdef __linux__
    return pipe2(p, O_CLOEXEC) == 0;
#else
    if (pipe(p) != 0) return false;
    fcntl(p[0], F_SETFD, FD_CLOEXEC);
    fcntl(p[1], F_SETFD, FD_CLOEXEC);
    return true;
#endif
}

int fd_close_limit(void) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur > 0) {
        if (rl.rlim_cur > 65536) return 65536;
        return (int)rl.rlim_cur;
    }
    long m = sysconf(_SC_OPEN_MAX);
    if (m > 0 && m <= 65536) return (int)m;
    return 1024;
}

void close_fds_from(int min_fd, int max_fd) {
    for (int f = min_fd; f < max_fd; f++) close(f);
}

long waitpid_retry(long pid, int *status, int flags) {
    pid_t r;
    while ((r = waitpid((pid_t)pid, status, flags)) < 0 && errno == EINTR) {}
    return (long)r;
}

double mono_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

char *find_executable(const char *cmd) {
    if (!cmd || !*cmd) return NULL;
    if (strchr(cmd, '/')) {
        if (access(cmd, X_OK) == 0 && !is_dir(cmd)) return xstrdup(cmd);
        return NULL;
    }
    const char *path = getenv("PATH");
    if (!path || !*path) path = "/usr/bin:/bin:/usr/local/bin";
    for (const char *p = path; *p; ) {
        const char *e = strchr(p, ':');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char full[PATH_MAX + 64];
        int k = snprintf(full, sizeof full, "%.*s/%s", n ? (int)n : 1, n ? p : ".", cmd);
        if (k > 0 && (size_t)k < sizeof full && access(full, X_OK) == 0 && !is_dir(full))
            return xstrdup(full);
        if (!e) break;
        p = e + 1;
    }
    return NULL;
}

static bool write_all_eintr(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w > 0) { off += (size_t)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

static int write_file_checked(const char *path, const char *data, size_t len, bool nofollow) {
    int flags = O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | (nofollow ? O_NOFOLLOW : 0);
    int fd = open(path, flags, 0666);
    if (fd < 0) return -1;
    bool ok = !len || write_all_eintr(fd, data, len);
    int saved = errno;
    if (close(fd) != 0 && ok) { ok = false; saved = errno; }
    if (!ok) { errno = saved; return -1; }
    return 0;
}

static const char *const IGNORED_DIRS[] = {
    ".git", "node_modules", "build", "target", "dist", ".gradle", ".idea",
    ".venv", "venv", "__pycache__", ".next", ".cache", ".tox",
    ".mypy_cache", ".pytest_cache", "coverage", ".corbienest", ".claude", ".worktrees", NULL
};
static const char *const GREP_EXCL_BASE[] = {
    ".git", "node_modules", ".venv", "__pycache__", NULL
};
static const char *const GREP_EXCL_INDEX[] = {
    "build", "target", "dist", ".gradle", ".idea", ".next", ".cache", ".claude", ".corbienest", ".worktrees", NULL
};

#define CONF_EDIT_K 0
#define CONF_BASH_K 1
#define CONF_FETCH_K 2
#define CONF_MCP_K 3
/* Everything a tool returns lands in the model's context and is re-sent on every following
 * round, so the caps are deliberately modest; the model is told to page with offset/limit. */
#define READ_FILE_MAX (4 * 1024 * 1024)  /* bytes of a file we look at (offset/limit page inside this) */
#define READ_LINES 2000                  /* default limit for read_file */
#define READ_CAP   (64 * 1024)           /* max bytes one read_file call returns */
#define OUT_CAP    (32 * 1024)           /* max bytes of bash/grep output fed back */
#define WEB_CAP    (24 * 1024)           /* max bytes one web_fetch call returns (it pages with offset) */
#define WEB_MAX    (2u * 1024 * 1024)    /* refuse to download more of a page than this */
#define MAX_ENTRIES 400

static bool g_always_write = false, g_always_edit = false, g_always_bash = false, g_always_fetch = false, g_always_mcp = false;
bool tools_no_confirm = false;   /* set by the caller for user-typed "!cmd": no prompt, no plan-mode veto */
/* The same "don't ask again" answers given inside a copy of the project (a sub-agent's or a /goal candidate's worktree):
 * kept apart, so an "always" given for a scratch copy never carries to the main agent's writes in the user's tree. */
static bool g_copy_write = false, g_copy_edit = false, g_copy_bash = false, g_copy_fetch = false, g_copy_mcp = false;
typedef struct {
    char   path[PATH_MAX];
    int    offset;
    int    limit;
    bool   has_offset;
    bool   has_limit;
    time_t mtime;
    off_t  size;
    int    line_from;
    int    line_to;
    size_t out_bytes;
    bool   is_outline;
    bool   used;
} rf_cache_ent;
enum { RF_CACHE_MAX = 32 };
static rf_cache_ent g_rf_cache[RF_CACHE_MAX];
static int g_rf_cache_next = 0;
static int g_rf_cache_last = -1;
static bool g_rf_cache_enabled = true;

bool tools_read_cache_enable(bool on) {
    bool prev = g_rf_cache_enabled;
    g_rf_cache_enabled = on;
    g_rf_cache_last = -1;
    return prev;
}

void tools_read_cache_drop_last(void) {
    if (g_rf_cache_last >= 0 && g_rf_cache_last < RF_CACHE_MAX)
        g_rf_cache[g_rf_cache_last].used = false;
    g_rf_cache_last = -1;
}

static void rf_norm_path(const char *p, char out[PATH_MAX]) {
    if (!p || !*p) { out[0] = '\0'; return; }
    if (!realpath(p, out)) {
        size_t n = strlen(p);
        if (n >= PATH_MAX) n = PATH_MAX - 1;
        memcpy(out, p, n);
        out[n] = '\0';
    }
}

void tools_read_cache_clear(void) {
    memset(g_rf_cache, 0, sizeof g_rf_cache);
    g_rf_cache_next = 0;
    g_rf_cache_last = -1;
}

void tools_read_cache_evict(const char *path) {
    char realp[PATH_MAX];
    rf_norm_path(path, realp);
    if (!realp[0]) return;
    for (int i = 0; i < RF_CACHE_MAX; i++) {
        if (g_rf_cache[i].used && strcmp(g_rf_cache[i].path, realp) == 0)
            g_rf_cache[i].used = false;
    }
}

void tools_reset_permissions(void) {
    g_always_write = g_always_edit = g_always_bash = g_always_fetch = g_always_mcp = false;
    g_copy_write = g_copy_edit = g_copy_bash = g_copy_fetch = g_copy_mcp = false;
    tools_read_cache_clear();
}
static repo_index *g_tools_idx = NULL;
static bool g_tools_idx_owned = false;
tools_index_ensure_fn tools_index_ensure = NULL;
void tools_index_set(repo_index *idx) {
    if (idx == g_tools_idx) return;
    if (g_tools_idx_owned && g_tools_idx) repo_index_free(g_tools_idx);
    g_tools_idx = idx;
    g_tools_idx_owned = false;
}

const char *tools_summary_line(void) {
    static char b[256];
    snprintf(b, sizeof b, "read_file, write_file, edit_file, list_dir, grep, bash, bash_job, todo_write, %stask%s",
             g_cfg.web ? "web_search, web_fetch, " : "",
             g_cfg.advisor ? ", advisor" : "");
    return b;
}

/* ---------- persistent project permissions ----------
 * The config directory's permissions/ file for this project (perm_path()) holds one rule per line. Allow rules:
 * "edit" (file writes/edits are fine in this project), "bash <words>" (shell commands whose leading words match, e.g.
 * "bash git status", "bash make") or "fetch <host>" (web_fetch may read pages from that host, e.g.
 * "fetch www.postgresql.org"). Commands with shell metacharacters (; | & $ ` > < newline) never match an allow
 * rule — a chained command is not "just git status". Guard rules: "deny <tool> <pattern>" and "ask <tool> <pattern>",
 * tool bash, edit or fetch, the pattern a glob (* and ** match any text, ? one character) matched against the command
 * (or any of its parts), the path, or the host (or the URL, when the pattern has a /). deny stops the tool in every
 * mode; ask prompts in every mode. deny beats ask beats allow. They are guardrails for the model, not a sandbox. */
#define PERM_MAX  200
static char *g_perm[PERM_MAX]; static int g_perm_n = 0;

/* Where this project's rules are kept: in the user's config directory, under a name made from the
 * project's path. A file in the project itself cannot grant anything — a cloned repository could
 * carry one that says "edit" or "bash git" — so the rules are never read from the working tree. */
static void project_dir(char *buf, size_t n);
static const char *perm_path(void) {
    static char path[1200];
    char cwd[PATH_MAX]; project_dir(cwd, sizeof cwd);
    unsigned long long h = fnv1a_64(cwd);
    snprintf(path, sizeof path, "%s/permissions/%016llx.rules", config_dir(), h);
    return path;
}

void tools_permissions_load(void) {
    for (int i = 0; i < g_perm_n; i++) free(g_perm[i]);
    g_perm_n = 0;
    if (access(".corbienest/permissions", F_OK) == 0)
        printf(C_DIM "  ⚠ .corbienest/permissions in this project is not read: a project cannot grant permissions (a cloned one could). Add its rules again with /permissions." C_RESET "\n");
    size_t n; char *d = read_whole_file(perm_path(), &n, 64 * 1024);
    if (!d) return;
    char *save = NULL;
    for (char *l = strtok_r(d, "\n", &save); l && g_perm_n < PERM_MAX; l = strtok_r(NULL, "\n", &save)) {
        while (*l == ' ' || *l == '\t') l++;
        size_t k = strlen(l); while (k && (l[k-1] == ' ' || l[k-1] == '\r' || l[k-1] == '\t')) l[--k] = 0;
        if (!*l || *l == '#') continue;
        g_perm[g_perm_n++] = xstrdup(l);
    }
    free(d);
}
static void perm_save(void) {
    if (!g_perm_n) { unlink(perm_path()); return; }
    sbuf b; sb_init(&b);
    char cwd[PATH_MAX]; project_dir(cwd, sizeof cwd);
    sb_printf(&b, "# corbienest project permissions for %s — one rule per line: \"edit\", \"bash <leading words>\", \"fetch <host>\", or \"deny|ask bash|edit|fetch <pattern>\" (see /permissions)\n", cwd);
    for (int i = 0; i < g_perm_n; i++) sb_printf(&b, "%s\n", g_perm[i]);
    char dir[1100]; snprintf(dir, sizeof dir, "%s/permissions", config_dir());
    mkdir_p(dir);
    write_whole_file_atomic(perm_path(), b.data, b.len);
    sb_free(&b);
}
int tools_permissions_count(void) { return g_perm_n; }
const char *tools_permissions_get(int i) { return i >= 0 && i < g_perm_n ? g_perm[i] : NULL; }
bool tools_permissions_add(const char *rule) {
    for (int i = 0; i < g_perm_n; i++) if (!strcmp(g_perm[i], rule)) return false;
    if (g_perm_n >= PERM_MAX) { free(g_perm[0]); memmove(g_perm, g_perm + 1, sizeof(char*) * (PERM_MAX - 1)); g_perm_n--; }
    g_perm[g_perm_n++] = xstrdup(rule);
    perm_save();
    return true;
}
bool tools_permissions_remove(int i) {
    if (i < 0 || i >= g_perm_n) return false;
    free(g_perm[i]); memmove(g_perm + i, g_perm + i + 1, sizeof(char*) * (size_t)(g_perm_n - i - 1)); g_perm_n--;
    perm_save();
    return true;
}
void tools_permissions_clear(void) { for (int i = 0; i < g_perm_n; i++) free(g_perm[i]); g_perm_n = 0; unlink(perm_path()); }

/* Rule text a command would be remembered under: its first word, plus the subcommand for
 * tools that have them (git, npm, cargo, docker …). Empty if the command is not "simple". */
static void bash_rule_for(const char *cmd, char *out, size_t n) {
    out[0] = 0;
    if (strpbrk(cmd, ";|&$`<>\n")) return;
    static const char *sub[] = { "git", "npm", "npx", "pnpm", "yarn", "cargo", "go", "docker", "kubectl", "gh", "pip", "pip3", "python", "python3", "uv", "poetry", NULL };
    const char *p = cmd; while (*p == ' ') p++;
    const char *e = p; while (*e && *e != ' ') e++;
    if (e == p) return;
    size_t l = (size_t)(e - p);
    snprintf(out, n, "bash %.*s", (int)l, p);
    for (int i = 0; sub[i]; i++) if (strlen(sub[i]) == l && !strncmp(sub[i], p, l)) {
        const char *q = e; while (*q == ' ') q++;
        const char *qe = q; while (*qe && *qe != ' ') qe++;
        if (qe > q && *q != '-') { size_t used = strlen(out); snprintf(out + used, n - used, " %.*s", (int)(qe - q), q); }
        break;
    }
}
/* does a saved rule cover this command? (rule words are a prefix of the command's words) */
static bool bash_rule_matches(const char *rule, const char *cmd) {
    if (strncmp(rule, "bash ", 5)) return false;
    if (strpbrk(cmd, ";|&$`<>\n")) return false;
    const char *r = rule + 5, *c = cmd;
    while (*c == ' ') c++;
    for (;;) {
        while (*r == ' ') r++;
        if (!*r) return true;
        const char *re = r; while (*re && *re != ' ') re++;
        while (*c == ' ') c++;
        const char *ce = c; while (*ce && *ce != ' ') ce++;
        if (ce - c != re - r || strncmp(r, c, (size_t)(re - r))) return false;
        r = re; c = ce;
    }
}
/* Rule text a URL is remembered under: its host, so approving one page of a manual approves
 * the manual. Empty if the URL has no host we can name. */
static void fetch_rule_for(const char *url, char *out, size_t n) {
    char host[512];
    out[0] = 0;
    if (!url_host(url, host, sizeof host)) return;
    if (strlen(host) + 7 > n) return;   /* a truncated host would match the wrong thing: offer no rule */
    snprintf(out, n, "fetch %s", host);
}
/* Exact host match — no wildcards: "always allow docs.example.org" should not quietly mean
 * every other name under example.org. */
static bool fetch_rule_matches(const char *rule, const char *url) {
    if (strncmp(rule, "fetch ", 6)) return false;
    char host[512];
    if (!url_host(url, host, sizeof host)) return false;
    return !strcmp(rule + 6, host);
}

/* glob_match() lives in util.c (shared with repo_index.c). */

/* A bash deny/ask pattern against a command: the whole command, or any one of its parts. The parts are split at ; | &
 * { } newlines (and un-prefixed ( ) subshells, leaving $(...) to the caller's VERDICT_ASK check), a leading NAME=value is
 * dropped, and a path in front of the program is cut to its name too (/bin/rm is rm). */
static bool is_bash_sep(const char *start, const char *p) {
    if (!*p) return true;
    if (strchr(";|&\n{}", *p)) return true;
    if (*p == '(' && (p == start || p[-1] != '$')) return true;
    if (*p == ')' && (p == start || p[-1] != '$')) return true;
    return false;
}
static bool bash_match(const char *pat, const char *cmd) {
    if (glob_match(pat, cmd)) return true;
    const char *p = cmd;
    for (;;) {
        while (*p == ' ' || *p == '\t' || (*p && strchr("{()}", *p) && !(*p == '(' && p > cmd && p[-1] == '$'))) p++;
        const char *e = p; while (*e && !is_bash_sep(cmd, e)) e++;
        const char *w = p;
        for (;;) {   /* leading NAME=value words */
            const char *we = w; while (we < e && *we != ' ' && *we != '\t') we++;
            const char *eq = memchr(w, '=', (size_t)(we - w));
            if (!eq || eq == w || !(isalpha((unsigned char)*w) || *w == '_') || memchr(w, '/', (size_t)(eq - w))) break;
            w = we; while (w < e && (*w == ' ' || *w == '\t')) w++;
        }
        if (w < e) {
            const char *fe = w; while (fe < e && *fe != ' ' && *fe != '\t') fe++;
            const char *base = fe; while (base > w && base[-1] != '/') base--;
            char *raw = xstrndup(w, (size_t)(e - w)), *named = xstrndup(base, (size_t)(e - base));
            for (char *t = raw + strlen(raw); t > raw && (t[-1] == ' ' || t[-1] == '\t'); ) *--t = 0;
            for (char *t = named + strlen(named); t > named && (t[-1] == ' ' || t[-1] == '\t'); ) *--t = 0;
            bool hit = glob_match(pat, raw) || glob_match(pat, named);
            free(raw); free(named);
            if (hit) return true;
        }
        if (!*e) return false;
        p = e + 1;
    }
}

#ifdef __APPLE__
static bool glob_match_ci(const char *p, const char *s) {
    const char *star = NULL, *mark = NULL;
    while (*s) {
        if (*p == '*') { while (*p == '*') p++; star = p; mark = s; continue; }
        if (*p && (*p == '?' || tolower((unsigned char)*p) == tolower((unsigned char)*s))) { p++; s++; continue; }
        if (!star) return false;
        p = star; s = ++mark;
    }
    while (*p == '*') p++;
    return !*p;
}
#endif

/* What one saved rule says about a target of `tool` ("bash", "edit" or "fetch"); the target is the command, the path
 * (as perm_path_norm() gives it) or the URL. */
int perm_rule_verdict(const char *rule, const char *tool, const char *target) {
    if (!rule || !tool || !target) return VERDICT_NONE;
    bool deny = !strncmp(rule, "deny ", 5), ask = !deny && !strncmp(rule, "ask ", 4);
    if (deny || ask) {
        const char *r = rule + (deny ? 5 : 4), *sp = strchr(r, ' ');
        if (!sp || (size_t)(sp - r) != strlen(tool) || strncmp(r, tool, (size_t)(sp - r))) return VERDICT_NONE;
        const char *pat = sp; while (*pat == ' ') pat++;
        if (!*pat) return VERDICT_NONE;
        bool hit;
        if (!strcmp(tool, "bash")) {
            hit = bash_match(pat, target);
            if (!hit && (strchr(target, '`') || strstr(target, "$("))) return VERDICT_ASK;   /* a subshell the rule cannot see into */
        } else if (!strcmp(tool, "fetch")) {
            if (strchr(pat, '/')) hit = glob_match(pat, target);
            else { char host[512]; hit = url_host(target, host, sizeof host) && glob_match(pat, host); }
        } else if (!strcmp(tool, "edit")) {
#ifdef __APPLE__
            hit = glob_match_ci(pat, target);
#else
            hit = glob_match(pat, target);
#endif
        } else hit = glob_match(pat, target);
        return hit ? (deny ? VERDICT_DENY : VERDICT_ASK) : VERDICT_NONE;
    }
    if (!strcmp(tool, "edit")) return !strcmp(rule, "edit") ? VERDICT_ALLOW : VERDICT_NONE;
    if (!strcmp(tool, "mcp")) return !strncmp(rule, "mcp ", 4) && !strcmp(rule + 4, target) ? VERDICT_ALLOW : VERDICT_NONE;
    if (!strcmp(tool, "bash")) return bash_rule_matches(rule, target) ? VERDICT_ALLOW : VERDICT_NONE;
    if (!strcmp(tool, "fetch")) return fetch_rule_matches(rule, target) ? VERDICT_ALLOW : VERDICT_NONE;
    return VERDICT_NONE;
}

/* The verdict of all the project's rules on a target: deny beats ask beats allow. *rule is the rule that decided it. */
static int perm_verdict_edit(const char *path, const char **rule);
static int perm_verdict(int kind, const char *target, const char **rule) {
    if (kind == CONF_EDIT_K) return perm_verdict_edit(target, rule);
    const char *tool = kind == CONF_BASH_K ? "bash" : kind == CONF_MCP_K ? "mcp" : "fetch";
    int best = VERDICT_NONE;
    *rule = NULL;
    for (int i = 0; i < g_perm_n; i++) {
        int v = perm_rule_verdict(g_perm[i], tool, target ? target : "");
        if (v == VERDICT_DENY) { *rule = g_perm[i]; return v; }
        if (v == VERDICT_ASK && best != VERDICT_ASK) { best = v; *rule = g_perm[i]; }
        else if (v == VERDICT_ALLOW && best == VERDICT_NONE) { best = v; *rule = g_perm[i]; }
    }
    return best;
}

/* Lexically normalize an absolute base + relative remainder, collapsing "." and ".." segments. */
static char *collapse_abs_path(const char *abs_base, const char *rest) {
    char **segs = NULL; int ns = 0, cap = 0;
    sbuf joined; sb_init(&joined);
    sb_puts(&joined, abs_base && *abs_base ? abs_base : "/");
    if (rest && *rest) {
        if (joined.len && joined.data[joined.len - 1] != '/') sb_putc(&joined, '/');
        sb_puts(&joined, rest);
    }
    const char *p = joined.data ? joined.data : "/";
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *e = p; while (*e && *e != '/') e++;
        size_t l = (size_t)(e - p);
        if (l == 1 && p[0] == '.') { /* skip */ }
        else if (l == 2 && p[0] == '.' && p[1] == '.') { if (ns > 0) { free(segs[--ns]); } }
        else {
            if (ns == cap) { cap = cap ? cap * 2 : 16; segs = xrealloc(segs, sizeof *segs * (size_t)cap); }
            segs[ns++] = xstrndup(p, l);
        }
        p = e;
    }
    sb_free(&joined);
    sbuf out; sb_init(&out);
    if (ns == 0) sb_putc(&out, '/');
    else for (int i = 0; i < ns; i++) { sb_putc(&out, '/'); sb_puts(&out, segs[i]); free(segs[i]); }
    free(segs);
    return sb_detach(&out);
}

/* Best-effort realpath: resolves symlinks even without "..", follows dangling symlinks, and resolves the
 * nearest existing ancestor while lexically collapsing ".." in the non-existent suffix. */
static char *resolve_path_norm(const char *p, int depth) {
    char rp[PATH_MAX];
    if (realpath(p, rp)) return xstrdup(rp);
    struct stat st;
    if (depth < 8 && lstat(p, &st) == 0 && S_ISLNK(st.st_mode)) {
        char link[PATH_MAX];
        ssize_t ln = readlink(p, link, sizeof link - 1);
        if (ln > 0) {
            link[ln] = 0;
            if (link[0] == '/') return resolve_path_norm(link, depth + 1);
            char *d = xstrdup(p); char *sl = strrchr(d, '/');
            sbuf next; sb_init(&next);
            if (!sl) sb_puts(&next, link);
            else if (sl == d) sb_printf(&next, "/%s", link);
            else { *sl = 0; sb_printf(&next, "%s/%s", d, link); }
            free(d);
            char *res = resolve_path_norm(next.data, depth + 1);
            sb_free(&next);
            return res;
        }
    }
    /* Walk up to the nearest existing ancestor */
    char *d = xstrdup(p);
    const char *rest = "";
    char base[PATH_MAX] = "";
    bool found = false;
    for (;;) {
        char *sl = strrchr(d, '/');
        if (!sl) { if (realpath(".", base)) { found = true; rest = p; } break; }
        if (sl == d) { snprintf(base, sizeof base, "/"); found = true; rest = p + 1; break; }
        *sl = 0;
        if (realpath(d, base)) { found = true; rest = p + (sl - d) + 1; break; }
    }
    free(d);
    if (!found) {
        if (p[0] == '/') return collapse_abs_path("/", p + 1);
        if (realpath(".", base)) return collapse_abs_path(base, p);
        return xstrdup(p);
    }
    return collapse_abs_path(base, rest);
}

/* Strip working directory (and leading ./) from a normalized path in place (returns malloc'd). */
static char *strip_cwd_prefix(char *p) {
    char cwd[PATH_MAX], rcwd[PATH_MAX];
    const char *cands[2] = { NULL, NULL };
    int nc = 0;
    if (getcwd(cwd, sizeof cwd)) {
        if (realpath(cwd, rcwd)) cands[nc++] = rcwd;
        if (!nc || strcmp(cands[0], cwd) != 0) cands[nc++] = cwd;
    }
    if (p[0] == '/') {
        for (int i = 0; i < nc; i++) {
            const char *cur = cands[i];
            size_t cl = strlen(cur);
            if (cl > 1 && !strncmp(p, cur, cl) && p[cl] == '/') {
                char *n = xstrdup(p + cl + 1); free(p); p = n;
                break;
            } else if (cl == 1 && cur[0] == '/' && p[0] == '/' && p[1] != 0) {
                char *n = xstrdup(p + 1); free(p); p = n;
                break;
            }
        }
    }
    while (p[0] == '.' && p[1] == '/') { char *n = xstrdup(p + 2); free(p); p = n; }
    return p;
}

/* Lexical normalization without following symlinks: ~ expanded, . and .. collapsed, working directory stripped. */
char *perm_path_lex(const char *path) {
    char *exp = expand_home(path ? path : "");
    char cwd[PATH_MAX], rcwd[PATH_MAX];
    const char *base = (exp[0] == '/') ? "/" : (getcwd(cwd, sizeof cwd) ? (realpath(cwd, rcwd) ? rcwd : cwd) : "/");
    char *p = collapse_abs_path(base, exp[0] == '/' ? exp + 1 : exp);
    free(exp);
    return strip_cwd_prefix(p);
}

/* The path a rule is matched against: ~ expanded, symlinks and .. resolved (even for non-existent parents), the
 * working directory and any ./ taken off, so "src/../.env", symlink->"/.env", and "a/nope/../../.env" match ".env". Malloc'd. */
char *perm_path_norm(const char *path) {
    char *exp = expand_home(path ? path : "");
    char *p = resolve_path_norm(exp, 0);
    free(exp);
    return strip_cwd_prefix(p);
}

/* Match edit rules: deny/ask check both the lexical path (so rules naming a symlink such as .env still match
 * when the link points outside cwd or is dangling) and the resolved path (so symlinks pointing at a denied
 * file are caught); allow rules check only the lexical path. */
static int perm_verdict_edit(const char *path, const char **rule) {
    char *lex = perm_path_lex(path ? path : "");
    char *res = perm_path_norm(path ? path : "");
    int best = VERDICT_NONE;
    *rule = NULL;
    /* Note: check lex first; for deny/ask also check res so symlinks cannot bypass a rule. */
    for (int i = 0; i < g_perm_n; i++) {
        const char *r = g_perm[i];
        int v = perm_rule_verdict(r, "edit", lex);
        if (v != VERDICT_DENY && (!strncmp(r, "deny ", 5) || !strncmp(r, "ask ", 4))) {
            int vr = perm_rule_verdict(r, "edit", res);
            if (vr == VERDICT_DENY || (vr == VERDICT_ASK && v == VERDICT_NONE)) v = vr;
        }
        if (v == VERDICT_DENY) { *rule = r; best = v; break; }
        if (v == VERDICT_ASK && best != VERDICT_ASK) { best = v; *rule = r; }
        else if (v == VERDICT_ALLOW && best == VERDICT_NONE) { best = v; *rule = r; }
    }
    free(lex); free(res);
    return best;
}

/* ---------- checkpoints (for /rewind) ----------
 * Before write_file/edit_file touch a file, its previous content (or "did not exist") is
 * kept together with the request ("turn") it happened in. tools_checkpoint_restore(turn)
 * puts every file changed in that request or later back the way it was — newest change
 * first, so a file edited several times ends up at its oldest saved state. In memory
 * only (per process), capped at CKPT_MAX_BYTES. */
#define CKPT_MAX_BYTES (64u * 1024 * 1024)
typedef struct { int turn; char *path; char *content; size_t len; bool existed; int step; } ckpt_t;
static ckpt_t *g_ckpt; static int g_ckpt_n, g_ckpt_cap; static size_t g_ckpt_bytes; static int g_ckpt_turn = -1;
static int g_ckpt_step = 0;   /* a part of the request that is looked at by itself (a task of /orchestrate); 0 = none */

void tools_checkpoint_turn(int turn) { g_ckpt_turn = turn; g_ckpt_step = 0; }
/* /goal and the sub-agents that write (task with isolation=worktree): while a candidate's or a sub-agent's tool call runs,
 * the working directory is its worktree and writes must stay in it. Never nested: one fd is kept. */
static const char *g_tool_root = NULL;
static const char *g_tool_mirror = NULL;   /* the directory the copy stands for: an absolute path under it means the same path in the copy */
static const char *g_tool_top = NULL, *g_tool_top_to = NULL;   /* the same for the repository's top and the copy's (a project in a subfolder) */
static const char *g_tool_who = NULL;      /* who is asking, put in front of a question ("[sub-agent alpha]") */
static bool g_tool_quiet = false;          /* a batch runs: a write that is not asked about shows nothing (its report comes at the end) */
static char g_tool_home[PATH_MAX];         /* the directory tools_enter() left: the project, whose rules and hooks still apply */
static int g_tool_saved = -1;
void (*tools_copy_wrote)(const char *path) = NULL;
bool tools_enter(const char *root) {
    if (g_tool_saved >= 0 || !root) return false;
    int fd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    if (!getcwd(g_tool_home, sizeof g_tool_home)) g_tool_home[0] = 0;
    if (chdir(root) != 0) { close(fd); g_tool_home[0] = 0; return false; }
    g_tool_saved = fd; g_tool_root = root;
    return true;
}
bool tools_enter_copy(const char *root, const char *mirror, const char *top, const char *top_to, const char *who, bool quiet) {
    if (!tools_enter(root)) return false;
    g_tool_mirror = mirror && *mirror ? mirror : NULL;
    g_tool_top = top && *top && top_to && *top_to ? top : NULL; g_tool_top_to = g_tool_top ? top_to : NULL;
    g_tool_who = who && *who ? who : NULL;
    g_tool_quiet = quiet;
    return true;
}
void tools_leave(void) {
    if (g_tool_saved < 0) return;
    if (fchdir(g_tool_saved) != 0) fprintf(stderr, "corbienest: cannot return to the working directory: %s\n", strerror(errno));
    close(g_tool_saved); g_tool_saved = -1; g_tool_root = NULL; g_tool_mirror = NULL; g_tool_top = g_tool_top_to = NULL; g_tool_who = NULL; g_tool_quiet = false; g_tool_home[0] = 0;
}
/* the project's directory: the working directory, or the one a copy's tool call left (its rules and hooks are the project's) */
static void project_dir(char *buf, size_t n) {
    if (g_tool_saved >= 0 && g_tool_home[0]) snprintf(buf, n, "%s", g_tool_home);
    else if (!getcwd(buf, n)) snprintf(buf, n, "?");
}
/* A path as a tool was given it: ~ expanded, and in a copy an absolute path under the directory the copy stands for is
 * the same path in the copy (the main agent's prompt names the user's files; the copy has the same ones). Malloc'd. */
static char *tool_path(const char *path) {
    char *p = expand_home(path);
    char cwd[PATH_MAX];   /* the copy as the working directory has it (symlinks resolved), so the rules match it as they match a relative path */
    if (!g_tool_root || !g_tool_mirror || !getcwd(cwd, sizeof cwd)) return p;
    char *in = copy_path_map(p, cwd, cwd), *in2 = in ? NULL : copy_path_map(p, g_tool_root, g_tool_root);
    if (in || in2) { free(in); free(in2); return p; }   /* already the copy's (it may lie under the project: a config folder in it) */
    char *m = copy_path_map(p, g_tool_mirror, cwd);
    if (!m && g_tool_top) m = copy_path_map(p, g_tool_top, g_tool_top_to);   /* above the working folder, still in the repository */
    if (m) { free(p); return m; }
    return p;
}
/* p is as a tool was given it, ~ expanded, and is taken from the current directory: inside the root? A path that does
 * not exist yet is checked by its folder. Symlinks are resolved, so one out of the worktree does not pass. */
enum { PATH_OK = 0, PATH_OUTSIDE, PATH_GIT };
static int path_check(const char *p) {
    if (!g_tool_root) return PATH_OK;
    char root[PATH_MAX], full[PATH_MAX];
    if (!realpath(g_tool_root, root)) return PATH_OUTSIDE;
    struct stat st;
    if (lstat(p, &st) == 0 && S_ISLNK(st.st_mode) && stat(p, &st) != 0) return PATH_OUTSIDE;   /* a link to nothing: writing it would create its target, wherever that is */
    if (!realpath(p, full)) {
        /* the nearest folder above it that is there, resolved, and the rest as written: no ".." in the rest, which
         * cannot be resolved where folders do not exist yet (mkdir_p makes them) */
        char *d = xstrdup(p);
        const char *rest = NULL;
        char real[PATH_MAX];
        bool found = false;
        for (;;) {
            char *slash = strrchr(d, '/');
            if (!slash) { if (realpath(".", real)) { found = true; rest = p; } break; }
            if (slash == d) { snprintf(real, sizeof real, "/"); found = true; rest = p + 1; break; }
            *slash = 0;
            if (realpath(d, real)) { found = true; rest = p + (slash - d) + 1; break; }
        }
        bool ok = found && *rest;
        for (const char *q = rest; ok && q && *q; ) {
            const char *e = strchr(q, '/'); size_t l = e ? (size_t)(e - q) : strlen(q);
            if (l == 2 && !strncmp(q, "..", 2)) ok = false;
            if (!e) { if (l == 0 || (l == 1 && *q == '.')) ok = false; break; }   /* the name itself */
            q = e + 1;
        }
        size_t rl = ok ? strlen(real) : 0, nl = ok ? strlen(rest) : 0;
        if (ok && rl + nl + 2 > sizeof full) ok = false;
        if (ok) { memcpy(full, real, rl); if (rl > 1) full[rl++] = '/'; memcpy(full + rl, rest, nl + 1); }
        free(d);
        if (!ok) return PATH_OUTSIDE;
    }
    size_t n = strlen(root);
    if (strncmp(full, root, n) || (full[n] != '/' && full[n] != 0)) return PATH_OUTSIDE;
    for (const char *q = full + n; *q; ) {   /* a copy's .git (or one below it) is git's, not the sub-agent's */
        while (*q == '/') q++;
        const char *e = strchr(q, '/'); size_t l = e ? (size_t)(e - q) : strlen(q);
        if (l == 4 && !strncmp(q, ".git", 4)) return PATH_GIT;
        if (!e) break;
        q = e;
    }
    return PATH_OK;
}
static bool path_refused(const char *p, const char *path, const char *verb, sbuf *out) {
    int pc = path_check(p);
    if (pc == PATH_OUTSIDE) sb_printf(out, "error: %s is outside the copy of the project you work in; %s inside the working directory, with a relative path", path, verb);
    else if (pc == PATH_GIT) sb_printf(out, "error: %s is git's own data in your copy; it is not yours to %s", path, verb);
    return pc != PATH_OK;
}
static bool g_in_subagent = false;   /* a sub-agent's calls are running (t_task, or a batch of them) */
void tools_checkpoint_step(int step) { g_ckpt_step = step; }
static void ckpt_free(ckpt_t *c) { free(c->path); free(c->content); g_ckpt_bytes -= c->len; }
void tools_checkpoint_clear(void) { for (int i = 0; i < g_ckpt_n; i++) ckpt_free(&g_ckpt[i]); g_ckpt_n = 0; }
static void ckpt_save(const char *path) {
    if (g_ckpt_turn < 0 || g_tool_root) return;   /* a candidate's files are not the user's (see tools_enter) */
    for (int i = 0; i < g_ckpt_n; i++) if (g_ckpt[i].turn == g_ckpt_turn && g_ckpt[i].step == g_ckpt_step && !strcmp(g_ckpt[i].path, path)) return;   /* first state in this turn (and step) wins */
    ckpt_t c = { g_ckpt_turn, xstrdup(path), NULL, 0, false, g_ckpt_step };
    if (is_file(path)) { c.content = read_whole_file(path, &c.len, CKPT_MAX_BYTES + 1); if (!c.content || c.len > CKPT_MAX_BYTES) { free(c.content); free(c.path); return; } c.existed = true; }   /* too big to keep whole: no checkpoint, so /rewind cannot put back a cut-off file */
    while (g_ckpt_n && g_ckpt_bytes + c.len > CKPT_MAX_BYTES) { ckpt_free(&g_ckpt[0]); memmove(g_ckpt, g_ckpt + 1, sizeof *g_ckpt * (size_t)(g_ckpt_n - 1)); g_ckpt_n--; }
    if (g_ckpt_n == g_ckpt_cap) { g_ckpt_cap = g_ckpt_cap ? g_ckpt_cap * 2 : 32; g_ckpt = xrealloc(g_ckpt, sizeof *g_ckpt * (size_t)g_ckpt_cap); }
    g_ckpt[g_ckpt_n++] = c; g_ckpt_bytes += c.len;
}
void tools_checkpoint_path(const char *path) { ckpt_save(path); }
/* files changed in `turn` or later: distinct paths, appended comma-separated to `names` (may be NULL); returns the count */
int tools_checkpoint_files(int turn, sbuf *names) {
    int n = 0;
    for (int i = 0; i < g_ckpt_n; i++) {
        if (g_ckpt[i].turn < turn) continue;
        bool seen = false; for (int j = 0; j < i; j++) if (g_ckpt[j].turn >= turn && !strcmp(g_ckpt[j].path, g_ckpt[i].path)) { seen = true; break; }
        if (seen) continue;
        if (names) sb_printf(names, "%s%s", n ? ", " : "", g_ckpt[i].path);
        n++;
    }
    return n;
}
/* What step `step` of request `turn` did to the files it wrote: a unified diff of each, from
 * the state saved before its first write to what is on disk now, appended to `out`. Returns the
 * number of files that differ. diff(1) does the comparing — it is on every POSIX system, and
 * writing the saved state to a temporary file for it is all it takes. */
/* One checkpoint against the file as it is now: the unified diff appended to `out`; 1 if the file differs. */
static int ckpt_diff1(const ckpt_t *c, sbuf *out) {
    const char *tmpdir = getenv("TMPDIR");
    char tmp[1100]; snprintf(tmp, sizeof tmp, "%s/corbienest_was_XXXXXX", tmpdir && *tmpdir ? tmpdir : "/tmp");
    int fd = mkstemp(tmp);
    if (fd < 0) return 0;
    if (c->existed && c->len) (void)write_all_eintr(fd, c->content, c->len);
    close(fd);
    sbuf cmd; sb_init(&cmd);
    sb_puts(&cmd, "diff -u -L ");
    { sbuf la; sb_init(&la); sb_printf(&la, "a/%s", c->path); sb_put_sh_quote(&cmd, la.data); sb_free(&la); }
    sb_puts(&cmd, " -L ");
    { sbuf lb; sb_init(&lb); sb_printf(&lb, "b/%s", c->path); sb_put_sh_quote(&cmd, lb.data); sb_free(&lb); }
    sb_puts(&cmd, " -- ");
    sb_put_sh_quote(&cmd, tmp);
    sb_putc(&cmd, ' ');
    sb_put_sh_quote(&cmd, is_file(c->path) ? c->path : "/dev/null");
    sb_puts(&cmd, " 2>&1");
    FILE *p = popen(cmd.data, "r");
    size_t before = out->len;
    if (p) { char buf[4096]; size_t k; while ((k = fread(buf, 1, sizeof buf, p)) > 0) sb_append(out, buf, k); pclose(p); }
    int differ = 0;
    if (out->len > before) { differ = 1; if (out->data[out->len - 1] != '\n') sb_putc(out, '\n'); }
    sb_free(&cmd);
    unlink(tmp);
    return differ;
}

int tools_checkpoint_diff(int turn, int step, sbuf *out) {
    int n = 0;
    for (int i = 0; i < g_ckpt_n; i++) {
        ckpt_t *c = &g_ckpt[i];
        if (c->turn != turn || c->step != step) continue;
        n += ckpt_diff1(c, out);
    }
    return n;
}

/* What the request that began at `turn` changed on disk: for each file it wrote, the diff from its state before the
 * request's first write to what is there now, so an edit that was undone counts as nothing. Returns the files that
 * differ; *lines is the number of changed lines over all of them. */
int tools_request_changes(int turn, int *lines) {
    int n = 0; *lines = 0;
    for (int i = 0; i < g_ckpt_n; i++) {
        if (g_ckpt[i].turn < turn) continue;
        bool seen = false; for (int j = 0; j < i; j++) if (g_ckpt[j].turn >= turn && !strcmp(g_ckpt[j].path, g_ckpt[i].path)) { seen = true; break; }
        if (seen) continue;
        sbuf d; sb_init(&d);
        n += ckpt_diff1(&g_ckpt[i], &d);
        *lines += diff_changed_lines(d.data);
        sb_free(&d);
    }
    return n;
}

int tools_checkpoint_restore(int turn) {
    int n = 0;
    for (int i = g_ckpt_n - 1; i >= 0; i--) {
        ckpt_t *c = &g_ckpt[i];
        if (c->turn < turn) continue;
        int rc = c->existed ? write_whole_file(c->path, c->content, c->len) : unlink(c->path);
        if (rc == 0 || (!c->existed && errno == ENOENT)) n++;
        else printf("  " C_YELLOW "rewind failed for %s: %s" C_RESET "\n", c->path, strerror(errno));
    }
    /* drop the used records (they are ≥ turn; all such sit at the tail because turns only grow) */
    int keep = 0; for (int i = 0; i < g_ckpt_n; i++) { if (g_ckpt[i].turn >= turn) ckpt_free(&g_ckpt[i]); else g_ckpt[keep++] = g_ckpt[i]; }
    g_ckpt_n = keep;
    return n;
}

/* ---------- tool definitions ---------- */
static cJSON *mk_tool(const char *name, const char *desc, cJSON *props, const char *required[]) {
    cJSON *t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "function");
    cJSON *f = cJSON_AddObjectToObject(t, "function");
    cJSON_AddStringToObject(f, "name", name);
    cJSON_AddStringToObject(f, "description", desc);
    cJSON *p = cJSON_AddObjectToObject(f, "parameters");
    cJSON_AddStringToObject(p, "type", "object");
    cJSON_AddItemToObject(p, "properties", props);
    cJSON *req = cJSON_AddArrayToObject(p, "required");
    for (int i = 0; required[i]; i++) cJSON_AddItemToArray(req, cJSON_CreateString(required[i]));
    return t;
}
static cJSON *prop(cJSON *props, const char *name, const char *type, const char *desc) {
    cJSON *o = cJSON_AddObjectToObject(props, name);
    cJSON_AddStringToObject(o, "type", type);
    cJSON_AddStringToObject(o, "description", desc);
    return o;
}

cJSON *tools_definitions(void) {
    cJSON *arr = cJSON_CreateArray();
    cJSON *p;

    p = cJSON_CreateObject();
    prop(p, "path", "string", "Path to the file (relative to the working directory or absolute).");
    prop(p, "offset", "integer", "Optional 1-based line number to start reading from.");
    prop(p, "limit", "integer", "Optional maximum number of lines to return.");
    if (g_cfg.index) {
        prop(p, "symbol", "string", "Optional comma-separated symbol name(s) (or Parent.name) to read directly instead of scanning line offsets.");
        cJSON_AddItemToArray(arr, mk_tool("read_file",
            "Read a text file. Returns content with line numbers (by default up to 2000 lines / 64 KB; code files over 800 lines return lines 1-80 plus a symbol outline, and non-code files over 800 lines return the first 160 lines / 12 KB). Pass symbol (comma-separated names or Parent.name; takes precedence over offset/limit; symbol reads cap at 8 KB total, and with 3+ symbols each body caps at 55 lines / 2.5 KB) to read specific symbol bodies directly, or use offset/limit. Outlines are for navigation only — read the symbol body before asserting behavior.",
            p, (const char*[]){"path", NULL}));
    } else {
        cJSON_AddItemToArray(arr, mk_tool("read_file",
            "Read a text file. Returns content with line numbers (up to 2000 lines / 64 KB). Use offset/limit to page through large files.",
            p, (const char*[]){"path", NULL}));
    }

    p = cJSON_CreateObject();
    prop(p, "path", "string", "Path of the file to create or overwrite.");
    prop(p, "content", "string", "The full new content of the file.");
    cJSON_AddItemToArray(arr, mk_tool("write_file",
        "Create a new file or completely overwrite an existing file with the given content. Parent directories are created automatically. Prefer edit_file for small changes to existing files.",
        p, (const char*[]){"path", "content", NULL}));

    p = cJSON_CreateObject();
    prop(p, "path", "string", "Path of the file to edit.");
    prop(p, "old_string", "string", "Exact text to find (must match exactly, including whitespace/indentation, and be unique in the file unless replace_all is true).");
    prop(p, "new_string", "string", "Replacement text.");
    prop(p, "replace_all", "boolean", "Replace every occurrence instead of requiring uniqueness. Default false.");
    cJSON_AddItemToArray(arr, mk_tool("edit_file",
        "Edit an existing file by replacing an exact string with a new string. Read the file first so old_string matches exactly.",
        p, (const char*[]){"path", "old_string", "new_string", NULL}));

    p = cJSON_CreateObject();
    prop(p, "path", "string", "Directory to list. Defaults to the current working directory.");
    cJSON_AddItemToArray(arr, mk_tool("list_dir",
        "List files and subdirectories in a directory (non-recursive).",
        p, (const char*[]){NULL}));

    p = cJSON_CreateObject();
    prop(p, "pattern", "string", g_cfg.index
        ? "Regular expression (grep -E syntax), or symbol name for mode=\"impact\", or \"from->to\" for mode=\"trace\"."
        : "Regular expression (grep -E syntax) to search for.");
    prop(p, "path", "string", "File or directory to search recursively. Defaults to the current working directory.");
    prop(p, "include", "string", "Optional glob to restrict files, e.g. \"*.c\" or \"*.py\".");
    if (g_cfg.index) {
        cJSON *gm = prop(p, "mode", "string", "Output mode: \"matches\" (default — use for normal/symbol lookups), \"count\" (only for broad frequency sweeps), \"files\" (only when matches would be huge), \"impact\" (transitive callers & affected files for a symbol name in pattern via call graph; ignores path/include), or \"trace\" (multi-hop call path for \"from->to\" in pattern via call graph; ignores path/include).");
        cJSON *gme = cJSON_AddArrayToObject(gm, "enum");
        cJSON_AddItemToArray(gme, cJSON_CreateString("matches"));
        cJSON_AddItemToArray(gme, cJSON_CreateString("count"));
        cJSON_AddItemToArray(gme, cJSON_CreateString("files"));
        cJSON_AddItemToArray(gme, cJSON_CreateString("impact"));
        cJSON_AddItemToArray(gme, cJSON_CreateString("trace"));
        cJSON_AddItemToArray(arr, mk_tool("grep",
            "Search file contents recursively with a regular expression, or query the call graph. Use mode=\"matches\" (default, path:line:text with symbol annotations) for normal/symbol lookups, mode=\"count\" only for broad frequency sweeps, mode=\"files\" only when matches would be huge, mode=\"impact\" (pattern=\"sym\") for transitive callers & affected files, or mode=\"trace\" (pattern=\"from->to\") for multi-hop call paths. Output is capped at 300 lines / 32 KB, so narrow the pattern, path or include glob rather than grepping broadly.",
            p, (const char*[]){"pattern", NULL}));
    } else {
        cJSON_AddItemToArray(arr, mk_tool("grep",
            "Search file contents recursively with a regular expression. Output is capped at 300 lines / 32 KB, so narrow the pattern, path or include glob rather than grepping broadly.",
            p, (const char*[]){"pattern", NULL}));
    }

    p = cJSON_CreateObject();
    prop(p, "command", "string", "The shell command to run (executed with /bin/sh -c). Use it for git, build tools, tests, package managers, find, etc.");
    prop(p, "timeout", "integer", "Optional timeout in seconds (default 120, max 600). Not used for a background command.");
    prop(p, "run_in_background", "boolean", "Start the command and return at once, for a long-running one (a dev server, a watch). Read it with bash_job.");
    cJSON_AddItemToArray(arr, mk_tool("bash",
        "Run a shell command in the working directory and return its combined stdout/stderr and exit code. Use for git operations, running builds/tests, installing packages, and anything the other tools do not cover. Avoid interactive commands. Output is capped at 32 KB (head and tail are kept), so filter or paginate noisy commands (| tail, | head, -q flags).",
        p, (const char*[]){"command", NULL}));

    if (g_cfg.web) {
        p = cJSON_CreateObject();
        prop(p, "url", "string", "Absolute http:// or https:// URL.");
        prop(p, "offset", "integer", "1-based line of the text to start at (for paging). Default 1.");
        prop(p, "timeout", "integer", "Seconds (default 30, max 120).");
        cJSON_AddItemToArray(arr, mk_tool("web_fetch",
            "Read a web page as text: markup, scripts and styling stripped, code samples kept. At most 24 KB per call — the page is paged, not truncated, so use offset for the rest.",
            p, (const char*[]){"url", NULL}));

        p = cJSON_CreateObject();
        prop(p, "query", "string", "A few precise words: the project, its version, and the exact symbol, option or error.");
        prop(p, "max_results", "integer", "Default 8, max 20.");
        cJSON_AddItemToArray(arr, mk_tool("web_search",
            "Find documentation when you do not know its URL. Returns title, URL and snippet per result; the snippets are not the docs — web_fetch the best one, preferring the project's own domain over blogs and Q&A sites.",
            p, (const char*[]){"query", NULL}));
    }

    p = cJSON_CreateObject();
    prop(p, "job", "string", "The job's id, as bash printed it (e.g. bg1).");
    cJSON *ap = prop(p, "action", "string", "output: what it printed since the last read, and whether it runs; kill: stop it.");
    cJSON *ae = cJSON_AddArrayToObject(ap, "enum");
    cJSON_AddItemToArray(ae, cJSON_CreateString("output")); cJSON_AddItemToArray(ae, cJSON_CreateString("kill"));
    cJSON_AddItemToArray(arr, mk_tool("bash_job",
        "Read the output of a background command that bash started (action output), or stop it (action kill). Each read gives what was printed since the last one.",
        p, (const char*[]){"job", "action", NULL}));

    p = cJSON_CreateObject();
    cJSON *ts = cJSON_AddObjectToObject(p, "todos");
    cJSON_AddStringToObject(ts, "type", "array");
    cJSON_AddStringToObject(ts, "description", "The whole task list, in order: every task, not only the changed ones. An empty array clears it.");
    cJSON *it = cJSON_AddObjectToObject(ts, "items");
    cJSON_AddStringToObject(it, "type", "object");
    cJSON *ip = cJSON_AddObjectToObject(it, "properties");
    prop(ip, "content", "string", "What the task is, in a few words.");
    cJSON *sp = prop(ip, "status", "string", "pending, in_progress (at most one) or completed.");
    cJSON *en = cJSON_AddArrayToObject(sp, "enum");
    cJSON_AddItemToArray(en, cJSON_CreateString("pending")); cJSON_AddItemToArray(en, cJSON_CreateString("in_progress")); cJSON_AddItemToArray(en, cJSON_CreateString("completed"));
    cJSON *rq = cJSON_AddArrayToObject(it, "required");
    cJSON_AddItemToArray(rq, cJSON_CreateString("content")); cJSON_AddItemToArray(rq, cJSON_CreateString("status"));
    cJSON_AddItemToArray(arr, mk_tool("todo_write",
        "Keep a visible task list for the work of this request. Send the whole list each time, with each task's status updated. Use it for work of three or more steps; skip it for a single change or a question.",
        p, (const char*[]){"todos", NULL}));

    p = cJSON_CreateObject();
    cJSON_AddItemToArray(arr, mk_tool("exit",
        "End the program once you have replied. Call it only when the user has said they are finished and want to leave (\"exit\", \"bye\", \"that's all\"): reply with a short goodbye first, in the same turn. Never call it to end a task.",
        p, (const char*[]){NULL}));

    p = cJSON_CreateObject();
    prop(p, "description", "string", "A short (3-6 word) label for what the sub-agent does, shown to the user.");
    prop(p, "agent", "string", "The name of a sub-agent defined for this project (listed in the system prompt): it runs with its own role and tools. Omit for a general sub-agent.");
    prop(p, "prompt", "string", "The complete task for the sub-agent. It starts with a fresh context and sees nothing of this conversation, so include every relevant detail: what to look for, where, and exactly what to report back.");
    cJSON *iso = prop(p, "isolation", "string", "Optional. worktree: the sub-agent changes files. It works in a git copy of the project (the files as they are now, uncommitted ones included; no build output or installed dependencies) with write_file and edit_file, and what it changed is applied to the working tree when it reports — kept as a git branch instead when it does not fit. Omit for research, which stays read-only.");
    cJSON *ien = cJSON_AddArrayToObject(iso, "enum"); cJSON_AddItemToArray(ien, cJSON_CreateString("worktree"));
    prop(p, "skills", "string", "Optional. Names of skills (the ones listed in the system prompt, with or without the leading /), comma separated: the sub-agent is given their full instructions. Use it when a skill describes how this task is done.");
    sbuf td; sb_init(&td);
    sb_puts(&td, "Delegate a self-contained research or exploration task to a sub-agent with its own fresh context. It can read files, list directories, grep and run read-only shell commands, but cannot modify files, and returns a text report — unless isolation is worktree: then it makes a change in a copy of its own, which is applied when it reports. "
                 "Use it for broad searches or investigations whose intermediate output would clutter your context (\"find every place X is handled and summarise\", \"figure out how the build works\"), not for simple one-file lookups.");
    if (g_cfg.parallel_tasks) {
        sb_puts(&td, " Parallel sub-agents are on: several task calls in ONE reply run at the same time (when no other tool is called in that reply), so split an investigation into independent tasks, each with its own complete prompt, and send them together. ");
        parallel_advice(&td);
        sb_puts(&td, " A change that falls into independent parts can be split the same way: give each part a task with isolation=worktree; each works in a copy of its own, and the changes are applied one after another, in the order you asked, when they are all done (one that no longer fits is kept as a branch, and its result says so). Do not split work that edits the same lines.");
    }
    cJSON_AddItemToArray(arr, mk_tool("task", td.data, p, (const char*[]){"description", "prompt", NULL}));
    sb_free(&td);

    if (g_cfg.advisor) {   /* only with /advisor MODEL: a tool that always fails is worse than none */
        p = cJSON_CreateObject();
        prop(p, "question", "string", "Optional. What you most want to know, in a sentence or two: your plan, the decision you face, or the error you cannot explain — and what you already tried. The advisor reads the whole conversation by itself, so do not repeat it.");
        cJSON_AddItemToArray(arr, mk_tool("advisor",
            "Consult the advisor: a stronger but much slower model that is shown this whole conversation — the request, every tool call you made and every result — and tells you how to proceed. It has no tools and cannot read files, so read the relevant code before you ask. "
            "Use it for the hard parts: before you commit to an approach for a non-trivial change (explore first, then ask, then edit), when an error has survived two attempts to fix it or a result makes no sense, and before you call a difficult task done. "
            "Do not use it for what a tool call can tell you.",   /* how often it may is in the system prompt: the tool list stays the same whatever the guidance */
            p, (const char*[]){NULL}));
    }
    return arr;
}

/* ---------- helpers ---------- */
static const char *jstr(cJSON *o, const char *k, const char *dflt) {
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsString(v) && v->valuestring) return v->valuestring;
    if (cJSON_IsNumber(v)) {
        static char nb[8][64];
        static unsigned ni = 0;
        char *b = nb[ni++ & 7];
        snprintf(b, 64, "%g", v->valuedouble);
        return b;
    }
    return dflt;
}
static int jint(cJSON *o, const char *k, int dflt) {
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsNumber(v)) {
        double d = v->valuedouble;
        if (!(d >= (double)INT_MIN && d <= (double)INT_MAX)) return dflt;
        return (int)d;
    }
    if (cJSON_IsString(v) && v->valuestring && isdigit((unsigned char)v->valuestring[0])) return atoi(v->valuestring);
    return dflt;
}
static bool jbool(cJSON *o, const char *k, bool dflt) {
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v);
    if (cJSON_IsString(v) && v->valuestring) return !strcasecmp(v->valuestring, "true");
    return dflt;
}

/* Truncate a big output keeping head and tail. */
static void cap_output(sbuf *b, size_t cap) {
    if (b->len <= cap) return;
    size_t head = utf8_cut(b->data, b->len, cap * 2 / 3), tail = cap - cap * 2 / 3;
    const char *t = b->data + b->len - tail;   /* the tail starts on a character too */
    while (tail && ((unsigned char)*t & 0xC0) == 0x80) { t++; tail--; }
    sbuf n; sb_init(&n);
    sb_append(&n, b->data, head);
    sb_printf(&n, "\n\n[... output truncated: %zu bytes omitted ...]\n\n", b->len - head - tail);
    sb_append(&n, t, tail);
    sb_free(b);
    *b = n;
}

/* Print a few lines of text with a prefix, coloured, for previews. `lang` (a file's extension, or NULL) colours
 * the code in it, as the replies' code blocks are; a line too long to fit is shown plain, as it always was. */
static void preview_lines(const char *text, int max_lines, const char *color, const char *lang) {
    int lines = 0, total = 0;
    for (const char *p = text; *p; p++) if (*p == '\n') total++;
    if (*text && text[strlen(text)-1] != '\n') total++;
    const char *p = text;
    size_t w = (size_t)term_width(); w = w > 8 ? w - 4 : 4;   /* 2 indent + room for the ellipsis */
    while (*p && lines < max_lines) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        sbuf pl; sb_init(&pl);
        sb_put_clean(&pl, p, n, SAN_CTRL_SPACE | SAN_SHOW_CTRL);
        const char *ps = pl.data ? pl.data : "";
        size_t pn = pl.len;
        if (lang && pn <= w) {
            sbuf h; sb_init(&h);
            highlight_line(lang, ps, &h, color);   /* the line as it is, with the code's colours */
            printf("  %s%s" C_RESET "\n", color, h.data ? h.data : "");
            sb_free(&h);
        } else printf("  %s%.*s%s" C_RESET "\n", color, (int)(pn > w ? w : pn), ps, pn > w ? "…" : "");
        sb_free(&pl);
        lines++;
        if (!e) break;
        p = e + 1;
    }
    if (total > lines) printf("  " C_DIM "… (%d more lines)" C_RESET "\n", total - lines);
}

/* a file's content folded away (a write that runs unasked): the head is the first line and how many more there are, the
 * body opens with a click, as a command's does (term_fold_begin); without folds it is the first lines, as preview_lines */
static void preview_folded(const char *text, const char *lang) {
    int total = 0;
    for (const char *p = text; *p; p++) if (*p == '\n') total++;
    if (text && *text && text[strlen(text) - 1] != '\n') total++;   /* a last line with no newline is a line too */
    if (total <= 1) { preview_lines(text, 12, C_GREEN, lang); return; }
    size_t first = strcspn(text, "\n");
    sbuf hp; sb_init(&hp);
    sb_put_clean(&hp, text, first > 200 ? 200 : first, SAN_CTRL_SPACE);
    char line[512]; snprintf(line, sizeof line, "  " C_DIM TERM_FOLD_CLOSED " %s" C_RESET C_DIM "  (+%d lines)" C_RESET, hp.data ? hp.data : "", total - 1);
    sb_free(&hp);
    if (term_fold_begin(line)) { preview_lines(text, total, C_GREEN, lang); term_fold_end(); }
    else preview_lines(text, 12, C_GREEN, lang);
}

enum { CONF_EDIT = CONF_EDIT_K, CONF_BASH = CONF_BASH_K, CONF_FETCH = CONF_FETCH_K, CONF_MCP = CONF_MCP_K };
/* Would confirm() ask? The same early returns, without the output: a command that will be asked
 * about is never folded away (the user approves what they can see). Keep in step with confirm_body(). */
static bool *always_here(bool *f) {   /* inside a copy, an "always" is the copy's (see g_copy_write); one the user gave the main agent holds there too */
    if (!g_tool_root || !f || *f) return f;
    return f == &g_always_write ? &g_copy_write : f == &g_always_edit ? &g_copy_edit : f == &g_always_bash ? &g_copy_bash
         : f == &g_always_fetch ? &g_copy_fetch : f == &g_always_mcp ? &g_copy_mcp : f;
}
static bool confirm_will_ask(int kind, bool *always_flag, const char *cmd) {
    if (tools_no_confirm) return false;
    always_flag = always_here(always_flag);
    const char *rule;
    int v = perm_verdict(kind, cmd, &rule);
    if (v == VERDICT_DENY) return false;
    if (v == VERDICT_ASK) return g_cfg.interactive;
    if (always_flag && *always_flag) return false;
    if (YOLO() || (kind == CONF_EDIT && g_cfg.mode == MODE_ACCEPT_EDITS)) return false;
    if (kind == CONF_EDIT && g_cfg.mode == MODE_PLAN) return false;
    if (v == VERDICT_ALLOW) return false;
    return g_cfg.interactive;
}
/* Confirmation prompt. Returns 1 allow, 0 deny. On deny, *reason may be set (malloc'd).
 * kind: CONF_EDIT for write/edit, CONF_BASH for shell commands, CONF_FETCH for web_fetch;
 * `cmd` is the shell command or the URL, or for an edit the path (matched against the project's rules). */
static int confirm_body(const char *what, int kind, bool *always_flag, const char *target, char **reason) {
    *reason = NULL;
    if (tools_no_confirm) return 1;   /* the user's own !cmd: the rules guard the model, not the user */
    const char *rule;
    int v = perm_verdict(kind, target, &rule);
    if (v == VERDICT_DENY) {   /* in every mode, and whatever was approved before */
        char msg[200]; snprintf(msg, sizeof msg, "%s", rule);
        printf("  " C_YELLOW "%s" C_RESET " " C_RED "denied (project rule: %s)" C_RESET "\n", what, msg);
        char r[480]; snprintf(r, sizeof r, "blocked by a project rule (%s): do not retry this action or a variant of it; do the job another way, or say what is needed.", msg);
        *reason = xstrdup(r);
        return 0;
    }
    if (v == VERDICT_ASK) {   /* asked in every mode, and never remembered: the rule would win over any saved allow */
        if (!g_cfg.interactive) {
            printf("  " C_YELLOW "%s" C_RESET " " C_RED "denied (project rule asks, and there is no one to ask)" C_RESET "\n", what);
            char r[480]; snprintf(r, sizeof r, "a project rule (%.200s) asks the user before this, and no one can be asked now. Do not do it; say what is needed.", rule);
            *reason = xstrdup(r);
            return 0;
        }
        term_confirm_quiet = kind == CONF_BASH;
        int r = term_confirm(what, "Yes, this once (a project rule asks each time)", NULL, reason);
        term_confirm_quiet = false;
        return r > 0;
    }
    if (always_flag && *always_flag) return 1;
    if (YOLO() || (kind == CONF_EDIT && g_cfg.mode == MODE_ACCEPT_EDITS)) {
        if (g_cfg.interactive && kind != CONF_BASH && !g_tool_quiet) printf("  " C_YELLOW "%s" C_RESET "  " C_DIM "auto-approved (%s mode)" C_RESET "\n", what, mode_name(g_cfg.mode));
        return 1;
    }
    if (kind == CONF_EDIT && g_cfg.mode == MODE_PLAN) {
        printf("  " C_YELLOW "%s" C_RESET " " C_RED "denied (plan mode is read-only)" C_RESET "\n", what);
        *reason = xstrdup("corbienest is in plan mode (read-only): do not modify files. Present your plan as text; the user will switch modes (shift+tab) when they want it implemented.");
        return 0;
    }
    if (v == VERDICT_ALLOW) {
        if (kind != CONF_BASH) printf("  " C_YELLOW "%s" C_RESET "  " C_DIM "auto-approved (project rule: %s)" C_RESET "\n", what, rule);
        return 1;
    }
    if (!g_cfg.interactive) {
        printf("  " C_YELLOW "%s" C_RESET " " C_RED "denied (non-interactive; use --yolo or --mode to allow)" C_RESET "\n", what);
        *reason = xstrdup("corbienest is running non-interactively and cannot ask for confirmation. Continue without this action.");
        return 0;
    }
    const char *always = kind == CONF_BASH  ? "Yes, and don't ask again for shell commands this session"
                       : kind == CONF_MCP ? "Yes, and don't ask again for this server's tools this session"
                       : kind == CONF_FETCH ? "Yes, and don't ask again for web fetches this session"
                                            : "Yes, and don't ask again for file edits this session";
    char newrule[256] = "", plabel[320] = "";
    if (kind == CONF_BASH) { bash_rule_for(target, newrule, sizeof newrule); if (newrule[0]) snprintf(plabel, sizeof plabel, "Yes, and always allow `%s …` in this project", newrule + 5); }
    else if (kind == CONF_MCP) { snprintf(newrule, sizeof newrule, "mcp %s", target); snprintf(plabel, sizeof plabel, "Yes, and always allow %s in this project", target); }
    else if (kind == CONF_FETCH) { fetch_rule_for(target, newrule, sizeof newrule); if (newrule[0]) snprintf(plabel, sizeof plabel, "Yes, and always allow fetching from %s in this project", newrule + 6); }
    else { snprintf(newrule, sizeof newrule, "edit"); snprintf(plabel, sizeof plabel, "Yes, and always allow file edits in this project"); }
    term_confirm_quiet = kind == CONF_BASH;
    int r = term_confirm(what, always, newrule[0] ? plabel : NULL, reason);
    term_confirm_quiet = false;
    if (r == 2 && always_flag) *always_flag = true;
    if (r == 3 && newrule[0]) { tools_permissions_add(newrule); printf("  " C_DIM "saved to %s: %s" C_RESET "\n", perm_path(), newrule); }
    return r > 0;
}
static int confirm(const char *what, int kind, bool *always_flag, const char *cmd, char **reason) {
    sbuf w; sb_init(&w);
    if (g_tool_who) sb_printf(&w, "[%s] %s", g_tool_who, what);   /* a sub-agent asks: the question says which */
    int r = confirm_body(g_tool_who ? w.data : what, kind, always_here(always_flag), cmd, reason);
    sb_free(&w);
    return r;
}

/* ---------- read_file ---------- */
static const rf_cache_ent *rf_cache_find(const char *realp, int offset, int limit,
                                         bool has_offset, bool has_limit,
                                         time_t mtime, off_t size) {
    for (int i = 0; i < RF_CACHE_MAX; i++) {
        const rf_cache_ent *e = &g_rf_cache[i];
        if (!e->used) continue;
        if (e->offset == offset && e->limit == limit &&
            e->has_offset == has_offset && e->has_limit == has_limit &&
            e->mtime == mtime && e->size == size &&
            strcmp(e->path, realp) == 0)
            return e;
    }
    return NULL;
}

static const rf_cache_ent *rf_cache_find_contained(const char *realp, int req_from, int req_to,
                                                   time_t mtime, off_t size) {
    if (req_from < 1 || req_to < req_from) return NULL;
    long long req_lines = (long long)req_to - (long long)req_from + 1;
    for (int i = 0; i < RF_CACHE_MAX; i++) {
        const rf_cache_ent *e = &g_rf_cache[i];
        if (!e->used || e->is_outline || e->out_bytes < 1024) continue;
        if (e->mtime == mtime && e->size == size &&
            e->line_from <= req_from && req_to <= e->line_to &&
            strcmp(e->path, realp) == 0) {
            long long sup_lines = (long long)e->line_to - (long long)e->line_from + 1;
            /* Avoid replacing a tiny 2-3 line peek with a ~200-byte "already read" stub */
            if (req_lines < 12 && req_lines * 2 < sup_lines) continue;
            return e;
        }
    }
    return NULL;
}

static void rf_cache_put(const char *realp, int offset, int limit,
                         bool has_offset, bool has_limit,
                         time_t mtime, off_t size,
                         int line_from, int line_to, size_t out_bytes, bool is_outline) {
    if (out_bytes < 1024) return;   /* tiny reads are cheap; dedup >=1 KB responses */
    rf_cache_ent *e = NULL;
    for (int i = 0; i < RF_CACHE_MAX; i++) {
        if (g_rf_cache[i].used &&
            g_rf_cache[i].offset == offset && g_rf_cache[i].limit == limit &&
            g_rf_cache[i].has_offset == has_offset && g_rf_cache[i].has_limit == has_limit &&
            strcmp(g_rf_cache[i].path, realp) == 0) {
            e = &g_rf_cache[i];
            break;
        }
    }
    if (!e) {
        e = &g_rf_cache[g_rf_cache_next % RF_CACHE_MAX];
        g_rf_cache_next = (g_rf_cache_next + 1) % RF_CACHE_MAX;
    }
    if (e) {
        int slot = (int)(e - g_rf_cache);
        memset(e, 0, sizeof *e);
        rf_norm_path(realp, e->path);
        e->offset = offset;
        e->limit = limit;
        e->has_offset = has_offset;
        e->has_limit = has_limit;
        e->mtime = mtime;
        e->size = size;
        e->line_from = line_from;
        e->line_to = line_to;
        e->out_bytes = out_bytes;
        e->is_outline = is_outline;
        e->used = true;
        g_rf_cache_last = slot;
    }
}

static tool_status t_read_file(cJSON *args, sbuf *out) {
    g_rf_cache_last = -1;
    const char *path = jstr(args, "path", NULL);
    if (!path) { sb_puts(out, "error: missing 'path'"); return TOOL_ERROR; }
    char *p = tool_path(path);
    if (is_dir(p)) { sb_printf(out, "error: %s is a directory (use list_dir)", path); free(p); return TOOL_ERROR; }
    const char *symbol = jstr(args, "symbol", NULL);
    while (symbol && (*symbol == ' ' || *symbol == '\t')) symbol++;
    bool has_symbol = (symbol && *symbol);
    bool has_offset = cJSON_GetObjectItemCaseSensitive(args, "offset") != NULL;
    bool has_limit  = cJSON_GetObjectItemCaseSensitive(args, "limit") != NULL;
    int offset = jint(args, "offset", 1), limit = jint(args, "limit", 0);
    if (offset < 1) offset = 1;

    /* Symbol-filtered reads require the repository index and bypass rf_cache so they never alias whole-file/offset entries. */
    if (has_symbol) {
        if (!g_cfg.index) {
            sb_puts(out, "error: read_file 'symbol' requires the repository index (/index on to enable)");
            free(p);
            return TOOL_ERROR;
        }
        size_t len = 0;
        char *d = read_whole_file(p, &len, READ_FILE_MAX);
        if (!d) { sb_printf(out, "error: cannot read %s: %s", path, strerror(errno)); free(p); return TOOL_ERROR; }
        if (memchr(d, 0, len)) { sb_printf(out, "error: %s appears to be a binary file", path); free(d); free(p); return TOOL_ERROR; }
        enum { READ_SYMBOL_CAP = 8192 };
        char *slices = idx_read_symbols(path, d, len, symbol, 0, READ_SYMBOL_CAP);
        free(d); free(p);
        if (slices) {
            sb_puts(out, slices);
            if (len >= READ_FILE_MAX)
                sb_printf(out, "\n[file is larger than %d MB; only the beginning was read]\n", READ_FILE_MAX / (1024 * 1024));
            free(slices);
            return TOOL_OK;
        }
        sb_printf(out, "error: no symbols extracted from %s (unsupported language or no symbols found) — use offset/limit or grep to inspect.", path);
        if (len >= READ_FILE_MAX)
            sb_printf(out, " [file is larger than %d MB; only the beginning was read]", READ_FILE_MAX / (1024 * 1024));
        return TOOL_ERROR;
    }

    /* Session read_file deduplication (when index is on and enabled for this conversation): avoid
     * re-injecting identical unmodified >=1 KB outlines/slices or contained sub-ranges into context;
     * invalidated per-path on write/edit, cleared on bash/compaction/elision. */
    char realp[PATH_MAX] = "";
    struct stat rf_st;
    bool have_rf_st = false;
    if (g_cfg.index && g_rf_cache_enabled && stat(p, &rf_st) == 0 && S_ISREG(rf_st.st_mode)) {
        have_rf_st = true;
        rf_norm_path(p, realp);
        const rf_cache_ent *hit = rf_cache_find(realp, offset, limit, has_offset, has_limit,
                                                rf_st.st_mtime, rf_st.st_size);
        if (hit) {
            if (hit->is_outline) {
                sb_printf(out, "[already read earlier in this session and unchanged: outline of %s (%zu bytes) — refer to the outline above and pass symbol=\"...\" or offset/limit to inspect specific symbols]\n",
                          path, hit->out_bytes);
            } else {
                sb_printf(out, "[already read earlier in this session and unchanged: %s lines %d-%d (%zu bytes) — refer to the previous read_file output above or pass a different offset/limit]\n",
                          path, hit->line_from, hit->line_to, hit->out_bytes);
            }
            free(p);
            return TOOL_OK;
        }
        if ((has_offset || has_limit) && limit > 0) {
            int req_to = limit > INT_MAX - offset ? INT_MAX : offset + limit - 1;
            const rf_cache_ent *sup = rf_cache_find_contained(realp, offset, req_to,
                                                              rf_st.st_mtime, rf_st.st_size);
            if (sup) {
                sb_printf(out, "[already read earlier in this session and unchanged: %s lines %d-%d are inside previously read lines %d-%d (%zu bytes) — refer to the previous read_file output above]\n",
                          path, offset, req_to, sup->line_from, sup->line_to, sup->out_bytes);
                free(p);
                return TOOL_OK;
            }
        }
    }

    size_t len = 0;
    char *d = read_whole_file(p, &len, READ_FILE_MAX);
    if (!d) { sb_printf(out, "error: cannot read %s: %s", path, strerror(errno)); free(p); return TOOL_ERROR; }
    /* binary check (scan whole buffer, matching edit_file) */
    if (memchr(d, 0, len)) { sb_printf(out, "error: %s appears to be a binary file", path); free(d); free(p); return TOOL_ERROR; }

    int total_lines = 0;
    if (g_cfg.index) {
        for (size_t i = 0; i < len; i++) if (d[i] == '\n') total_lines++;
        if (len > 0 && d[len - 1] != '\n') total_lines++;
    }

    /* Smart read_file (when index is on and no offset/limit was requested): only for genuinely huge code files
     * (>800 lines, where raw read_file would dump 30-64 KB or truncate), return lines 1-80 + a compact structural
     * symbol outline with exact Lstart-Lend ranges. Normal files (<=800L) and explicit offset/limit read verbatim. */
    if (g_cfg.index && !has_offset && !has_limit && total_lines > 800) {
        int nsyms = 0;
        char *outline = idx_file_outline(path, d, len, 400, &nsyms);
        if (outline) {
            size_t start_o = out->len;
            int ln = 0;
            const char *s = d, *end = d + len;
            while (s < end && ln < 80) {
                const char *e = memchr(s, '\n', (size_t)(end - s));
                size_t n = e ? (size_t)(e - s) : (size_t)(end - s);
                ln++;
                sb_printf(out, "%6d| ", ln);
                sb_append(out, s, n);
                sb_putc(out, '\n');
                if (!e) break;
                s = e + 1;
            }
            sb_printf(out, "\n[outline of %s (%d lines, %d symbols) — call read_file(path, symbol=\"name1,name2\") or read_file(path, offset=START, limit=LEN) to inspect symbol bodies before asserting behavior]:\n",
                      path, total_lines, nsyms);
            sb_puts(out, outline);
            if (have_rf_st)
                rf_cache_put(realp, offset, limit, has_offset, has_limit,
                             rf_st.st_mtime, rf_st.st_size, 1, total_lines, out->len - start_o, true);
            free(outline);
            free(d); free(p);
            return TOOL_OK;
        }
        /* Huge non-code/lock/data file (>800L, no structural symbols): cap un-ranged read to
         * first 160 lines / 12 KB instead of dumping 64 KB of package-lock/Cargo.lock/JSON. */
        int ln = 0;
        size_t start_o = out->len;
        const char *s = d, *end = d + len;
        while (s < end && ln < 160) {
            const char *e = memchr(s, '\n', (size_t)(end - s));
            size_t n = e ? (size_t)(e - s) : (size_t)(end - s);
            if (ln > 0 && out->len - start_o + n > 12 * 1024) break;
            ln++;
            sb_printf(out, "%6d| ", ln);
            sb_append(out, s, n);
            sb_putc(out, '\n');
            if (!e) break;
            s = e + 1;
        }
        sb_printf(out, "\n[large non-code file %s (%d lines, %zu KB) — showing lines 1-%d; use grep(pattern, path=...) or read_file(path, offset=%d, limit=...) to inspect further]\n",
                  path, total_lines, (len + 512) / 1024, ln, ln + 1);
        if (have_rf_st)
            rf_cache_put(realp, offset, limit, has_offset, has_limit,
                         rf_st.st_mtime, rf_st.st_size, 1, ln, out->len - start_o, false);
        free(d); free(p);
        return TOOL_OK;
    }

    bool explicit_limit = limit > 0;
    int eff_limit = limit;
    if (!explicit_limit) {
        /* When index is on and offset is given without limit on a large remaining range (>320L),
         * default to a focused 250-line window instead of dumping 2000 lines / 64 KB. */
        if (g_cfg.index && has_offset && total_lines - offset + 1 > 320) eff_limit = 250;
        else eff_limit = READ_LINES;
    }
    if (have_rf_st && offset <= total_lines && (has_offset || has_limit)) {
        int eff_to = eff_limit > INT_MAX - offset ? INT_MAX : offset + eff_limit - 1;
        if (eff_to > total_lines) eff_to = total_lines;
        const rf_cache_ent *sup = rf_cache_find_contained(realp, offset, eff_to,
                                                          rf_st.st_mtime, rf_st.st_size);
        if (sup) {
            sb_printf(out, "[already read earlier in this session and unchanged: %s lines %d-%d are inside previously read lines %d-%d (%zu bytes) — refer to the previous read_file output above]\n",
                      path, offset, eff_to, sup->line_from, sup->line_to, sup->out_bytes);
            free(d); free(p);
            return TOOL_OK;
        }
    }
    int lineno = 0, emitted = 0;
    bool capped = false;   /* stopped early: default line limit or byte cap reached with more of the file left */
    size_t start = out->len;
    const char *s = d, *end = d + len;
    while (s < end) {
        const char *e = memchr(s, '\n', (size_t)(end - s));
        size_t n = e ? (size_t)(e - s) : (size_t)(end - s);
        lineno++;
        if (lineno >= offset) {
            if (emitted >= eff_limit) { capped = !explicit_limit; break; }   /* the model asked for exactly this many */
            if (emitted > 0 && out->len - start + n > READ_CAP) { capped = true; break; }
            sb_printf(out, "%6d| ", lineno);
            sb_append(out, s, n);
            sb_putc(out, '\n');
            emitted++;
        }
        if (!e) break;
        s = e + 1;
    }
    if (emitted == 0) sb_printf(out, "(no lines in range; file has %d lines)\n", lineno);
    else if (capped) sb_printf(out, "\n[showing lines %d-%d; more follows: call read_file again with offset=%d]\n", offset, lineno - 1, lineno);
    else if (len >= READ_FILE_MAX) sb_printf(out, "\n[file is larger than %d MB; only the beginning was read]\n", READ_FILE_MAX / (1024 * 1024));
    if (have_rf_st && emitted > 0)
        rf_cache_put(realp, offset, limit, has_offset, has_limit,
                     rf_st.st_mtime, rf_st.st_size, offset, offset + emitted - 1, out->len - start, false);
    free(d); free(p);
    return TOOL_OK;
}

/* ---------- write_file ---------- */
static tool_status t_write_file(cJSON *args, sbuf *out) {
    const char *path = jstr(args, "path", NULL);
    const char *content = jstr(args, "content", NULL);
    if (!path || !content) { sb_puts(out, "error: need 'path' and 'content'"); return TOOL_ERROR; }
    char *p = tool_path(path);
    if (path_refused(p, path, "write", out)) { free(p); return TOOL_ERROR; }
    bool exists = is_file(p);
    /* /config write hide: no header and no preview, unless the user is about to be asked (they approve what they see) */
    bool asked = confirm_will_ask(CONF_EDIT, &g_always_write, p);
    bool show_prev = (g_cfg.show_write && !g_tool_quiet) || asked;
    if (show_prev) printf("  " C_DIM "%s %s (%zu bytes)" C_RESET "\n", exists ? "overwrite" : "create", path, strlen(content));
    const char *dot = strrchr(path, '.'), *slash = strrchr(path, '/');
    const char *lang = dot && (!slash || dot > slash) ? dot + 1 : NULL;
    /* A write the user is asked about shows its first lines as before: they approve what they see. A write that
     * goes through without a question is folded like a command that runs unasked (the head says how much). */
    if (!show_prev) {}
    else if (!asked) preview_folded(content, lang);
    else preview_lines(content, 12, C_GREEN, lang);
    struct stat pst;
    bool was_symlink = (lstat(p, &pst) == 0 && S_ISLNK(pst.st_mode));
    char *reason = NULL;
    if (!confirm(exists ? "Overwrite this file?" : "Create this file?", CONF_EDIT, &g_always_write, p, &reason)) {
        sb_printf(out, "User denied writing %s.%s%s", path, reason ? " Reason: " : "", reason ? reason : "");
        free(reason); free(p); return TOOL_DENIED;
    }
    /* mkdir parents */
    char *dir = xstrdup(p); char *sl = strrchr(dir, '/');
    if (sl && sl != dir) { *sl = 0; mkdir_p(dir); }
    free(dir);
    ckpt_save(p);
    /* Inside an isolated copy (g_tool_root), always refuse following symlinks so writes cannot escape the copy. */
    if (write_file_checked(p, content, strlen(content), g_tool_root != NULL || !was_symlink) != 0) {
        sb_printf(out, "error: cannot write %s: %s", path, (g_tool_root && errno == ELOOP) ? "refusing to write through a symlink inside an isolated copy" : strerror(errno));
        free(p); return TOOL_ERROR;
    }
    tools_read_cache_evict(p);
    if (g_tools_idx && !g_tool_root) repo_index_mark_dirty(g_tools_idx, p);
    int lines = 0; for (const char *c = content; *c; c++) if (*c == '\n') lines++;
    sb_printf(out, "Wrote %zu bytes (%d lines) to %s", strlen(content), lines, path);
    if (g_tool_root && tools_copy_wrote) tools_copy_wrote(p);
    free(p);
    return TOOL_OK;
}

/* ---------- edit_file ---------- */
static int count_occ(const char *hay, const char *needle) {
    int c = 0; size_t nl = strlen(needle);
    if (!nl) return 0;
    for (const char *p = hay; (p = strstr(p, needle)); p += nl) c++;
    return c;
}
static tool_status t_edit_file(cJSON *args, sbuf *out) {
    const char *path = jstr(args, "path", NULL);
    const char *olds = jstr(args, "old_string", NULL);
    const char *news = jstr(args, "new_string", NULL);
    bool all = jbool(args, "replace_all", false);
    if (!path || !olds || !news) { sb_puts(out, "error: need 'path', 'old_string' and 'new_string'"); return TOOL_ERROR; }
    if (!*olds) { sb_puts(out, "error: old_string must not be empty (use write_file to create files)"); return TOOL_ERROR; }
    char *p = tool_path(path);
    if (path_refused(p, path, "edit", out)) { free(p); return TOOL_ERROR; }
    size_t len; char *d = read_whole_file(p, &len, 0);
    if (!d) { sb_printf(out, "error: cannot read %s: %s", path, strerror(errno)); free(p); return TOOL_ERROR; }
    if (memchr(d, 0, len)) { sb_printf(out, "error: %s contains NUL bytes (binary); edit_file works on text files", path); free(d); free(p); return TOOL_ERROR; }
    int occ = count_occ(d, olds);
    if (occ == 0) { sb_printf(out, "error: old_string not found in %s. Re-read the file and match the text exactly (whitespace matters).", path); free(d); free(p); return TOOL_ERROR; }
    if (occ > 1 && !all) { sb_printf(out, "error: old_string occurs %d times in %s; include more surrounding context to make it unique, or set replace_all=true.", occ, path); free(d); free(p); return TOOL_ERROR; }
    /* build result */
    sbuf nb; sb_init(&nb);
    size_t ol = strlen(olds);
    const char *s = d;
    for (;;) {
        const char *m = strstr(s, olds);
        if (!m) { sb_puts(&nb, s); break; }
        sb_append(&nb, s, (size_t)(m - s));
        sb_puts(&nb, news);
        s = m + ol;
        if (!all) { sb_puts(&nb, s); break; }
    }
    /* /config edit hide: no diff in the transcript, unless the user is about to be asked (they approve what they see) */
    bool show_diff = (g_cfg.show_edit && !g_tool_quiet) || confirm_will_ask(CONF_EDIT, &g_always_edit, p);
    if (show_diff) printf("  " C_DIM "edit %s (%d replacement%s)" C_RESET "\n", path, occ, occ == 1 ? "" : "s");
    /* diff-ish preview */
    if (show_diff) { sbuf t; sb_init(&t); const char *q = olds; while (*q) { const char *e = strchr(q, '\n'); size_t n = e ? (size_t)(e-q) : strlen(q); sb_printf(&t, "- %.*s\n", (int)n, q); if (!e) break; q = e + 1; } preview_lines(t.data, 10, C_RED, NULL); sb_free(&t); }
    if (show_diff) { sbuf t; sb_init(&t); const char *q = news; if (!*q) sb_puts(&t, "+ (deleted)\n"); while (*q) { const char *e = strchr(q, '\n'); size_t n = e ? (size_t)(e-q) : strlen(q); sb_printf(&t, "+ %.*s\n", (int)n, q); if (!e) break; q = e + 1; } preview_lines(t.data, 10, C_GREEN, NULL); sb_free(&t); }
    struct stat pst;
    bool was_symlink = (lstat(p, &pst) == 0 && S_ISLNK(pst.st_mode));
    char *reason = NULL;
    if (!confirm("Apply this edit?", CONF_EDIT, &g_always_edit, p, &reason)) {
        sb_printf(out, "User denied editing %s.%s%s", path, reason ? " Reason: " : "", reason ? reason : "");
        free(reason); sb_free(&nb); free(d); free(p); return TOOL_DENIED;
    }
    ckpt_save(p);
    /* Inside an isolated copy (g_tool_root), always refuse following symlinks so edits cannot escape the copy. */
    if (write_file_checked(p, nb.data ? nb.data : "", nb.len, g_tool_root != NULL || !was_symlink) != 0) {
        sb_printf(out, "error: cannot write %s: %s", path, (g_tool_root && errno == ELOOP) ? "refusing to write through a symlink inside an isolated copy" : strerror(errno));
        sb_free(&nb); free(d); free(p); return TOOL_ERROR;
    }
    tools_read_cache_evict(p);
    if (g_tools_idx && !g_tool_root) repo_index_mark_dirty(g_tools_idx, p);
    sb_printf(out, "Edited %s: %d replacement%s made.", path, occ, occ == 1 ? "" : "s");
    if (g_tool_root && tools_copy_wrote) tools_copy_wrote(p);
    sb_free(&nb); free(d); free(p);
    return TOOL_OK;
}

/* ---------- list_dir ---------- */
static int cmp_str(const void *a, const void *b) { return strcmp(*(char* const*)a, *(char* const*)b); }

/* Smart list_dir helpers (used when g_cfg.index is on): collapse single-child directory chains
 * (e.g. src/main/java/com/acme/), count files & tests while skipping build/VCS noise, inline
 * small subdirectories (<=6 files), and highlight key manifests/Dockerfiles/workflows/static dirs. */
static bool ld_is_ignored_dir(const char *name) {
    for (int i = 0; IGNORED_DIRS[i]; i++) if (!strcmp(name, IGNORED_DIRS[i])) return true;
    return false;
}

static bool ld_ends_with(const char *s, const char *suf) {
    size_t ls = strlen(s), lf = strlen(suf);
    return ls >= lf && strcmp(s + ls - lf, suf) == 0;
}

static bool ld_is_test_path(const char *rel, const char *base) {
    if (strstr(rel, "/test/") || strstr(rel, "/tests/") ||
        !strncmp(rel, "test/", 5) || !strncmp(rel, "tests/", 6)) return true;
    if (!strncmp(base, "test_", 5) || !strncmp(base, "Test", 4)) return true;
    return ld_ends_with(base, "Test.java") || ld_ends_with(base, "Tests.java") ||
           ld_ends_with(base, "IT.java") || ld_ends_with(base, "Test.kt") ||
           ld_ends_with(base, "_test.go") || ld_ends_with(base, "_test.c") ||
           ld_ends_with(base, "_test.py") || ld_ends_with(base, ".test.ts") ||
           ld_ends_with(base, ".test.js") || ld_ends_with(base, ".spec.ts") ||
           ld_ends_with(base, ".spec.js");
}

static bool ld_is_key_file(const char *rel, const char *base) {
    static const char *const EXACT[] = {
        "Makefile", "CMakeLists.txt", "meson.build", "build.gradle", "build.gradle.kts",
        "settings.gradle", "settings.gradle.kts", "gradle.properties", "gradle-wrapper.properties",
        "libs.versions.toml", "pom.xml", "package.json", "Cargo.toml", "go.mod",
        "pyproject.toml", "setup.py", "requirements.txt", "Dockerfile", "Containerfile",
        "AGENTS.md", "CLAUDE.md", NULL
    };
    for (int i = 0; EXACT[i]; i++) if (!strcmp(base, EXACT[i])) return true;
    if (ld_ends_with(base, ".gradle") || ld_ends_with(base, ".gradle.kts")) return true;
    if (!strncmp(base, "Dockerfile.", 11)) return true;
    if (!strncmp(base, "docker-compose", 14) && (ld_ends_with(base, ".yml") || ld_ends_with(base, ".yaml"))) return true;
    if (!strncmp(base, "requirements", 12) && ld_ends_with(base, ".txt")) return true;
    if (strstr(rel, "workflows/") && (ld_ends_with(base, ".yml") || ld_ends_with(base, ".yaml"))) return true;
    return false;
}

static bool ld_is_vendor_dir(const char *base) {
    return !strcmp(base, "vendor") || !strcmp(base, "third_party") ||
           !strcmp(base, "thirdparty") || !strcmp(base, "static");
}

enum { LD_SMALL_MAX = 6, LD_KEY_MAX = 4, LD_CHILD_DIR_MAX = 8, LD_SUBDIR_BUDGET = 1500, LD_TOTAL_BUDGET = 12000 };

typedef struct {
    int  n_files;
    int  n_tests;
    int  visited;
    bool truncated;
    bool has_vendor;
    int  n_small;
    char small[LD_SMALL_MAX][160];
    int  n_keys;
    char keys[LD_KEY_MAX][160];
    int  n_child_dirs;
    int  total_child_dirs;
    char child_dirs[LD_CHILD_DIR_MAX][64];
} ld_stats;

static void ld_add_key(ld_stats *st, const char *rel) {
    if (st->n_keys >= LD_KEY_MAX) return;
    for (int i = 0; i < st->n_keys; i++) if (!strcmp(st->keys[i], rel)) return;
    snprintf(st->keys[st->n_keys++], sizeof st->keys[0], "%.159s", rel);
}

static void ld_walk(const char *abs_dir, const char *rel_prefix, int depth, ld_stats *st, int *total_budget) {
    if (depth > 10 || st->visited >= LD_SUBDIR_BUDGET || *total_budget <= 0) {
        st->truncated = true;
        return;
    }
    DIR *d = opendir(abs_dir);
    if (!d) return;
    char **ents = NULL; int n = 0, cap = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (n == cap) { cap = cap ? cap * 2 : 32; ents = xrealloc(ents, sizeof(char*) * (size_t)cap); }
        ents[n++] = xstrdup(de->d_name);
    }
    closedir(d);
    if (n > 1) qsort(ents, (size_t)n, sizeof(char*), cmp_str);

    for (int i = 0; i < n; i++) {
        if (st->visited >= LD_SUBDIR_BUDGET || *total_budget <= 0) { st->truncated = true; break; }
        st->visited++;
        (*total_budget)--;
        char full[4096], rel[512];
        snprintf(full, sizeof full, "%s/%s", abs_dir, ents[i]);
        if (rel_prefix && *rel_prefix) snprintf(rel, sizeof rel, "%s/%s", rel_prefix, ents[i]);
        else snprintf(rel, sizeof rel, "%s", ents[i]);

        struct stat sb;
        if (lstat(full, &sb) != 0 || S_ISLNK(sb.st_mode)) continue;
        if (S_ISDIR(sb.st_mode)) {
            if (ld_is_ignored_dir(ents[i])) continue;
            if (depth == 0) {
                st->total_child_dirs++;
                if (st->n_child_dirs < LD_CHILD_DIR_MAX)
                    snprintf(st->child_dirs[st->n_child_dirs++], sizeof st->child_dirs[0], "%.63s", ents[i]);
            }
            if (depth >= 1 && !st->has_vendor && ld_is_vendor_dir(ents[i])) {
                char vrel[160];
                snprintf(vrel, sizeof vrel, "%.158s/", rel);
                ld_add_key(st, vrel);
                st->has_vendor = true;
            }
            ld_walk(full, rel, depth + 1, st, total_budget);
        } else if (S_ISREG(sb.st_mode)) {
            st->n_files++;
            if (ld_is_test_path(rel, ents[i])) st->n_tests++;
            if (st->n_small < LD_SMALL_MAX)
                snprintf(st->small[st->n_small++], sizeof st->small[0], "%.159s", rel);
            if (ld_is_key_file(rel, ents[i]))
                ld_add_key(st, rel);
        }
    }
    for (int i = 0; i < n; i++) free(ents[i]);
    free(ents);
}

/* Follow single-child non-ignored directory chains (up to 8 levels) starting at `out_abs`/`out_rel`. */
static void ld_descend_chain(char *out_rel, size_t out_rel_sz, char *out_abs, size_t out_abs_sz) {
    for (int hop = 0; hop < 8; hop++) {
        DIR *d = opendir(out_abs);
        if (!d) break;
        char only[256] = "";
        int count = 0;
        struct dirent *de;
        while ((de = readdir(d))) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            if (ld_is_ignored_dir(de->d_name)) continue;
            count++;
            if (count == 1) snprintf(only, sizeof only, "%s", de->d_name);
            else break;
        }
        closedir(d);
        if (count != 1 || !only[0]) break;
        size_t rl = strlen(out_rel), al = strlen(out_abs), ol = strlen(only);
        if (rl + 1 + ol + 1 >= out_rel_sz || al + 1 + ol + 1 >= out_abs_sz) break;
        char next_abs[4096];
        if (al + 1 + ol + 1 >= sizeof next_abs) break;
        memcpy(next_abs, out_abs, al);
        next_abs[al] = '/';
        memcpy(next_abs + al + 1, only, ol + 1);
        struct stat sb;
        if (lstat(next_abs, &sb) != 0 || !S_ISDIR(sb.st_mode) || S_ISLNK(sb.st_mode)) break;
        if (rl > 0 && out_rel[rl - 1] == '/') {
            memcpy(out_rel + rl, only, ol + 1);
        } else {
            out_rel[rl] = '/';
            memcpy(out_rel + rl + 1, only, ol + 1);
        }
        memcpy(out_abs, next_abs, al + 1 + ol + 1);
    }
}

/* Follow single-child non-ignored directory chains (up to 8 levels) so e.g. `src/` becomes `src/main/java/com/acme/`. */
static void ld_collapse_chain(const char *parent_abs, const char *first_name,
                              char *out_rel, size_t out_rel_sz,
                              char *out_abs, size_t out_abs_sz) {
    snprintf(out_rel, out_rel_sz, "%s", first_name);
    snprintf(out_abs, out_abs_sz, "%s/%s", parent_abs, first_name);
    ld_descend_chain(out_rel, out_rel_sz, out_abs, out_abs_sz);
}

static tool_status t_list_dir(cJSON *args, sbuf *out) {
    const char *path = jstr(args, "path", ".");
    if (!*path) path = ".";
    char *p = tool_path(path);
    char disp_path[4096];
    snprintf(disp_path, sizeof disp_path, "%.4095s", path);
    /* When index is on and the target directory itself is a single-child wrapper chain (e.g.
     * `list_dir("src/main/java")` -> `src/main/java/ai/intellistream/hms/`), auto-descend up to 8 hops
     * so one call reveals the real packages/files instead of returning a single nested path. */
    if (g_cfg.index) {
        char cur_abs[4096];
        snprintf(cur_abs, sizeof cur_abs, "%.4095s", p);
        ld_descend_chain(disp_path, sizeof disp_path, cur_abs, sizeof cur_abs);
        if (strcmp(cur_abs, p) != 0) {
            free(p);
            p = xstrdup(cur_abs);
        }
    }
    DIR *d = opendir(p);
    if (!d) { sb_printf(out, "error: cannot open %s: %s", path, strerror(errno)); free(p); return TOOL_ERROR; }
    char **names = NULL; int n = 0, cap = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (n == cap) { cap = cap ? cap * 2 : 64; names = xrealloc(names, sizeof(char*) * (size_t)cap); }
        names[n++] = xstrdup(de->d_name);
    }
    closedir(d);
    qsort(names, (size_t)n, sizeof(char*), cmp_str);
    sb_printf(out, "%s/ (%d entries)\n", disp_path, n);
    /* Mega-directory guard: if a directory has >80 non-ignored subdirectories (e.g. ClickHouse/contrib/
     * with 300+ submodules), skip recursive ld_walk() summaries to keep output lean and instant. */
    int n_subdirs = 0;
    if (g_cfg.index) {
        for (int i = 0; i < n && i < MAX_ENTRIES && n_subdirs <= 80; i++) {
            if (ld_is_ignored_dir(names[i])) continue;
            char full[4096]; snprintf(full, sizeof full, "%s/%s", p, names[i]);
            struct stat st;
            if (lstat(full, &st) == 0 && S_ISDIR(st.st_mode)) n_subdirs++;
        }
    }
    bool smart_walk = (g_cfg.index && n_subdirs <= 80);
    int total_budget = LD_TOTAL_BUDGET;
    for (int i = 0; i < n && i < MAX_ENTRIES; i++) {
        char full[4096]; snprintf(full, sizeof full, "%s/%s", p, names[i]);
        struct stat st;
        if (lstat(full, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                if (!g_cfg.index) {
                    sb_printf(out, "  %s/\n", names[i]);
                } else if (ld_is_ignored_dir(names[i])) {
                    sb_printf(out, "  %s/  (ignored)\n", names[i]);
                } else if (!smart_walk) {
                    sb_printf(out, "  %s/\n", names[i]);
                } else {
                    char crel[512], cabs[4096];
                    ld_collapse_chain(p, names[i], crel, sizeof crel, cabs, sizeof cabs);
                    ld_stats ls; memset(&ls, 0, sizeof ls);
                    ld_walk(cabs, "", 0, &ls, &total_budget);
                    if (ls.n_files == 0) {
                        sb_printf(out, "  %s/  (empty)\n", crel);
                    } else if (!ls.truncated && ls.n_files <= LD_SMALL_MAX) {
                        sb_printf(out, "  %s/  (%d %s", crel, ls.n_files, ls.n_files == 1 ? "file" : "files");
                        if (ls.n_tests > 0) sb_printf(out, ", %d %s", ls.n_tests, ls.n_tests == 1 ? "test" : "tests");
                        sb_puts(out, ": ");
                        for (int k = 0; k < ls.n_small; k++) {
                            if (k > 0) sb_puts(out, ", ");
                            sb_puts(out, ls.small[k]);
                        }
                        sb_puts(out, ")\n");
                    } else {
                        sb_printf(out, "  %s/  (%d%s files", crel, ls.n_files, ls.truncated ? "+" : "");
                        if (ls.n_tests > 0) sb_printf(out, ", %d %s", ls.n_tests, ls.n_tests == 1 ? "test" : "tests");
                        if (ls.n_keys > 0) {
                            sb_puts(out, " | ");
                            for (int k = 0; k < ls.n_keys; k++) {
                                if (k > 0) sb_puts(out, ", ");
                                sb_puts(out, ls.keys[k]);
                            }
                        }
                        if (ls.total_child_dirs >= 2) {
                            sb_puts(out, " | dirs: ");
                            for (int k = 0; k < ls.n_child_dirs; k++) {
                                if (k > 0) sb_puts(out, ", ");
                                sb_printf(out, "%s/", ls.child_dirs[k]);
                            }
                            if (ls.total_child_dirs > ls.n_child_dirs)
                                sb_printf(out, " +%d", ls.total_child_dirs - ls.n_child_dirs);
                        }
                        sb_puts(out, ")\n");
                    }
                }
            } else if (S_ISLNK(st.st_mode)) sb_printf(out, "  %s@\n", names[i]);
            else sb_printf(out, "  %s  (%lld bytes)\n", names[i], (long long)st.st_size);
        } else sb_printf(out, "  %s\n", names[i]);
    }
    if (n > MAX_ENTRIES) sb_printf(out, "  ... %d more entries not shown\n", n - MAX_ENTRIES);
    for (int i = 0; i < n; i++) free(names[i]);
    free(names); free(p);
    return TOOL_OK;
}

/* ---------- shell runner ---------- */
/* The process group of the command run_shell() is waiting for (0: none). It is a group of its own, so a signal that
 * ends corbienest does not reach it: the handler below kills it, or it would run on with nobody to read it. */
static volatile pid_t g_fg_pgid = 0;

/* Runs cmd via /bin/sh -c, capturing stdout+stderr. Returns exit code (or -1 on failure,
 * 124 on timeout, 130 if interrupted by user). A message queued meanwhile does not stop it.
 * `cap` bounds what is kept while it streams (a runaway command cannot eat the heap);
 * `busy`/`verb` label the status bar and the inline spinner while it runs. */
static bool g_shell_hold = false;   /* tools_shell_hold(): commands run to their end, Esc stays for whoever reads next */
void tools_shell_hold(bool on) { g_shell_hold = on; }
/* Build child envp before fork() (async-signal-safe: no setenv() after fork in a multithreaded process). */
static char **build_shell_env(void) {
    static const char *const OVR[] = { "GIT_TERMINAL_PROMPT=0", "PAGER=cat", "GIT_PAGER=cat", NULL };
    int count = 0;
    if (environ) for (char **e = environ; *e; e++) count++;
    char **envp = xmalloc(sizeof(char *) * (size_t)(count + 4));
    int ne = 0;
    if (environ) for (char **e = environ; *e; e++) {
        bool skip = false;
        for (int k = 0; OVR[k]; k++) {
            size_t kl = strcspn(OVR[k], "=");
            if (!strncmp(*e, OVR[k], kl) && (*e)[kl] == '=') { skip = true; break; }
        }
        if (!skip) envp[ne++] = *e;
    }
    for (int k = 0; OVR[k]; k++) envp[ne++] = (char *)OVR[k];
    envp[ne] = NULL;
    return envp;
}

static int run_shell(const char *cmd, int timeout_s, sbuf *out, bool *interrupted,
                     size_t cap, const char *busy, const char *verb) {
    *interrupted = false;
    int pfd[2];
    if (!cloexec_pipe(pfd)) return -1;
    char **envp = build_shell_env();
    int max_fd = fd_close_limit();
    pid_t pid = fork();
    if (pid < 0) { free(envp); close(pfd[0]); close(pfd[1]); return -1; }
    if (pid == 0) {
        setpgid(0, 0);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            if (devnull != STDIN_FILENO) { dup2(devnull, STDIN_FILENO); close(devnull); }
        }
        if (pfd[1] == STDOUT_FILENO) fcntl(pfd[1], F_SETFD, 0);
        else dup2(pfd[1], STDOUT_FILENO);
        if (pfd[1] == STDERR_FILENO) fcntl(pfd[1], F_SETFD, 0);
        else dup2(pfd[1], STDERR_FILENO);
        if (pfd[0] > 2) close(pfd[0]);
        if (pfd[1] > 2) close(pfd[1]);
        close_fds_from(3, max_fd);
        /* restore default signals */
        signal(SIGINT, SIG_DFL); signal(SIGPIPE, SIG_DFL); signal(SIGTERM, SIG_DFL); signal(SIGHUP, SIG_DFL);
        char *argv[] = { (char *)"sh", (char *)"-c", (char *)cmd, NULL };
        execve("/bin/sh", argv, envp);
        _exit(127);
    }
    free(envp);
    close(pfd[1]);
    setpgid(pid, pid);
    g_fg_pgid = pid;
    struct pollfd fds[2] = { { pfd[0], POLLIN, 0 }, { g_cfg.interactive && !g_shell_hold ? term_interrupt_fd() : -1, POLLIN, 0 } };
    bool timed_out = false, eof = false, reaped = false;
    int status = 0, eof_idle = 0;
    term_raw(true);
    term_busy(busy);
    double t0 = mono_seconds();
    int spin = 0; bool spin_shown = false;
    for (;;) {
        int r = poll(fds, 2, eof ? 10 : 100);
        if (r < 0) { if (errno == EINTR) continue; break; }
        term_busy_tick();
        /* monotonic clock, not wall clock or a count of quiet polls */
        if (mono_seconds() - t0 >= (double)timeout_s) { timed_out = true; break; }
        /* the pipe is closed but the command may still run (it redirected its own output): wait for it here, where Esc and the timeout are seen */
        if (eof && waitpid_retry(pid, &status, WNOHANG) == pid) { reaped = true; break; }
        if (r == 0) {
            if (eof && ++eof_idle % 10) continue;
            if (g_cfg.interactive) {   /* inline spinner: nothing else moves while the command runs */
                double el = mono_seconds() - t0;
                static const char *SP[] = { "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏" };
                spin = (spin + 1) % 10;
                printf("\r\x1b[2K  " C_ORANGE "%s" C_RESET C_DIM " %s… (%.0fs)  " C_RESET "%s", SP[spin], verb, el, g_shell_hold ? "" : "ctrl-c to interrupt");
                fflush(stdout); spin_shown = true;
            }
            continue;
        }
        if (fds[1].revents & POLLIN) {
            if (term_poll_interrupt()) { *interrupted = true; break; }   /* (a queued message waits for the command to finish) */
        }
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            char buf[8192]; ssize_t n = read(pfd[0], buf, sizeof buf);
            if (n > 0) { sb_append(out, buf, (size_t)n); if (out->len > cap * 2) cap_output(out, cap); }
            else if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            else { eof = true; fds[0].fd = -1; }   /* EOF or fatal read error */
        }
    }
    if (spin_shown) { fputs("\r\x1b[2K", stdout); fflush(stdout); }
    term_busy(NULL);
    if (timed_out || *interrupted) { kill(-pid, SIGTERM); usleep(200 * 1000); kill(-pid, SIGKILL); }
    /* drain */
    close(pfd[0]);
    if (!reaped) waitpid_retry(pid, &status, 0);
    g_fg_pgid = 0;
    if (timed_out) return 124;
    if (*interrupted) return 130;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
}

/* The command as the transcript shows it. A command of several lines is folded to its first line,
 * with a mark that opens the rest (term_fold_begin); not when the user is about to be asked about
 * it (they approve what they can see), and off full-screen mode it is printed whole, as before. */
/* A one-line command short enough to sit in the question: the approval shows it in full, so no "$" line. */
int tools_shell_in(const char *dir, const char *cmd, int timeout_s, sbuf *out, bool *interrupted, const char *busy, const char *verb) {
    bool entered = dir ? tools_enter(dir) : false;
    if (dir && !entered) { *interrupted = false; sb_printf(out, "cannot enter %s", dir); return -1; }
    int rc = run_shell(cmd, timeout_s, out, interrupted, OUT_CAP * 2, busy, verb);
    if (entered) tools_leave();
    return rc;
}

static bool cmd_in_question(const char *cmd) {
    size_t len = strlen(cmd);
    if (len > 160) return false;
    sbuf c; sb_init(&c);
    sb_put_clean(&c, cmd, len, SAN_CTRL_SPACE | SAN_SHOW_CTRL);
    bool same = c.len == len && c.data && !memcmp(c.data, cmd, len);
    sb_free(&c);
    return same;
}
static void print_command(const char *cmd, bool will_ask) {
    char first[320];
    int w = term_width() - 6 - 16; if (w < 12) w = 12;   /* "  ▸ $ " and "  (+NNNN lines)" */
    int more = cmd_head(cmd, w, first, sizeof first);
    if (!g_cfg.show_bash && !will_ask) return;   /* /config bash hide; a command the user is asked about stays visible: they approve what they see */
    if (will_ask && cmd_in_question(cmd)) return;
    if (!will_ask && more == 0) return;   /* not asked, one line: the result's line shows it */
    if (more > 0 && !will_ask) {
        char head[512];
        snprintf(head, sizeof head, "  " C_DIM TERM_FOLD_CLOSED " $ " C_RESET C_BOLD "%s" C_RESET C_DIM "  (+%d lines)" C_RESET, first, more);
        if (term_fold_begin(head)) {
            for (const char *p = cmd; *p; ) {
                size_t len = strcspn(p, "\n");
                fputs("     " C_DIM, stdout);
                for (size_t i = 0; i < len; i++) { unsigned char c = (unsigned char)p[i]; if (c == '\t') fputs("    ", stdout); else fputc(c < 32 || c == 127 ? ' ' : c, stdout); }   /* no carriage returns, no escapes: they would move the model's cursor (cmd_head maps the same) */
                fputs(C_RESET "\n", stdout);
                p += len; if (*p == '\n') p++;
            }
            term_fold_end();
            return;
        }
    }
    sbuf clean; sb_init(&clean);
    sb_put_clean(&clean, cmd, strlen(cmd), SAN_CTRL_SPACE | SAN_SHOW_CTRL | SAN_KEEP_NL);
    printf("  " C_DIM "$ " C_RESET C_BOLD "%s" C_RESET "\n", clean.data ? clean.data : "");
    sb_free(&clean);
}

/* ---------- background jobs ----------
 * bash with run_in_background starts its command and returns at once. Its output goes to a file in TMPDIR, not a pipe:
 * nothing has to read it while the model works, and the job never blocks on it. bash_job reads what it printed since
 * the last read, and stops it. Jobs belong to this process: /ui re-executes it and quitting stops them. The job's
 * group is killed when corbienest exits by any way it can be told to (atexit, SIGTERM, SIGHUP); a SIGKILL of
 * corbienest is covered on Linux by PR_SET_PDEATHSIG for the shell only. */
#define BG_MAX 8
#define BG_READ_MAX (32 * 1024)
typedef struct { char id[16]; pid_t pid; char *cmd, *file; off_t off; bool done, killed; int rc; } bg_job;
static bg_job g_bg[BG_MAX];
static volatile pid_t g_bg_pgid[BG_MAX];   /* the groups still running, for the signal handler (async-signal-safe reads) */
static int g_bg_next = 1;

static void bg_reap(bg_job *j) {
    if (!j->cmd || j->done || j->pid <= 0) return;
    int st = 0;
    long r = waitpid_retry(j->pid, &st, WNOHANG);
    if (r == 0 || (r < 0 && errno != ECHILD)) return;
    j->done = true;
    j->rc = r < 0 ? -1 : WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);   /* -1: gone, the code unknown */
    for (int i = 0; i < BG_MAX; i++) if (&g_bg[i] == j) g_bg_pgid[i] = 0;
}
static void bg_sweep(void) { for (int i = 0; i < BG_MAX; i++) bg_reap(&g_bg[i]); }
static void bg_forget(bg_job *j) {
    if (j->file) unlink(j->file);
    free(j->cmd); free(j->file);
    memset(j, 0, sizeof *j);
}
static void bg_signal_all(int sig) {
    for (int i = 0; i < BG_MAX; i++) { pid_t g = g_bg_pgid[i]; if (g > 0) kill(-g, sig); }
    pid_t fg = g_fg_pgid; if (fg > 0) kill(-fg, sig);   /* the command being waited for, if any */
}
/* Stops every job still running and removes the files: at exit, and before corbienest re-executes itself. */
void tools_bg_kill_all(void) {
    bg_signal_all(SIGTERM);
    for (int k = 0; k < 10; k++) {   /* up to half a second for them to go */
        bool alive = false;
        for (int i = 0; i < BG_MAX; i++) if (g_bg_pgid[i] > 0) { bg_reap(&g_bg[i]); if (g_bg_pgid[i] > 0) alive = true; }
        if (!alive) break;
        usleep(50000);
    }
    bg_signal_all(SIGKILL);
    for (int i = 0; i < BG_MAX; i++) if (g_bg[i].cmd) { bg_reap(&g_bg[i]); bg_forget(&g_bg[i]); }
}
static void bg_on_signal(int sig) {
    bg_signal_all(SIGKILL);
    mcp_kill_signal();
    term_fatal_restore();   /* the terminal's modes too: a closed or killed run must not leave them on */
    signal(sig, SIG_DFL);
    raise(sig);
}
void tools_bg_init(void) {
    atexit(tools_bg_kill_all);
    signal(SIGTERM, bg_on_signal);
    signal(SIGHUP, bg_on_signal);
    /* SIGINT from outside (kill -INT, a parent, an IDE): the keys never raise it, raw mode has ISIG off. Without this it
     * ended the program on the alternate screen with the mouse reporting on and the tty raw. */
    signal(SIGINT, bg_on_signal);
}

static bg_job *bg_find(const char *id) {
    for (int i = 0; i < BG_MAX; i++) if (g_bg[i].cmd && !strcmp(g_bg[i].id, id)) return &g_bg[i];
    return NULL;
}
/* A free slot; when there is none, the oldest finished job gives its place up (its output is gone with it). */
static bg_job *bg_slot(void) {
    for (int i = 0; i < BG_MAX; i++) if (!g_bg[i].cmd) return &g_bg[i];
    for (int i = 0; i < BG_MAX; i++) if (g_bg[i].done) { bg_forget(&g_bg[i]); return &g_bg[i]; }
    return NULL;
}
static tool_status bg_start(const char *cmd, sbuf *out) {
    bg_sweep();
    bg_job *j = bg_slot();
    if (!j) { sb_printf(out, "error: %d background jobs are running; stop one with bash_job (action kill) first", BG_MAX); return TOOL_ERROR; }
    const char *tmpdir = getenv("TMPDIR");
    char tmp[1100]; snprintf(tmp, sizeof tmp, "%s/corbienest_bg_XXXXXX", tmpdir && *tmpdir ? tmpdir : "/tmp");
    int fd = mkstemp(tmp);
    if (fd < 0) { sb_printf(out, "error: cannot make the job's output file: %s", strerror(errno)); return TOOL_ERROR; }
    int max_fd = fd_close_limit();
#ifdef __linux__   /* read only by the PDEATHSIG check below, which is Linux's */
    pid_t parent = getpid();
#endif
    pid_t pid = fork();
    if (pid < 0) { close(fd); unlink(tmp); sb_printf(out, "error: fork: %s", strerror(errno)); return TOOL_ERROR; }
    if (pid == 0) {
        setpgid(0, 0);
        signal(SIGINT, SIG_DFL); signal(SIGPIPE, SIG_DFL); signal(SIGTERM, SIG_DFL); signal(SIGHUP, SIG_DFL);
#ifdef __linux__
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parent) _exit(1);   /* corbienest died before the job began */
#endif
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) { dup2(dn, STDIN_FILENO); if (dn != STDIN_FILENO) close(dn); }
        if (fd != STDOUT_FILENO) dup2(fd, STDOUT_FILENO);
        if (fd != STDERR_FILENO) dup2(fd, STDERR_FILENO);
        if (fd > 2) close(fd);
        close_fds_from(3, max_fd);   /* the job inherits none of the session's descriptors */
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    setpgid(pid, pid);   /* (the child does it too: whichever runs first) */
    close(fd);
    memset(j, 0, sizeof *j);
    snprintf(j->id, sizeof j->id, "bg%d", g_bg_next++);
    j->pid = pid; j->cmd = xstrdup(cmd); j->file = xstrdup(tmp);
    g_bg_pgid[j - g_bg] = pid;
    sb_printf(out, "started background job %s (pid %d): %s\nRead what it prints with bash_job (action output); it runs until it ends or you stop it with bash_job (action kill). A background job belongs to this session: /resume does not bring it back, and quitting or /ui stops it.", j->id, (int)pid, cmd);
    return TOOL_OK;
}
/* One read of a job's output: what it printed since the last read (at most BG_READ_MAX of it), then its state. */
static void bg_read(bg_job *j, sbuf *out) {
    int fd = open(j->file, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) { sb_printf(out, "(no output file: %s)\n", strerror(errno)); return; }
    struct stat st;
    off_t size = fstat(fd, &st) == 0 ? st.st_size : j->off;
    if (size - j->off > BG_READ_MAX) { sb_printf(out, "(%lld bytes skipped)\n", (long long)(size - j->off - BG_READ_MAX)); j->off = size - BG_READ_MAX; }
    size_t want = (size_t)(size - j->off);
    if (want) {
        char *buf = xmalloc(want + 1);
        ssize_t r;
        while ((r = pread(fd, buf, want, j->off)) < 0 && errno == EINTR) {}
        if (r > 0) { sb_append(out, buf, (size_t)r); j->off += r; }
        free(buf);
    }
    close(fd);
    if (out->len && out->data[out->len - 1] != '\n') sb_putc(out, '\n');
    if (!out->len) sb_puts(out, "(no new output)\n");
}
static tool_status t_bash_job(cJSON *args, sbuf *out) {
    const char *id = jstr(args, "job", NULL), *action = jstr(args, "action", NULL);
    if (!id || !action) { sb_puts(out, "error: need 'job' (e.g. bg1) and 'action' (output or kill)"); return TOOL_ERROR; }
    bg_sweep();
    bg_job *j = bg_find(id);
    if (!j) { sb_printf(out, "error: no background job %s (the ones running now are listed as bgN in the bash results)", id); return TOOL_ERROR; }
    if (!strcmp(action, "output")) {
        bg_read(j, out);
        if (!j->done) sb_printf(out, "[job %s: running]", id);
        else if (j->killed) sb_printf(out, "[job %s: stopped]", id);
        else if (j->rc < 0) sb_printf(out, "[job %s: exited, code unknown]", id);
        else sb_printf(out, "[job %s: exit code %d]", id, j->rc);
        return TOOL_OK;
    }
    if (!strcmp(action, "kill")) {
        if (!j->done) {
            j->killed = true;
            kill(-j->pid, SIGTERM);
            for (int k = 0; k < 40 && !j->done; k++) { bg_reap(j); if (!j->done) usleep(50000); }
            if (!j->done) { kill(-j->pid, SIGKILL); for (int k = 0; k < 20 && !j->done; k++) { bg_reap(j); if (!j->done) usleep(10000); } }
        }
        bg_read(j, out);
        sb_printf(out, "[job %s: %s]", id, j->killed ? "stopped" : j->rc >= 0 ? "had already exited" : "had already exited (code unknown)");
        bg_forget(j);
        return TOOL_OK;
    }
    sb_printf(out, "error: action must be output or kill, not %s", action);
    return TOOL_ERROR;
}

/* A call of a server's tool: the user approves it like a shell command (allow rule: "mcp NAME", the always option
 * saves it), and the project's deny and ask guards apply to the tool's name. */
static tool_status t_mcp(const char *name, cJSON *args, sbuf *out) {
    char *reason = NULL;
    if (!confirm("Call this MCP tool?", CONF_MCP, &g_always_mcp, name, &reason)) {
        if (reason) sb_printf(out, "%s was not run: %s", name, reason); else sb_printf(out, "User denied calling %s.", name);
        free(reason); return TOOL_DENIED;
    }
    return mcp_call(name, args, out);
}
/* ---------- sandbox (sandbox=bwrap) ----------
 * The model's shell commands run in bubblewrap when the config says so: the whole filesystem read-only, the project
 * directory writable, a private /tmp, and the network as it is. The user's own !lines, the hooks and the MCP servers
 * are not in it. */
char *sandbox_command(const char *cwd, const char *cmd) {
    sbuf b; sb_init(&b);
    sb_puts(&b, "bwrap --ro-bind / / --dev /dev --proc /proc --tmpfs /tmp --die-with-parent --new-session --bind ");
    sb_put_sh_quote(&b, cwd); sb_putc(&b, ' '); sb_put_sh_quote(&b, cwd);
    sb_puts(&b, " --chdir "); sb_put_sh_quote(&b, cwd);
    sb_puts(&b, " -- /bin/sh -c "); sb_put_sh_quote(&b, cmd);
    return sb_detach(&b);
}
static int g_sandbox_state = 0;      /* 0 not asked, 1 usable, -1 not usable */
static char g_sandbox_why[600];
bool sandbox_available(void) {
    if (g_sandbox_state) return g_sandbox_state > 0;
    char *bw = find_executable("bwrap");
    if (!bw) { snprintf(g_sandbox_why, sizeof g_sandbox_why, "bwrap is not installed (apt install bubblewrap)"); g_sandbox_state = -1; return false; }
    free(bw);
    sbuf o; sb_init(&o);
    bool intr = false;
    bool prev_hold = g_shell_hold;
    g_shell_hold = true;
    int rc = run_shell("bwrap --ro-bind / / --dev /dev --proc /proc --die-with-parent --new-session true", 15, &o, &intr, 2048, "checking sandbox", "sandbox");
    g_shell_hold = prev_hold;
    if (rc == 0) {
        sb_free(&o);
        snprintf(g_sandbox_why, sizeof g_sandbox_why, "bwrap: the project directory writable, the rest read-only, a private /tmp, network allowed");
        g_sandbox_state = 1;
        return true;
    }
    sbuf err; sb_init(&err);
    if (o.len) sb_put_clean(&err, o.data, o.len > 400 ? 400 : o.len, SAN_CTRL_SPACE);
    sb_free(&o);
    snprintf(g_sandbox_why, sizeof g_sandbox_why, "bwrap cannot start here (%s; user namespaces may be disabled)", err.len ? err.data : "exit status not 0");
    sb_free(&err);
    g_sandbox_state = -1;
    return false;
}
const char *sandbox_why(void) { return g_sandbox_why; }

static tool_status t_bash(cJSON *args, sbuf *out) {
    const char *cmd = jstr(args, "command", NULL);
    if (!cmd || !*cmd) { sb_puts(out, "error: missing 'command'"); return TOOL_ERROR; }
    int timeout = jint(args, "timeout", 120);
    if (timeout <= 0) timeout = 120;
    if (timeout > 600) timeout = 600;
    bool bg = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(args, "run_in_background"));
    if (bg && g_in_subagent) { sb_puts(out, "error: a sub-agent cannot start background commands; run it in the foreground"); return TOOL_ERROR; }
    bool asked = confirm_will_ask(CONF_BASH, &g_always_bash, cmd);
    print_command(cmd, asked);
    char q[256];   /* the question carries a short command in full: the approval is of what is shown */
    if (asked && cmd_in_question(cmd)) {
        sbuf qc; sb_init(&qc);
        sb_put_clean(&qc, cmd, strlen(cmd), SAN_CTRL_SPACE | SAN_SHOW_CTRL);
        snprintf(q, sizeof q, bg ? "Run this command in the background?  %s" : "Run this command?  %s", qc.data ? qc.data : "");
        sb_free(&qc);
    } else snprintf(q, sizeof q, bg ? "Run this command in the background?" : "Run this command?");
    char *reason = NULL;
    if (!confirm(q, CONF_BASH, &g_always_bash, cmd, &reason)) {
        sb_printf(out, "User denied running the command.%s%s", reason ? " Reason: " : "", reason ? reason : "");
        free(reason); return TOOL_DENIED;
    }
    /* the model's commands go through bwrap when the config says so (not the user's own !lines) */
    char *sbx = NULL; const char *run = cmd;
    if (g_cfg.sandbox && !tools_no_confirm) {
        char cwd[PATH_MAX];
        if (!sandbox_available()) {
            if (YOLO() || !g_cfg.interactive) {
                sb_printf(out, "error: sandbox=bwrap is enabled, but %s. Refusing to run unsandboxed; install bubblewrap or turn off sandbox (/sandbox off).", g_sandbox_why);
                return TOOL_ERROR;
            }
            static bool said = false;
            if (!said) { said = true; printf("  " C_YELLOW "sandbox off" C_RESET C_DIM " — %s" C_RESET "\n", g_sandbox_why); }
        } else if (getcwd(cwd, sizeof cwd)) { sbx = sandbox_command(cwd, cmd); run = sbx; }
    }
    if (bg) { tools_read_cache_clear(); tool_status st = bg_start(run, out); free(sbx); return st; }
    sbuf o; sb_init(&o);
    bool intr = false;
    int rc = run_shell(run, timeout, &o, &intr, OUT_CAP * 2, "running command", "running");
    tools_read_cache_clear();
    free(sbx);
    cap_output(&o, OUT_CAP);
    if (rc == 124) sb_printf(out, "(command timed out after %ds and was killed)\n", timeout);
    if (intr) sb_puts(out, "(command interrupted by user with Ctrl-C)\n");
    if (o.len) { sb_append(out, o.data, o.len); if (o.data[o.len-1] != '\n') sb_putc(out, '\n'); }
    else sb_puts(out, "(no output)\n");
    sb_printf(out, "exit code: %d", rc);
    sb_free(&o);
    return TOOL_OK;
}

/* ---------- grep ---------- */
#define sh_quote sb_put_sh_quote
static void grep_append_excludes(sbuf *cmd, bool with_index) {
    for (int i = 0; GREP_EXCL_BASE[i]; i++) sb_printf(cmd, "--exclude-dir=%s ", GREP_EXCL_BASE[i]);
    if (with_index)
        for (int i = 0; GREP_EXCL_INDEX[i]; i++) sb_printf(cmd, "--exclude-dir=%s ", GREP_EXCL_INDEX[i]);
}
/* Find nearest enclosing .git directory or file (submodule/worktree) up to 16 parent levels. */
static bool grep_find_git_root(const char *start_dir, char *out, size_t out_sz) {
    char cur[PATH_MAX];
    if (!realpath(start_dir, cur)) return false;
    for (int up = 0; up < 16; up++) {
        char probe[PATH_MAX + 8];
        snprintf(probe, sizeof probe, "%s/.git", cur);
        if (access(probe, F_OK) == 0) {
            snprintf(out, out_sz, "%s", cur);
            return true;
        }
        char *sl = strrchr(cur, '/');
        if (!sl || sl == cur) break;
        *sl = '\0';
    }
    return false;
}

static void grep_strip_prefix(const char *s, size_t len, const char *cwd, size_t cwd_len,
                              const char **out_s, size_t *out_l) {
    if (cwd_len > 0 && len > cwd_len + 1 && memcmp(s, cwd, cwd_len) == 0 && s[cwd_len] == '/') {
        *out_s = s + cwd_len + 1;
        *out_l = len - cwd_len - 1;
    } else if (len > 2 && s[0] == '.' && s[1] == '/') {
        *out_s = s + 2;
        *out_l = len - 2;
    } else {
        *out_s = s;
        *out_l = len;
    }
}

typedef struct {
    const char *path;
    size_t      path_len;
    long        count;
} grep_count_ent;

static int grep_count_cmp(const void *a, const void *b) {
    const grep_count_ent *x = (const grep_count_ent *)a;
    const grep_count_ent *y = (const grep_count_ent *)b;
    if (x->count != y->count) return x->count > y->count ? -1 : 1;
    size_t ml = x->path_len < y->path_len ? x->path_len : y->path_len;
    int c = ml ? memcmp(x->path, y->path, ml) : 0;
    if (c != 0) return c;
    return x->path_len < y->path_len ? -1 : (x->path_len > y->path_len ? 1 : 0);
}

static void grep_count_scan_slice(const char *p, const char *end, const char *single_file,
                                  const char *cwd, size_t cwd_len, grep_count_ent **ents, int *n, int *cap) {
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
        while (ll > 0 && p[ll - 1] == '\r') ll--;
        if (ll > 0) {
            size_t dstart = ll;
            while (dstart > 0 && isdigit((unsigned char)p[dstart - 1])) dstart--;
            long cnt = 0;
            const char *fp = NULL;
            size_t fl = 0;
            if (dstart < ll) {
                char num[32];
                size_t nl_len = ll - dstart;
                if (nl_len < sizeof num) {
                    memcpy(num, p + dstart, nl_len);
                    num[nl_len] = '\0';
                    cnt = strtol(num, NULL, 10);
                }
                if (dstart > 1 && p[dstart - 1] == ':') {
                    grep_strip_prefix(p, dstart - 1, cwd, cwd_len, &fp, &fl);
                } else if (dstart == 0 && single_file && *single_file) {
                    grep_strip_prefix(single_file, strlen(single_file), cwd, cwd_len, &fp, &fl);
                }
            }
            if (fp && fl > 0 && cnt > 0) {
                if (*n == *cap) { *cap *= 2; *ents = xrealloc(*ents, sizeof **ents * (size_t)*cap); }
                (*ents)[*n].path = fp;
                (*ents)[*n].path_len = fl;
                (*ents)[*n].count = cnt;
                (*n)++;
            }
        }
        p = nl ? nl + 1 : end;
    }
}

static int grep_format_count(const char *raw, size_t len, const char *single_file,
                             const char *cwd, size_t cwd_len, size_t max_bytes, bool *was_truncated, sbuf *out) {
    int cap = 64, n = 0;
    grep_count_ent *ents = xmalloc(sizeof *ents * (size_t)cap);
    static const char TRUNC_MARK[] = "\n\n[... output truncated: ";
    const char *mark = len >= sizeof TRUNC_MARK ? memmem(raw, len, TRUNC_MARK, sizeof TRUNC_MARK - 1) : NULL;
    if (was_truncated) *was_truncated = (mark != NULL);
    if (mark) {
        /* cap_output() keeps head + marker + tail; drop the potentially cut line before and after the marker. */
        const char *head_end = mark;
        while (head_end > raw && head_end[-1] != '\n') head_end--;
        grep_count_scan_slice(raw, head_end, single_file, cwd, cwd_len, &ents, &n, &cap);
        const char *mend = memmem(mark + sizeof TRUNC_MARK - 1, (size_t)((raw + len) - (mark + sizeof TRUNC_MARK - 1)), "]\n\n", 3);
        if (mend) {
            const char *tail_start = mend + 3;
            const char *tnl = memchr(tail_start, '\n', (size_t)((raw + len) - tail_start));
            if (tnl) grep_count_scan_slice(tnl + 1, raw + len, single_file, cwd, cwd_len, &ents, &n, &cap);
        }
    } else {
        grep_count_scan_slice(raw, raw + len, single_file, cwd, cwd_len, &ents, &n, &cap);
    }
    if (n > 1) qsort(ents, (size_t)n, sizeof *ents, grep_count_cmp);
    int limit = n < 300 ? n : 300;
    int emitted = 0;
    for (int i = 0; i < limit; i++) {
        if (emitted > 0 && out->len + ents[i].path_len + 24 > max_bytes) break;
        sb_append(out, ents[i].path, ents[i].path_len);
        sb_printf(out, ":%ld\n", ents[i].count);
        emitted++;
    }
    if (n > emitted) sb_printf(out, "... (+%d more files)\n", n - emitted);
    free(ents);
    return n;
}

typedef struct {
    const char *dir;   /* includes trailing '/', or NULL/len 0 for root */
    size_t      dir_len;
    const char *base;
    size_t      base_len;
} grep_file_ent;

static int cmp_grep_file_ent(const void *a, const void *b) {
    const grep_file_ent *ea = a, *eb = b;
    size_t dm = ea->dir_len < eb->dir_len ? ea->dir_len : eb->dir_len;
    int c = dm ? memcmp(ea->dir, eb->dir, dm) : 0;
    if (c != 0) return c;
    if (ea->dir_len != eb->dir_len) return ea->dir_len < eb->dir_len ? -1 : 1;
    size_t bm = ea->base_len < eb->base_len ? ea->base_len : eb->base_len;
    c = bm ? memcmp(ea->base, eb->base, bm) : 0;
    if (c != 0) return c;
    return (ea->base_len > eb->base_len) - (ea->base_len < eb->base_len);
}

static bool grep_file_same_dir(const grep_file_ent *a, const grep_file_ent *b) {
    return a->dir_len == b->dir_len && (a->dir_len == 0 || memcmp(a->dir, b->dir, a->dir_len) == 0);
}

static bool grep_file_same_base(const grep_file_ent *a, const grep_file_ent *b) {
    return a->base_len == b->base_len && (a->base_len == 0 || memcmp(a->base, b->base, a->base_len) == 0);
}

static void grep_format_files(const char *raw, size_t len, const char *cwd, size_t cwd_len,
                              size_t max_bytes, sbuf *out) {
    enum { MAX_FILES_OUT = 300, WRAP_COL = 120 };
    grep_file_ent ents[MAX_FILES_OUT];
    int n = 0;
    bool capped = false;
    const char *p = raw, *end = raw + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
        while (ll > 0 && p[ll - 1] == '\r') ll--;
        if (ll > 0) {
            const char *fp; size_t fl;
            grep_strip_prefix(p, ll, cwd, cwd_len, &fp, &fl);
            if (n >= MAX_FILES_OUT) { capped = true; break; }
            size_t sl = fl;
            while (sl > 0 && fp[sl - 1] != '/') sl--;
            ents[n].dir = sl > 0 ? fp : NULL;
            ents[n].dir_len = sl;
            ents[n].base = fp + sl;
            ents[n].base_len = fl - sl;
            n++;
        }
        p = nl ? nl + 1 : end;
    }
    if (n == 0) return;
    if (n > 1) qsort(ents, (size_t)n, sizeof(ents[0]), cmp_grep_file_ent);

    size_t start_len = out->len;
    for (int i = 0; i < n; ) {
        int j = i + 1;
        while (j < n && grep_file_same_dir(&ents[i], &ents[j])) j++;

        /* Count unique basenames in this directory run */
        int uniq = 0;
        for (int k = i; k < j; k++) {
            if (k > i && grep_file_same_base(&ents[k - 1], &ents[k])) continue;
            uniq++;
        }

        if (ents[i].dir_len == 0 || uniq == 1) {
            for (int k = i; k < j; k++) {
                if (k > i && grep_file_same_base(&ents[k - 1], &ents[k])) continue;
                size_t need = ents[k].dir_len + ents[k].base_len + 1;
                if (out->len > start_len && out->len + need > max_bytes) { capped = true; goto done; }
                if (ents[k].dir_len) sb_append(out, ents[k].dir, ents[k].dir_len);
                sb_append(out, ents[k].base, ents[k].base_len);
                sb_putc(out, '\n');
            }
        } else {
            size_t hdr_need = ents[i].dir_len + 2;
            if (out->len > start_len && out->len + hdr_need + ents[i].base_len + 3 > max_bytes) {
                capped = true;
                goto done;
            }
            sb_append(out, ents[i].dir, ents[i].dir_len);
            sb_puts(out, ":\n");
            size_t col = 0;
            bool first_on_run = true;
            for (int k = i; k < j; k++) {
                if (k > i && grep_file_same_base(&ents[k - 1], &ents[k])) continue;
                size_t bl = ents[k].base_len;
                size_t need = first_on_run ? (2 + bl) : ((col + 2 + bl > WRAP_COL) ? (3 + bl) : (2 + bl));
                if (out->len + need + 1 > max_bytes) {
                    if (!first_on_run) sb_putc(out, '\n');
                    capped = true;
                    goto done;
                }
                if (first_on_run) {
                    sb_puts(out, "  ");
                    sb_append(out, ents[k].base, bl);
                    col = 2 + bl;
                    first_on_run = false;
                } else if (col + 2 + bl > WRAP_COL) {
                    sb_puts(out, ",\n  ");
                    sb_append(out, ents[k].base, bl);
                    col = 2 + bl;
                } else {
                    sb_puts(out, ", ");
                    sb_append(out, ents[k].base, bl);
                    col += 2 + bl;
                }
            }
            sb_putc(out, '\n');
        }
        i = j;
    }
done:
    if (capped)
        sb_puts(out, "... (output capped; narrow pattern, path, or include glob)\n");
}

static repo_index *active_index(bool *owned);
static void release_index(repo_index *idx, bool owned);

static tool_status t_grep(cJSON *args, sbuf *out) {
    const char *pat = jstr(args, "pattern", NULL);
    const char *path = jstr(args, "path", ".");
    const char *inc = jstr(args, "include", NULL);
    const char *mode_s = jstr(args, "mode", "matches");
    if (!pat || !*pat) { sb_puts(out, "error: missing 'pattern'"); return TOOL_ERROR; }
    if (!g_cfg.index) {
        if (mode_s && *mode_s && strcmp(mode_s, "matches") != 0) {
            sb_printf(out, "error: grep mode '%s' requires the repository index (/index on to enable)", mode_s);
            return TOOL_ERROR;
        }
        mode_s = "matches";
    }
    enum { GM_MATCHES = 0, GM_FILES, GM_COUNT, GM_IMPACT, GM_TRACE } mode = GM_MATCHES;
    if (!mode_s || !*mode_s || !strcmp(mode_s, "matches")) mode = GM_MATCHES;
    else if (!strcmp(mode_s, "files")) mode = GM_FILES;
    else if (!strcmp(mode_s, "count")) mode = GM_COUNT;
    else if (!strcmp(mode_s, "impact")) mode = GM_IMPACT;
    else if (!strcmp(mode_s, "trace")) mode = GM_TRACE;
    else { sb_printf(out, "error: invalid grep mode '%s' (expected matches, files, count, impact, or trace)", mode_s); return TOOL_ERROR; }
    if (mode == GM_IMPACT) {
        while (*pat == ' ' || *pat == '\t' || *pat == '\r' || *pat == '\n') pat++;
        size_t sl = strlen(pat);
        while (sl > 0 && (pat[sl - 1] == ' ' || pat[sl - 1] == '\t' || pat[sl - 1] == '\r' || pat[sl - 1] == '\n')) sl--;
        if (!sl) { sb_puts(out, "error: missing symbol name in 'pattern' for mode=\"impact\""); return TOOL_ERROR; }
        if (sl >= 256) { sb_puts(out, "error: symbol name too long"); return TOOL_ERROR; }
        char sym[256];
        memcpy(sym, pat, sl); sym[sl] = '\0';
        bool owned = false;
        repo_index *idx = active_index(&owned);
        if (!idx) { sb_puts(out, "error: could not open repository index"); return TOOL_ERROR; }
        repo_index_impact(idx, sym, 4, 40, false, out);
        release_index(idx, owned);
        return TOOL_OK;
    }
    if (mode == GM_TRACE) {
        const char *arrow = strstr(pat, "->");
        if (!arrow) {
            sb_puts(out, "error: mode=\"trace\" requires 'from->to' in pattern (e.g. \"main->parse_args\")");
            return TOOL_ERROR;
        }
        const char *f = pat, *fe = arrow;
        while (f < fe && (*f == ' ' || *f == '\t' || *f == '\r' || *f == '\n')) f++;
        while (fe > f && (fe[-1] == ' ' || fe[-1] == '\t' || fe[-1] == '\r' || fe[-1] == '\n')) fe--;
        const char *t = arrow + 2, *te = t + strlen(t);
        while (t < te && (*t == ' ' || *t == '\t' || *t == '\r' || *t == '\n')) t++;
        while (te > t && (te[-1] == ' ' || te[-1] == '\t' || te[-1] == '\r' || te[-1] == '\n')) te--;
        if (strstr(t, "->")) {
            sb_puts(out, "error: mode=\"trace\" takes a single 'from->to' pair (only one '->')");
            return TOOL_ERROR;
        }
        size_t fl = (size_t)(fe - f), tl = (size_t)(te - t);
        if (!fl || !tl) {
            sb_puts(out, "error: mode=\"trace\" requires non-empty 'from->to' in pattern (e.g. \"main->parse_args\")");
            return TOOL_ERROR;
        }
        if (fl >= 256 || tl >= 256) { sb_puts(out, "error: symbol name too long"); return TOOL_ERROR; }
        char from[256], to[256];
        memcpy(from, f, fl); from[fl] = '\0';
        memcpy(to, t, tl); to[tl] = '\0';
        bool owned = false;
        repo_index *idx = active_index(&owned);
        if (!idx) { sb_puts(out, "error: could not open repository index"); return TOOL_ERROR; }
        repo_index_trace(idx, from, to, 6, 40, false, out);
        release_index(idx, owned);
        return TOOL_OK;
    }
    if (!*path) path = ".";
    char *p = tool_path(path);
    struct stat p_st;
    if (lstat(p, &p_st) != 0 && errno == ENOENT && (strchr(path, ' ') || strchr(path, '\t'))) {
        sb_printf(out, "error: path '%s' does not exist (grep 'path' takes a single file or directory, not space-separated paths; run separate calls or use 'include')", path);
        free(p);
        return TOOL_ERROR;
    }
    bool p_is_file = is_file(p);
    sbuf cmd; sb_init(&cmd);

    /* When index is on and searching a directory inside the current git repo (not a separate submodule),
     * use `git grep --untracked -nIE` (or -lIE / -cIE): respects .gitignore, skips git submodules,
     * includes new untracked files, returns sorted paths, and runs 5-20x faster on large repos. */
    bool use_git_grep = false;
    char rel_p[PATH_MAX] = ".";
    char cwd[PATH_MAX] = "";
    size_t cwd_len = 0;
    if (getcwd(cwd, sizeof cwd)) cwd_len = strlen(cwd);
    if (g_cfg.index && !p_is_file && is_dir(p) && cwd_len > 0) {
        char real_p[PATH_MAX], g_cwd[PATH_MAX], g_p[PATH_MAX];
        if (realpath(p, real_p) &&
            grep_find_git_root(cwd, g_cwd, sizeof g_cwd) &&
            grep_find_git_root(real_p, g_p, sizeof g_p) &&
            strcmp(g_cwd, g_p) == 0) {
            if (strcmp(real_p, cwd) == 0) {
                snprintf(rel_p, sizeof rel_p, ".");
                use_git_grep = true;
            } else if (strncmp(real_p, cwd, cwd_len) == 0 && real_p[cwd_len] == '/') {
                size_t rl = strlen(real_p + cwd_len + 1);
                if (rl < sizeof rel_p) {
                    memcpy(rel_p, real_p + cwd_len + 1, rl + 1);
                    use_git_grep = true;
                }
            }
        }
    }

    const char *gg_flags = mode == GM_FILES ? "-lIE" : mode == GM_COUNT ? "-cIE" : "-nIE";
    const char *gr_flags = mode == GM_FILES ? "-rlIE" : mode == GM_COUNT ? "-rcIE" : "-rnIE";

    if (use_git_grep) {
        sb_printf(&cmd, "{ git grep --untracked %s --no-color ", gg_flags);
        sb_puts(&cmd, "-e ");
        sh_quote(&cmd, pat);
        sb_puts(&cmd, " -- ");
        if (inc && *inc) {
            sbuf ps; sb_init(&ps);
            if (!strcmp(rel_p, ".")) sb_printf(&ps, ":(glob)**/%s", inc);
            else sb_printf(&ps, ":(glob)%s/**/%s", rel_p, inc);
            sh_quote(&cmd, ps.data);
            sb_free(&ps);
        } else {
            sh_quote(&cmd, rel_p);
        }
        static const char *const GG_EXCL[] = {
            ".claude", ".corbienest", ".worktrees", "build", "target", "dist",
            ".gradle", ".idea", "node_modules", ".venv", "__pycache__", NULL
        };
        for (int i = 0; GG_EXCL[i]; i++) {
            size_t el = strlen(GG_EXCL[i]);
            if (strncmp(rel_p, GG_EXCL[i], el) == 0 && (rel_p[el] == '\0' || rel_p[el] == '/')) continue;
            sb_printf(&cmd, " ':(exclude)%s'", GG_EXCL[i]);
        }
        /* Safety net: if git grep errors (exit >= 2, e.g. unsupported glob), fall back to GNU grep. */
        sb_printf(&cmd, " 2>/dev/null; if [ $? -ge 2 ]; then grep %s ", gr_flags);
        grep_append_excludes(&cmd, true);
        if (inc && *inc) { sb_puts(&cmd, "--include="); sh_quote(&cmd, inc); sb_putc(&cmd, ' '); }
        sb_puts(&cmd, "-e "); sh_quote(&cmd, pat); sb_puts(&cmd, " -- ");
        sh_quote(&cmd, p);
        if (mode == GM_COUNT) sb_puts(&cmd, " 2>/dev/null; fi; } | grep -v ':0$'");
        else sb_puts(&cmd, " 2>/dev/null; fi; } | head -n 300");
    } else {
        sb_printf(&cmd, "grep %s ", gr_flags);
        grep_append_excludes(&cmd, g_cfg.index);
        if (inc && *inc) { sb_puts(&cmd, "--include="); sh_quote(&cmd, inc); sb_putc(&cmd, ' '); }
        sb_puts(&cmd, "-e "); sh_quote(&cmd, pat); sb_puts(&cmd, " -- ");
        sh_quote(&cmd, p);
        if (mode == GM_COUNT) sb_puts(&cmd, " 2>/dev/null | grep -v ':0$'");
        else sb_puts(&cmd, " 2>/dev/null | head -n 300");
    }
    size_t shell_cap = (mode == GM_COUNT) ? OUT_CAP * 8 : (g_cfg.index ? OUT_CAP * 4 : OUT_CAP * 2);
    sbuf o; sb_init(&o); bool intr = false;
    int rc = run_shell(cmd.data, 60, &o, &intr, shell_cap, "running command", "running");
    if (intr) { sb_puts(out, "(grep interrupted by user with Ctrl-C)"); free(p); sb_free(&o); sb_free(&cmd); return TOOL_ERROR; }
    if (rc == 124) { sb_printf(out, "error: grep timed out after 60s searching %s", path); free(p); sb_free(&o); sb_free(&cmd); return TOOL_ERROR; }
    if (!o.len) sb_printf(out, "No matches for /%s/ in %s", pat, path);
    else if (mode == GM_COUNT) {
        bool trunc = false;
        int found = grep_format_count(o.data, o.len, p_is_file ? path : NULL, cwd, cwd_len, OUT_CAP, &trunc, out);
        if (found > 0 && trunc)
            sb_puts(out, "... (ranking may be partial: count stream exceeded cap; narrow path or include glob)\n");
        if (!found) sb_printf(out, "No matches for /%s/ in %s", pat, path);
    } else if (mode == GM_FILES) {
        grep_format_files(o.data, o.len, cwd, cwd_len, OUT_CAP, out);
    } else if (g_cfg.index) {
        /* Format BEFORE cap_output so one huge minified JS/JSON line gets line-capped to 220 chars
         * instead of truncating all subsequent matches, and multi-match files share one header. */
        char *ann = idx_annotate_grep(o.data, o.len, p_is_file ? p : NULL, OUT_CAP);
        if (ann) { sb_puts(out, ann); free(ann); }
        else { cap_output(&o, OUT_CAP); sb_append(out, o.data, o.len); }
    } else {
        cap_output(&o, OUT_CAP);
        sb_append(out, o.data, o.len);
    }
    free(p);
    sb_free(&o); sb_free(&cmd);
    return TOOL_OK;
}

/* ---------- web_fetch ----------
 * corbienest's own HTTP client is plain POSIX sockets and does not speak TLS (http.c), and a
 * TLS library would break the "C11 + cJSON, nothing else" promise — so the page comes in
 * through curl (or wget), which any machine that can build corbienest already has. What the
 * model gets back is readable text, not markup: a docs page is worth a tool round, its <div>
 * soup is not. */
#define WEB_MARK "<<<corbie-fetch:"

static char *find_last_bytes(const char *hay, size_t hay_len, const char *needle, size_t needle_len) {
    if (!hay || !needle || !needle_len || hay_len < needle_len) return NULL;
    for (size_t i = hay_len - needle_len + 1; i > 0; i--)
        if (memcmp(hay + i - 1, needle, needle_len) == 0)
            return (char *)(hay + i - 1);
    return NULL;
}

/* wget tells us nothing about the content type, so sniff the start of the body. */
static bool looks_like_html(const char *d, size_t len) {
    size_t n = len < 2048 ? len : 2048;
    for (size_t i = 0; i + 5 < n; i++)
        if (d[i] == '<' && (!strncasecmp(d + i, "<html", 5) || !strncasecmp(d + i, "<!doctype html", 14) ||
                            !strncasecmp(d + i, "<head", 5) || !strncasecmp(d + i, "<body", 5))) return true;
    return false;
}

/* Downloads `url`. On success `body` holds the page (owned by the caller), *status the HTTP
 * status (0 with wget, which does not report one) and `ctype` its content type. On failure
 * `err` gets a line the model can act on. */
static bool web_get(const char *url, int timeout, const char *busy, const char *verb,
                    sbuf *body, int *status, char *ctype, size_t ctype_n, char *loc, size_t loc_n, sbuf *err) {
    sb_init(body); *status = 0; if (ctype_n) ctype[0] = 0; if (loc_n) loc[0] = 0;
    char *curl_bin = find_executable("curl");
    char *wget_bin = curl_bin ? NULL : find_executable("wget");
    bool curl = curl_bin != NULL;
    if (!curl && !wget_bin) {
        sb_puts(err, "error: neither curl nor wget is installed, so corbienest cannot reach the network. Tell the user; do not guess what the page says.");
        return false;
    }
    free(curl_bin); free(wget_bin);
    sbuf cmd; sb_init(&cmd);
    if (curl) {
        /* -q MUST be first (disables ~/.curlrc); -g/--globoff disables {a,b}/[1-9] URL globbing (SSRF/rule bypass);
         * no -L: a redirect is not followed here, the new address is reported and fetched as a call of its own */
        sb_printf(&cmd, "curl -q -g -sS --proto =http,https --max-time %d --max-filesize %u --compressed -A 'corbienest/%s' "
                        "-H 'Accept: text/html,text/plain,text/markdown,application/json;q=0.9,*/*;q=0.8' "
                        "-w '\n" WEB_MARK "%%{http_code} %%{content_type}\n%%{redirect_url}>>>' -- ", timeout, WEB_MAX, CORBIE_VERSION);
        sh_quote(&cmd, url);
    } else {
        /* --no-config disables ~/.wgetrc; pipe through head -c to enforce WEB_MAX without downloading unbounded bodies,
         * and preserve wget's exit status through a tiny status file since POSIX sh has no pipefail. */
        sb_puts(&cmd, "T=$(mktemp \"${TMPDIR:-/tmp}/corbienest_wg.XXXXXX\") || exit 1; { ");
        sb_printf(&cmd, "wget --no-config -q -O - --max-redirect=0 --timeout=%d --tries=2 -U 'corbienest/%s' -- ", timeout, CORBIE_VERSION);
        sh_quote(&cmd, url);
        sb_printf(&cmd, "; echo $? >\"$T\"; } | head -c %u; rc=$(cat \"$T\" 2>/dev/null); rm -f \"$T\"; exit \"${rc:-1}\"", WEB_MAX + 1);
    }

    bool intr = false;
    int rc = run_shell(cmd.data, timeout + 5, body, &intr, WEB_MAX, busy, verb);
    sb_free(&cmd);

    /* curl's -w marker is appended after the body: binary-safe scan from end so embedded NULs cannot spoof/hide it */
    if (curl && body->len) {
        char *mark = find_last_bytes(body->data, body->len, WEB_MARK, strlen(WEB_MARK));
        if (mark) {
            /* "CODE CONTENT-TYPE\nREDIRECT>>>": the type and the address are each on their own line */
            size_t tail_len = body->len - (size_t)(mark - body->data);
            size_t mlen = strlen(WEB_MARK);
            const char *q = mark + mlen;
            size_t qlen = tail_len > mlen ? tail_len - mlen : 0;
            const char *nl = memchr(q, '\n', qlen);
            const char *end = nl ? find_last_bytes(nl + 1, qlen - (size_t)(nl + 1 - q), ">>>", 3) : NULL;
            *status = atoi(q);
            const char *sp = memchr(q, ' ', nl ? (size_t)(nl - q) : qlen);
            if (ctype_n && sp && nl && sp < nl) {
                sbuf cc; sb_init(&cc);
                sb_put_clean(&cc, sp + 1, (size_t)(nl - sp - 1), SAN_CTRL_SPACE);
                snprintf(ctype, ctype_n, "%s", cc.data ? cc.data : "");
                sb_free(&cc);
            }
            if (loc_n && nl && end && nl < end) {
                bool clean = true;   /* a server's address goes to the model and the screen: printable, no spaces */
                for (const char *c = nl + 1; c < end; c++) if ((unsigned char)*c <= 0x20 || (unsigned char)*c >= 0x7f) clean = false;
                if (clean) snprintf(loc, loc_n, "%.*s", (int)(end - nl - 1), nl + 1);
            }
            size_t at = (size_t)(mark - body->data);
            if (at && body->data[at-1] == '\n') at--;
            body->data[at] = 0; body->len = at;
        }
    }

    bool ok = true;
    if (rc == 124) { sb_printf(err, "error: fetching %s timed out after %ds", url, timeout); ok = false; }
    else if (intr) { sb_puts(err, "(the fetch was interrupted by the user with Ctrl-C)"); ok = false; }
    else if (*status >= 300 && *status < 400) {
        sb_printf(err, "error: %s redirects to %s. Redirects are not followed: if that page is wanted, call web_fetch with the new address (it is checked and confirmed like any other).",
                  url, loc[0] ? loc : "another address");
        ok = false;
    }
    else if (*status && (*status < 200 || *status >= 300))
        { sb_printf(err, "error: %s returned HTTP %d.%s", url, *status,
                    *status == 404 ? " The page does not exist — check the URL or the documentation version." : ""); ok = false; }
    /* When wget is piped to `head -c WEB_MAX+1`, hitting the cap closes the pipe and wget exits 141 (SIGPIPE) or 3 (write error). */
    else if ((curl && !*status) || (!curl && rc != 0 && !((rc == 141 || rc == 3) && body->len >= WEB_MAX))) {
        /* no HTTP response at all: DNS, TLS, connection refused. What curl said is on stderr,
         * which run_shell captured with the body — hand it to the model, it explains itself. */
        char msg[320] = "";
        if (body->len) {
            size_t n = body->len > 220 ? 220 : body->len;
            snprintf(msg, sizeof msg, ": %.*s", (int)n, body->data);
            for (char *q = msg; *q; q++) if (*q == '\n' || *q == '\r') *q = ' ';
        }
        sb_printf(err, "error: could not fetch %s (%s exited %d)%s", url, curl ? "curl" : "wget", rc, msg);
        ok = false;
    }
    else if (!body->len) { sb_printf(err, "error: %s returned nothing", url); ok = false; }
    if (!ok) sb_free(body);
    return ok;
}

static tool_status t_web_fetch(cJSON *args, sbuf *out) {
    const char *url = jstr(args, "url", NULL);
    if (!url || !*url) { sb_puts(out, "error: missing 'url'"); return TOOL_ERROR; }
    if (!g_cfg.web) { sb_puts(out, "error: web access is off in this session (the user can turn it on with /web on). Say so instead of guessing what the page says."); return TOOL_ERROR; }
    if (!url_ok(url)) { sb_printf(out, "error: web_fetch will not open '%s' — http:// or https:// only, no whitespace or control characters, and cloud-metadata addresses are refused.", url); return TOOL_ERROR; }
    int timeout = jint(args, "timeout", 30);
    if (timeout <= 0) timeout = 30;
    if (timeout > 120) timeout = 120;
    int offset = jint(args, "offset", 1);
    if (offset < 1) offset = 1;

    { sbuf su; sb_init(&su); sb_put_clean(&su, url, strlen(url), SAN_CTRL_SPACE); printf("  " C_DIM "⇣ " C_RESET C_BOLD "%s" C_RESET "\n", su.data ? su.data : ""); sb_free(&su); }
    char *reason = NULL;
    if (!confirm("Fetch this page?", CONF_FETCH, &g_always_fetch, url, &reason)) {
        sb_printf(out, "User denied fetching the page.%s%s", reason ? " Reason: " : "", reason ? reason : "");
        free(reason); return TOOL_DENIED;
    }

    sbuf o; int status; char ctype[128], loc[1024];
    if (!web_get(url, timeout, "fetching page", "fetching", &o, &status, ctype, sizeof ctype, loc, sizeof loc, out)) return TOOL_ERROR;

    bool html = ctype[0] ? (strcasestr(ctype, "html") != NULL || strcasestr(ctype, "xml") != NULL)
                         : looks_like_html(o.data, o.len);
    char base[600] = "";   /* scheme://host, so rooted links come back fetchable */
    { const char *sl = strchr(url + 8, '/'); snprintf(base, sizeof base, "%.*s", sl ? (int)(sl - url) : (int)strlen(url), url); }
    size_t tlen = 0;
    char *text = NULL;
    if (html) { text = html_to_text(o.data, o.len, base); tlen = strlen(text); }
    else { text = xstrndup(o.data, o.len); tlen = o.len; }
    sb_free(&o);

    char size[32];
    if (tlen < 2048) snprintf(size, sizeof size, "%zu bytes", tlen);
    else snprintf(size, sizeof size, "%zu KB", (tlen + 512) / 1024);
    sb_printf(out, "%s%s%s (%s of text)\n\n", url, ctype[0] ? " — " : "", ctype[0] ? ctype : "", size);
    int total = 0;
    for (size_t i = 0; i < tlen; i++) if (text[i] == '\n') total++;
    if (tlen && text[tlen-1] != '\n') total++;

    int lineno = 0, emitted = 0; bool capped = false;
    size_t start = out->len;
    const char *end = text + tlen;
    for (const char *q = text; q < end; ) {
        const char *e = memchr(q, '\n', (size_t)(end - q));
        size_t n = e ? (size_t)(e - q) : (size_t)(end - q);
        lineno++;
        if (lineno >= offset) {
            if (emitted > 0 && out->len - start + n > WEB_CAP) { capped = true; break; }
            sb_append(out, q, n);
            sb_putc(out, '\n');
            emitted++;
        }
        if (!e) break;
        q = e + 1;
    }
    if (!emitted) sb_printf(out, "(no text at line %d; the page has %d lines)\n", offset, total);
    else if (capped) sb_printf(out, "\n[showing lines %d-%d of %d; call web_fetch again with the same url and offset=%d for the rest]\n", offset, lineno - 1, total, lineno);
    free(text);
    return TOOL_OK;
}

/* ---------- web_search ----------
 * The engine is a URL template with %s where the query goes (config `search_url`, /web
 * engine), so anyone can point this at their own SearXNG instead of the default. Results
 * come back as title / URL / snippet — the model is expected to web_fetch the good one. */
const char *SEARCH_URL_DEFAULT = "https://html.duckduckgo.com/html/?q=%s";

static tool_status t_web_search(cJSON *args, sbuf *out) {
    const char *q = jstr(args, "query", NULL);
    if (!q || !*q) { sb_puts(out, "error: missing 'query'"); return TOOL_ERROR; }
    if (!g_cfg.web) { sb_puts(out, "error: web access is off in this session (the user can turn it on with /web on). Say so instead of guessing."); return TOOL_ERROR; }
    int max = jint(args, "max_results", 8);
    if (max < 1) max = 1;
    if (max > 20) max = 20;

    const char *tmpl = g_cfg.search_url && *g_cfg.search_url ? g_cfg.search_url : SEARCH_URL_DEFAULT;
    char *enc = url_encode(q);
    sbuf u; sb_init(&u);
    const char *pct = strstr(tmpl, "%s");
    if (pct) { sb_append(&u, tmpl, (size_t)(pct - tmpl)); sb_puts(&u, enc); sb_puts(&u, pct + 2); }
    else { sb_puts(&u, tmpl); sb_puts(&u, enc); }   /* a template without %s: the query goes on the end */
    free(enc);
    char *url = sb_detach(&u);
    if (!url_ok(url)) { sb_printf(out, "error: the search engine URL '%s' is not usable (see /web engine)", url); free(url); return TOOL_ERROR; }
    char ehost[512] = ""; url_host(url, ehost, sizeof ehost);

    { sbuf sq; sb_init(&sq); sb_put_clean(&sq, q, strlen(q), SAN_CTRL_SPACE); printf("  " C_DIM "⌕ " C_RESET C_BOLD "%s" C_RESET C_DIM " · %s" C_RESET "\n", sq.data ? sq.data : "", ehost); sb_free(&sq); }
    char *reason = NULL;
    if (!confirm("Search the web?", CONF_FETCH, &g_always_fetch, url, &reason)) {
        sb_printf(out, "User denied the search.%s%s", reason ? " Reason: " : "", reason ? reason : "");
        free(reason); free(url); return TOOL_DENIED;
    }

    sbuf o; int status; char ctype[128], loc[1024];
    if (!web_get(url, 30, "searching the web", "searching", &o, &status, ctype, sizeof ctype, loc, sizeof loc, out)) { free(url); return TOOL_ERROR; }

    int n = 0;
    char *list = search_results_text(o.data, o.len, url, max, &n);
    sb_free(&o);
    if (!n) {
        sb_printf(out, "error: %s returned no results that could be read (the engine may have changed its page or refused the request). "
                       "Try different words, or web_fetch a documentation URL directly.", ehost);
        free(list); free(url);
        return TOOL_ERROR;
    }
    sb_printf(out, "%d result%s for \"%s\" via %s — web_fetch the best one, the snippets are not the docs.\n\n",
              n, n == 1 ? "" : "s", q, ehost);
    sb_puts(out, list);
    if (out->len > WEB_CAP) cap_output(out, WEB_CAP);
    free(list); free(url);
    return TOOL_OK;
}

/* ---------- task (sub-agent) ---------- */
/* the sub-agent flag of t_task, set for a batch of sub-agents that the turn loop runs (main.c) */
void tools_in_subagent(bool on) { g_in_subagent = on; }
tools_subagent_fn tools_subagent = NULL;
char *tools_arg_list(cJSON *args, const char *key) {
    cJSON *v = args ? cJSON_GetObjectItemCaseSensitive(args, key) : NULL;
    if (cJSON_IsString(v)) return v->valuestring[0] ? xstrdup(v->valuestring) : NULL;
    if (!cJSON_IsArray(v)) return NULL;
    sbuf b; sb_init(&b);
    cJSON *e;
    cJSON_ArrayForEach(e, v) if (cJSON_IsString(e) && e->valuestring[0]) sb_printf(&b, "%s%s", b.len ? "," : "", e->valuestring);
    return b.len ? sb_detach(&b) : NULL;
}
static tool_status t_task(cJSON *args, sbuf *out) {
    const char *desc = jstr(args, "description", "sub-agent");
    const char *prompt = jstr(args, "prompt", NULL);
    if (!prompt || !*prompt) { sb_puts(out, "error: missing 'prompt'"); return TOOL_ERROR; }
    if (!tools_subagent) { sb_puts(out, "error: sub-agents are not available here"); return TOOL_ERROR; }
    if (g_in_subagent) { sb_puts(out, "error: a sub-agent cannot start another sub-agent; do the work yourself"); return TOOL_ERROR; }
    g_in_subagent = true;
    char *skills = tools_arg_list(args, "skills");
    task_req t = { desc, prompt, jstr(args, "agent", NULL), skills, jstr(args, "isolation", NULL) };
    int rc = tools_subagent(&t, out);
    free(skills);
    g_in_subagent = false;
    return rc == 0 ? TOOL_OK : TOOL_ERROR;
}

/* ---------- exit (the model sees the user is leaving) ----------
 * The call only sets a flag: main.c ends the program when the turn is over, so the reply that says
 * goodbye is still written and the session is saved as on /quit. */
static bool g_exit_asked = false;
bool tools_exit_asked(void) { return g_exit_asked; }
void tools_exit_clear(void) { g_exit_asked = false; }
/* The task list (todo_write): the model's own plan for this request, shown in the transcript and saved with the session.
 * Not a tool the sub-agents have (run_subagent offers its own list). */
static cJSON *g_todos;
cJSON *tools_todos_get(void) { return g_todos; }
void tools_todos_set(cJSON *list) { cJSON_Delete(g_todos); g_todos = list; }
void tools_todo_render(sbuf *out) {
    if (!g_todos || !cJSON_GetArraySize(g_todos)) return;
    int done = 0, n = 0;
    cJSON *t;
    cJSON_ArrayForEach(t, g_todos) { n++; cJSON *s = cJSON_GetObjectItemCaseSensitive(t, "status"); if (cJSON_IsString(s) && !strcmp(s->valuestring, "completed")) done++; }
    sb_printf(out, "Tasks (%d of %d done)\n", done, n);
    cJSON_ArrayForEach(t, g_todos) {
        cJSON *c = cJSON_GetObjectItemCaseSensitive(t, "content"), *s = cJSON_GetObjectItemCaseSensitive(t, "status");
        const char *st = cJSON_IsString(s) ? s->valuestring : "pending";
        sb_printf(out, "  %s %s\n", !strcmp(st, "completed") ? "☑" : !strcmp(st, "in_progress") ? "◐" : "☐", cJSON_IsString(c) ? c->valuestring : "");
    }
}
static tool_status t_todo_write(cJSON *args, sbuf *out) {
    cJSON *todos = cJSON_GetObjectItemCaseSensitive(args, "todos");
    if (!cJSON_IsArray(todos)) { sb_puts(out, "error: todos must be an array of {content, status}"); return TOOL_ERROR; }
    cJSON *list = cJSON_CreateArray(), *t;
    int busy = 0, i = 0;
    cJSON_ArrayForEach(t, todos) {
        i++;
        cJSON *c = cJSON_GetObjectItemCaseSensitive(t, "content"), *s = cJSON_GetObjectItemCaseSensitive(t, "status");
        const char *st = cJSON_IsString(s) ? s->valuestring : "";
        if (!cJSON_IsString(c) || !c->valuestring[0]) { cJSON_Delete(list); sb_printf(out, "error: task %d has no content", i); return TOOL_ERROR; }
        if (strcmp(st, "pending") && strcmp(st, "in_progress") && strcmp(st, "completed")) {
            cJSON_Delete(list); sb_printf(out, "error: task %d: status must be pending, in_progress or completed", i); return TOOL_ERROR;
        }
        if (!strcmp(st, "in_progress")) busy++;
        cJSON *n = cJSON_CreateObject();
        cJSON_AddStringToObject(n, "content", c->valuestring); cJSON_AddStringToObject(n, "status", st);
        cJSON_AddItemToArray(list, n);
    }
    if (busy > 1) { cJSON_Delete(list); sb_puts(out, "error: only one task may be in_progress at a time"); return TOOL_ERROR; }
    tools_todos_set(list);
    if (!cJSON_GetArraySize(list)) sb_puts(out, "Task list cleared.");
    else tools_todo_render(out);
    return TOOL_OK;
}

static tool_status t_exit(sbuf *out) {
    if (g_in_subagent) { sb_puts(out, "error: a sub-agent cannot end the program"); return TOOL_ERROR; }
    g_exit_asked = true;
    sb_puts(out, "ok: the program ends after this reply. Say goodbye in one short line.");
    return TOOL_OK;
}

/* ---------- code_outline / code_search / code_symbol (semantic repo index) ---------- */
static repo_index *active_index(bool *owned) {
    *owned = false;
    if (!g_cfg.index) return NULL;
    if (g_tool_root) {   /* inside a scratch worktree copy: query the copy itself without polluting the main index */
        repo_index *tmp = repo_index_open(".");
        if (tmp) *owned = true;
        return tmp;
    }
    if (tools_index_ensure) return tools_index_ensure();
    if (!g_tools_idx) {
        g_tools_idx = repo_index_open(".");
        g_tools_idx_owned = (g_tools_idx != NULL);
    }
    return g_tools_idx;
}
static void release_index(repo_index *idx, bool owned) {
    if (!owned || !idx) return;
    repo_index_free(idx);
    repo_index_clear_cache(".");
}

static tool_status t_code_outline(cJSON *args, sbuf *out) {
    if (!g_cfg.index) { sb_puts(out, "error: repository index is off (/index on to enable)"); return TOOL_ERROR; }
    bool owned = false;
    repo_index *idx = active_index(&owned);
    if (!idx) { sb_puts(out, "error: could not open repository index"); return TOOL_ERROR; }
    repo_index_outline(idx, jstr(args, "path", "."), jint(args, "max_lines", 120), out);
    release_index(idx, owned);
    return TOOL_OK;
}

static tool_status t_code_search(cJSON *args, sbuf *out) {
    if (!g_cfg.index) { sb_puts(out, "error: repository index is off (/index on to enable)"); return TOOL_ERROR; }
    const char *q = jstr(args, "query", NULL);
    if (!q || !*q) { sb_puts(out, "error: missing 'query'"); return TOOL_ERROR; }
    bool owned = false;
    repo_index *idx = active_index(&owned);
    if (!idx) { sb_puts(out, "error: could not open repository index"); return TOOL_ERROR; }
    repo_index_search(idx, q, jstr(args, "kind", NULL), jstr(args, "path", NULL), jint(args, "limit", 10), out);
    release_index(idx, owned);
    return TOOL_OK;
}

static tool_status t_code_symbol(cJSON *args, sbuf *out) {
    if (!g_cfg.index) { sb_puts(out, "error: repository index is off (/index on to enable)"); return TOOL_ERROR; }
    const char *nm = jstr(args, "name", NULL);
    if (!nm || !*nm) { sb_puts(out, "error: missing 'name'"); return TOOL_ERROR; }
    bool owned = false;
    repo_index *idx = active_index(&owned);
    if (!idx) { sb_puts(out, "error: could not open repository index"); return TOOL_ERROR; }
    repo_index_symbol_ex(idx, nm, jstr(args, "file", NULL), jbool(args, "include_body", true),
                         jbool(args, "include_refs", true), jint(args, "call_context", 0), out);
    release_index(idx, owned);
    return TOOL_OK;
}

/* ---------- advisor (a stronger model, consulted) ---------- */
tools_advisor_fn tools_advisor = NULL;
static tool_status t_advisor(cJSON *args, sbuf *out) {
    const char *q = jstr(args, "question", NULL);
    if (!q) q = jstr(args, "prompt", NULL);
    if (!q) q = jstr(args, "query", "");
    if (!tools_advisor || !g_cfg.advisor) { sb_puts(out, "error: no advisor is set in this session (the user can set one with /advisor MODEL). Carry on by yourself."); return TOOL_ERROR; }
    if (g_in_subagent) { sb_puts(out, "error: the advisor is not available to a sub-agent; report what you found and let the main agent ask"); return TOOL_ERROR; }
    return tools_advisor(q, out) == 0 ? TOOL_OK : TOOL_ERROR;
}

/* ---------- dispatch ---------- */
/* ---------- hooks ----------
 * A hook is a shell command the user keeps for this project, in the config directory's hooks/ file (kept like the
 * permission rules: never read from the project tree, where a cloned repository could put commands). One per line:
 *   pre TOOL COMMAND    before a tool call. TOOL is the tool's name or a glob (* for all). Exit 2 stops the call, and
 *                       what the hook printed is the reason the model is given; a timeout, an interrupt or a hook that
 *                       could not run stops it too. Any other exit lets it run.
 *   post TOOL COMMAND   after a tool call; what it prints is added to the result, as a note for the model.
 *   start COMMAND       when corbienest starts; stop COMMAND when a request ends. What they print is shown.
 * A hook reads the event as JSON on its standard input: {"event", "tool", "input", "result", "cwd"}. Hooks run for the
 * model's tool calls; the user's own !lines are not hooked. */
#define HOOK_MAX 64
#define HOOK_TIMEOUT 60
static char *g_hook[HOOK_MAX]; static int g_hook_n = 0;

static const char *hook_path(void) {
    static char path[1200];
    char cwd[PATH_MAX]; project_dir(cwd, sizeof cwd);
    unsigned long long h = fnv1a_64(cwd);
    snprintf(path, sizeof path, "%s/hooks/%016llx.hooks", config_dir(), h);
    return path;
}
void tools_hooks_load(void) {
    for (int i = 0; i < g_hook_n; i++) free(g_hook[i]);
    g_hook_n = 0;
    size_t n; char *d = read_whole_file(hook_path(), &n, 64 * 1024);
    if (!d) return;
    char *save = NULL;
    for (char *l = strtok_r(d, "\n", &save); l && g_hook_n < HOOK_MAX; l = strtok_r(NULL, "\n", &save)) {
        while (*l == ' ' || *l == '\t') l++;
        size_t k = strlen(l); while (k && (l[k-1] == ' ' || l[k-1] == '\r' || l[k-1] == '\t')) l[--k] = 0;
        if (!*l || *l == '#') continue;
        g_hook[g_hook_n++] = xstrdup(l);
    }
    free(d);
}
static void hooks_save(void) {
    if (!g_hook_n) { unlink(hook_path()); return; }
    sbuf b; sb_init(&b);
    sb_puts(&b, "# corbienest hooks for this project — one per line: pre TOOL COMMAND, post TOOL COMMAND, start COMMAND, stop COMMAND (see /hooks)\n");
    for (int i = 0; i < g_hook_n; i++) sb_printf(&b, "%s\n", g_hook[i]);
    char dir[1100]; snprintf(dir, sizeof dir, "%s/hooks", config_dir());
    mkdir_p(dir);
    write_whole_file_atomic(hook_path(), b.data, b.len);
    sb_free(&b);
}
int tools_hooks_count(void) { return g_hook_n; }
const char *tools_hooks_get(int i) { return i >= 0 && i < g_hook_n ? g_hook[i] : NULL; }
bool tools_hooks_add(const char *line) {
    for (int i = 0; i < g_hook_n; i++) if (!strcmp(g_hook[i], line)) return false;
    if (g_hook_n >= HOOK_MAX) return false;
    g_hook[g_hook_n++] = xstrdup(line);
    hooks_save();
    return true;
}
bool tools_hooks_remove(int i) {
    if (i < 0 || i >= g_hook_n) return false;
    free(g_hook[i]); memmove(g_hook + i, g_hook + i + 1, sizeof(char*) * (size_t)(g_hook_n - i - 1)); g_hook_n--;
    hooks_save();
    return true;
}
void tools_hooks_clear(void) { for (int i = 0; i < g_hook_n; i++) free(g_hook[i]); g_hook_n = 0; unlink(hook_path()); }

/* Is this hook line an `event` hook (for `tool`, when it is a pre or post hook)? *cmd is its command. */
bool hook_match(const char *line, const char *event, const char *tool, const char **cmd) {
    if (!line || !event) return false;
    size_t el = strlen(event);
    if (strncmp(line, event, el) || line[el] != ' ') return false;
    const char *r = line + el + 1;
    if (!strcmp(event, "pre") || !strcmp(event, "post")) {
        const char *sp = strchr(r, ' ');
        if (!sp) return false;
        if (tool) {
            char pat[128]; size_t pl = (size_t)(sp - r);
            if (pl >= sizeof pat) return false;
            memcpy(pat, r, pl); pat[pl] = 0;
            if (!glob_match(pat, tool)) return false;
        }
        r = sp + 1; while (*r == ' ') r++;
    }
    if (!*r) return false;
    if (cmd) *cmd = r;
    return true;
}

/* Runs a hook's command with the event on its standard input. Returns the exit code, or run_shell's (124 timed out,
 * 130 interrupted, -1 could not run); what it printed goes to out. */
static int hook_run(const char *cmd, cJSON *ev, sbuf *out, bool *interrupted) {
    char *txt = cJSON_PrintUnformatted(ev);
    if (!txt) { *interrupted = false; return -1; }
    const char *tmpdir = getenv("TMPDIR");
    char tmp[1100]; snprintf(tmp, sizeof tmp, "%s/corbienest_hook_XXXXXX", tmpdir && *tmpdir ? tmpdir : "/tmp");
    int fd = mkstemp(tmp);
    if (fd < 0) { free(txt); *interrupted = false; return -1; }
    bool wok = write_all_eintr(fd, txt, strlen(txt));
    close(fd); free(txt);
    if (!wok) { unlink(tmp); *interrupted = false; return -1; }
    sbuf full; sb_init(&full);
    sb_printf(&full, "( %s\n) < ", cmd);   /* the newline keeps a comment at the end of cmd from eating the ) */
    sb_put_sh_quote(&full, tmp);
    int rc = run_shell(full.data, HOOK_TIMEOUT, out, interrupted, OUT_CAP * 2, "running a hook", "hook");
    sb_free(&full);
    unlink(tmp);
    return rc;
}
/* The event as the hook reads it. `result` is cut to a bounded size. */
static cJSON *hook_event(const char *event, const char *tool, cJSON *input, const char *result) {
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "event", event);
    if (tool) cJSON_AddStringToObject(e, "tool", tool);
    if (input) cJSON_AddItemToObject(e, "input", cJSON_Duplicate(input, 1));
    if (result) { char *r = xstrndup(result, 8192); cJSON_AddStringToObject(e, "result", r); free(r); }
    char cwd[1024]; if (getcwd(cwd, sizeof cwd)) cJSON_AddStringToObject(e, "cwd", cwd);
    return e;
}
static void hook_say(const char *text, const char *color) {
    if (!text || !*text) return;
    const char *nl = strchr(text, '\n');
    size_t len = nl ? (size_t)(nl - text) : strlen(text);
    sbuf clean; sb_init(&clean);
    sb_put_clean(&clean, text, len, SAN_CTRL_SPACE);
    printf("  %s%s" C_RESET "\n", color, clean.data ? clean.data : "");
    sb_free(&clean);
}
/* Before a tool call: true if a hook stops it, and why goes to `why`. */
static bool hook_pre(const char *tool, cJSON *input, sbuf *why) {
    for (int i = 0; i < g_hook_n; i++) {
        const char *cmd;
        if (!hook_match(g_hook[i], "pre", tool, &cmd)) continue;
        cJSON *e = hook_event("pre", tool, input, NULL);
        sbuf out; sb_init(&out); bool intr = false;
        int rc = hook_run(cmd, e, &out, &intr);
        cJSON_Delete(e);
        const char *said = out.data && *out.data ? out.data : "";
        if (rc == 0) { sb_free(&out); continue; }
        if (rc == 2 || rc == 124 || rc == 130 || rc == -1) {
            if (rc == 2) sb_printf(why, "blocked by a hook (%s): %s", cmd, *said ? said : "no reason given");
            else sb_printf(why, "blocked: the hook (%s) %s", cmd, rc == 124 ? "timed out" : rc == 130 ? "was interrupted" : "could not run");
            printf("  " C_YELLOW "hook" C_RESET " " C_RED "stopped %s" C_RESET "\n", tool);
            hook_say(why->data, C_DIM);
            sb_free(&out);
            return true;
        }
        printf("  " C_DIM "hook exited %d: %s" C_RESET "\n", rc, cmd);
        sb_free(&out);
    }
    return false;
}
/* After a tool call: what the hooks print is added to its result, for the model. */
static void hook_post(const char *tool, cJSON *input, sbuf *result) {
    for (int i = 0; i < g_hook_n; i++) {
        const char *cmd;
        if (!hook_match(g_hook[i], "post", tool, &cmd)) continue;
        cJSON *e = hook_event("post", tool, input, result->data ? result->data : "");
        sbuf out; sb_init(&out); bool intr = false;
        int rc = hook_run(cmd, e, &out, &intr);
        cJSON_Delete(e);
        if (out.len) sb_printf(result, "\n[hook %s: exit %d]\n%s", cmd, rc, out.data);
        else if (rc != 0) sb_printf(result, "\n[hook %s: exit %d]\n", cmd, rc);
        sb_free(&out);
    }
}
/* The start and stop events: the hooks run, and what they print is shown. */
void tools_hook_event(const char *event) {
    for (int i = 0; i < g_hook_n; i++) {
        const char *cmd;
        if (!hook_match(g_hook[i], event, NULL, &cmd)) continue;
        cJSON *e = hook_event(event, NULL, NULL, NULL);
        sbuf out; sb_init(&out); bool intr = false;
        int rc = hook_run(cmd, e, &out, &intr);
        cJSON_Delete(e);
        if (out.len) { sb_putc(&out, '\n'); for (char *l = out.data; *l; ) { char *nl = strchr(l, '\n'); if (!nl) break; *nl = 0; printf("  " C_DIM "%s" C_RESET "\n", l); l = nl + 1; } }
        if (rc != 0) printf("  " C_DIM "hook %s exited %d" C_RESET "\n", cmd, rc);
        sb_free(&out);
    }
}

tool_status tools_execute(const char *name, cJSON *args, sbuf *out) {
    cJSON *tmp = NULL;
    if (!args || !cJSON_IsObject(args)) { tmp = cJSON_CreateObject(); args = tmp; }
    bool hooked = !tools_no_confirm && g_hook_n > 0;   /* the model's calls; the user's own !lines are not hooked */
    cJSON *hargs = args;   /* in a copy, the hooks are told the path the tool uses, not the project's one the model named */
    if (hooked && g_tool_root && g_tool_mirror) {
        const char *hp = jstr(args, "path", NULL);
        if (hp) { char *m = tool_path(hp); hargs = cJSON_Duplicate(args, 1); cJSON_ReplaceItemInObjectCaseSensitive(hargs, "path", cJSON_CreateString(m)); free(m); }
    }
    if (hooked) {
        sbuf why; sb_init(&why);
        if (hook_pre(name, hargs, &why)) { sb_clear(out); sb_puts(out, why.data); sb_free(&why); if (hargs != args) cJSON_Delete(hargs); if (tmp) cJSON_Delete(tmp); return TOOL_DENIED; }
        sb_free(&why);
    }
    tool_status st;
    if (!strcmp(name, "read_file")) st = t_read_file(args, out);
    else if (!strcmp(name, "write_file")) st = t_write_file(args, out);
    else if (!strcmp(name, "edit_file")) st = t_edit_file(args, out);
    else if (!strcmp(name, "list_dir")) st = t_list_dir(args, out);
    else if (!strcmp(name, "grep")) st = t_grep(args, out);
    else if (!strcmp(name, "code_outline")) st = t_code_outline(args, out);
    else if (!strcmp(name, "code_search")) st = t_code_search(args, out);
    else if (!strcmp(name, "code_symbol")) st = t_code_symbol(args, out);
    else if (!strcmp(name, "bash") || !strcmp(name, "shell") || !strcmp(name, "run_command")) st = t_bash(args, out);
    else if (!strcmp(name, "web_fetch") || !strcmp(name, "fetch_url") || !strcmp(name, "fetch")) st = t_web_fetch(args, out);
    else if (!strcmp(name, "web_search") || !strcmp(name, "search_web") || !strcmp(name, "search")) st = t_web_search(args, out);
    else if (!strcmp(name, "task")) st = t_task(args, out);
    else if (!strcmp(name, "advisor")) st = t_advisor(args, out);
    else if (!strcmp(name, "todo_write")) st = t_todo_write(args, out);
    else if (!strcmp(name, "bash_job")) st = t_bash_job(args, out);
    else if (mcp_is_tool(name)) st = t_mcp(name, args, out);
    else if (!strcmp(name, "exit")) st = t_exit(out);
    else { sb_printf(out, "error: unknown tool '%s'. Available tools: %s", name, tools_summary_line()); st = TOOL_ERROR; }
    if (hooked) hook_post(name, hargs, out);
    if (hargs != args) cJSON_Delete(hargs);
    if (tmp) cJSON_Delete(tmp);
    /* what a tool returned goes to the terminal and into the request: replace embedded NULs and invalid UTF-8 without truncating */
    if (out->data && memchr(out->data, 0, out->len)) {
        sbuf clean; sb_init(&clean);
        for (size_t i = 0; i < out->len; i++) {
            if (out->data[i] == 0) sb_append(&clean, "\xef\xbf\xbd", 3);
            else sb_putc(&clean, out->data[i]);
        }
        sb_free(out);
        *out = clean;
    }
    if (out->data && !utf8_ok(out->data, out->len)) { char *fx = utf8_fix(out->data); sb_clear(out); sb_puts(out, fx); free(fx); }
    return st;
}

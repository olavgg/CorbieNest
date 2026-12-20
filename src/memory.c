/* Project memory: extraction, snapshot/prune, detached worker (--memory-worker), and /memory. */
#define _GNU_SOURCE
#include "app.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static char *g_memory = NULL;      /* contents of MEMORY_PATH (see memory_*) */
static bool  g_in_mem_worker = false; /* true inside --memory-worker child process */

/* ---------- project memory ----------
 * Like Claude Code's auto-memory: a per-project markdown file (MEMORY_PATH, in the working
 * directory) that the *model* curates. It is loaded into the system prompt of every request,
 * the model may edit it directly with edit_file, and at the end of every request a quiet
 * extraction call asks the model whether this exchange taught it anything durable — who the
 * user is, feedback on how to work, project goals/decisions/constraints, references — and,
 * if so, to return the updated file (or NO_CHANGE). Off with /memory off (saved in config). */
#define MEMORY_MAX    (24 * 1024)     /* larger files are cut when loaded; the model is told to keep it short */
#define MEMORY_MAX_TOKENS 6144   /* num_predict cap for the memory-update call (a full MEMORY_MAX file fits) */

/* The file as the model is shown it (at most MEMORY_MAX bytes, whole lines). NULL: no file. Malloc'd. */
static char *memory_read(void) {
    if (!is_file(MEMORY_PATH)) return NULL;
    size_t n; char *d = read_whole_file(MEMORY_PATH, &n, MEMORY_MAX);
    if (!d) return NULL;
    if (n >= MEMORY_MAX) { char *nl = strrchr(d, '\n'); if (nl) *nl = 0; }
    char *ok = utf8_fix(d);   /* a Latin-1 file must not make the request body invalid */
    free(d);
    return ok;
}

void load_memory(void) { free(g_memory); g_memory = memory_read(); }

static const char *MEMORY_TEMPLATE =
    "# Project memory\n\n"
    "<!-- Kept by corbienest (" MEMORY_PATH "). Loaded into every request; updated by the model after each request\n"
    "     and editable by hand. One durable fact per bullet; keep it short. -->\n\n"
    "## User\n\n## Feedback\n\n## Project\n\n## Reference\n";

static const char *MEMORY_RULES =
    "The memory file has four sections. Save only what will still matter in a future session:\n"
    "- User: who the user is (role, expertise, preferences, tools they like).\n"
    "- Feedback: guidance the user gave on how to work — corrections and confirmed approaches — with the why.\n"
    "- Project: goals, decisions, constraints and ongoing work that cannot be derived from the code or git history; write dates as absolute dates.\n"
    "- Reference: pointers to external things (URLs, tickets, dashboards, hosts).\n"
    "Do NOT save what the repository already records (code structure, what a file contains, fixes just made), transient task state, "
    "or anything only relevant to the current conversation. Update or delete facts that turned out wrong; merge duplicates. "
    "Keep the whole file under ~80 lines, one bullet per fact.";


/* Ask the model (quietly, without tools) to fold anything worth remembering from the
 * exchanges since g_messages[first] into the memory file. In one-shot (-p) runs the file is
 * only touched if the project directory already exists, so `corbienest -p` leaves no litter.
 *
 * This is a separate prompt, so it evicts Ollama's prompt cache for the conversation and the
 * next request re-evaluates the whole context: that is why it is not run after every request
 * but batched — memory_note() counts finished requests and memory_flush() runs the call once
 * g_cfg.memory_every of them are pending, or when the conversation is about to go away
 * (exit, /clear, /compact, /cd, /resume).
 *
 * The update does not hold the prompt. An interactive run hands it to a worker process
 * (memory_spawn: `corbienest --memory-worker SNAPSHOT FD`, started with setsid and no terminal, which
 * nothing waits for; memory_worker() below), and memory_reap() collects it at the prompt: its usage is
 * counted, and a file it wrote is loaded and said so. A one-shot run does it here, because its process
 * ends right after. Either way the update takes a lock (memory_lock) for the read, the call and the write,
 * so two updates never interleave, and it writes only if the file is still what it read: a `# fact` or an
 * edit made meanwhile wins, and this update's exchange is then not learned from. */
static int g_mem_first = -1;      /* index of the first message not yet folded into memory (-1 = none pending) */
static double g_mem_due = 0;      /* when the pending extraction runs anyway (mono_now seconds; 0 = not armed): see memory_arm_idle */
static int g_mem_pending = 0;     /* finished requests since the last flush */

/* What one update did: whether the model was called (its usage is counted), and whether the file was written. */
typedef struct { bool called, written; chat_stats st; } mem_result;

/* Strip an optional ```markdown fence around the model's reply. Returns a malloc'd string. */
static char *unfence(const char *t) {
    while (*t == ' ' || *t == '\n' || *t == '\r' || *t == '\t') t++;
    size_t n = strlen(t);
    while (n && (t[n-1] == ' ' || t[n-1] == '\n' || t[n-1] == '\r' || t[n-1] == '\t')) n--;
    if (n >= 6 && !strncmp(t, "```", 3) && !strncmp(t + n - 3, "```", 3)) {
        const char *b = strchr(t, '\n'); if (!b || b >= t + n - 3) return xstrndup(t, n);
        b++; size_t e = n - 3; while (e > (size_t)(b - t) && (t[e-1] == '\n' || t[e-1] == ' ')) e--;
        return xstrndup(b, e - (size_t)(b - t));
    }
    return xstrndup(t, n);
}

/* The lock of this project's memory update: a file in the config directory, named by a hash of the working
 * directory. The memory file itself cannot hold it, since each write replaces it. -1 when there is none
 * (the update then runs without one). */
static int memory_lock(void) {
    char dir[1100]; snprintf(dir, sizeof dir, "%s/memory-locks", config_dir());
    if (mkdir_p(dir) != 0) return -1;
    unsigned long long h = 1469598103934665603ULL;   /* FNV-1a */
    for (const char *p = g_cwd; *p; p++) { h ^= (unsigned char)*p; h *= 1099511628211ULL; }
    char path[1200]; snprintf(path, sizeof path, "%s/%016llx.lock", dir, h);
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    while (flock(fd, LOCK_EX) != 0) if (errno != EINTR) { close(fd); return -1; }
    return fd;
}

/* The messages of the extraction call: the rules and the file as it is, then the exchange since g_messages[first]. */
static cJSON *memory_messages(int first, int total, const char *base) {
    cJSON *msgs = cJSON_CreateArray();
    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "role", "system");
    sbuf sp; sb_init(&sp);
    sb_printf(&sp, "You maintain the persistent memory file %s of a coding assistant. You are shown the exchange that just finished. %s\n\n"
                   "Current memory file:\n\n%s", MEMORY_PATH, MEMORY_RULES, base ? base : MEMORY_TEMPLATE);
    cJSON_AddStringToObject(sys, "content", sp.data); sb_free(&sp);
    cJSON_AddItemToArray(msgs, sys);
    for (int i = first; i < total; i++) {
        cJSON *m = cJSON_GetArrayItem(g_messages, i);
        cJSON *role = cJSON_GetObjectItemCaseSensitive(m, "role");
        cJSON *c = cJSON_GetObjectItemCaseSensitive(m, "content");
        cJSON *tc = cJSON_GetObjectItemCaseSensitive(m, "tool_calls");
        const char *r = cJSON_IsString(role) ? role->valuestring : "user";
        cJSON *n = cJSON_CreateObject();
        /* keep it plain: tool results become user text (no tools are offered on this call) */
        cJSON_AddStringToObject(n, "role", !strcmp(r, "assistant") ? "assistant" : "user");
        sbuf b; sb_init(&b);
        if (!strcmp(r, "tool")) { cJSON *tn = cJSON_GetObjectItemCaseSensitive(m, "tool_name"); sb_printf(&b, "[result of %s]\n", cJSON_IsString(tn) ? tn->valuestring : "tool"); }
        if (cJSON_IsString(c) && c->valuestring[0]) {
            size_t len = strlen(c->valuestring), cap = 4000, keep = utf8_cut(c->valuestring, len, cap);
            sb_append(&b, c->valuestring, keep);
            if (len > keep) sb_puts(&b, "\n[…truncated]");
        }
        if (cJSON_IsArray(tc)) {
            char *t = cJSON_PrintUnformatted(tc);
            if (t) { size_t tl = strlen(t); sb_printf(&b, "%s[tool calls] %.*s", b.len ? "\n" : "", (int)utf8_cut(t, tl, 600), t); free(t); }
        }
        if (!b.len) sb_puts(&b, "(empty)");
        cJSON_AddStringToObject(n, "content", b.data); sb_free(&b);
        cJSON_AddItemToArray(msgs, n);
    }
    cJSON *u = cJSON_CreateObject();
    cJSON_AddStringToObject(u, "role", "user");
    cJSON_AddStringToObject(u, "content",
        "Update the memory file with anything durable this exchange revealed, following the rules. "
        "If nothing is worth saving, reply with exactly NO_CHANGE. Otherwise reply with the complete updated memory file "
        "in markdown, keeping the existing headings, and nothing else.");
    cJSON_AddItemToArray(msgs, u);
    return msgs;
}

/* The one model call of an update, with no terminal in it (the worker runs it too): one unstreamed request to the
 * model that does the work, Ollama's /api/chat or a hosted provider's. NULL: no answer (*aborted if it was stopped). */
static cJSON *memory_call(cJSON *msgs, chat_stats *st, bool *aborted) {
    memset(st, 0, sizeof *st); *aborted = false;
    const char *model = g_cfg.model;
    char err[512] = ""; http_result res; sbuf out; sb_init(&out);
    cJSON *reply = NULL;
    /* a background call: no thinking (it only adds latency here), a hard cap on the reply so a
     * runaway generation cannot hang the prompt */
    ollama_call.think = 0; ollama_call.num_predict = MEMORY_MAX_TOKENS; ollama_call.busy = "updating memory";
    const provider_def *p = provider_find(model, NULL);
    if (provider_works(p)) {
        char *body = provider_turn_request(msgs, NULL);
        const char *hdrs[4]; sbuf keep;
        bool ok = body && provider_call_headers(model, hdrs, &keep, err, sizeof err);
        if (ok) {
            http_opts ho = { .interrupt_fd = -1, .idle_timeout_ms = 0, .headers = hdrs };
            int rc = 0; bool dropped = false;
            const char *mid = model; provider_find(model, &mid);
            for (int calls = 1;; calls++) {   /* a Flex call (Gemini) is made again after a 503/429, or at Standard when the model has no Flex: no terminal here to say so (the worker prints nothing: the note is quiet) */
                rc = http_request_opts(provider_base_url(p), "POST", provider_chat_path(p), body, &out, NULL, NULL, &ho, &res);
                if (rc != 0 || res.aborted || !provider_body_flex(body)) break;
                if (!dropped && flex_refused(res.status, out.data)) {
                    char *plain = provider_flex_refuse(p, mid, true) ? provider_without_tier(body) : NULL;
                    if (!plain) break;
                    free(body); body = plain; dropped = true; calls--;
                } else {
                    int wait = flex_retry_status(res.status) ? retry_delay_s(calls) : 0;
                    if (wait <= 0 || !g_in_mem_worker) break;
                    sleep((unsigned)wait);
                }
                sb_free(&out); sb_init(&out);
            }
            if (rc == 0) { *aborted = res.aborted; if (!*aborted) reply = provider_turn_reply(model, out.data, res.status, st, err, sizeof err); }
            else snprintf(err, sizeof err, "%s", res.err);
            sb_free(&keep);
        } else if (!body) snprintf(err, sizeof err, "the request could not be built");
        free(body);
    } else {
        char *body = ollama_chat_request(msgs, NULL);
        if (body) {
            http_opts ho = { .interrupt_fd = -1, .idle_timeout_ms = 0 };
            int rc = http_request_opts(g_cfg.host, "POST", "/api/chat", body, &out, NULL, NULL, &ho, &res);
            if (rc == 0) { *aborted = res.aborted; if (!*aborted) reply = ollama_chat_reply(out.data, res.status, true, st, err, sizeof err); }
            else snprintf(err, sizeof err, "%s", res.err);
        } else snprintf(err, sizeof err, "the request could not be built");
        free(body);
    }
    ollama_call_reset();
    sb_free(&out);
    return reply;
}

/* One update, in this process: the file as it is under the lock, the exchange since g_messages[first] folded into
 * it by one call, and the result written if the file has not changed meanwhile. Prints only when interactive. */
static void memory_work(int first, mem_result *r) {
    memset(r, 0, sizeof *r);
    int total = cJSON_GetArraySize(g_messages);
    if (first < 0 || first >= total) first = 0;   /* e.g. auto-compact replaced the conversation */
    if (total - first < 2) return;                 /* no reply: nothing to learn */
    char *base = memory_read();
    cJSON *msgs = memory_messages(first, total, base);
    if (g_cfg.interactive) { printf(C_DIM "✎ updating memory…" C_RESET); fflush(stdout); }
    bool ab = false;
    cJSON *reply = memory_call(msgs, &r->st, &ab);
    r->called = true;
    cJSON_Delete(msgs);
    if (g_cfg.interactive) { fputs("\r\x1b[2K", stdout); term_status_refresh(); }
    if (!reply) { free(base); return; }
    cJSON *c = cJSON_GetObjectItemCaseSensitive(reply, "content");
    char *text = unfence(cJSON_IsString(c) ? c->valuestring : "");
    cJSON_Delete(reply);
    bool cut = !strcmp(r->st.done_reason, "length");   /* hit num_predict: never write a truncated file */
    bool nochange = ab || cut || !*text || strstr(text, "NO_CHANGE") || *text != '#' || strlen(text) > 2 * MEMORY_MAX;
    if (!nochange && (!base || strcmp(text, base))) {
        /* the lock is ours, so only a write that did not take it (a `# fact`, an edit_file) can have changed the file */
        char *now = memory_read();
        bool same = now ? (base && !strcmp(now, base)) : !base;
        free(now);
        size_t n = strlen(text);
        if (same && n && text[n-1] != '\n') { text = xrealloc(text, n + 2); text[n++] = '\n'; text[n] = 0; }
        if (same && mkdir_p(".corbienest") == 0 && write_whole_file_atomic(MEMORY_PATH, text, n) == 0) {
            r->written = true;
            if (g_cfg.interactive) printf(C_DIM "✎ memory updated (%s) · %.1fs" C_RESET "\n", MEMORY_PATH, r->st.total_seconds);
        }
    }
    /* show what this step cost, so a slow turn is never a mystery */
    if (!r->written && g_cfg.interactive && r->st.total_seconds > 0)
        printf(C_GRAY "✎ memory: %s · %.1fs%s" C_RESET "\n", cut ? "reply too long, ignored" : "no change", r->st.total_seconds,
               r->st.total_seconds >= 15 ? "  (slow? /memory off skips this step)" : "");
    free(text); free(base);
}

/* A one-shot run's update: here, and the usage is counted at once. */
static void memory_here(int first) {
    int lock = memory_lock();
    mem_result r;
    memory_work(first, &r);
    if (lock >= 0) close(lock);
    if (r.called) account(&r.st);
    if (r.written) load_memory();
    if (g_cfg.interactive) term_status_refresh();
}

/* The workers started and not yet collected: the pid, the read end of its result pipe, and the model it was called on. */
#define MEM_KIDS 8
#define MEM_WIRE_MAGIC 0x434d454du
#define MEM_WIRE_VER   1u
typedef struct {
    uint32_t magic, version, size;
    uint32_t flags;          /* bit 0: called, bit 1: written */
    int64_t  prompt_tokens, cache_read, cache_write, eval_tokens, think_chunks;
    double   eval_seconds, prompt_seconds, think_seconds, total_seconds, load_seconds;
    char     done_reason[16];
} mem_result_wire;
typedef struct { pid_t pid; int rfd; char model[160]; } mem_kid;
static mem_kid g_kids[MEM_KIDS];
static int g_nkids = 0;

static void mem_result_to_wire(const mem_result *r, mem_result_wire *w) {
    memset(w, 0, sizeof *w);
    w->magic = MEM_WIRE_MAGIC;
    w->version = MEM_WIRE_VER;
    w->size = (uint32_t)sizeof *w;
    w->flags = (r->called ? 1u : 0u) | (r->written ? 2u : 0u);
    w->prompt_tokens = r->st.prompt_tokens;
    w->cache_read = r->st.cache_read;
    w->cache_write = r->st.cache_write;
    w->eval_tokens = r->st.eval_tokens;
    w->think_chunks = r->st.think_chunks;
    w->eval_seconds = r->st.eval_seconds;
    w->prompt_seconds = r->st.prompt_seconds;
    w->think_seconds = r->st.think_seconds;
    w->total_seconds = r->st.total_seconds;
    w->load_seconds = r->st.load_seconds;
    memcpy(w->done_reason, r->st.done_reason, sizeof w->done_reason);
    w->done_reason[sizeof w->done_reason - 1] = 0;
}

static bool mem_result_from_wire(const mem_result_wire *w, mem_result *r) {
    if (w->magic != MEM_WIRE_MAGIC || w->version != MEM_WIRE_VER || w->size != (uint32_t)sizeof *w) return false;
    memset(r, 0, sizeof *r);
    r->called = (w->flags & 1u) != 0;
    r->written = (w->flags & 2u) != 0;
    r->st.prompt_tokens = (int)w->prompt_tokens;
    r->st.cache_read = (int)w->cache_read;
    r->st.cache_write = (int)w->cache_write;
    r->st.eval_tokens = (int)w->eval_tokens;
    r->st.think_chunks = (int)w->think_chunks;
    r->st.eval_seconds = w->eval_seconds;
    r->st.prompt_seconds = w->prompt_seconds;
    r->st.think_seconds = w->think_seconds;
    r->st.total_seconds = w->total_seconds;
    r->st.load_seconds = w->load_seconds;
    memcpy(r->st.done_reason, w->done_reason, sizeof r->st.done_reason);
    r->st.done_reason[sizeof r->st.done_reason - 1] = 0;
    return true;
}

static void memory_jobs_prune(const char *dir) {
    DIR *d = opendir(dir); if (!d) return;
    struct dirent *e;
    time_t now = time(NULL);
    while ((e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (l < 6 || (strcmp(e->d_name + l - 5, ".json") && strcmp(e->d_name + l - 4, ".tmp"))) continue;
        int tf = openat(dirfd(d), e->d_name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (tf >= 0) {
            struct stat ts;
            bool old = fstat(tf, &ts) == 0 && S_ISREG(ts.st_mode) && now - ts.st_mtime > 86400;
            close(tf);
            if (old) unlinkat(dirfd(d), e->d_name, 0);
        }
    }
    closedir(d);
}

/* Hands the update to a worker and returns at once. False when none could be started (the caller then runs it here). */
static bool memory_spawn(int first) {
    if (g_nkids == MEM_KIDS || !g_cfg.model || !g_cfg.host) return false;
    int total = cJSON_GetArraySize(g_messages);
    if (first < 0 || first >= total) first = 0;
    /* the snapshot: what the worker needs of this process — the directory (the memory file is relative to it), the
     * model and host as they are now, and the messages from `first` on */
    cJSON *snap = cJSON_CreateObject();
    cJSON_AddStringToObject(snap, "cwd", g_cwd);
    cJSON_AddStringToObject(snap, "model", g_cfg.model);
    cJSON_AddStringToObject(snap, "host", g_cfg.host);
    cJSON *msgs = cJSON_AddArrayToObject(snap, "messages");
    for (int i = first; i < total; i++) cJSON_AddItemToArray(msgs, cJSON_Duplicate(cJSON_GetArrayItem(g_messages, i), 1));
    char *text = cJSON_PrintUnformatted(snap);
    cJSON_Delete(snap);
    char dir[1100]; snprintf(dir, sizeof dir, "%s/memory-jobs", config_dir());
    if (mkdir_p(dir) != 0) { free(text); return false; }
    chmod(dir, 0700);
    memory_jobs_prune(dir);
    static int seq = 0;
    char snap_path[1200]; snprintf(snap_path, sizeof snap_path, "%s/%ld-%d.json", dir, (long)getpid(), ++seq);
    if (!text || write_whole_file_atomic(snap_path, text, strlen(text)) != 0) { free(text); return false; }
    free(text);
    int fds[2];
    if (pipe(fds) != 0) { unlink(snap_path); return false; }
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);   /* the child clears it again, just before its exec */
    /* everything the child execs with is made here: after fork only async-signal-safe calls */
    const char *self = self_exe_path();
    int maxfd = compute_maxfd();
    int wfd = fds[1];
    if (wfd <= 2) {   /* keep pipe write end out of 0..2 so dup2(/dev/null) cannot clobber it */
        int nfd = fcntl(wfd, F_DUPFD_CLOEXEC, 3);
        if (nfd < 0) { close(fds[0]); close(fds[1]); unlink(snap_path); return false; }
        close(wfd);
        wfd = nfd;
    }
    char fdarg[16]; snprintf(fdarg, sizeof fdarg, "%d", wfd);
    char *av[] = { (char *)self, "--memory-worker", snap_path, fdarg, NULL };
    pid_t pid = fork();
    if (pid < 0) { close(fds[0]); close(wfd); unlink(snap_path); return false; }
    if (pid == 0) {
        setsid();   /* its own session: no terminal signal reaches it, and it outlives this process */
        int dn = open("/dev/null", O_RDWR);
        if (dn < 0) _exit(127);
        dup2(dn, STDIN_FILENO); dup2(dn, STDOUT_FILENO); dup2(dn, STDERR_FILENO);
        if (dn > 2) close(dn);
        close_fds_except(wfd, maxfd);   /* the terminal, the tools' pipes, the servers' */
        fcntl(wfd, F_SETFD, 0);
        execv(self, av);
        if (!strchr(self, '/')) execvp(self, av);
        execv("/proc/self/exe", av);   /* the file was replaced (the link reads "... (deleted)"): the image still runs */
        _exit(127);
    }
    close(wfd);
    mem_kid *k = &g_kids[g_nkids++];
    k->pid = pid; k->rfd = fds[0];
    snprintf(k->model, sizeof k->model, "%s", g_cfg.model);
    return true;
}

static bool parse_worker_fd(const char *s, int *out) {
    if (!s || !*s) return false;
    for (const char *p = s; *p; p++) if (*p < '0' || *p > '9') return false;
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v <= 2 || v > INT_MAX) return false;
    if (fcntl((int)v, F_GETFD) == -1) return false;
    *out = (int)v;
    return true;
}

static bool path_under_dir(const char *path, const char *dir) {
    char rp[PATH_MAX], rd[PATH_MAX];
    if (!realpath(path, rp) || !realpath(dir, rd)) return false;
    size_t dl = strlen(rd);
    return !strncmp(rp, rd, dl) && rp[dl] == '/';
}

/* `corbienest --memory-worker SNAPSHOT FD`: the update memory_spawn() asked for, run with no terminal (the worker is
 * a process of its own: it loads the config like any start, reads the snapshot and writes its result to FD). */
int memory_worker(const char *snap_path, const char *fd_arg) {
    int fd = -1;
    if (!parse_worker_fd(fd_arg, &fd)) _exit(1);
    char jobs_dir[1100]; snprintf(jobs_dir, sizeof jobs_dir, "%s/memory-jobs", config_dir());
    if (!path_under_dir(snap_path, jobs_dir)) _exit(1);
    size_t n; char *text = read_whole_file(snap_path, &n, 512u * 1024u * 1024u);
    cJSON *snap = text ? cJSON_Parse(text) : NULL;
    free(text);
    const cJSON *cwd = snap ? cJSON_GetObjectItemCaseSensitive(snap, "cwd") : NULL;
    const cJSON *model = snap ? cJSON_GetObjectItemCaseSensitive(snap, "model") : NULL;
    const cJSON *host = snap ? cJSON_GetObjectItemCaseSensitive(snap, "host") : NULL;
    const cJSON *msgs = snap ? cJSON_GetObjectItemCaseSensitive(snap, "messages") : NULL;
    if (!cwd || !cJSON_IsString(cwd) || !model || !cJSON_IsString(model) || !host || !cJSON_IsString(host) || !cJSON_IsArray(msgs)) {
        cJSON_Delete(snap);
        _exit(1);
    }
    unlink(snap_path);   /* remove only after confirming it is a valid snapshot under memory-jobs/ */
    if (!g_cfg.memory) { cJSON_Delete(snap); close(fd); _exit(0); }
    if (chdir(cwd->valuestring) != 0) { cJSON_Delete(snap); _exit(1); }
    snprintf(g_cwd, sizeof g_cwd, "%s", cwd->valuestring);
    free(g_cfg.model); g_cfg.model = xstrdup(model->valuestring);
    free(g_cfg.host); g_cfg.host = xstrdup(host->valuestring);
    g_cfg.interactive = false;
    g_in_mem_worker = true;
    g_messages = cJSON_DetachItemFromObject(snap, "messages");
    cJSON_Delete(snap);
    if (!g_messages || !cJSON_IsArray(g_messages)) { g_messages = cJSON_CreateArray(); _exit(1); }
    refresh_model_caps(true);   /* the model's limits and capabilities, as a start reads them */
    int lock = memory_lock();
    mem_result r;
    memory_work(0, &r);
    if (lock >= 0) close(lock);
    mem_result_wire wire;
    mem_result_to_wire(&r, &wire);
    write_all_eintr(fd, &wire, sizeof wire);
    close(fd);
    _exit(0);
}

/* True when a worker has finished (its exit is waited for without reaping it: memory_reap collects it). */
bool memory_done(void) {
    for (int i = 0; i < g_nkids; i++) {
        siginfo_t si; memset(&si, 0, sizeof si);
        if (waitid(P_PID, (id_t)g_kids[i].pid, &si, WEXITED | WNOHANG | WNOWAIT) == 0 && si.si_pid == g_kids[i].pid) return true;
    }
    return false;
}

/* Collects the workers that have finished. Never waits: a worker still running is left for the next call. */
void memory_reap(void) {
    for (int i = 0; i < g_nkids; ) {
        int st;
        if (waitpid(g_kids[i].pid, &st, WNOHANG) != g_kids[i].pid) { i++; continue; }
        mem_result_wire wire; memset(&wire, 0, sizeof wire);
        bool ok = read_all_eintr(g_kids[i].rfd, &wire, sizeof wire);
        close(g_kids[i].rfd);
        mem_kid gone = g_kids[i];
        g_kids[i] = g_kids[--g_nkids];
        mem_result r;
        if (!ok || !mem_result_from_wire(&wire, &r)) continue;   /* it died before it reported, or binary version mismatch */
        if (r.called) { account_as(gone.model, &r.st); if (g_cfg.interactive) term_status_refresh(); }
        if (r.written) { load_memory(); if (g_cfg.interactive) printf(C_DIM "✎ memory updated (%s) · %.1fs" C_RESET "\n", MEMORY_PATH, r.st.total_seconds); }
    }
}

/* Run the pending extraction now (if anything is pending). */
void memory_flush(void) {
    g_mem_due = 0;
    if (!g_cfg.memory || g_mem_first < 0) { g_mem_first = -1; g_mem_pending = 0; return; }
    if (g_nkids == MEM_KIDS) return;   /* workers pile up only when the server hangs: the requests stay pending for the next flush */
    int first = g_mem_first;
    g_mem_first = -1; g_mem_pending = 0;
    if (first >= cJSON_GetArraySize(g_messages)) return;   /* rewound past it: nothing left to learn */
    if (!g_cfg.interactive && !is_dir(".corbienest")) return;   /* -p leaves no litter in a project that has no memory yet */
    if (g_cfg.interactive && memory_spawn(first)) { printf(C_DIM "✎ memory: updating in the background" C_RESET "\n"); return; }
    memory_here(first);
}

/* How long the next prompt should wait before folding a finished request into memory
 * (0 = not at all: nothing pending, or the idle flush is switched off). */
void memory_arm_idle(void) {
    memory_reap();
    bool on = g_cfg.memory && g_cfg.memory_idle > 0 && g_mem_first >= 0;
    if (!on) g_mem_due = 0;
    else if (g_mem_due <= 0) g_mem_due = mono_now() + g_cfg.memory_idle;   /* counted from this prompt; a later prompt keeps it */
    prompt_arm();
}

/* A request finished (it started at g_messages[first]): remember it for the next flush,
 * and flush when enough have accumulated. Aborted requests are not counted but stay
 * covered by the range. One-shot runs flush at once (the process is about to exit). */
void memory_note(int first, bool aborted) {
    if (!g_cfg.memory || !model_set()) return;   /* a refused turn (no model yet) is not a request */
    int total = cJSON_GetArraySize(g_messages);
    if (first < 0 || first > total) first = 0;   /* the conversation was replaced meanwhile (compact) */
    if (g_mem_first < 0 || first < g_mem_first) g_mem_first = first;
    if (aborted) return;
    g_mem_pending++;
    if (!g_cfg.interactive) { memory_flush(); return; }
    if (g_mem_pending < g_cfg.memory_every) return;
    if (g_cfg.suggest && g_cfg.memory_idle > 0) g_mem_due = mono_now() + SUGGEST_IDLE_S;   /* prompt_idle: the suggestion first, then this */
    else memory_flush();
}

/* "# fact" typed at the prompt: append a bullet to a section of the memory file without a
 * model call (like Claude Code's # shortcut). Interactive: pick the section from a menu;
 * otherwise it goes under Project. */
void memory_quick_add(const char *fact) {
    static const char *secs[] = { "Project", "User", "Feedback", "Reference" };
    static const char *descs[] = { "goals, decisions, constraints, ongoing work", "who you are, how you like to work", "how the assistant should work (corrections, confirmed approaches)", "URLs, tickets, dashboards, hosts" };
    int sec = 0;
    if (g_cfg.interactive) {
        char title[200]; snprintf(title, sizeof title, "Remember \"%.60s%s\" under which section?", fact, strlen(fact) > 60 ? "…" : "");
        sec = term_select(title, secs, descs, 4, 0);
        if (sec < 0) { printf(C_DIM "not saved" C_RESET "\n"); return; }
    }
    size_t n = 0; char *old = is_file(MEMORY_PATH) ? read_whole_file(MEMORY_PATH, &n, 4 * 1024 * 1024) : NULL;
    sbuf f; sb_init(&f);
    sb_puts(&f, old && *old ? old : MEMORY_TEMPLATE);
    free(old);
    char head[32]; snprintf(head, sizeof head, "## %s", secs[sec]);
    char *h = strstr(f.data, head);
    if (!h) { if (f.data[f.len-1] != '\n') sb_putc(&f, '\n'); sb_printf(&f, "\n%s\n", head); h = strstr(f.data, head); }
    /* insert after the last non-blank line of that section (before the next "## " or EOF) */
    char *next = strstr(h + 3, "\n## "); size_t sec_end = next ? (size_t)(next - f.data) + 1 : f.len;
    size_t ins = sec_end; while (ins > (size_t)(h - f.data) && f.data[ins-1] == '\n') ins--;
    sbuf line; sb_init(&line); sb_printf(&line, "\n- %s", fact);
    sbuf out; sb_init(&out); sb_append(&out, f.data, ins); sb_append(&out, line.data, line.len);
    if (ins < f.len) sb_append(&out, f.data + ins, f.len - ins); else sb_putc(&out, '\n');
    if (out.data[out.len-1] != '\n') sb_putc(&out, '\n');
    if (mkdir_p(".corbienest") == 0 && write_whole_file_atomic(MEMORY_PATH, out.data, out.len) == 0) {
        load_memory();
        printf(C_GREEN "✓ remembered under %s" C_RESET C_DIM " (%s)" C_RESET "\n", secs[sec], MEMORY_PATH);
    } else printf(C_RED "✗ cannot write %s: %s" C_RESET "\n", MEMORY_PATH, strerror(errno));
    sb_free(&f); sb_free(&line); sb_free(&out);
}

static const char *memory_cadence(void) {
    static char b[160];
    char idle[64] = "";
    if (g_cfg.memory_idle > 0) snprintf(idle, sizeof idle, ", after %ds idle at the prompt", g_cfg.memory_idle);
    if (g_cfg.memory_every <= 1) snprintf(b, sizeof b, "after each request");
    else snprintf(b, sizeof b, "every %d requests%s (and at exit, /clear, /compact)", g_cfg.memory_every, idle);
    return b;
}
void cmd_memory(const char *arg) {
    if (arg && (!strcmp(arg, "on") || !strcmp(arg, "off"))) {
        g_cfg.memory = !strcmp(arg, "on"); config_save();
        if (g_cfg.memory) printf(C_GREEN "✓ memory on" C_RESET C_DIM " — " MEMORY_PATH " is updated %s" C_RESET "\n", memory_cadence());
        else printf(C_GREEN "✓ memory off" C_RESET "\n");
        return;
    }
    if (arg && !strncmp(arg, "every", 5)) {
        int n = atoi(arg + 5);
        if (n <= 0) { printf("usage: /memory every N   (N ≥ 1; larger keeps the model's prompt cache warm between requests)\n"); return; }
        g_cfg.memory_every = n; config_save();
        printf(C_GREEN "✓ memory updated %s" C_RESET "\n", memory_cadence());
        if (g_mem_pending >= n) memory_flush();
        return;
    }
    if (arg && !strncmp(arg, "idle", 4)) {
        const char *v = arg + 4; while (*v == ' ') v++;
        int n = !strcmp(v, "off") ? 0 : atoi(v);
        if (n < 0 || (!n && strcmp(v, "off") && strcmp(v, "0"))) { printf("usage: /memory idle N   (seconds idle at the prompt before a pending update runs; 'off' waits for exit)\n"); return; }
        g_cfg.memory_idle = n; config_save();
        if (n) printf(C_GREEN "✓ pending memory update runs after %ds idle at the prompt" C_RESET "\n", n);
        else printf(C_GREEN "✓ memory idle update off" C_RESET C_DIM " — pending updates wait for %d requests or exit" C_RESET "\n", g_cfg.memory_every);
        return;
    }
    if (arg && !strcmp(arg, "update")) { if (g_mem_first < 0) printf(C_DIM "nothing pending" C_RESET "\n"); else memory_flush(); return; }
    if (arg && !strcmp(arg, "clear")) {
        if (is_file(MEMORY_PATH) && unlink(MEMORY_PATH) == 0) { load_memory(); printf(C_GREEN "✓ removed %s" C_RESET "\n", MEMORY_PATH); }
        else printf(C_DIM "no memory file" C_RESET "\n");
        return;
    }
    if (arg && *arg) { printf("usage: /memory [on|off|clear|update|every N|idle N]\n"); return; }
    printf(C_DIM "%s — %s; loaded into the system prompt · /memory on|off|clear|update|every N|idle N" C_RESET "\n", MEMORY_PATH, g_cfg.memory ? memory_cadence() : "auto-update is off");
    if (g_cfg.memory && g_mem_pending > 0) printf(C_DIM "(%d request%s pending extraction — /memory update runs it now)" C_RESET "\n", g_mem_pending, g_mem_pending == 1 ? "" : "s");
    if (!g_memory) { printf(C_DIM "(no memory yet — nothing durable has been recorded)" C_RESET "\n"); return; }
    fputs(g_memory, stdout);
    if (g_memory[strlen(g_memory) - 1] != '\n') printf("\n");
}

const char *memory_text(void) { return g_memory; }
double memory_due(void) { return g_mem_due; }
int memory_pending(void) { return g_mem_pending; }
void memory_reset(void) { g_mem_first = -1; g_mem_pending = 0; g_mem_due = 0; }
void memory_rewind_to(int at) { if (g_mem_first >= at) memory_reset(); }

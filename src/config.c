#define _GNU_SOURCE
#include "common.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef WITH_ZLIB
#include <zlib.h>
#endif

config_t g_cfg;
/* The mode the config file keeps. It is what /mode saves and what the file says: a mode a session has for its run only
 * (--yolo, --mode, Shift+Tab, /yolo) is live in g_cfg.mode and never written, so a later save does not keep it. */
static int g_mode_saved = MODE_MANUAL;
session_stats g_session;

/* ---------- config ---------- */
const char *config_dir(void) {
    static char dir[1024];
    if (!dir[0]) {
        const char *x = getenv("XDG_CONFIG_HOME");
        if (x && *x) snprintf(dir, sizeof dir, "%s/corbienest", x);
        else {
            char *h = expand_home("~/.config/corbienest");
            snprintf(dir, sizeof dir, "%s", h);
            free(h);
        }
        mkdir_p(dir);
    }
    return dir;
}

static void config_text(sbuf *bp);
static char *g_cfg_base;

void config_load(void) {
    char path[1200];
    snprintf(path, sizeof path, "%s/config", config_dir());
    FILE *f = fopen(path, "r");
    if (!f) { sbuf t; sb_init(&t); config_text(&t); free(g_cfg_base); g_cfg_base = sb_detach(&t); return; }
    char line[4096];
    char *legacy_level = NULL;   /* think_level=: one level for every model, from before levels were kept per model */
    while (fgets(line, sizeof line, f)) {
        trim(line);
        if (!line[0] || line[0] == '#') continue;
        /* key=value, split at the first '=' — except effort.<model>=<level>, at the last: a model name may hold one, a level never does */
        char *eq = !strncmp(line, "effort.", 7) || !strncmp(line, "price.", 6) ? strrchr(line, '=') : strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        const char *k = line, *v = eq + 1;
        if (!strcmp(k, "model")) { free(g_cfg.model); g_cfg.model = xstrdup(v); }
        else if (!strcmp(k, "host")) { free(g_cfg.host); g_cfg.host = xstrdup(v); }
        else if (!strcmp(k, "num_ctx")) g_cfg.num_ctx = atoi(v);
        else if (!strcmp(k, "temperature")) { char *end; double t = strtod(v, &end); if (end != v && isfinite(t)) g_cfg.temperature = t; }
        else if (!strcmp(k, "think")) g_cfg.think = atoi(v);
        else if (!strcmp(k, "think_level")) { free(legacy_level); legacy_level = *v ? xstrdup(v) : NULL; }
        else if (!strncmp(k, "effort.", 7)) { if (k[7] && effort_name_ok(v)) effort_set(k + 7, v); }
        else if (!strncmp(k, "gzip.", 5)) { if (k[5] && (!strcmp(v, "0") || !strcmp(v, "1"))) gzip_set(k + 5, !strcmp(v, "1")); }
        else if (!strncmp(k, "service_tier.", 13)) { if (k[13] && service_tier_ok(v)) service_tier_set(k + 13, v); }
        else if (!strncmp(k, "price.", 6)) { double pi, po; if (k[6] && sscanf(v, "%lf/%lf", &pi, &po) == 2 && isfinite(pi) && isfinite(po) && pi >= 0 && po >= 0) price_set(k + 6, pi, po); }
        else if (!strncmp(k, "host.", 5)) {   /* host.NAME=URL|KEY_ENV (/model add); a host that no longer passes the rules is said and skipped */
            char buf[1024]; snprintf(buf, sizeof buf, "%s", v);
            char *bar = strchr(buf, '|'); if (bar) *bar++ = 0;
            char err[160] = "";
            if (provider_host_add(k + 5, buf, bar, err, sizeof err) != 0) fprintf(stderr, "corbienest: host %s in the config is not used: %s\n", k + 5, err);
        }
        else if (!strcmp(k, "advisor")) { free(g_cfg.advisor); g_cfg.advisor = *v ? xstrdup(v) : NULL; }
        else if (!strcmp(k, "advisor_ctx")) { int n = atoi(v); if (n == 0 || n >= ADVISOR_CTX_MIN) g_cfg.advisor_ctx = n; }
        else if (!strcmp(k, "subagent")) { free(g_cfg.subagent); g_cfg.subagent = *v ? xstrdup(v) : NULL; }
        else if (!strcmp(k, "workers")) { int n = atoi(v); if (n >= 1 && n <= ORCH_PARALLEL_MAX) g_cfg.workers = n; }
        else if (!strcmp(k, "parallel_agents")) { int n = atoi(v); if (n >= 1 && n <= ORCH_PARALLEL_MAX) g_cfg.parallel_n = n; }   /* parallel_agents=N: a fixed number; no line is automatic */
        else if (!strcmp(k, "parallel")) g_cfg.parallel_tasks = !strcmp(v, "on") || atoi(v) != 0;   /* parallel=on, as /effort parallel saves it */
        else if (!strcmp(k, "build")) { free(g_cfg.build); g_cfg.build = *v ? xstrdup(v) : NULL; }
        else if (!strcmp(k, "advisor_window")) { double m = atof(v); if (m >= 0 && m <= 24 * 60) g_cfg.advisor_window = (int)(m * 60 + 0.5); }
        else if (!strcmp(k, "advisor_guidance")) { int n = advisor_guidance_parse(v); if (n >= 0) g_cfg.advisor_guidance = n; }
        else if (!strcmp(k, "show_thinking")) g_cfg.show_thinking = atoi(v) != 0;
        else if (!strcmp(k, "show_bash")) g_cfg.show_bash = atoi(v) != 0;
        else if (!strcmp(k, "show_read")) g_cfg.show_read = atoi(v) != 0;
        else if (!strcmp(k, "show_grep")) g_cfg.show_grep = atoi(v) != 0;
        else if (!strcmp(k, "show_list")) g_cfg.show_list = atoi(v) != 0;
        else if (!strcmp(k, "show_fetch")) g_cfg.show_fetch = atoi(v) != 0;
        else if (!strcmp(k, "show_search")) g_cfg.show_search = atoi(v) != 0;
        else if (!strcmp(k, "show_edit")) g_cfg.show_edit = atoi(v) != 0;
        else if (!strcmp(k, "show_write")) g_cfg.show_write = atoi(v) != 0;
        else if (!strcmp(k, "show_index")) g_cfg.show_index = atoi(v) != 0;
        else if (!strcmp(k, "ui")) { free(g_cfg.ui); g_cfg.ui = !strcmp(v, "notcurses") ? xstrdup("notcurses") : NULL; }
        else if (!strcmp(k, "theme")) {   /* a name no theme has is said, and the default is used */
            if (theme_set(v)) { free(g_cfg.theme); g_cfg.theme = xstrdup(v); }
            else fprintf(stderr, "corbienest: no theme named \"%s\" in the config: the default is used\n", v);
        }
        else if (!strcmp(k, "yolo")) { if (atoi(v)) { g_cfg.mode = MODE_AUTO; g_mode_saved = MODE_AUTO; } }
        else if (!strcmp(k, "mode")) { int m = mode_parse(v); if (m >= 0) { g_cfg.mode = m; g_mode_saved = m; } }
        else if (!strcmp(k, "memory")) g_cfg.memory = atoi(v) != 0;
        else if (!strcmp(k, "web")) g_cfg.web = atoi(v) != 0;
        else if (!strcmp(k, "index")) g_cfg.index = atoi(v) != 0;
        else if (!strcmp(k, "index_map")) g_cfg.index_map = atoi(v) != 0;
        else if (!strcmp(k, "index_embed")) { free(g_cfg.index_embed); g_cfg.index_embed = *v ? xstrdup(v) : NULL; }
        else if (!strcmp(k, "sandbox")) g_cfg.sandbox = !strcmp(v, "bwrap") || atoi(v) != 0;
        else if (!strcmp(k, "search_url")) { free(g_cfg.search_url); g_cfg.search_url = *v ? xstrdup(v) : NULL; }
        else if (!strcmp(k, "max_iters")) { int n = atoi(v); if (n > 0) g_cfg.max_iters = n; }
        else if (!strcmp(k, "memory_every")) { int n = atoi(v); if (n > 0) g_cfg.memory_every = n; }
        else if (!strcmp(k, "memory_idle")) { int n = atoi(v); if (n >= 0) g_cfg.memory_idle = n; }
        else if (!strcmp(k, "suggest")) g_cfg.suggest = atoi(v) != 0;
        else if (!strcmp(k, "title")) g_cfg.title = atoi(v) != 0;
        else if (!strcmp(k, "keep_alive")) { free(g_cfg.keep_alive); g_cfg.keep_alive = *v ? xstrdup(v) : NULL; }
    }
    fclose(f);
    /* what this session starts from, see config_save: the file as read, before the migration below, so that the migrated
     * effort.<model> line differs from it and the next save writes it, and the old think_level key (still in the base,
     * no longer in our text) is dropped from the file */
    sbuf t; sb_init(&t); config_text(&t);
    /* the old global level belonged to whatever model was in use when it was set */
    if (legacy_level && effort_name_ok(legacy_level) && g_cfg.model && !effort_get(g_cfg.model)) {
        effort_set(g_cfg.model, legacy_level);
        sb_printf(&t, "think_level=%s\n", legacy_level);
    }
    free(legacy_level);
    free(g_cfg_base); g_cfg_base = sb_detach(&t);
}

/* The whole file is rewritten on every setting change, and another session may be reading it
 * (or writing it) at that moment — so it is built in memory and swapped in in one step: a torn or
 * truncated config is impossible. Two sessions open at once must not undo each other's settings
 * either (a session started before /effort parallel on was typed in another one would write the old
 * value back with its next save), so a save is a three-way merge, per key, of g_cfg_base (what this
 * process last wrote, or read), the text of this process's settings now, and the file as it is: a key
 * this session did not change is taken from the file, one it changed is its own. The lock file keeps
 * two saves from interleaving their read and write. */
/* An explicit /mode is a change even when it names the mode this session loaded: take its line out of the base, so the
 * save writes ours (a file with no mode= yet gets one, and a mode another session saved meanwhile is overridden). */
static void config_base_forget(const char *key) {
    if (!g_cfg_base) return;
    size_t kl = strlen(key);
    sbuf o; sb_init(&o);
    for (const char *p = g_cfg_base; *p; ) {
        const char *e = strchr(p, '\n'); size_t n = e ? (size_t)(e - p) : strlen(p);
        if (!(n > kl && !strncmp(p, key, kl) && p[kl] == '=')) { sb_append(&o, p, n); sb_puts(&o, "\n"); }
        p = e ? e + 1 : p + n;
    }
    free(g_cfg_base); g_cfg_base = sb_detach(&o);
}
void config_set_mode(int mode) { g_cfg.mode = mode; g_mode_saved = mode; config_base_forget("mode"); }

static void sb_put_cfg(sbuf *b, const char *k, const char *v) {
    sb_puts(b, k); sb_putc(b, '=');
    for (const char *p = v ? v : ""; *p; p++)
        if (*p != '\n' && *p != '\r') sb_putc(b, *p);
    sb_putc(b, '\n');
}

static void config_text(sbuf *bp) {
    sbuf b = *bp;
    sb_puts(&b, "# corbienest config (auto-written)\n");
    if (g_cfg.model && *g_cfg.model) sb_put_cfg(&b, "model", g_cfg.model);
    if (g_cfg.host) sb_put_cfg(&b, "host", g_cfg.host);
    sb_printf(&b, "num_ctx=%d\n", g_cfg.num_ctx);
    if (g_cfg.temperature >= 0) sb_printf(&b, "temperature=%g\n", g_cfg.temperature);
    sb_printf(&b, "think=%d\n", g_cfg.think);
    for (int i = 0; i < g_cfg.n_efforts; i++) sb_printf(&b, "effort.%s=%s\n", g_cfg.efforts[i].model, g_cfg.efforts[i].level);
    for (int i = 0; i < g_cfg.n_prices; i++) sb_printf(&b, "price.%s=%g/%g\n", g_cfg.prices[i].model, g_cfg.prices[i].in, g_cfg.prices[i].out);
    for (int i = 0; i < g_cfg.n_gzips; i++) sb_printf(&b, "gzip.%s=%d\n", g_cfg.gzips[i].name, g_cfg.gzips[i].on ? 1 : 0);
    for (int i = 0; i < g_cfg.n_tiers; i++) sb_printf(&b, "service_tier.%s=%s\n", g_cfg.tiers[i].name, g_cfg.tiers[i].tier);
    for (int i = 0; provider_at(i); i++) if (provider_at(i)->host) {
        sb_printf(&b, "host.%s=", provider_at(i)->name);
        for (const char *p = provider_at(i)->url ? provider_at(i)->url : ""; *p; p++)
            if (*p != '\n' && *p != '\r' && *p != '|') sb_putc(&b, *p);
        sb_printf(&b, "|%s\n", provider_at(i)->key_env);
    }
    if (g_cfg.advisor) sb_put_cfg(&b, "advisor", g_cfg.advisor);
    if (g_cfg.advisor_ctx > 0) sb_printf(&b, "advisor_ctx=%d\n", g_cfg.advisor_ctx);
    if (g_cfg.subagent && *g_cfg.subagent) sb_put_cfg(&b, "subagent", g_cfg.subagent);
    if (g_cfg.workers > 0) sb_printf(&b, "workers=%d\n", g_cfg.workers);
    if (g_cfg.parallel_tasks) sb_puts(&b, "parallel=on\n");
    if (g_cfg.parallel_n > 0) sb_printf(&b, "parallel_agents=%d\n", g_cfg.parallel_n);
    if (g_cfg.build && *g_cfg.build) sb_put_cfg(&b, "build", g_cfg.build);
    if (g_cfg.advisor_window != ADVISOR_WINDOW_DEFAULT) sb_printf(&b, "advisor_window=%g\n", g_cfg.advisor_window / 60.0);   /* in minutes, as it is typed */
    if (g_cfg.advisor_guidance != GUIDANCE_NORMAL) sb_put_cfg(&b, "advisor_guidance", advisor_guidance()->name);
    sb_printf(&b, "show_thinking=%d\n", g_cfg.show_thinking ? 1 : 0);
    sb_printf(&b, "show_bash=%d\n", g_cfg.show_bash ? 1 : 0);
    sb_printf(&b, "show_read=%d\n", g_cfg.show_read ? 1 : 0);
    sb_printf(&b, "show_grep=%d\n", g_cfg.show_grep ? 1 : 0);
    sb_printf(&b, "show_list=%d\n", g_cfg.show_list ? 1 : 0);
    sb_printf(&b, "show_fetch=%d\n", g_cfg.show_fetch ? 1 : 0);
    sb_printf(&b, "show_search=%d\n", g_cfg.show_search ? 1 : 0);
    sb_printf(&b, "show_edit=%d\n", g_cfg.show_edit ? 1 : 0);
    sb_printf(&b, "show_write=%d\n", g_cfg.show_write ? 1 : 0);
    sb_printf(&b, "show_index=%d\n", g_cfg.show_index ? 1 : 0);
    sb_printf(&b, "mode=%s\n", mode_name(g_mode_saved));
    sb_printf(&b, "max_iters=%d\n", g_cfg.max_iters);
    sb_printf(&b, "memory=%d\n", g_cfg.memory ? 1 : 0);
    sb_printf(&b, "web=%d\n", g_cfg.web ? 1 : 0);
    sb_printf(&b, "index=%d\n", g_cfg.index ? 1 : 0);
    sb_printf(&b, "index_map=%d\n", g_cfg.index_map ? 1 : 0);
    if (g_cfg.index_embed && *g_cfg.index_embed) sb_put_cfg(&b, "index_embed", g_cfg.index_embed);
    sb_printf(&b, "sandbox=%s\n", g_cfg.sandbox ? "bwrap" : "off");
    if (g_cfg.search_url) sb_put_cfg(&b, "search_url", g_cfg.search_url);
    sb_printf(&b, "memory_every=%d\n", g_cfg.memory_every);
    sb_printf(&b, "memory_idle=%d\n", g_cfg.memory_idle);
    sb_printf(&b, "suggest=%d\n", g_cfg.suggest ? 1 : 0);
    sb_printf(&b, "title=%d\n", g_cfg.title ? 1 : 0);
    sb_put_cfg(&b, "keep_alive", g_cfg.keep_alive ? g_cfg.keep_alive : "");
    if (g_cfg.ui) sb_put_cfg(&b, "ui", g_cfg.ui);
    if (g_cfg.theme) sb_put_cfg(&b, "theme", g_cfg.theme);
    *bp = b;
}

/* the key of a config line: split at the first '=', except effort.<model> and price.<model>, at the last (as config_load) */
static size_t config_key_len(const char *line, size_t len) {
    bool last = !strncmp(line, "effort.", 7) || !strncmp(line, "price.", 6);
    size_t k = len;
    for (size_t i = 0; i < len; i++) if (line[i] == '=') { k = i; if (!last) break; }
    return k;
}

/* the line of text for key (length kl) in a config text, or NULL; *ll is its length */
static const char *config_find(const char *text, const char *key, size_t kl, size_t *ll) {
    for (const char *p = text; p && *p; ) {
        const char *e = strchr(p, '\n'); size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n && p[0] != '#' && config_key_len(p, n) == kl && !strncmp(p, key, kl) && p[kl] == '=') { *ll = n; return p; }
        p = e ? e + 1 : NULL;
    }
    return NULL;
}

char *config_merge(const char *base, const char *ours, const char *theirs) {
    if (!base) base = "";
    if (!theirs) theirs = "";
    sbuf out; sb_init(&out);
    sb_puts(&out, "# corbienest config (auto-written)\n");
    for (const char *p = ours; p && *p; ) {
        const char *e = strchr(p, '\n'); size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n && p[0] != '#') {
            size_t kl = config_key_len(p, n), bl = 0, tl = 0;
            const char *b = config_find(base, p, kl, &bl), *t = config_find(theirs, p, kl, &tl);
            if (b && bl == n && !strncmp(b, p, n)) {   /* not changed here: the file has the say (a key deleted there stays deleted) */
                if (t) { sb_append(&out, t, tl); sb_puts(&out, "\n"); }
            } else { sb_append(&out, p, n); sb_puts(&out, "\n"); }
        }
        p = e ? e + 1 : NULL;
    }
    for (const char *p = theirs; p && *p; ) {   /* what only the file has: written there since, unless this session deleted it */
        const char *e = strchr(p, '\n'); size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n && p[0] != '#') {
            size_t kl = config_key_len(p, n), l = 0;
            if (!config_find(ours, p, kl, &l) && !config_find(base, p, kl, &l)) { sb_append(&out, p, n); sb_puts(&out, "\n"); }
        }
        p = e ? e + 1 : NULL;
    }
    return sb_detach(&out);
}

void config_save(void) {
    char path[1200], lockp[1200];
    snprintf(path, sizeof path, "%s/config", config_dir());
    snprintf(lockp, sizeof lockp, "%s/config.lock", config_dir());
    sbuf b; sb_init(&b);
    config_text(&b);
    char *ours = sb_detach(&b);
    int lk = open(lockp, O_CREAT | O_RDWR, 0600);
    if (lk >= 0) flock(lk, LOCK_EX);
    size_t sz; char *theirs = read_whole_file(path, &sz, 1024 * 1024);
    char *merged = theirs ? config_merge(g_cfg_base, ours, theirs) : xstrdup(ours);
    write_whole_file_atomic(path, merged, strlen(merged));
    if (lk >= 0) { flock(lk, LOCK_UN); close(lk); }
    free(merged); free(theirs);
    free(g_cfg_base); g_cfg_base = ours;   /* ours, not the merge: a key not changed here keeps following the file */
}

/* ---------- effort: how hard each model thinks ---------- */
bool effort_name_ok(const char *s) {
    if (!s || !*s || strlen(s) >= EFFORT_NAME_MAX) return false;
    for (; *s; s++) if (!((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') || *s == '-' || *s == '_')) return false;
    return true;
}

/* "qwen3.8" and "qwen3.8:latest" are one model to the server */
bool model_same(const char *a, const char *b) {
    if (!a || !b) return false;
    size_t la = strlen(a), lb = strlen(b);
    if (la > 7 && !strcmp(a + la - 7, ":latest")) la -= 7;
    if (lb > 7 && !strcmp(b + lb - 7, ":latest")) lb -= 7;
    return la == lb && !strncmp(a, b, la);
}

/* One of Ollama's cloud models: the local server relays the call to ollama.com */
bool model_is_cloud(const char *name) {
    size_t l = name ? strlen(name) : 0;
    return l > 6 && (!strcmp(name + l - 6, ":cloud") || !strcmp(name + l - 6, "-cloud"));
}

/* ---------- prices ----------
 * The providers' list prices, USD per million input / output tokens, as their pricing pages had
 * them in October 2026. Prices move and models come and go: /usage says which price it used, and
 * /usage price sets another. The higher rates some charge for a very long prompt (xAI from 200k
 * tokens, OpenAI from 272k, Haiku 5.5 from 100k) are left out: the one hosted call corbienest
 * makes is a consultation, whose brief is capped far below that. */
static const struct { const char *name; double in, out, cache; } LIST_PRICES[] = {
    /* cache: what a cached input token costs, × the input price (the providers' cached-input column; the
     * newest Anthropic models read at 5% or 2.5%). A model with no cached price is 1: no discount assumed. */
    { "anthropic:claude-fable-5", 10, 50, 0.10 },     { "anthropic:claude-fable-5-1", 10, 50, 0.025 },
    { "anthropic:claude-mythos-5", 10, 50, 0.10 },    { "anthropic:claude-mythos-5-1", 10, 50, 0.025 },
    { "anthropic:claude-opus-5-5", 4, 20, 0.05 },     { "anthropic:claude-opus-5", 5, 25, 0.10 },
    { "anthropic:claude-opus-4", 5, 25, 0.10 },       { "anthropic:claude-opus-4-1", 15, 75, 0.10 },
    { "anthropic:claude-sonnet-5-5", 2, 10, 0.05 },   { "anthropic:claude-sonnet-5", 2, 10, 0.10 },
    { "anthropic:claude-sonnet-4", 3, 15, 0.10 },
    { "anthropic:claude-haiku-5", 0.10, 0.50, 0.10 }, { "anthropic:claude-haiku-4-5", 1, 5, 0.10 },
    { "openai:gpt-6-astra", 10, 50, 0.10 },   { "openai:gpt-6.1-sol", 2, 10, 0.05 },   { "openai:gpt-6-sol", 2, 10, 0.10 },   { "openai:gpt-6-luna", 0.10, 0.50, 0.10 },
    { "openai:gpt-5.6-sol", 4, 20, 0.10 },    { "openai:gpt-5.6-terra", 2, 12, 0.10 }, { "openai:gpt-5.6-luna", 0.20, 1.20, 0.10 },
    { "openai:gpt-5.5", 5, 30, 0.10 },        { "openai:gpt-5.5-pro", 30, 180, 1 },
    { "openai:gpt-5.4", 2.50, 15, 0.10 },     { "openai:gpt-5.4-mini", 0.75, 4.50, 0.10 }, { "openai:gpt-5.4-nano", 0.20, 1.25, 0.10 }, { "openai:gpt-5.4-pro", 30, 180, 1 },
    { "openai:gpt-5.2", 1.75, 14, 0.10 },     { "openai:gpt-5.2-pro", 21, 168, 1 },  { "openai:gpt-5.1", 1.25, 10, 0.10 },
    { "openai:gpt-5", 1.25, 10, 0.10 },       { "openai:gpt-5-mini", 0.25, 2, 0.10 },   { "openai:gpt-5-nano", 0.05, 0.40, 0.10 }, { "openai:gpt-5-pro", 15, 120, 1 },
    { "openai:gpt-4.1", 2, 8, 0.25 },         { "openai:gpt-4.1-mini", 0.40, 1.60, 0.25 }, { "openai:gpt-4.1-nano", 0.10, 0.40, 0.25 },
    { "openai:gpt-4o", 2.50, 10, 0.50 },      { "openai:gpt-4o-mini", 0.15, 0.60, 0.50 },
    { "openai:o3", 2, 8, 0.25 },              { "openai:o3-pro", 20, 80, 1 },        { "openai:o3-mini", 1.10, 4.40, 0.50 },   { "openai:o4-mini", 1.10, 4.40, 0.25 },
    /* Gemini 4 (aistudio.google.com/docs/pricing, read 2026-11-29; standard tier, implicit caching only). Carbon and Argon are
     * 2/10 until 2026-11-30 and 4/20 from the day after: the later figure is the one listed */
    { "google:gemini-4-carbon", 4, 20, 0.05 }, { "google:gemini-4-argon", 4, 20, 0.05 },
    { "google:gemini-4-neon", 3, 15, 0.05 },   { "google:gemini-4-hydrogen", 1.50, 7.50, 0.05 },
    { "xai:grok-4.7", 2, 6, 0.25 },           { "xai:grok-4.6", 2, 6, 0.25 },           { "xai:grok-4.5", 2, 6, 0.15 },
    { "xai:grok-4.3", 1.25, 2.50, 0.16 },     { "xai:grok-4.20", 1.25, 2.50, 0.16 },    { "xai:grok-4.20-multi-agent", 1.25, 2.50, 0.16 }, { "xai:grok-build-0.1", 1, 2, 0.20 },
};

/* a hosted model under its provider's own name ("claude:x" is "anthropic:x"); any other as it is. malloc'd */
static char *price_key(const char *model) {
    const char *m; const provider_def *p = provider_find(model, &m);
    if (!p) return xstrdup(model);
    sbuf b; sb_init(&b); sb_printf(&b, "%s:%s", p->name, m);
    return sb_detach(&b);
}

/* the built-in price for a key ("provider:model"): the longest name it is, or a dated snapshot of, -1 if none.
 * "gpt-5" says nothing about "gpt-5.9" or "gpt-5-mini" */
static int list_match(const char *key) {
    int best = -1; size_t bl = 0;
    for (size_t i = 0; i < sizeof LIST_PRICES / sizeof *LIST_PRICES; i++) {
        size_t l = strlen(LIST_PRICES[i].name);
        if (l <= bl || strncmp(key, LIST_PRICES[i].name, l)) continue;
        if (key[l] && !(key[l] == '-' && isdigit((unsigned char)key[l + 1]))) continue;
        best = (int)i; bl = l;
    }
    return best;
}

int model_price(const char *model, double *in, double *out) {
    if (!model || !*model) return 0;
    char *key = price_key(model);
    int found = 0;
    for (int i = 0; !found && i < g_cfg.n_prices; i++)
        if (!strcmp(g_cfg.prices[i].model, key)) { *in = g_cfg.prices[i].in; *out = g_cfg.prices[i].out; found = 2; }
    if (!found) { int m = list_match(key); if (m >= 0) { *in = LIST_PRICES[m].in; *out = LIST_PRICES[m].out; found = 1; } }
    free(key);
    return found;
}

/* Prompt caching, as Anthropic bills it (its prompt-caching and models pages): a read costs a tenth of
 * the base input price — 2.5% on Fable 5.1 and Mythos 5.1, 5% on Opus 5.5 and Sonnet 5.5 — and a write to
 * the 5-minute cache 1.25 times it. OpenAI and xAI bill cached input at the rate in LIST_PRICES (their
 * usage reports it as a part of the prompt; they bill no separate write). */
static bool anthropic_model(const char *model, const char **name) {
    const provider_def *p = model ? provider_find(model, name) : NULL;
    return p && p->style == PROVIDER_MESSAGES;
}
double model_cache_write_ratio(const char *model) { return anthropic_model(model, NULL) ? 1.25 : 1; }
/* a cached input token costs this × the input price: the list's figure, else Anthropic's tenth and 1 for the rest */
double model_cache_read_ratio(const char *model) {
    if (!model || !*model) return 1;
    char *key = price_key(model);
    int m = list_match(key);
    double r = m >= 0 ? LIST_PRICES[m].cache : anthropic_model(model, NULL) ? 0.10 : 1;
    free(key);
    return r;
}
/* what a model's tokens cost in USD: the uncached input at the input price, the cache reads and writes
 * at their ratios, the output at the output price. known = model_price()'s answer (0 = no price: cost 0). */
double usage_cost_usd(const char *model, long in, long out, long cache_read, long cache_write, int *known) {
    double pi = 0, po = 0;
    *known = model_price(model, &pi, &po);
    if (!*known) return 0;
    long plain = in - cache_read - cache_write; if (plain < 0) plain = 0;
    double cost = ((double)plain * pi + (double)cache_read * pi * model_cache_read_ratio(model)
                   + (double)cache_write * pi * model_cache_write_ratio(model) + (double)out * po) / 1e6;
    return *known == 1 ? cost * provider_cost_factor(model) : cost;   /* a price the user set is theirs: the list price is what Flex halves */
}

void price_set(const char *model, double in, double out) {
    if (!model || !*model || strchr(model, '\n')) return;
    char *key = price_key(model);
    int i = 0;
    while (i < g_cfg.n_prices && strcmp(g_cfg.prices[i].model, key)) i++;
    if (in < 0) {   /* forget it */
        if (i < g_cfg.n_prices) { free(g_cfg.prices[i].model); g_cfg.prices[i] = g_cfg.prices[--g_cfg.n_prices]; }
        free(key);
        return;
    }
    if (i == g_cfg.n_prices) {
        g_cfg.prices = xrealloc(g_cfg.prices, sizeof *g_cfg.prices * (size_t)(g_cfg.n_prices + 1));
        g_cfg.prices[g_cfg.n_prices++] = (price_entry){ key, in, out };
    } else { g_cfg.prices[i].in = in; g_cfg.prices[i].out = out; free(key); }
}

/* ---------- gzip request bodies ----------
 * A body is gzipped only where the server has been seen to take it (the per-provider setting, probed
 * by /gzip probe); a refusal falls back to the plain body (provider.c). The compression itself needs
 * zlib, built in with WITH_ZLIB; without it gzip_available() is false and nothing is compressed. */
#ifdef WITH_ZLIB
bool gzip_available(void) { return true; }

char *gzip_body(const char *in, size_t n, size_t *out_n) {
    if (n > UINT_MAX / 2) return NULL;
    z_stream z; memset(&z, 0, sizeof z);
    /* windowBits 15 + 16: the gzip wrapper (RFC 1952), not zlib's own, which is what Content-Encoding: gzip means */
    if (deflateInit2(&z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) return NULL;
    size_t cap = deflateBound(&z, (uLong)n) + 64;
    unsigned char *out = malloc(cap);
    if (!out) { deflateEnd(&z); return NULL; }
    z.next_in = (Bytef *)in; z.avail_in = (uInt)n;
    z.next_out = out; z.avail_out = (uInt)cap;
    int rc = deflate(&z, Z_FINISH);
    size_t produced = cap - z.avail_out;
    deflateEnd(&z);
    if (rc != Z_STREAM_END) { free(out); return NULL; }
    *out_n = produced;
    return (char *)out;
}
#else
bool gzip_available(void) { return false; }
char *gzip_body(const char *in, size_t n, size_t *out_n) { (void)in; (void)n; (void)out_n; return NULL; }
#endif

/* A server that cannot read a gzipped body says so with 415, or with a 400 whose message names the
 * encoding or the JSON it could not read. Any other 400 (a bad parameter, a long context) is not
 * one: it would be answered the same way plain. */
bool gzip_refused(int status, const char *answer) {
    if (status == 415) return true;
    if (status != 400 || !answer) return false;
    static const char *WORDS[] = { "encod", "gzip", "decompress", "valid json", "not json", "parse", NULL };
    for (int i = 0; WORDS[i]; i++) if (strcasestr(answer, WORDS[i])) return true;
    return false;
}

int gzip_probe_verdict(int plain_status, int gz_status, const char *gz_answer) {
    if (plain_status < 200 || plain_status > 299) return -1;   /* without a working plain call there is nothing to compare with */
    if (gz_status >= 200 && gz_status <= 299) return 1;
    if (gzip_refused(gz_status, gz_answer)) return 0;
    return -1;
}

static gzip_entry *gzip_find(const char *name) {
    for (int i = 0; i < g_cfg.n_gzips; i++) if (!strcasecmp(g_cfg.gzips[i].name, name)) return &g_cfg.gzips[i];
    return NULL;
}

bool gzip_get(const char *name, bool *on) {
    gzip_entry *e = gzip_find(name);
    if (!e) return false;
    *on = e->on;
    return true;
}

void gzip_set(const char *name, bool on) {
    if (!name || !*name) return;
    gzip_entry *e = gzip_find(name);
    if (e) { e->on = on; return; }
    g_cfg.gzips = xrealloc(g_cfg.gzips, sizeof *g_cfg.gzips * (size_t)(g_cfg.n_gzips + 1));
    g_cfg.gzips[g_cfg.n_gzips++] = (gzip_entry){ xstrdup(name), on };
}

bool service_tier_ok(const char *tier) {
    return tier && (!strcmp(tier, "flex") || !strcmp(tier, "standard") || !strcmp(tier, "priority"));
}

static tier_entry *tier_find(const char *name) {
    for (int i = 0; name && i < g_cfg.n_tiers; i++) if (!strcasecmp(g_cfg.tiers[i].name, name)) return &g_cfg.tiers[i];
    return NULL;
}

const char *service_tier_saved(const char *name) {
    tier_entry *e = tier_find(name);
    return e ? e->tier : NULL;
}

void service_tier_set(const char *name, const char *tier) {
    if (!name || !*name || strchr(name, '\n')) return;
    tier_entry *e = tier_find(name);
    if (!tier) {   /* forget it */
        if (!e) return;
        free(e->name); free(e->tier);
        *e = g_cfg.tiers[--g_cfg.n_tiers];
        return;
    }
    if (!service_tier_ok(tier)) return;
    if (e) { free(e->tier); e->tier = xstrdup(tier); return; }
    g_cfg.tiers = xrealloc(g_cfg.tiers, sizeof *g_cfg.tiers * (size_t)(g_cfg.n_tiers + 1));
    g_cfg.tiers[g_cfg.n_tiers++] = (tier_entry){ xstrdup(name), xstrdup(tier) };
}

bool flex_retry_status(int status) { return status == 503 || status == 429; }

/* a flat 30 s, FLEX_TRIES calls: longer than Google's suggested backoff (base 5 s), so a busy queue is waited out rather than hammered */
int retry_delay_s(int failed_calls) {
    if (failed_calls < 1 || failed_calls >= FLEX_TRIES) return 0;
    return FLEX_RETRY_S;
}

/* a model that is not on the Flex list is refused with a 400 that names the field */
bool flex_refused(int status, const char *answer) {
    return status == 400 && answer && (strcasestr(answer, "service_tier") || strcasestr(answer, "service tier")
                                       || (strcasestr(answer, "flex") && strcasestr(answer, "tier")));   /* not "flex" alone: a 400 may echo the request */
}

const char *effort_get(const char *model) {
    for (int i = 0; model && i < g_cfg.n_efforts; i++) if (model_same(g_cfg.efforts[i].model, model)) return g_cfg.efforts[i].level;
    return NULL;
}

void effort_set(const char *model, const char *level) {
    if (!model || !*model || strchr(model, '\n')) return;
    int i = 0;
    while (i < g_cfg.n_efforts && !model_same(g_cfg.efforts[i].model, model)) i++;
    if (!level) {   /* forget it */
        if (i == g_cfg.n_efforts) return;
        free(g_cfg.efforts[i].model); free(g_cfg.efforts[i].level);
        g_cfg.efforts[i] = g_cfg.efforts[--g_cfg.n_efforts];
        return;
    }
    if (i == g_cfg.n_efforts) {
        g_cfg.efforts = xrealloc(g_cfg.efforts, sizeof *g_cfg.efforts * (size_t)(g_cfg.n_efforts + 1));
        g_cfg.efforts[g_cfg.n_efforts++] = (effort_entry){ xstrdup(model), NULL };
    }
    free(g_cfg.efforts[i].level); g_cfg.efforts[i].level = xstrdup(level);
}

int effort_supported(const model_info *mi, const char *level) {
    if (!mi->thinking || !effort_name_ok(level)) return 0;
    if (!strcmp(level, "off")) return mi->think_off;
    if (!strcmp(level, "on")) return mi->think_on;
    for (int i = 0; i < mi->n_think_levels; i++) if (!strcmp(mi->think_levels[i], level)) return 1;
    if (mi->think_declared || mi->n_think_levels) return 0;   /* its levels are known, and this is not one of them */
    /* an on/off model as far as anyone knows: the server still takes the four names it has always known */
    return (!strcmp(level, "low") || !strcmp(level, "medium") || !strcmp(level, "high") || !strcmp(level, "max")) ? -1 : 0;
}

/* What is sent for a saved level: the level itself when the model has it (or may), and for
 * "as hard as it goes" — high, xhigh, max — the strongest one the model does have. The names of
 * the top level differ between models and between server versions (qwen3.8: "high" up to
 * Ollama 0.34.2, "xhigh" from 0.34.3, where "high" quietly means medium), and what the user
 * meant is the same. NULL = nothing the model can be set to. */
const char *effort_resolve(const model_info *mi, const char *want, bool *mapped) {
    if (mapped) *mapped = false;
    if (!want) return NULL;
    if (effort_supported(mi, want) != 0) return want;
    static const char *TOP[] = { "high", "xhigh", "max" };
    const char *strongest = mi->thinking && mi->n_think_levels ? mi->think_levels[mi->n_think_levels - 1] : NULL;
    bool want_top = false, has_top = false;
    for (int i = 0; i < 3; i++) { if (!strcmp(want, TOP[i])) want_top = true; if (strongest && !strcmp(strongest, TOP[i])) has_top = true; }
    if (!want_top || !has_top) return NULL;
    if (mapped) *mapped = true;
    return strongest;
}

/* ---------- permission modes ---------- */
static const char *MODE_NAMES[MODE_COUNT]  = { "manual", "accept-edits", "plan", "auto" };
static const char *MODE_LABELS[MODE_COUNT] = {
    "manual — confirm every edit and command",
    "accept edits — file edits auto-approved, commands still confirmed",
    "plan — read-only: explore and propose a plan, no edits",
    "auto — every tool call auto-approved (yolo)",
};
const char *mode_name(int mode)  { return mode >= 0 && mode < MODE_COUNT ? MODE_NAMES[mode] : "?"; }
const char *mode_label(int mode) { return mode >= 0 && mode < MODE_COUNT ? MODE_LABELS[mode] : "?"; }
int mode_parse(const char *s) {
    if (!s) return -1;
    for (int i = 0; i < MODE_COUNT; i++) if (!strcasecmp(s, MODE_NAMES[i])) return i;
    if (!strcasecmp(s, "yolo") || !strcasecmp(s, "bypass")) return MODE_AUTO;
    if (!strcasecmp(s, "edits") || !strcasecmp(s, "accept") || !strcasecmp(s, "accept_edits") || !strcasecmp(s, "acceptEdits")) return MODE_ACCEPT_EDITS;
    if (!strcasecmp(s, "default") || !strcasecmp(s, "normal") || !strcasecmp(s, "off")) return MODE_MANUAL;
    return -1;
}

/* ---------- the advisor: how much it is leaned on ----------
 * normal is what the advisor always was: the agent asks when it judges the work hard. A small
 * model is a poor judge of that — it is sure of the wrong approach, and calls a task done that is
 * not — so strong has corbienest ask as well, before a request that changed a lot ends, and max
 * also before the request's first change is made. The advice gets longer and more concrete the
 * higher it goes: the reader is a model that follows steps better than it follows advice. */
const advisor_guidance_def ADVISOR_GUIDANCE[GUIDANCE_COUNT] = {
    { "light",  1, 250, 32 * 1024, false, false, false, false, "only when the agent is stuck · 1 consultation per request · short answers" },
    { "normal", 3, 400, 48 * 1024, false, false, false, true,  "when the work is hard · 3 per request" },
    { "strong", 6, 700, 96 * 1024, true,  false, false, true,  "early and often · 6 per request · concrete steps · and reviews a request that changed a lot (40 lines or 3 files) before it ends" },
    { "max",   10, 900, 96 * 1024, true,  true,  true,  true,  "as strong, 10 per request · reviews any change before the request ends · and checks the first change of a request before it is made" },
};

const advisor_guidance_def *advisor_guidance(void) {
    int g = g_cfg.advisor_guidance;
    return &ADVISOR_GUIDANCE[g >= 0 && g < GUIDANCE_COUNT ? g : GUIDANCE_NORMAL];
}
int advisor_guidance_parse(const char *s) {
    for (int i = 0; s && i < GUIDANCE_COUNT; i++) if (!strcasecmp(s, ADVISOR_GUIDANCE[i].name)) return i;
    return -1;
}

void parallel_advice(sbuf *b) {
    if (g_cfg.parallel_n > 0) sb_printf(b, "Up to %d run at once.", g_cfg.parallel_n);
    else sb_printf(b, "Up to %d run at once: split the work into 2 to %d sub-agents depending on how complex it is — 2 or 3 for a modest request, more only when it really falls into that many independent parts.", PARALLEL_AUTO_MAX, PARALLEL_AUTO_MAX);
}

/* ---------- the advisor: where it runs, and what it is shown ----------
 * Three placements, and they want opposite things. The main model as its own advisor must be
 * called exactly as the main model is: another num_ctx makes the server reload it, and
 * keep_alive 0 would unload it — either way the conversation's cache is gone. A model that is
 * not on this machine (one of Ollama's cloud models, or a hosted API) has its own window and no
 * memory of ours to give back, so neither key means anything. Another local model gets a window
 * of its own (a 70B model pays several times the memory per token of context that a small one
 * does) and keep_alive 0, so that its memory is free again when the main model wants it back. */
void advisor_plan_for(const char *advisor, int trained_ctx, advisor_plan *p) {
    memset(p, 0, sizeof *p);
    p->same = model_same(advisor, g_cfg.model);
    /* a hosted API is called through its provider even when it is the main model too: it has no Ollama window or keep_alive to keep */
    p->api = provider_find(advisor, NULL) != NULL;
    p->cloud = p->api || (!p->same && model_is_cloud(advisor));
    if (p->api) { p->window = trained_ctx > 0 ? trained_ctx : ADVISOR_CTX_API; p->send_ctx = -1; p->keep_alive = ""; }
    else if (p->same) { p->window = g_cfg.num_ctx > 0 ? g_cfg.num_ctx : ADVISOR_CTX_UNSET; }
    else if (p->cloud) {
        p->window = trained_ctx > 0 && trained_ctx < ADVISOR_CTX_CLOUD ? trained_ctx : ADVISOR_CTX_CLOUD;
        p->send_ctx = -1; p->keep_alive = "";
    } else {
        int n = g_cfg.advisor_ctx > 0 ? g_cfg.advisor_ctx : g_cfg.num_ctx > ADVISOR_CTX_AUTO ? ADVISOR_CTX_AUTO : g_cfg.num_ctx;
        if (n > 0 && trained_ctx > 0 && n > trained_ctx) n = trained_ctx;
        p->window = n > 0 ? n : ADVISOR_CTX_UNSET;   /* left to the server: plan for the little it gives */
        p->send_ctx = n; p->keep_alive = "0";
    }
    int cap = p->api ? ADVISOR_REPLY_API : ADVISOR_REPLY_MAX;
    p->reply = p->window / 3 < cap ? p->window / 3 : cap;
    /* bytes for the whole prompt at a careful 3 bytes a token (it is another tokenizer than the
     * one the context estimate is calibrated on), and no more than the guidance's brief_max
     * however large the window: what the advisor has to read first is the wait */
    int tokens = p->window - p->reply - 256;
    size_t room = tokens > 0 ? (size_t)tokens * 3 : 0, most = advisor_guidance()->brief_max;
    if (room < ADVISOR_BRIEF_MIN) room = ADVISOR_BRIEF_MIN;   /* a window too small to plan for (-c 512): a floor, and the server cuts what it must */
    p->budget = room < most ? room : most;
}

/* ---------- rate limits of a response (anthropic-ratelimit-* headers) ---------- */
/* One header line as libcurl hands it over ("name: value", CRLF at the end); only the
 * requests and token headers of the limits count, the tokens-* aggregate is left out. */
void ratelimit_header(ratelimit_info *rl, const char *line, size_t n) {
    static const char P[] = "anthropic-ratelimit-";
    size_t pl = sizeof P - 1;
    if (n < pl || strncasecmp(line, P, pl)) return;
    const char *colon = memchr(line, ':', n);
    if (!colon) return;
    size_t nl = (size_t)(colon - line);
    char name[64], val[64];
    if (nl >= sizeof name) return;
    memcpy(name, line, nl); name[nl] = 0;
    for (char *q = name; *q; q++) *q = (char)tolower((unsigned char)*q);
    const char *v = colon + 1; const char *end = line + n;
    while (v < end && (*v == ' ' || *v == '\t')) v++;
    while (end > v && (end[-1] == '\r' || end[-1] == '\n' || end[-1] == ' ' || end[-1] == '\t')) end--;
    if ((size_t)(end - v) >= sizeof val) return;
    memcpy(val, v, (size_t)(end - v)); val[end - v] = 0;
    const char *what = name + pl;
    long long *slot = NULL;
    if (!strncmp(what, "requests-", 9)) {
        if (!strcmp(what + 9, "limit")) slot = &rl->req_lim; else if (!strcmp(what + 9, "remaining")) slot = &rl->req_rem;
    } else if (!strncmp(what, "input-tokens-", 13)) {
        if (!strcmp(what + 13, "limit")) slot = &rl->in_lim; else if (!strcmp(what + 13, "remaining")) slot = &rl->in_rem;
        else if (!strcmp(what + 13, "reset")) {
            size_t o = 0;
            for (const unsigned char *q = (const unsigned char *)val; *q && o + 1 < sizeof rl->reset; q++)
                if (*q >= 0x20 && *q < 0x7f) rl->reset[o++] = (char)*q;
            rl->reset[o] = 0;
            rl->have = true;
            return;
        }
    } else if (!strncmp(what, "output-tokens-", 14)) {
        if (!strcmp(what + 14, "limit")) slot = &rl->out_lim; else if (!strcmp(what + 14, "remaining")) slot = &rl->out_rem;
    }
    if (!slot) return;
    char *e; long long x = strtoll(val, &e, 10);
    if (e == val || *e) return;
    *slot = x; rl->have = true;
}

/* The last rate limits seen per model this session: /usage shows them under each hosted model. */
#define RATELIMIT_MAX 16
static struct { char model[128]; ratelimit_info rl; } g_ratelimits[RATELIMIT_MAX];
static int g_n_ratelimits = 0;
void ratelimit_set(const char *model, const ratelimit_info *rl) {
    if (!model || !rl || !rl->have) return;
    for (int i = 0; i < g_n_ratelimits; i++)
        if (!strcmp(g_ratelimits[i].model, model)) { g_ratelimits[i].rl = *rl; return; }
    if (g_n_ratelimits == RATELIMIT_MAX) return;
    snprintf(g_ratelimits[g_n_ratelimits].model, sizeof g_ratelimits[0].model, "%s", model);
    g_ratelimits[g_n_ratelimits++].rl = *rl;
}
bool ratelimit_get(const char *model, ratelimit_info *out) {
    for (int i = 0; model && i < g_n_ratelimits; i++)
        if (!strcmp(g_ratelimits[i].model, model)) { *out = g_ratelimits[i].rl; return true; }
    return false;
}

/* Session persistence (--continue / --resume / /resume), /usage, /cost, and /rewind. */
#define _GNU_SOURCE
#include "app.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

char g_session_id[64]; /* current session (file stem under config_dir()/sessions) */

bool valid_session_id(const char *id) {
    if (!id || !*id || strlen(id) >= 64) return false;
    if (id[0] == '-' || id[0] == '.') return false;
    for (const unsigned char *p = (const unsigned char *)id; *p; p++) {
        if (*p == '/' || *p == '\\' || *p <= 0x20 || *p == 0x7f) return false;
        if (p[0] == '.' && p[1] == '.') return false;
    }
    return true;
}

/* what each model was sent and gave in this session: /usage, and what it estimates the cost from */
typedef struct { char *model; long in, out; int calls; long cr, cw; } usage_row;   /* in = all input; cr/cw = its cache reads and writes */
static usage_row *g_usage = NULL;
static int g_n_usage = 0;
void usage_add(const char *model, long in, long out, long cr, long cw, int calls) {
    if (!model || !*model) model = "(no model)";
    int i = 0;
    while (i < g_n_usage && strcmp(g_usage[i].model, model)) i++;
    if (i == g_n_usage) {
        g_usage = xrealloc(g_usage, sizeof *g_usage * (size_t)(g_n_usage + 1));
        g_usage[g_n_usage++] = (usage_row){ xstrdup(model), 0, 0, 0, 0, 0 };
    }
    g_usage[i].in += in; g_usage[i].out += out; g_usage[i].calls += calls; g_usage[i].cr += cr; g_usage[i].cw += cw;
}
void usage_clear(void) {
    for (int i = 0; i < g_n_usage; i++) free(g_usage[i].model);
    free(g_usage); g_usage = NULL; g_n_usage = 0;
}

/* one model call finished: fold its stats into the session totals — account() for the model
 * doing the work, account_as() for a call to another one (the advisor) */
void account_as(const char *model, const chat_stats *st) {
    usage_add(model, st->prompt_tokens, st->eval_tokens, st->cache_read, st->cache_write, 1);
    g_session.prompt_tokens += st->prompt_tokens;
    g_session.cache_read += st->cache_read;
    g_session.eval_tokens += st->eval_tokens;
    g_session.model_seconds += st->total_seconds;
    g_session.eval_seconds += st->eval_seconds;
    g_session.think_seconds += st->think_seconds; g_session.think_chunks += st->think_chunks;
    g_session.calls++;
}
void account(const chat_stats *st) { account_as(g_cfg.model, st); }

/* ---------- sessions (--continue / --resume / /resume) ----------
 * Every conversation is persisted as JSON under config_dir()/sessions/<id>.json after each
 * request (id = start time + pid). --continue reloads the latest session started in this
 * working directory, --resume [ID] / /resume [ID] pick one from a menu (or by id). The
 * latest SESSIONS_KEEP files are kept. */
#define SESSIONS_KEEP 100

static const char *sessions_dir(void) {
    static char d[1200];
    if (!d[0]) { snprintf(d, sizeof d, "%s/sessions", config_dir()); mkdir_p(d); }
    return d;
}

static bool session_path(const char *id, char *out, size_t n) {
    if (!valid_session_id(id)) { if (n) out[0] = 0; return false; }
    int k = snprintf(out, n, "%s/%s.json", sessions_dir(), id);
    return k > 0 && (size_t)k < n;
}

/* first line of the first user message, for menus */
static char *session_title_of(cJSON *messages) {
    cJSON *m;
    cJSON_ArrayForEach(m, messages) {
        cJSON *r = cJSON_GetObjectItemCaseSensitive(m, "role"), *c = cJSON_GetObjectItemCaseSensitive(m, "content");
        if (cJSON_IsString(r) && !strcmp(r->valuestring, "user") && cJSON_IsString(c) && c->valuestring[0]) {
            const char *t = c->valuestring; while (*t == ' ' || *t == '\n') t++;
            size_t n = strcspn(t, "\n");
            n = utf8_cut(t, n, 70);
            char *out = xmalloc(n + 4); memcpy(out, t, n); out[n] = 0;
            if (t[n]) strcat(out, "…");
            return out;
        }
    }
    return xstrdup("(empty)");
}

static void sessions_prune(void) {
    DIR *d = opendir(sessions_dir()); if (!d) return;
    struct { char name[128]; time_t mt; } *ents = NULL; int n = 0, cap = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (l > 4 && !strcmp(e->d_name + l - 4, ".tmp")) {   /* a save that a crash cut off (write_whole_file_atomic); a day old is nobody's write in flight */
            /* judged by the open descriptor, never by a path looked at and then used (a TOCTOU race): O_NOFOLLOW keeps a symlink out */
            int tf = openat(dirfd(d), e->d_name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
            if (tf >= 0) {
                struct stat ts; bool old = fstat(tf, &ts) == 0 && S_ISREG(ts.st_mode) && time(NULL) - ts.st_mtime > 86400;
                close(tf);
                if (old) unlinkat(dirfd(d), e->d_name, 0);
            }
            continue;
        }
        if (l < 6 || strcmp(e->d_name + l - 5, ".json")) continue;
        char p[1400]; snprintf(p, sizeof p, "%s/%s", sessions_dir(), e->d_name);
        struct stat st; if (stat(p, &st) != 0) continue;
        if (n == cap) { cap = cap ? cap * 2 : 64; ents = xrealloc(ents, sizeof *ents * (size_t)cap); }
        snprintf(ents[n].name, sizeof ents[n].name, "%s", e->d_name); ents[n].mt = st.st_mtime; n++;
    }
    closedir(d);
    while (n > SESSIONS_KEEP) {   /* drop the oldest one at a time (n is small) */
        int oldest = 0; for (int i = 1; i < n; i++) if (ents[i].mt < ents[oldest].mt) oldest = i;
        char p[1400]; snprintf(p, sizeof p, "%s/%s", sessions_dir(), ents[oldest].name); unlink(p);
        ents[oldest] = ents[--n];
    }
    free(ents);
}

static void session_new_id(void) {
    time_t t = time(NULL); char ts[32]; strftime(ts, sizeof ts, "%Y%m%d-%H%M%S", localtime(&t));
    snprintf(g_session_id, sizeof g_session_id, "%s-%d", ts, (int)getpid());
}

/* What the user typed for each message they sent: the line as typed (its ↑ history entry) and the message as it was
 * sent (after @mentions). A resumed session's history and its replay come from this: the other user messages are the
 * app's own (a compacted summary, an advisor's note), and are neither. */
typedef struct { char *raw, *msg; } typed_t;
static typed_t *g_typed; static int g_typed_n, g_typed_cap;
static bool g_typed_known = true;   /* false for a session saved before this record existed: every user message is replayed */
void typed_note(const char *raw, const char *msg) {
    if (g_typed_n == g_typed_cap) { g_typed_cap = g_typed_cap ? g_typed_cap * 2 : 16; g_typed = xrealloc(g_typed, sizeof *g_typed * (size_t)g_typed_cap); }
    g_typed[g_typed_n].raw = xstrdup(raw ? raw : ""); g_typed[g_typed_n].msg = xstrdup(msg ? msg : "");
    g_typed_n++;
}
/* What the user was shown that is not part of the conversation: a model call that failed (the API credit is used up, the key is
 * refused, the server cannot be reached), a request that a guard stopped. The model never sees these, and a session that kept only
 * its messages lost them, so /resume showed a conversation that ended for no visible reason. They are kept with the session and
 * replayed where they happened: `at` is the number of messages there were then, so a notice comes before the message of that index. */
typedef struct { int at; bool warn; char *text; } notice_t;
#define NOTICES_MAX 200
#define NOTICE_LEN 1024
static notice_t *g_notices; static int g_notices_n, g_notices_cap;
void notices_clear(void) {
    for (int i = 0; i < g_notices_n; i++) free(g_notices[i].text);
    g_notices_n = 0;
}
static void notice_put(int at, bool warn, const char *text) {
    if (!text || !*text) return;
    for (int i = g_notices_n - 1; i >= 0 && g_notices[i].at == at; i--)   /* a retry that fails the same way is one notice */
        if (!strcmp(g_notices[i].text, text)) return;
    if (g_notices_n == NOTICES_MAX) { free(g_notices[0].text); memmove(g_notices, g_notices + 1, sizeof *g_notices * (size_t)(NOTICES_MAX - 1)); g_notices_n--; }
    if (g_notices_n == g_notices_cap) { g_notices_cap = g_notices_cap ? g_notices_cap * 2 : 8; g_notices = xrealloc(g_notices, sizeof *g_notices * (size_t)g_notices_cap); }
    char *t = xstrndup(text, strnlen(text, NOTICE_LEN)); char *u = utf8_fix(t); free(t);   /* (a cut can end inside a character, and the file must be JSON) */
    g_notices[g_notices_n++] = (notice_t){ at, warn, u };
}
void notice_add(bool warn, const char *text) { if (g_messages) notice_put(cJSON_GetArraySize(g_messages), warn, text); }   /* now: after the messages there are */
static void notices_trim(int n) {   /* the conversation was cut back to n messages (/rewind): what came after is gone with it */
    int k = 0;
    for (int i = 0; i < g_notices_n; i++) { if (g_notices[i].at > n) free(g_notices[i].text); else g_notices[k++] = g_notices[i]; }
    g_notices_n = k;
}
void typed_clear(void) {
    for (int i = 0; i < g_typed_n; i++) { free(g_typed[i].raw); free(g_typed[i].msg); }
    g_typed_n = 0; g_typed_known = true;
    notices_clear();   /* (every place that starts a conversation over clears the typed lines; the notices belong to the same conversation) */
}

void session_save(void) {
    if (!g_messages || cJSON_GetArraySize(g_messages) == 0) return;
    if (!g_session_id[0]) session_new_id();
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", g_session_id);
    cJSON_AddStringToObject(o, "cwd", g_cwd);
    cJSON_AddStringToObject(o, "model", g_cfg.model ? g_cfg.model : "");
    cJSON_AddNumberToObject(o, "updated", (double)time(NULL));
    char *title = session_title_of(g_messages); cJSON_AddStringToObject(o, "title", title); free(title);
    cJSON_AddNumberToObject(o, "prompt_tokens", (double)g_session.prompt_tokens);
    if (g_session.cache_read) cJSON_AddNumberToObject(o, "cache_read", (double)g_session.cache_read);
    cJSON_AddNumberToObject(o, "eval_tokens", (double)g_session.eval_tokens);
    cJSON *us = cJSON_AddArrayToObject(o, "usage");   /* per model, for /usage after a --resume */
    for (int i = 0; i < g_n_usage; i++) {
        cJSON *u = cJSON_CreateObject();
        cJSON_AddStringToObject(u, "model", g_usage[i].model);
        cJSON_AddNumberToObject(u, "in", (double)g_usage[i].in); cJSON_AddNumberToObject(u, "out", (double)g_usage[i].out);
        cJSON_AddNumberToObject(u, "calls", g_usage[i].calls);
        if (g_usage[i].cr) cJSON_AddNumberToObject(u, "cr", (double)g_usage[i].cr);
        if (g_usage[i].cw) cJSON_AddNumberToObject(u, "cw", (double)g_usage[i].cw);
        cJSON_AddItemToArray(us, u);
    }
    cJSON *ty = cJSON_AddArrayToObject(o, "typed");   /* see typed_note() */
    for (int i = 0; i < g_typed_n; i++) {
        cJSON *t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "raw", g_typed[i].raw); cJSON_AddStringToObject(t, "msg", g_typed[i].msg);
        cJSON_AddItemToArray(ty, t);
    }
    notices_trim(cJSON_GetArraySize(g_messages));
    if (g_notices_n) {   /* see notice_add() */
        cJSON *no = cJSON_AddArrayToObject(o, "notices");
        for (int i = 0; i < g_notices_n; i++) {
            cJSON *t = cJSON_CreateObject();
            cJSON_AddNumberToObject(t, "at", g_notices[i].at); cJSON_AddStringToObject(t, "kind", g_notices[i].warn ? "warn" : "error"); cJSON_AddStringToObject(t, "text", g_notices[i].text);
            cJSON_AddItemToArray(no, t);
        }
    }
    if (tools_todos_get()) cJSON_AddItemReferenceToObject(o, "todos", tools_todos_get());   /* the task list, if the model kept one */
    if (g_think_fp) cJSON_AddStringToObject(o, "think_prefix", g_think_fp);   /* what the saved thinking blocks were signed against */
    cJSON_AddItemReferenceToObject(o, "messages", g_messages);
    char *txt = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    char path[1400];
    if (!session_path(g_session_id, path, sizeof path)) { free(txt); return; }
    if (txt) write_whole_file_atomic(path, txt, strlen(txt));
    free(txt);
    sessions_prune();
}


static int session_cmp(const void *a, const void *b) {
    const session_info *x = a, *y = b;
    return x->updated < y->updated ? 1 : x->updated > y->updated ? -1 : 0;
}

/* newest first; if only_cwd, just the sessions started in the current directory */
session_info *sessions_list(bool only_cwd, int *count) {
    session_info *v = NULL; int n = 0, cap = 0;
    DIR *d = opendir(sessions_dir());
    struct dirent *e;
    while (d && (e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (l < 6 || l >= 128 || strcmp(e->d_name + l - 5, ".json")) continue;
        char p[1400]; snprintf(p, sizeof p, "%s/%s", sessions_dir(), e->d_name);
        size_t sz; char *txt = read_whole_file(p, &sz, 64 * 1024 * 1024);
        if (!txt) continue;
        cJSON *o = cJSON_Parse(txt); free(txt);
        if (!o) continue;
        cJSON *cwd = cJSON_GetObjectItemCaseSensitive(o, "cwd");
        if (only_cwd && !(cJSON_IsString(cwd) && !strcmp(cwd->valuestring, g_cwd))) { cJSON_Delete(o); continue; }
        if (n == cap) { cap = cap ? cap * 2 : 32; v = xrealloc(v, sizeof *v * (size_t)cap); }
        session_info *si = &v[n++]; memset(si, 0, sizeof *si);
        snprintf(si->id, sizeof si->id, "%.*s", (int)(l - 5), e->d_name);
        cJSON *t = cJSON_GetObjectItemCaseSensitive(o, "title"), *m = cJSON_GetObjectItemCaseSensitive(o, "model"), *u = cJSON_GetObjectItemCaseSensitive(o, "updated");
        si->title = xstrdup(cJSON_IsString(t) ? t->valuestring : "?");
        si->cwd = xstrdup(cJSON_IsString(cwd) ? cwd->valuestring : "?");
        si->model = xstrdup(cJSON_IsString(m) ? m->valuestring : "?");
        si->updated = cJSON_IsNumber(u) ? (time_t)u->valuedouble : 0;
        si->nmsg = cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(o, "messages"));
        cJSON_Delete(o);
    }
    if (d) closedir(d);
    if (n) qsort(v, (size_t)n, sizeof *v, session_cmp);
    *count = n;
    return v;
}
void sessions_free(session_info *v, int n) { for (int i = 0; i < n; i++) { free(v[i].title); free(v[i].cwd); free(v[i].model); } free(v); }

/* The conversation of a resumed session, printed as it was shown: what the user typed, the replies (as the markdown
 * printer shows them), each tool call's header and its folded result. Only the last REPLAY_MAX messages; the rest are
 * in the model's history all the same. A user message is shown only when it is one the user typed (typed_note()),
 * unless the session has no such record. */
#define REPLAY_MAX 200
static void replay_notices(int at) {   /* what the user was shown at this point that the conversation does not hold (notice_add()) */
    for (int i = 0; i < g_notices_n; i++) {
        if (g_notices[i].at != at) continue;
        printf("%s%s %s" C_RESET "\n", g_notices[i].warn ? C_YELLOW : C_RED, g_notices[i].warn ? "⚠" : "✗", g_notices[i].text);
    }
}
static void replay_conversation(void) {
    int n = cJSON_GetArraySize(g_messages), from = n > REPLAY_MAX ? n - REPLAY_MAX : 0;
    if (from) printf(C_DIM "  … %d earlier message%s not shown" C_RESET "\n", from, from == 1 ? "" : "s");
    int tp = 0;   /* the typed entries are in the order they were sent: a user message is looked for from the last one found */
    for (int i = from; i < n; i++) {
        replay_notices(i);
        cJSON *m = cJSON_GetArrayItem(g_messages, i);
        cJSON *r = cJSON_GetObjectItemCaseSensitive(m, "role"), *c = cJSON_GetObjectItemCaseSensitive(m, "content");
        const char *role = cJSON_IsString(r) ? r->valuestring : "", *text = cJSON_IsString(c) ? c->valuestring : NULL;
        if (!strcmp(role, "user")) {
            if (!text) continue;
            if (!g_typed_known) { echo_queued(text); continue; }
            int k = tp; while (k < g_typed_n && strcmp(g_typed[k].msg, text)) k++;
            if (k == g_typed_n) continue;   /* the app's own note, not something the user typed */
            tp = k + 1;
            echo_queued(g_typed[k].raw);
        } else if (!strcmp(role, "assistant")) {
            if (text) while (*text == '\n' || *text == ' ') text++;
            if (text && *text) {
                fputs(C_ORANGE "●" C_RESET " ", stdout);
                md_state md; md_init(&md); md.col = 2;
                md_feed(&md, text, strlen(text)); md_finish(&md);
            }
            cJSON *call;
            cJSON_ArrayForEach(call, cJSON_GetObjectItemCaseSensitive(m, "tool_calls")) {
                cJSON *fn = cJSON_GetObjectItemCaseSensitive(call, "function");
                cJSON *nm = fn ? cJSON_GetObjectItemCaseSensitive(fn, "name") : NULL, *args = fn ? cJSON_GetObjectItemCaseSensitive(fn, "arguments") : NULL;
                const char *name = cJSON_IsString(nm) ? nm->valuestring : "?";
                cJSON *parsed = NULL;
                if (cJSON_IsString(args)) { parsed = cJSON_Parse(args->valuestring); args = parsed; }
                char summ[160]; tool_arg_summary(name, args, summ, sizeof summ);
                if (g_cfg.show_bash || strcmp(name, "bash")) {
                    printf(C_GREEN "●" C_RESET " " C_BOLD "%s" C_RESET, name);
                    if (summ[0]) printf(C_DIM "(%s)" C_RESET, summ);
                    printf("\n");
                }
                if (parsed) cJSON_Delete(parsed);
            }
        } else if (!strcmp(role, "tool")) {
            cJSON *tn = cJSON_GetObjectItemCaseSensitive(m, "tool_name");
            const char *name = cJSON_IsString(tn) ? tn->valuestring : "";
            if (!strcmp(name, "todo_write")) print_task_lines(text);
            else if (tool_output_hidden(name)) {}
            else print_result_folded(text ? text : "", (!strcmp(name, "read_file") || !strcmp(name, "web_fetch")) ? 3 : 8, NULL);
        }
    }
    replay_notices(n);
    if (n > from || g_notices_n) printf(C_DIM "  — end of the earlier conversation —" C_RESET "\n");
}

static void typed_trim_to_messages(int nmsg) {
    if (!g_typed_known || !g_messages) return;
    int tp = 0;
    for (int i = 0; i < nmsg; i++) {
        cJSON *m = cJSON_GetArrayItem(g_messages, i);
        if (strcmp(json_str(m, "role", ""), "user")) continue;
        const char *text = json_str(m, "content", NULL);
        if (!text) continue;
        int k = tp;
        while (k < g_typed_n && strcmp(g_typed[k].msg, text)) k++;
        if (k < g_typed_n) tp = k + 1;
    }
    for (int i = tp; i < g_typed_n; i++) { free(g_typed[i].raw); free(g_typed[i].msg); }
    g_typed_n = tp;
}

/* Load a session into g_messages; returns false if not found / unreadable. */
bool session_load(const char *id) {
    char path[1400];
    if (!session_path(id, path, sizeof path)) return false;
    size_t sz; char *txt = read_whole_file(path, &sz, 64 * 1024 * 1024);
    if (!txt) return false;
    cJSON *o = cJSON_Parse(txt); free(txt);
    if (!o) return false;
    cJSON *msgs = cJSON_DetachItemFromObjectCaseSensitive(o, "messages");
    if (!cJSON_IsArray(msgs)) { if (msgs) cJSON_Delete(msgs); cJSON_Delete(o); return false; }
    memory_flush();
    memory_reset();
    g_sug_seen = -1; g_compact_tried_at = -1;
    cJSON_Delete(g_messages); g_messages = msgs; g_prev_request_first = -1;
    typed_clear();
    free(g_think_fp); g_think_fp = NULL;
    cJSON *tpf = cJSON_GetObjectItemCaseSensitive(o, "think_prefix");
    if (cJSON_IsString(tpf) && tpf->valuestring[0]) g_think_fp = xstrdup(tpf->valuestring);
    cJSON *td = cJSON_DetachItemFromObjectCaseSensitive(o, "todos");
    tools_todos_set(cJSON_IsArray(td) ? td : NULL);
    if (td && !cJSON_IsArray(td)) cJSON_Delete(td);
    cJSON *ty = cJSON_GetObjectItemCaseSensitive(o, "typed");
    g_typed_known = cJSON_IsArray(ty);
    if (g_typed_known) { cJSON *t; cJSON_ArrayForEach(t, ty) { cJSON *r = cJSON_GetObjectItemCaseSensitive(t, "raw"), *mm = cJSON_GetObjectItemCaseSensitive(t, "msg"); if (cJSON_IsString(r) && cJSON_IsString(mm)) typed_note(r->valuestring, mm->valuestring); } }
    {   /* typed_clear() emptied the notices above: these are the session's */
        cJSON *no = cJSON_GetObjectItemCaseSensitive(o, "notices"), *t; int nm = cJSON_GetArraySize(g_messages);
        cJSON_ArrayForEach(t, no) {
            cJSON *at = cJSON_GetObjectItemCaseSensitive(t, "at"), *kd = cJSON_GetObjectItemCaseSensitive(t, "kind"), *tx = cJSON_GetObjectItemCaseSensitive(t, "text");
            if (!cJSON_IsNumber(at) || !cJSON_IsString(tx) || at->valueint < 0 || at->valueint > nm) continue;
            notice_put(at->valueint, cJSON_IsString(kd) && !strcmp(kd->valuestring, "warn"), tx->valuestring);
        }
    }
    tools_reset_permissions(); tools_checkpoint_clear();
    snprintf(g_session_id, sizeof g_session_id, "%s", id);
    cJSON *pt = cJSON_GetObjectItemCaseSensitive(o, "prompt_tokens"), *et = cJSON_GetObjectItemCaseSensitive(o, "eval_tokens");
    g_session.prompt_tokens = cJSON_IsNumber(pt) ? (long)pt->valuedouble : 0;
    cJSON *cr = cJSON_GetObjectItemCaseSensitive(o, "cache_read");
    g_session.cache_read = cJSON_IsNumber(cr) ? (long)cr->valuedouble : 0;
    g_session.eval_tokens = cJSON_IsNumber(et) ? (long)et->valuedouble : 0;
    usage_clear();   /* the totals are the resumed session's from here on, and so is what /usage lists */
    cJSON *u; cJSON_ArrayForEach(u, cJSON_GetObjectItemCaseSensitive(o, "usage")) {
        cJSON *um = cJSON_GetObjectItemCaseSensitive(u, "model"), *ui = cJSON_GetObjectItemCaseSensitive(u, "in"), *uo = cJSON_GetObjectItemCaseSensitive(u, "out"), *uc = cJSON_GetObjectItemCaseSensitive(u, "calls");
        cJSON *ucr = cJSON_GetObjectItemCaseSensitive(u, "cr"), *ucw = cJSON_GetObjectItemCaseSensitive(u, "cw");
        if (cJSON_IsString(um) && cJSON_IsNumber(ui) && cJSON_IsNumber(uo))
            usage_add(um->valuestring, (long)ui->valuedouble, (long)uo->valuedouble, cJSON_IsNumber(ucr) ? (long)ucr->valuedouble : 0,
                      cJSON_IsNumber(ucw) ? (long)ucw->valuedouble : 0, cJSON_IsNumber(uc) ? (int)uc->valuedouble : 0);
    }
    g_session.last_prompt_tokens = 0;
    cJSON *cwd = cJSON_GetObjectItemCaseSensitive(o, "cwd");
    /* recap: title, size, and how the last exchange ended */
    char *title = session_title_of(g_messages);
    int n = cJSON_GetArraySize(g_messages);
    printf(C_GREEN "✓ resumed session %s" C_RESET C_DIM " · %d message%s · %s%s%s" C_RESET "\n", id, n, n == 1 ? "" : "s", title,
           cJSON_IsString(cwd) && strcmp(cwd->valuestring, g_cwd) ? " · started in " : "", cJSON_IsString(cwd) && strcmp(cwd->valuestring, g_cwd) ? cwd->valuestring : "");
    free(title);
    if (g_cfg.interactive) {   /* a one-shot run (-p, a pipe) prints its answer and leaves the ↑ history alone */
        if (g_typed_known) { for (int i = 0; i < g_typed_n; i++) if (g_typed[i].raw[0] && !hist_contains(g_typed[i].raw)) hist_add(g_typed[i].raw); hist_save(); }
        replay_conversation();
        sbuf tl; sb_init(&tl); tools_todo_render(&tl);
        if (tl.len) { printf(C_BOLD "Tasks" C_RESET C_DIM " (the list as the session left it)" C_RESET "\n"); print_task_lines(tl.data); }
        sb_free(&tl);
    }
    cJSON_Delete(o);
    term_status_refresh();
    return true;
}

/* /resume [ID|all]: menu of sessions (this directory first; "all" for every directory) */
void cmd_resume(const char *arg) {
    if (arg && *arg && strcmp(arg, "all")) { if (!session_load(arg)) printf(C_RED "no session %s" C_RESET " — /resume lists them\n", arg); return; }
    bool all = arg && !strcmp(arg, "all");
    int n; session_info *v = sessions_list(!all, &n);
    if (!n && !all) { sessions_free(v, n); v = sessions_list(false, &n); all = true; }
    if (!n) { printf(C_DIM "no saved sessions yet" C_RESET "\n"); sessions_free(v, n); return; }
    if (!g_cfg.interactive) { for (int i = 0; i < n; i++) printf("%s  %s\n", v[i].id, v[i].title); sessions_free(v, n); return; }
    const char **items = xmalloc(sizeof(char*) * (size_t)n), **descs = xmalloc(sizeof(char*) * (size_t)n);
    char **bufs = xmalloc(sizeof(char*) * (size_t)n * 2);
    for (int i = 0; i < n; i++) {
        char when[32]; strftime(when, sizeof when, "%Y-%m-%d %H:%M", localtime(&v[i].updated));
        sbuf a; sb_init(&a); sb_printf(&a, "%s  %s", when, v[i].title); bufs[2*i] = sb_detach(&a); items[i] = bufs[2*i];
        sbuf b; sb_init(&b); sb_printf(&b, "%d messages · %s", v[i].nmsg, v[i].model);
        if (strcmp(v[i].cwd, g_cwd)) sb_printf(&b, " · %s", v[i].cwd);
        if (!strcmp(v[i].id, g_session_id)) sb_puts(&b, " · current");
        bufs[2*i+1] = sb_detach(&b); descs[i] = bufs[2*i+1];
    }
    int r = term_select(all ? "Resume a session (all directories)" : "Resume a session (this directory; /resume all for every directory)", items, descs, n, 0);
    if (r >= 0) session_load(v[r].id);
    else printf(C_DIM "cancelled" C_RESET "\n");
    for (int i = 0; i < 2 * n; i++) free(bufs[i]);
    free(bufs); free(items); free(descs); sessions_free(v, n);
}

/* ---------- /usage: tokens per model, and what the hosted ones cost ----------
 * The tokens are the ones each API reported for the calls of this session; the money is those
 * tokens at a price per million (model_price()). It is an estimate: the providers only tell
 * what was really billed to an admin key, and then for the whole organisation, not this session. */
void fmt_usd(double v, char *out, size_t n) { snprintf(out, n, v > 0 && v < 0.01 ? "$%.4f" : "$%.2f", v); }

/* what the session's hosted calls come to at their prices; *priced says whether any had one */
static double usage_cost_total(bool *priced) {
    double total = 0;
    *priced = false;
    for (int i = 0; i < g_n_usage; i++) {
        int known = 0; double cost = usage_cost_usd(g_usage[i].model, g_usage[i].in, g_usage[i].out, g_usage[i].cr, g_usage[i].cw, &known);
        if (known) { total += cost; *priced = true; }
    }
    return total;
}

static void usage_price(const char *v) {
    char model[200], word[32]; double pi, po;
    while (*v == ' ') v++;
    if (sscanf(v, "%199s %lf %lf", model, &pi, &po) == 3 && isfinite(pi) && isfinite(po) && pi >= 0 && po >= 0) {
        price_set(model, pi, po); config_save();
        printf(C_GREEN "✓ %s: $%g in · $%g out per million tokens" C_RESET "\n", model, pi, po);
    } else if (sscanf(v, "%199s %31s", model, word) == 2 && !strcmp(word, "default")) {
        price_set(model, -1, -1); config_save();
        if (model_price(model, &pi, &po)) printf(C_GREEN "✓ %s: back to the list price, $%g in · $%g out per million tokens" C_RESET "\n", model, pi, po);
        else printf(C_GREEN "✓ %s: no price" C_RESET "\n", model);
    } else {
        printf("usage: /usage price MODEL IN OUT   (USD per million input and output tokens, e.g. /usage price openai:gpt-5.2 1.75 14)\n"
               "       /usage price MODEL default  (back to the built-in list price)\n");
        for (int i = 0; i < g_cfg.n_prices; i++) printf(C_DIM "  %s  $%g in · $%g out" C_RESET "\n", g_cfg.prices[i].model, g_cfg.prices[i].in, g_cfg.prices[i].out);
    }
}

/* The last response's rate limits of a hosted model, as a line of /usage ("" when there are none):
 * what is left of each per-minute limit, and when the input limit is back in full. */
static void usage_limits_line(const char *model, sbuf *o) {
    ratelimit_info rl;
    if (!provider_find(model, NULL) || !ratelimit_get(model, &rl) || !rl.have) return;
    char a[32], b[32], c[32], d[32];
    fmt_tokens(rl.in_rem, a, sizeof a); fmt_tokens(rl.in_lim, b, sizeof b);
    fmt_tokens(rl.out_rem, c, sizeof c); fmt_tokens(rl.out_lim, d, sizeof d);
    sb_printf(o, "      " C_DIM "limits at its last reply: input %s of %s · output %s of %s · requests %lld of %lld a minute",
              a, b, c, d, rl.req_rem, rl.req_lim);
    if (strlen(rl.reset) >= 16) {
        char hhmm[6]; memcpy(hhmm, rl.reset + 11, 5); hhmm[5] = 0;
        bool ok = isdigit((unsigned char)hhmm[0]) && isdigit((unsigned char)hhmm[1]) && hhmm[2] == ':' && isdigit((unsigned char)hhmm[3]) && isdigit((unsigned char)hhmm[4]);
        if (ok) sb_printf(o, " · input back in full at %sZ UTC", hhmm);   /* HH:MM from RFC 3339 */
    }
    sb_puts(o, C_RESET "\n");
}

/* /usage: the session's tokens and cost per model. On a full-screen conversation it comes up as a
 * centred window that the running request goes on underneath (Esc closes it); otherwise it is printed. */
void cmd_usage(const char *arg) {
    if (arg && !strncmp(arg, "price", 5) && (arg[5] == ' ' || !arg[5])) { usage_price(arg + 5); return; }
    if (arg) { printf("usage: /usage   ·   /usage price MODEL IN OUT   ·   /usage price MODEL default\n"); return; }
    if (!g_n_usage) { printf(C_DIM "no model has been called in this session yet" C_RESET "\n"); return; }
    sbuf o; sb_init(&o);
    sb_printf(&o, C_BOLD "usage" C_RESET C_DIM " (this session: the tokens each API counted, input ↑ (cached included) and output ↓)" C_RESET "\n");
    int w = 0;
    for (int i = 0; i < g_n_usage; i++) { int l = (int)strlen(g_usage[i].model); if (l > w) w = l; }
    if (w > 40) w = 40;
    double total = 0; bool priced = false, unknown = false;
    for (int i = 0; i < g_n_usage; i++) {
        const usage_row *u = &g_usage[i];
        char tin[32], tout[32], usd[32]; fmt_tokens(u->in, tin, sizeof tin); fmt_tokens(u->out, tout, sizeof tout);
        double pi = 0, po = 0; int known = model_price(u->model, &pi, &po);
        sb_printf(&o, "  %-*s  %4d call%s  ↑%-6s ↓%-6s  ", w, u->model, u->calls, u->calls == 1 ? " " : "s", tin, tout);
        if (known) {
            int kn = 0; double cost = usage_cost_usd(u->model, u->in, u->out, u->cr, u->cw, &kn);
            total += cost; priced = true;
            fmt_usd(cost, usd, sizeof usd);
            sb_printf(&o, "≈ %s" C_DIM "  ($%g in · $%g out per million, %s)" C_RESET "\n", usd, pi, po, known == 2 ? "set with /usage price" : provider_cost_factor(u->model) < 1 ? "list price, billed at half on the Flex tier" : "list price");
        } else if (provider_find(u->model, NULL)) {
            unknown = true;
            sb_printf(&o, C_YELLOW "no price known" C_RESET C_DIM " — /usage price %s IN OUT" C_RESET "\n", u->model);
        } else if (model_is_cloud(u->model)) sb_printf(&o, C_DIM "an Ollama cloud model: on your ollama.com plan" C_RESET "\n");
        else sb_printf(&o, C_DIM "local: no charge" C_RESET "\n");
        if (u->cr || u->cw) {   /* the cache: its hits are billed at a fraction of the input, its writes above it */
            char tr[32], tw[32]; fmt_tokens(u->cr, tr, sizeof tr); fmt_tokens(u->cw, tw, sizeof tw);
            sb_printf(&o, C_DIM "      ⟳ cache: %s read at %.3g%% of the input price" C_RESET "\n", tr, 100 * model_cache_read_ratio(u->model));
            if (u->cw) sb_printf(&o, C_DIM "      ⟳ cache: %s written at %.4g× the input price" C_RESET "\n", tw, model_cache_write_ratio(u->model));
        }
        usage_limits_line(u->model, &o);
    }
    if (priced) {
        char usd[32]; fmt_usd(total, usd, sizeof usd);
        sb_printf(&o, "  estimated cost  " C_BOLD "≈ %s" C_RESET "%s\n", usd, unknown ? C_DIM "  (without the models that have no price)" C_RESET : "");
        sb_printf(&o, C_DIM "  an estimate from token counts and prices per million tokens — what the provider bills is on its own usage page" C_RESET "\n");
    }
    if (!term_overlay_show(o.data)) fputs(o.data, stdout);
    sb_free(&o);
}

/* ---------- /cost ---------- */
static void fmt_dur(double sec, char *out, size_t n) {
    if (sec < 60) snprintf(out, n, "%.1fs", sec);
    else if (sec < 3600) snprintf(out, n, "%dm %ds", (int)sec / 60, (int)sec % 60);
    else snprintf(out, n, "%dh %dm", (int)sec / 3600, ((int)sec % 3600) / 60);
}
void cmd_cost(void) {
    char tin[32], tout[32], ttot[32], wall[32], model[32], gen[32];
    fmt_tokens(g_session.prompt_tokens, tin, sizeof tin);
    fmt_tokens(g_session.eval_tokens, tout, sizeof tout);
    fmt_tokens(g_session.prompt_tokens + g_session.eval_tokens, ttot, sizeof ttot);
    fmt_dur(difftime(time(NULL), g_session.started), wall, sizeof wall);
    fmt_dur(g_session.model_seconds, model, sizeof model);
    fmt_dur(g_session.eval_seconds, gen, sizeof gen);
    bool priced; double money = usage_cost_total(&priced);
    printf(C_BOLD "session cost" C_RESET C_DIM " (%s)" C_RESET "\n", priced ? "the local model: tokens and time; the hosted one: money too" : "local model: no money, just tokens and time");
    printf("  tokens        %s  " C_DIM "(↑%s in · ↓%s out)" C_RESET "\n", ttot, tin, tout);
    printf("  model calls   %d  " C_DIM "(%d request%s · %d tool call%s)" C_RESET "\n", g_session.calls, g_session.turns, g_session.turns == 1 ? "" : "s", g_session.tool_calls, g_session.tool_calls == 1 ? "" : "s");
    printf("  model time    %s  " C_DIM "(%s generating", model, gen);
    if (g_session.eval_seconds - g_session.advisor_eval_seconds > 0)   /* the main model's speed: the advisor's is another model's */
        printf(" · %.1f tok/s", (g_session.eval_tokens - g_session.advisor_eval_tokens) / (g_session.eval_seconds - g_session.advisor_eval_seconds));
    if (g_session.think_chunks) { char tk[32], th[32]; fmt_tokens(g_session.think_chunks, tk, sizeof tk); fmt_dur(g_session.think_seconds, th, sizeof th); printf(" · %s thinking ≈%s tok — a lower /effort, /think auto or /think off spends less", th, tk); }
    printf(")" C_RESET "\n");
    if (g_session.advisor_calls || g_session.advisor_tokens) {
        char at[32], ad[32]; fmt_tokens(g_session.advisor_tokens, at, sizeof at); fmt_dur(g_session.advisor_seconds, ad, sizeof ad);
        printf("  advisor       %d consultation%s  " C_DIM "(%s tokens · %s · %s — included in the figures above)" C_RESET "\n", g_session.advisor_calls, g_session.advisor_calls == 1 ? "" : "s", at, ad, g_cfg.advisor ? g_cfg.advisor : "off now");
    }
    if (priced) { char usd[32]; fmt_usd(money, usd, sizeof usd); printf("  est. cost     ≈ %s  " C_DIM "(the hosted models' tokens at their price per million — /usage has it per model)" C_RESET "\n", usd); }
    printf("  wall time     %s\n", wall);
    if (g_cfg.num_ctx > 0 && g_session.last_prompt_tokens > 0)
        printf("  context       %d of %d tokens (%d%%)\n", g_session.last_prompt_tokens, g_cfg.num_ctx, (int)(100.0 * g_session.last_prompt_tokens / g_cfg.num_ctx));
    printf("  model         %s\n", model_set() ? g_cfg.model : "(none)");
}

/* The loop guard's note to the model (see run_turn): a user message the app wrote, so /rewind does not offer it as a request. */
static bool is_loop_note(const cJSON *m) {
    const cJSON *c = cJSON_GetObjectItemCaseSensitive(m, "content");
    return cJSON_IsString(c) && !strncmp(c->valuestring, LOOP_NOTE_PREFIX, sizeof LOOP_NOTE_PREFIX - 1);
}

/* ---------- /rewind (also Esc Esc at an empty prompt) ----------
 * Pick an earlier request; then restore the files changed since it, truncate the
 * conversation to just before it (the request text comes back into the editor), or both. */
int cmd_rewind(void) {
    int total = cJSON_GetArraySize(g_messages);
    int idx[256]; int n = 0;
    int first = 0;   /* requests before the last 256 are not offered; the numbering follows from here */
    for (int i = 0; i < total; i++) {
        cJSON *m = cJSON_GetArrayItem(g_messages, i);
        cJSON *r = cJSON_GetObjectItemCaseSensitive(m, "role");
        if (cJSON_IsString(r) && !strcmp(r->valuestring, "user") && !is_loop_note(m)) {
            if (n == 256) { memmove(idx, idx + 1, sizeof(int) * 255); n--; first++; }
            idx[n++] = i;
        }
    }
    if (!n) { printf(C_DIM "nothing to rewind: the conversation is empty" C_RESET "\n"); return 0; }
    if (!g_cfg.interactive) { printf(C_DIM "/rewind needs an interactive session" C_RESET "\n"); return 0; }
    const char **items = xmalloc(sizeof(char*) * (size_t)n), **descs = xmalloc(sizeof(char*) * (size_t)n);
    char **bufs = xmalloc(sizeof(char*) * (size_t)n * 2);
    for (int i = 0; i < n; i++) {
        cJSON *c = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(g_messages, idx[i]), "content");
        const char *t = cJSON_IsString(c) ? c->valuestring : ""; while (*t == ' ' || *t == '\n') t++;
        size_t l = utf8_cut(t, strcspn(t, "\n"), 60);
        sbuf a; sb_init(&a); sb_printf(&a, "%d. %.*s%s", first + i + 1, (int)l, t, t[l] ? "…" : ""); bufs[2*i] = sb_detach(&a); items[i] = bufs[2*i];
        sbuf names; sb_init(&names); sb_append(&names, "", 0);
        int nf = tools_checkpoint_files(idx[i], &names);
        sbuf b; sb_init(&b);
        if (nf) sb_printf(&b, "%d file%s changed since: %.80s%s", nf, nf == 1 ? "" : "s", names.data, strlen(names.data) > 80 ? "…" : ""); else sb_puts(&b, "no file changes since");
        bufs[2*i+1] = sb_detach(&b); descs[i] = bufs[2*i+1]; sb_free(&names);
    }
    int r = term_select("Rewind to before which request?", items, descs, n, n - 1);
    if (r >= 0) {
        int at = idx[r];
        int nf = tools_checkpoint_files(at, NULL);
        const char *what[] = { "Restore conversation and files", "Restore conversation only", "Restore files only" };
        const char *wdesc[3]; char d0[96], d2[96];
        snprintf(d0, sizeof d0, "forget %d message%s and undo %d file change%s", total - at, total - at == 1 ? "" : "s", nf, nf == 1 ? "" : "s");
        snprintf(d2, sizeof d2, "undo %d file change%s, keep the conversation", nf, nf == 1 ? "" : "s");
        wdesc[0] = d0; wdesc[1] = "the request comes back into the editor for you to change"; wdesc[2] = d2;
        int w = term_select(items[r], what, wdesc, 3, 0);
        if (w >= 0) {
            int restored = 0;
            if (w == 0 || w == 2) restored = tools_checkpoint_restore(at);
            if (w == 0 || w == 1) {
                cJSON *c = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(g_messages, at), "content");
                char *text = cJSON_IsString(c) ? xstrdup(c->valuestring) : NULL;
                while (cJSON_GetArraySize(g_messages) > at) cJSON_DeleteItemFromArray(g_messages, cJSON_GetArraySize(g_messages) - 1);
                typed_trim_to_messages(at);
                notices_trim(at);
                tools_read_cache_clear();
                if (g_prev_request_first >= at) g_prev_request_first = -1;
                memory_rewind_to(at);
                g_sug_seen = -1;
                g_compact_tried_at = -1;
                g_session.last_prompt_tokens = 0;
                if (text && !strchr(text, '<')) term_editor_prefill(text);   /* (skip prompts with attached files/skills) */
                free(text);
                session_save();
            }
            printf(C_GREEN "↩ rewound to before request %d" C_RESET C_DIM " · %s%d file%s restored%s" C_RESET "\n", first + r + 1,
                   (w == 0 || w == 1) ? "conversation truncated · " : "", restored, restored == 1 ? "" : "s",
                   (w == 0 || w == 1) ? " · the request is back in the editor" : "");
            term_status_refresh();
        } else printf(C_DIM "cancelled" C_RESET "\n");
    } else printf(C_DIM "cancelled" C_RESET "\n");
    for (int i = 0; i < 2 * n; i++) free(bufs[i]);
    free(bufs); free(items); free(descs);
    return 0;
}

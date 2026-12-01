/* Ollama /api/chat streaming client. */
#define _GNU_SOURCE
#include "common.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

typedef struct {
    md_state md;
    sbuf content;
    sbuf thinking;
    cJSON *tool_calls;      /* array or NULL */
    chat_stats *stats;
    bool got_content;       /* printed any visible content yet */
    bool thinking_header;   /* printed thinking header */
    bool spinner_shown;
    int  think_tokens;
    struct timeval t_think; /* first thinking chunk */
    double think_secs;      /* thinking time once the first visible chunk arrived (or at the end) */
    int  out_chunks;        /* streamed chunks so far (≈ tokens), for the live status bar */
    char error[512];
    struct timeval t0;
    int spin_i;
} chat_ctx;

static double elapsed(struct timeval *t0) {
    struct timeval t; gettimeofday(&t, NULL);
    return (double)(t.tv_sec - t0->tv_sec) + (double)(t.tv_usec - t0->tv_usec) / 1e6;
}

static const char *SPIN[] = { "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏" };

bool ollama_quiet = false;
char ollama_error[512];
ollama_call_opts ollama_call = { .think = -1 };
model_info g_model_info;      /* set by main.c from /api/show (and /api/tags) */
void ollama_call_reset(void) { ollama_call = (ollama_call_opts){ .think = -1 }; }
/* status-bar label: a per-call override (e.g. "updating memory") replaces every phase label */
static const char *busy_or(const char *def) { return ollama_call.busy ? ollama_call.busy : def; }
static const char *busy_label(void) { return busy_or("generating"); }

static void spinner_clear(chat_ctx *c) {
    if (c->spinner_shown) { fputs("\r\x1b[2K", stdout); fflush(stdout); c->spinner_shown = false; }
}

static void on_idle(void *ud) {
    chat_ctx *c = ud;
    term_busy_tick();
    if (!g_cfg.interactive || c->got_content || ollama_quiet) return;
    if (c->thinking_header && g_cfg.show_thinking) return;   /* thinking is being streamed visibly */
    c->spin_i = (c->spin_i + 1) % 10;
    if (c->think_tokens > 0)
        printf("\r\x1b[2K" C_MAGENTA "%s" C_RESET C_DIM " thinking… (%d tokens, %.0fs)  " C_RESET "esc to interrupt", SPIN[c->spin_i], c->think_tokens, elapsed(&c->t0));
    else
        printf("\r\x1b[2K" C_ORANGE "%s" C_RESET C_DIM " %s… (%.0fs)  " C_RESET "esc to interrupt", SPIN[c->spin_i],
               elapsed(&c->t0) > 8 ? "loading model / waiting" : "thinking", elapsed(&c->t0));
    fflush(stdout);
    c->spinner_shown = true;
}

static int on_line(const char *line, size_t len, void *ud) {
    chat_ctx *c = ud;
    if (len == 0) return 0;
    cJSON *j = cJSON_ParseWithLength(line, len);
    if (!j) return 0;
    cJSON *err = cJSON_GetObjectItemCaseSensitive(j, "error");
    if (cJSON_IsString(err)) { snprintf(c->error, sizeof c->error, "%s", err->valuestring); cJSON_Delete(j); return 0; }
    cJSON *msg = cJSON_GetObjectItemCaseSensitive(j, "message");
    if (msg) {
        term_status_live(++c->out_chunks);
        term_busy_tick();
        cJSON *th = cJSON_GetObjectItemCaseSensitive(msg, "thinking");
        if (cJSON_IsString(th) && th->valuestring[0]) {
            if (c->think_tokens == 0) { term_busy(busy_or("thinking")); gettimeofday(&c->t_think, NULL); }
            c->think_tokens++;
            sb_puts(&c->thinking, th->valuestring);
            if (g_cfg.show_thinking && !ollama_quiet) {
                spinner_clear(c);
                if (!c->thinking_header) { printf(C_MAGENTA "✻ Thinking…" C_RESET "\n" C_GRAY); c->thinking_header = true; }
                fputs(th->valuestring, stdout); fflush(stdout);
            } else if (!c->thinking_header) c->thinking_header = true;
        }
        cJSON *ct = cJSON_GetObjectItemCaseSensitive(msg, "content");
        cJSON *tc0 = cJSON_GetObjectItemCaseSensitive(msg, "tool_calls");
        if (c->think_tokens && c->think_secs == 0 && ((cJSON_IsString(ct) && ct->valuestring[0]) || cJSON_IsArray(tc0)))
            c->think_secs = elapsed(&c->t_think);   /* thinking is over: the first visible output arrived */
        if (cJSON_IsString(ct) && ct->valuestring[0]) {
            if (ollama_quiet) { sb_puts(&c->content, ct->valuestring); term_busy(busy_label()); }
            else if (!c->got_content) {
                spinner_clear(c);
                term_busy(busy_label());
                if (c->thinking_header && g_cfg.show_thinking) printf(C_RESET "\n\n");
                /* skip leading whitespace-only starts */
                fputs(C_ORANGE "●" C_RESET " ", stdout);
                c->md.col = 2;   /* the marker is two columns: the word wrap counts from the text */
                c->got_content = true;
                const char *s = ct->valuestring; while (*s == '\n' || *s == ' ') s++;
                sb_puts(&c->content, ct->valuestring);
                md_feed(&c->md, s, strlen(s));
            } else {
                sb_puts(&c->content, ct->valuestring);
                md_feed(&c->md, ct->valuestring, strlen(ct->valuestring));
            }
        }
        cJSON *tc = cJSON_GetObjectItemCaseSensitive(msg, "tool_calls");
        if (cJSON_IsArray(tc)) {
            if (!c->tool_calls) { c->tool_calls = cJSON_CreateArray(); term_busy(busy_or("calling tools")); }
            cJSON *it;
            cJSON_ArrayForEach(it, tc) cJSON_AddItemToArray(c->tool_calls, cJSON_Duplicate(it, 1));
        }
    }
    cJSON *done = cJSON_GetObjectItemCaseSensitive(j, "done");
    if (cJSON_IsTrue(done) && c->stats) {
        cJSON *v;
        if ((v = cJSON_GetObjectItemCaseSensitive(j, "prompt_eval_count"))) c->stats->prompt_tokens = (int)v->valuedouble;
        if ((v = cJSON_GetObjectItemCaseSensitive(j, "eval_count"))) c->stats->eval_tokens = (int)v->valuedouble;
        if ((v = cJSON_GetObjectItemCaseSensitive(j, "eval_duration"))) c->stats->eval_seconds = v->valuedouble / 1e9;
        if ((v = cJSON_GetObjectItemCaseSensitive(j, "prompt_eval_duration"))) c->stats->prompt_seconds = v->valuedouble / 1e9;
        if ((v = cJSON_GetObjectItemCaseSensitive(j, "total_duration"))) c->stats->total_seconds = v->valuedouble / 1e9;
        if ((v = cJSON_GetObjectItemCaseSensitive(j, "load_duration"))) c->stats->load_seconds = v->valuedouble / 1e9;
        if ((v = cJSON_GetObjectItemCaseSensitive(j, "done_reason")) && cJSON_IsString(v)) snprintf(c->stats->done_reason, sizeof c->stats->done_reason, "%s", v->valuestring);
        if (c->think_tokens) { c->stats->think_chunks = c->think_tokens; c->stats->think_seconds = c->think_secs > 0 ? c->think_secs : elapsed(&c->t_think); }
    }
    cJSON_Delete(j);
    return 0;
}

/* ---------- fallback: tool calls leaked as text ----------
 * Some local models emit their native tool syntax as plain content when the
 * server-side parser fails. We recognise two shapes:
 *   Qwen3-Coder XML:  <function=NAME><parameter=K>V</parameter>...</function>
 *   Hermes/Qwen2.5:   <tool_call>{"name": "...", "arguments": {...}}</tool_call>
 * Returns a cJSON array of {function:{name,arguments}} or NULL. */
static char *trim_nl(const char *s, size_t n) {
    while (n && (s[0] == '\n' || s[0] == '\r')) { s++; n--; }
    while (n && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ')) n--;
    return xstrndup(s, n);
}
cJSON *parse_text_tool_calls(const char *content) {
    cJSON *arr = NULL;
    const char *p = content;
    while ((p = strstr(p, "<function="))) {
        const char *ns = p + 10, *ne = strchr(ns, '>');
        if (!ne) break;
        char *name = trim_nl(ns, (size_t)(ne - ns));
        const char *fend = strstr(ne, "</function>");
        const char *q = ne + 1;
        cJSON *args = cJSON_CreateObject();
        while ((q = strstr(q, "<parameter=")) && (!fend || q < fend)) {
            const char *ks = q + 11, *ke = strchr(ks, '>');
            if (!ke) break;
            const char *ve = strstr(ke + 1, "</parameter>");
            if (!ve) break;
            char *k = trim_nl(ks, (size_t)(ke - ks));
            char *v = trim_nl(ke + 1, (size_t)(ve - ke - 1));
            cJSON_AddStringToObject(args, k, v);
            free(k); free(v);
            q = ve + 12;
        }
        if (name[0]) {
            if (!arr) arr = cJSON_CreateArray();
            cJSON *call = cJSON_CreateObject(); cJSON *fn = cJSON_AddObjectToObject(call, "function");
            cJSON_AddStringToObject(fn, "name", name); cJSON_AddItemToObject(fn, "arguments", args);
            cJSON_AddItemToArray(arr, call);
        } else cJSON_Delete(args);
        free(name);
        p = fend ? fend + 11 : ne + 1;
    }
    if (arr) return arr;
    p = content;
    while ((p = strstr(p, "<tool_call>"))) {
        const char *js = p + 11, *je = strstr(js, "</tool_call>");
        size_t n = je ? (size_t)(je - js) : strlen(js);
        cJSON *j = cJSON_ParseWithLength(js, n);
        if (j) {
            cJSON *nm = cJSON_GetObjectItemCaseSensitive(j, "name");
            cJSON *ag = cJSON_GetObjectItemCaseSensitive(j, "arguments");
            if (!ag) ag = cJSON_GetObjectItemCaseSensitive(j, "parameters");
            if (cJSON_IsString(nm)) {
                if (!arr) arr = cJSON_CreateArray();
                cJSON *call = cJSON_CreateObject(); cJSON *fn = cJSON_AddObjectToObject(call, "function");
                cJSON_AddStringToObject(fn, "name", nm->valuestring);
                cJSON_AddItemToObject(fn, "arguments", ag ? cJSON_Duplicate(ag, 1) : cJSON_CreateObject());
                cJSON_AddItemToArray(arr, call);
            }
            cJSON_Delete(j);
        }
        p = je ? je + 12 : js + n;
    }
    return arr;
}

/* ---------- what "think" is set to ----------
 * See common.h. In short: off is off; a named level goes with every call that shares the
 * conversation's prompt, because the models that have levels write them into the top of it
 * (gpt-oss "Reasoning: high", qwen3.8 "Reasoning effort is set to …") and a prompt whose top
 * changed is read again from the first token; only on/off may flip between the first call of a
 * request and its tool rounds (/think auto), since that changes nothing but the end of it. */
think_kind think_decide(int when, bool quiet, bool followup, const char *effort, const model_info *mi, const char **level) {
    *level = NULL;
    if (!mi->thinking) return (when == 0 || (quiet && when > 0)) ? THINK_FALSE : THINK_OMIT;   /* never anything but false: the server refuses it */
    effort = effort_resolve(mi, effort, NULL);   /* NULL when saved against a list the model no longer has */
    bool off = effort && !strcmp(effort, "off"), on = effort && !strcmp(effort, "on");
    bool named = effort && !off && !on;
    bool own = named && effort_supported(mi, effort) == 1;   /* a level of the model's own: that is what is written into the prompt */
    const char *weakest = mi->n_think_levels ? mi->think_levels[0] : NULL;   /* as near to off as a model that cannot stop gets */
    /* "think", where no level of its own is set: a name passed on in hope (an on/off model takes
     * it as on); true; or, for a model that has levels and no "true" (gpt-oss, qwen3.8, some
     * cloud models), its default level by name — what true does to those is anyone's guess */
    const char *yes = named ? effort : !mi->think_on && mi->think_default[0] && strcmp(mi->think_default, "on") && strcmp(mi->think_default, "off") ? mi->think_default : NULL;
    #define THINK_YES()  (yes ? (*level = yes, THINK_LEVEL) : mi->think_on ? THINK_TRUE : THINK_OMIT)
    #define THINK_FIRST() ((when == 1 || on || named) ? THINK_YES() : THINK_OMIT)   /* asked for, or left to the model */
    #define THINK_LEAST() (mi->think_off ? THINK_FALSE : weakest ? (*level = weakest, THINK_LEVEL) : THINK_OMIT)
    if (when == 0 || off) return THINK_LEAST();   /* the same for every call, so nothing flips */
    if (own && (followup || !quiet)) { *level = effort; return THINK_LEVEL; }   /* part of the prompt: every call that shares it */
    bool flips = mi->think_off && !mi->think_off_top;   /* false changes nothing but the end of the prompt */
    if (quiet) return flips || !followup ? THINK_LEAST() : THINK_FIRST();   /* else: do not change the prompt it continues */
    if (when < 0 && followup) return flips ? THINK_FALSE : THINK_FIRST();   /* /think auto: think about the request once */
    return THINK_FIRST();
    #undef THINK_YES
    #undef THINK_FIRST
    #undef THINK_LEAST
}

/* keep_alive is a duration ("30m") or a bare number of seconds — and the server only takes the
 * latter as a JSON number: "-1" or "300" as a string is refused (missing unit in duration). */
static void add_keep_alive(cJSON *req, const char *v) {
    if (!v || !*v) return;
    char *end; double n = strtod(v, &end);
    /* only a plain decimal is a number: strtod also takes "inf", "nan" and "1e400", which cJSON
     * prints as null — "not set" to the server, in silence. As a string the server says what is wrong */
    if (end != v && !*end && strspn(v, "+-.0123456789") == strlen(v)) cJSON_AddNumberToObject(req, "keep_alive", n);
    else cJSON_AddStringToObject(req, "keep_alive", v);
}

/* The body of an /api/chat call as ollama_call and the configuration say it: the one place a
 * request to the model is put together, streamed or not. malloc'd. */
static char *chat_request(cJSON *messages, cJSON *tools, bool stream) {
    const char *model = ollama_call.model ? ollama_call.model : g_cfg.model;   /* the advisor call names its own */
    cJSON *req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "model", model);
    cJSON_AddItemReferenceToObject(req, "messages", messages);
    cJSON_AddBoolToObject(req, "stream", stream);
    if (tools && cJSON_GetArraySize(tools) > 0) cJSON_AddItemReferenceToObject(req, "tools", tools);
    /* thinking: whether, and how hard, is the model's own business — see think_decide() */
    static const model_info no_info;   /* a model we know nothing about: it cannot think, as far as we know */
    const model_info *mi = ollama_call.model ? (ollama_call.info ? ollama_call.info : &no_info) : &g_model_info;
    const char *level = NULL;
    /* a call to another model is no part of the conversation's rhythm: /think says when the main
     * model thinks, the other one follows its own effort */
    switch (think_decide(ollama_call.model ? -1 : g_cfg.think, ollama_call.think == 0, ollama_call.followup, effort_get(model), mi, &level)) {
        case THINK_FALSE: cJSON_AddBoolToObject(req, "think", false); break;
        case THINK_TRUE:  cJSON_AddBoolToObject(req, "think", true); break;
        case THINK_LEVEL: cJSON_AddStringToObject(req, "think", level); break;
        case THINK_OMIT:  break;
    }
    add_keep_alive(req, ollama_call.keep_alive ? ollama_call.keep_alive : g_cfg.keep_alive);
    cJSON *opts = cJSON_AddObjectToObject(req, "options");
    int num_ctx = ollama_call.num_ctx > 0 ? ollama_call.num_ctx : ollama_call.num_ctx < 0 ? 0 : g_cfg.num_ctx;
    if (num_ctx > 0) cJSON_AddNumberToObject(opts, "num_ctx", num_ctx);
    /* temperature and the draft length were chosen for the main model; and the main model gets
     * them on every call, its own advisor call included — a changed draft length reloads it */
    bool other = ollama_call.model && !model_same(ollama_call.model, g_cfg.model);
    if (g_cfg.temperature >= 0 && !other) cJSON_AddNumberToObject(opts, "temperature", g_cfg.temperature);
    if (ollama_call.num_predict > 0) cJSON_AddNumberToObject(opts, "num_predict", ollama_call.num_predict);
    if (g_cfg.draft >= 0 && !other) cJSON_AddNumberToObject(opts, "draft_num_predict", g_cfg.draft);   /* changing it reloads the model */
    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    return body;
}

/* ---------- a call that is not streamed: for a worker of /orchestrate ----------
 * Several workers wait for the model at once, each on a thread that does nothing but the HTTP
 * (http_job_*). So the call is asked for in one piece: ollama_chat_request() is its body — the
 * same as a streamed call's, think and all — and ollama_chat_reply() turns the answer into the
 * assistant message ollama_chat() would have built, with the same recovery of tool calls that
 * came as text. Both run on the main thread; nothing is printed. NULL = it failed, and err says how. */
char *ollama_chat_request(cJSON *messages, cJSON *tools) { return chat_request(messages, tools, false); }

cJSON *ollama_chat_reply(const char *json, int status, bool tools, chat_stats *st, char *err, size_t n) {
    memset(st, 0, sizeof *st); err[0] = 0;
    cJSON *j = cJSON_Parse(json ? json : "");
    cJSON *e = cJSON_GetObjectItemCaseSensitive(j, "error"), *m = cJSON_GetObjectItemCaseSensitive(j, "message");
    if (cJSON_IsString(e) || status >= 400 || !cJSON_IsObject(m)) {
        snprintf(err, n, "%s", cJSON_IsString(e) ? e->valuestring : status >= 400 ? "the server refused the call" : "no message in the server's answer");
        cJSON_Delete(j);
        return NULL;
    }
    cJSON *v;
    if (cJSON_IsNumber(v = cJSON_GetObjectItemCaseSensitive(j, "prompt_eval_count"))) st->prompt_tokens = (int)v->valuedouble;
    if (cJSON_IsNumber(v = cJSON_GetObjectItemCaseSensitive(j, "eval_count"))) st->eval_tokens = (int)v->valuedouble;
    if (cJSON_IsNumber(v = cJSON_GetObjectItemCaseSensitive(j, "eval_duration"))) st->eval_seconds = v->valuedouble / 1e9;
    if (cJSON_IsNumber(v = cJSON_GetObjectItemCaseSensitive(j, "prompt_eval_duration"))) st->prompt_seconds = v->valuedouble / 1e9;
    if (cJSON_IsNumber(v = cJSON_GetObjectItemCaseSensitive(j, "total_duration"))) st->total_seconds = v->valuedouble / 1e9;
    if (cJSON_IsNumber(v = cJSON_GetObjectItemCaseSensitive(j, "load_duration"))) st->load_seconds = v->valuedouble / 1e9;
    if (cJSON_IsString(v = cJSON_GetObjectItemCaseSensitive(j, "done_reason"))) snprintf(st->done_reason, sizeof st->done_reason, "%s", v->valuestring);
    cJSON *ct = cJSON_GetObjectItemCaseSensitive(m, "content"), *tc = cJSON_GetObjectItemCaseSensitive(m, "tool_calls");
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "role", "assistant");
    cJSON_AddStringToObject(msg, "content", cJSON_IsString(ct) ? ct->valuestring : "");
    cJSON *calls = cJSON_IsArray(tc) && cJSON_GetArraySize(tc) > 0 ? cJSON_Duplicate(tc, 1) : NULL;
    if (!calls && tools && cJSON_IsString(ct)) calls = parse_text_tool_calls(ct->valuestring);
    if (calls) cJSON_AddItemToObject(msg, "tool_calls", calls);
    cJSON_Delete(j);
    return msg;
}

cJSON *ollama_chat(cJSON *messages, cJSON *tools, chat_stats *stats, bool *aborted) {
    *aborted = false;
    ollama_error[0] = 0;
    if (stats) memset(stats, 0, sizeof *stats);
    char *body = chat_request(messages, tools, true);
    const char *model = ollama_call.model ? ollama_call.model : g_cfg.model;   /* (for what an error says) */

    chat_ctx c; memset(&c, 0, sizeof c);
    md_init(&c.md); sb_init(&c.content); sb_init(&c.thinking);
    c.stats = stats;
    gettimeofday(&c.t0, NULL);

    term_raw(true);
    http_interrupt_fd = g_cfg.interactive ? term_interrupt_fd() : -1;
    http_interrupt_check = term_poll_interrupt;   /* a message queued meanwhile waits for the next request */
    http_idle = on_idle; http_idle_ud = &c;
    term_busy(busy_or("waiting for model"));
    on_idle(&c);
    http_result res;
    int idle_was = http_idle_timeout_ms;
    if (ollama_call.idle_ms > 0) http_idle_timeout_ms = ollama_call.idle_ms;
    int rc = http_request(g_cfg.host, "POST", "/api/chat", body, NULL, on_line, &c, &res);
    http_idle_timeout_ms = idle_was;
    http_idle = NULL; http_interrupt_fd = -1;
    term_busy(NULL);
    free(body);
    term_status_live(0);   /* the caller adds the final counts and refreshes the bar */
    spinner_clear(&c);
    if (c.got_content) { md_finish(&c.md); }
    else if (c.thinking_header && g_cfg.show_thinking) fputs(C_RESET, stdout);

    cJSON *msg = NULL;
    if (res.aborted) {
        *aborted = true;
        printf("\n" C_YELLOW "⏹ interrupted" C_RESET "\n");
    } else if (rc != 0) {
        snprintf(ollama_error, sizeof ollama_error, "%s", res.err);
        printf(C_RED "✗ request failed: %s" C_RESET "\n", res.err);
        if (strstr(res.err, "connect")) printf(C_DIM "  is ollama running? try: ollama serve   (host: %s)" C_RESET "\n", g_cfg.host);
    } else if (c.error[0] || res.status >= 400) {
        snprintf(ollama_error, sizeof ollama_error, "%s", c.error[0] ? c.error : "unknown");
        printf(C_RED "✗ ollama error (%d): %s" C_RESET "\n", res.status, c.error[0] ? c.error : "unknown");
        if (strstr(c.error, "not found")) printf(C_DIM "  try /models to list, or: ollama pull %s" C_RESET "\n", model);
        if (strstr(c.error, "does not support tools")) printf(C_DIM "  this model has no tool support; use /tools off or pick another model" C_RESET "\n");
        /* the server's own three complaints about it — not any error that quotes a model called "…-thinking" */
        if (strstr(c.error, "think value") || strstr(c.error, "think must be") || strstr(c.error, "does not support thinking")) printf(C_DIM "  the server refused the \"think\" value sent to %s — %s default takes it back" C_RESET "\n", model, ollama_call.model ? "/advisor effort" : "/effort");
    }
    /* Build the assistant message even on abort (partial content keeps context coherent) */
    if (res.aborted || (rc == 0 && !c.error[0] && res.status < 400)) {
        if (c.got_content) printf("\n");
        msg = cJSON_CreateObject();
        cJSON_AddStringToObject(msg, "role", "assistant");
        cJSON_AddStringToObject(msg, "content", c.content.data ? c.content.data : "");
        if (!res.aborted && (!c.tool_calls || cJSON_GetArraySize(c.tool_calls) == 0) && c.content.data && tools) {
            cJSON *fromtext = parse_text_tool_calls(c.content.data);
            if (fromtext) {
                if (c.tool_calls) cJSON_Delete(c.tool_calls);
                c.tool_calls = fromtext;
                printf(C_DIM "  (recovered %d tool call%s from text output)" C_RESET "\n", cJSON_GetArraySize(fromtext), cJSON_GetArraySize(fromtext) == 1 ? "" : "s");
            }
        }
        if (c.tool_calls && !res.aborted && cJSON_GetArraySize(c.tool_calls) > 0) { cJSON_AddItemToObject(msg, "tool_calls", c.tool_calls); c.tool_calls = NULL; }
        if (res.aborted && !c.content.len) { cJSON_Delete(msg); msg = NULL; }
    }
    if (c.tool_calls) cJSON_Delete(c.tool_calls);
    sb_free(&c.content); sb_free(&c.thinking);
    fflush(stdout);
    return msg;
}

/* ---------- plain (non-streaming) requests: spinner while we wait ---------- */
typedef struct { struct timeval t0; int frame; bool shown; const char *what; } wait_ctx;
static void wait_idle(void *ud) {
    wait_ctx *w = ud;
    term_busy_tick();
    if (!g_cfg.interactive) return;
    w->frame = (w->frame + 1) % 10;
    printf("\r\x1b[2K" C_ORANGE "%s" C_RESET C_DIM " %s… (%.0fs)" C_RESET, SPIN[w->frame], w->what, elapsed(&w->t0));
    fflush(stdout);
    w->shown = true;
}
static int plain_request(const char *method, const char *path, const char *body, const char *what, sbuf *out, http_result *res) {
    wait_ctx w = { .frame = 0, .shown = false, .what = what };
    gettimeofday(&w.t0, NULL);
    http_idle = wait_idle; http_idle_ud = &w;
    term_busy(what);
    int rc = http_request(g_cfg.host, method, path, body, out, NULL, NULL, res);
    http_idle = NULL; http_idle_ud = NULL;
    term_busy(NULL);
    if (w.shown) { fputs("\r\x1b[2K", stdout); fflush(stdout); }
    return rc;
}

static cJSON *models_from_tags(const char *json);

cJSON *ollama_list_models(void) {
    sbuf out; sb_init(&out);
    http_result res;
    if (plain_request("GET", "/api/tags", NULL, "listing models", &out, &res) != 0 || res.status != 200) {
        printf(C_RED "✗ cannot list models: %s" C_RESET "\n", res.err[0] ? res.err : "bad status");
        sb_free(&out); return NULL;
    }
    cJSON *arr = models_from_tags(out.data);
    sb_free(&out);
    return arr;
}

/* The same list for the suggestions under the input field: nothing is printed and nothing shown
 * in the bar, and a server that does not answer within wait_ms is given up on. */
cJSON *ollama_list_models_quiet(int wait_ms) {
    sbuf out; sb_init(&out);
    http_result res;
    int idle_was = http_idle_timeout_ms, fd_was = http_interrupt_fd;
    http_idle_timeout_ms = wait_ms; http_interrupt_fd = -1;
    int rc = http_request(g_cfg.host, "GET", "/api/tags", NULL, &out, NULL, NULL, &res);
    http_idle_timeout_ms = idle_was; http_interrupt_fd = fd_was;
    cJSON *arr = rc == 0 && res.status == 200 ? models_from_tags(out.data) : NULL;
    sb_free(&out);
    return arr;
}

static cJSON *models_from_tags(const char *json) {
    cJSON *j = cJSON_Parse(json ? json : "");
    if (!j) return NULL;
    cJSON *arr = cJSON_CreateArray();
    cJSON *models = cJSON_GetObjectItemCaseSensitive(j, "models"), *m;
    cJSON_ArrayForEach(m, models) {
        cJSON *n = cJSON_GetObjectItemCaseSensitive(m, "name");
        if (cJSON_IsString(n)) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "name", n->valuestring);
            cJSON *d = cJSON_GetObjectItemCaseSensitive(m, "details");
            cJSON *ps = d ? cJSON_GetObjectItemCaseSensitive(d, "parameter_size") : NULL;
            cJSON_AddStringToObject(o, "size", cJSON_IsString(ps) ? ps->valuestring : "");
            cJSON *caps = cJSON_GetObjectItemCaseSensitive(m, "capabilities");
            bool tools = false, think = false;
            cJSON *cp; cJSON_ArrayForEach(cp, caps) { if (cJSON_IsString(cp)) { if (!strcmp(cp->valuestring, "tools")) tools = true; if (!strcmp(cp->valuestring, "thinking")) think = true; } }
            cJSON_AddBoolToObject(o, "tools", tools);
            cJSON_AddBoolToObject(o, "thinking", think);
            cJSON_AddItemToArray(arr, o);
        }
    }
    cJSON_Delete(j);
    return arr;
}

int ollama_ping(char *ver, size_t verlen) {
    sbuf out; sb_init(&out); http_result res;
    int rc = plain_request("GET", "/api/version", NULL, "contacting ollama", &out, &res);
    if (rc == 0 && res.status == 200 && out.data) {
        cJSON *j = cJSON_Parse(out.data);
        cJSON *v = j ? cJSON_GetObjectItemCaseSensitive(j, "version") : NULL;
        snprintf(ver, verlen, "%s", cJSON_IsString(v) ? v->valuestring : "?");
        cJSON_Delete(j);
    } else { snprintf(ver, verlen, "%s", res.err[0] ? res.err : "unreachable"); rc = -1; }
    sb_free(&out);
    return rc;
}

/* The /api/show body: the trained context length (model_info."<arch>.context_length"), the
 * model's own draft_num_predict (the Modelfile PARAMETER lines come as text), its family and
 * what it can do. */
void model_info_parse(const char *json, model_info *mi) {
    memset(mi, 0, sizeof *mi); mi->draft = -1;
    cJSON *j = cJSON_Parse(json ? json : "");
    if (!j) return;
    cJSON *info = cJSON_GetObjectItemCaseSensitive(j, "model_info");
    cJSON *k; cJSON_ArrayForEach(k, info) {
        size_t l = k->string ? strlen(k->string) : 0;
        if (l >= 15 && !strcmp(k->string + l - 15, ".context_length") && cJSON_IsNumber(k)) { mi->context_length = (int)k->valuedouble; break; }
    }
    cJSON *p = cJSON_GetObjectItemCaseSensitive(j, "parameters");
    const char *d = cJSON_IsString(p) ? strstr(p->valuestring, "draft_num_predict") : NULL;
    if (d) mi->draft = atoi(d + strlen("draft_num_predict"));
    cJSON *det = cJSON_GetObjectItemCaseSensitive(j, "details");
    cJSON *fam = det ? cJSON_GetObjectItemCaseSensitive(det, "family") : NULL;
    if (cJSON_IsString(fam)) snprintf(mi->family, sizeof mi->family, "%s", fam->valuestring);
    cJSON *caps = cJSON_GetObjectItemCaseSensitive(j, "capabilities"), *cp;
    if (cJSON_IsArray(caps)) {
        mi->caps_known = true;
        cJSON_ArrayForEach(cp, caps) {
            if (!cJSON_IsString(cp)) continue;
            if (!strcmp(cp->valuestring, "tools")) mi->tools = true;
            if (!strcmp(cp->valuestring, "thinking")) mi->thinking = true;
        }
    }
    /* "RENDERER qwen3.8" in the Modelfile: the only thing that tells qwen3.8 (levels) from the
     * rest of its family (on/off) on a server that does not list the levels */
    cJSON *mf = cJSON_GetObjectItemCaseSensitive(j, "modelfile");
    for (const char *l = cJSON_IsString(mf) ? mf->valuestring : NULL; l; l = strchr(l, '\n'), l = l ? l + 1 : NULL)
        if (!strncmp(l, "RENDERER ", 9)) { sscanf(l + 9, "%31s", mi->renderer); break; }
    /* thinking: {values: [false, "low", "high", …], default: …} — Ollama ≥ 0.34.3 */
    cJSON *th = cJSON_GetObjectItemCaseSensitive(j, "thinking");
    cJSON *vals = th ? cJSON_GetObjectItemCaseSensitive(th, "values") : NULL, *v;
    if (cJSON_IsArray(vals) && cJSON_GetArraySize(vals) > 0) {
        mi->think_declared = true;
        cJSON_ArrayForEach(v, vals) {
            if (cJSON_IsFalse(v)) mi->think_off = true;
            else if (cJSON_IsTrue(v)) mi->think_on = true;
            else if (cJSON_IsString(v) && effort_name_ok(v->valuestring) && mi->n_think_levels < EFFORT_LEVELS_MAX)
                snprintf(mi->think_levels[mi->n_think_levels++], EFFORT_NAME_MAX, "%s", v->valuestring);
        }
        cJSON *d = cJSON_GetObjectItemCaseSensitive(th, "default");
        if (cJSON_IsBool(d)) snprintf(mi->think_default, EFFORT_NAME_MAX, "%s", cJSON_IsTrue(d) ? "on" : "off");
        else if (cJSON_IsString(d) && effort_name_ok(d->valuestring)) snprintf(mi->think_default, EFFORT_NAME_MAX, "%s", d->valuestring);
        if (mi->think_on || mi->n_think_levels) mi->thinking = true;   /* it says how it thinks: it thinks */
    }
    cJSON_Delete(j);
    model_think_profile(mi);
}

/* A server before 0.34.3 only says *that* a model thinks. These are the ones known to act on a
 * level (from the server's own renderers and templates); any other thinking model is on/off —
 * it is sent a level as readily, and takes it as plain "on". */
void model_think_profile(model_info *mi) {
    /* glimmer writes every strength into the system message, "none" included: its off is a level like the others */
    mi->think_off_top = !strcmp(mi->family, "muse-glimmer") || !strcmp(mi->renderer, "glimmer");
    if (mi->think_declared) return;
    mi->think_off = mi->think_on = false; mi->n_think_levels = 0; mi->think_default[0] = 0;
    if (!mi->thinking) return;
    static const struct { const char *family, *renderer, *levels[EFFORT_LEVELS_MAX]; bool off; const char *dflt; } KNOWN[] = {
        { "gptoss",       NULL,      { "low", "medium", "high" },        false, "medium" },   /* cannot stop thinking; true/false are ignored */
        { "gpt-oss",      NULL,      { "low", "medium", "high" },        false, "medium" },
        { NULL,           "qwen3.8", { "low", "medium", "high" },        true,  "medium" },
        { "muse-glimmer", "glimmer", { "low", "medium", "high", "max" }, true,  "high" },
    };
    for (size_t i = 0; i < sizeof KNOWN / sizeof *KNOWN; i++) {
        if (!(KNOWN[i].family && !strcmp(mi->family, KNOWN[i].family)) && !(KNOWN[i].renderer && !strcmp(mi->renderer, KNOWN[i].renderer))) continue;
        for (int k = 0; k < EFFORT_LEVELS_MAX && KNOWN[i].levels[k]; k++) snprintf(mi->think_levels[mi->n_think_levels++], EFFORT_NAME_MAX, "%s", KNOWN[i].levels[k]);
        mi->think_off = KNOWN[i].off;
        snprintf(mi->think_default, EFFORT_NAME_MAX, "%s", KNOWN[i].dflt);
        return;
    }
    mi->think_off = mi->think_on = true;
    snprintf(mi->think_default, EFFORT_NAME_MAX, "on");
}

int ollama_model_show(const char *model, model_info *mi) {
    model_info_parse(NULL, mi);
    if (!model || !*model) return -1;
    cJSON *req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "model", model);
    char *body = cJSON_PrintUnformatted(req); cJSON_Delete(req);
    sbuf out; sb_init(&out); http_result res;
    int rc = plain_request("POST", "/api/show", body, "reading model info", &out, &res);
    free(body);
    bool ok = rc == 0 && res.status == 200 && out.data;
    if (ok) model_info_parse(out.data, mi);
    sb_free(&out);
    return ok ? 0 : -1;
}

int ollama_model_context_length(const char *model) { model_info mi; ollama_model_show(model, &mi); return mi.context_length; }
int ollama_model_draft(const char *model) { model_info mi; ollama_model_show(model, &mi); return mi.draft; }

/* Where the model is loaded (from /api/ps): total size and the part in GPU memory. */
int ollama_model_placement(const char *model, double *size, double *size_vram) {
    *size = *size_vram = 0;
    if (!model || !*model) return -1;
    sbuf out; sb_init(&out); http_result res;
    int rc = plain_request("GET", "/api/ps", NULL, "checking model placement", &out, &res);
    int found = -1;
    if (rc == 0 && res.status == 200 && out.data) {
        cJSON *j = cJSON_Parse(out.data);
        cJSON *models = j ? cJSON_GetObjectItemCaseSensitive(j, "models") : NULL, *m;
        char withtag[512]; snprintf(withtag, sizeof withtag, "%s:latest", model);
        cJSON_ArrayForEach(m, models) {
            cJSON *n = cJSON_GetObjectItemCaseSensitive(m, "name");
            if (!cJSON_IsString(n) || (strcmp(n->valuestring, model) && strcmp(n->valuestring, withtag))) continue;
            cJSON *sz = cJSON_GetObjectItemCaseSensitive(m, "size"), *sv = cJSON_GetObjectItemCaseSensitive(m, "size_vram");
            if (cJSON_IsNumber(sz)) *size = sz->valuedouble;
            if (cJSON_IsNumber(sv)) *size_vram = sv->valuedouble;
            found = 0; break;
        }
        cJSON_Delete(j);
    }
    sb_free(&out);
    return found;
}

/* ---------- embeddings (POST /api/embed) ---------- */
int ollama_embed_parse(const char *json, int expected, float **vecs_out, int *dim_out, char *err, size_t err_n) {
    *vecs_out = NULL; *dim_out = 0; if (err_n) err[0] = 0;
    if (expected <= 0) { snprintf(err, err_n, "no inputs to embed"); return -1; }
    cJSON *j = cJSON_Parse(json ? json : "");
    if (!j) { snprintf(err, err_n, "invalid JSON from /api/embed"); return -1; }
    cJSON *e = cJSON_GetObjectItemCaseSensitive(j, "error");
    if (cJSON_IsString(e)) { snprintf(err, err_n, "%s", e->valuestring); cJSON_Delete(j); return -1; }
    cJSON *embs = cJSON_GetObjectItemCaseSensitive(j, "embeddings");
    if (!cJSON_IsArray(embs) || cJSON_GetArraySize(embs) != expected) {
        snprintf(err, err_n, "expected %d embeddings, got %d", expected, cJSON_IsArray(embs) ? cJSON_GetArraySize(embs) : 0);
        cJSON_Delete(j); return -1;
    }
    cJSON *first = cJSON_GetArrayItem(embs, 0);
    int dim = cJSON_IsArray(first) ? cJSON_GetArraySize(first) : 0;
    if (dim <= 0 || dim > 8192) {
        snprintf(err, err_n, "invalid embedding dimension %d", dim);
        cJSON_Delete(j); return -1;
    }
    float *buf = xmalloc(sizeof(float) * (size_t)expected * (size_t)dim);
    for (int i = 0; i < expected; i++) {
        cJSON *row = cJSON_GetArrayItem(embs, i);
        if (!cJSON_IsArray(row) || cJSON_GetArraySize(row) != dim) {
            snprintf(err, err_n, "embedding %d has mismatched dimension", i);
            free(buf); cJSON_Delete(j); return -1;
        }
        float *dst = buf + (size_t)i * (size_t)dim;
        double norm2 = 0.0;
        int k = 0;
        cJSON *v;
        cJSON_ArrayForEach(v, row) {
            float fv = cJSON_IsNumber(v) && isfinite(v->valuedouble) ? (float)v->valuedouble : 0.0f;
            dst[k++] = fv;
            norm2 += (double)fv * (double)fv;
        }
        if (norm2 > 1e-12) {
            float inv = (float)(1.0 / sqrt(norm2));
            for (k = 0; k < dim; k++) dst[k] *= inv;
        }
    }
    cJSON_Delete(j);
    *vecs_out = buf;
    *dim_out = dim;
    return 0;
}

int ollama_embed(const char *model, const char *const *inputs, int n, float **vecs_out, int *dim_out, char *err, size_t err_n) {
    *vecs_out = NULL; *dim_out = 0; if (err_n) err[0] = 0;
    if (!model || !*model || !inputs || n <= 0) { snprintf(err, err_n, "missing model or inputs"); return -1; }
    if (http_busy()) { snprintf(err, err_n, "HTTP client is busy"); return -1; }
    cJSON *req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "model", model);
    cJSON *arr = cJSON_AddArrayToObject(req, "input");
    for (int i = 0; i < n; i++) cJSON_AddItemToArray(arr, cJSON_CreateString(inputs[i] ? inputs[i] : ""));
    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);

    sbuf out; sb_init(&out); http_result res;
    int idle_was = http_idle_timeout_ms;
    http_idle_timeout_ms = 60000;
    int rc = http_request(g_cfg.host, "POST", "/api/embed", body, &out, NULL, NULL, &res);
    http_idle_timeout_ms = idle_was;
    free(body);

    if (rc != 0) { snprintf(err, err_n, "%s", res.err[0] ? res.err : "request failed"); sb_free(&out); return -1; }
    if (res.aborted) { snprintf(err, err_n, "interrupted"); sb_free(&out); return -1; }
    if (res.status >= 400 || res.status == 0) {
        cJSON *j = cJSON_Parse(out.data ? out.data : "");
        cJSON *e = j ? cJSON_GetObjectItemCaseSensitive(j, "error") : NULL;
        snprintf(err, err_n, "ollama /api/embed (%d): %s", res.status, cJSON_IsString(e) ? e->valuestring : "request failed");
        cJSON_Delete(j); sb_free(&out); return -1;
    }
    int pr = ollama_embed_parse(out.data, n, vecs_out, dim_out, err, err_n);
    sb_free(&out);
    return pr;
}

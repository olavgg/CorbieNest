/* corbienest — a Claude-Code-style terminal coding agent for local and hosted models. */
#define _GNU_SOURCE
#include "app.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/utsname.h>
#include <sys/resource.h>
#include <stdarg.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

cJSON        *g_messages = NULL;    /* conversation, without system prompt */
cJSON        *g_tools = NULL;       /* tool definitions */
bool          g_model_tools = true; /* current model supports tools */
bool          g_model_bad = false;  /* the working model cannot be used (a hosted one with no key, or an advisor-only provider) */
char          g_model_err[512];
static bool   g_placement_checked = false; /* /api/ps warning about a partly-CPU model shown once per model */
static bool   g_while_busy = false;        /* a slash command is running inside the turn (see run_slash_while_busy) */
int           g_model_max_ctx = 0;  /* context length the model was trained for (0 = unknown) */
char          g_cwd[PATH_MAX];
char         *g_project_instructions = NULL;
static repo_index *g_repo_index = NULL;           /* live semantic repo index for g_cwd */
static int    g_advisor_uses = 0;                /* consultations of the advisor in the current request (see run_advisor) */
static time_t g_advisor_since = 0;               /* ... counted from here: a request that runs long gets them again (advisor_window_roll) */
static bool   g_advisor_said = false;            /* run_advisor() printed what came of the tool call in hand (see run_turn) */
static bool   g_advisor_reviewed = false;        /* this request's review before it ends has been had (guidance strong and up) */
static bool   g_advisor_checked = false;         /* and the check of its first change (max) */
static bool   g_advisor_stepped_in = false;      /* and its stepping in when the tool calls kept failing (normal and up) */
static int    g_fail_rounds = 0;                 /* rounds of tool calls in a row, in this request, with a failure in them */
int           g_compact_tried_at = -1;           /* last context estimate at which auto-compact was tried */

/* ---------- small core helpers ---------- */
bool in_git_repo(void) {
    char br[16];
    return git_branch(".", br, sizeof br) != 0;
}

static void fputs_clean(const char *s, FILE *f, bool keep_nl) {
    if (!s || !*s) return;
    sbuf b; sb_init(&b);
    sb_put_clean(&b, s, strlen(s), SAN_KEEP_TAB | (keep_nl ? SAN_KEEP_NL : 0));
    if (b.len) fputs(b.data, f);
    sb_free(&b);
}

bool write_all_eintr(int fd, const void *buf, size_t n) {
    const char *p = (const char *)buf;
    size_t left = n;
    while (left > 0) {
        ssize_t k = write(fd, p, left);
        if (k < 0) { if (errno == EINTR) continue; return false; }
        if (k == 0) return false;
        p += k; left -= (size_t)k;
    }
    return true;
}

bool read_all_eintr(int fd, void *buf, size_t n) {
    char *p = (char *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t k = read(fd, p + got, n - got);
        if (k < 0) { if (errno == EINTR) continue; return false; }
        if (k == 0) return false;
        got += (size_t)k;
    }
    return true;
}

int compute_maxfd(void) {
    long maxfd = sysconf(_SC_OPEN_MAX);
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur > 0 && rl.rlim_cur < (rlim_t)65536)
        maxfd = (long)rl.rlim_cur;
    if (maxfd < 1024) maxfd = 1024;
    if (maxfd > 65536) maxfd = 65536;
    return (int)maxfd;
}

/* Close all descriptors >= 3 except keep_fd (-1 to close all). Async-signal-safe. */
void close_fds_except(int keep_fd, int maxfd) {
    for (int fd = 3; fd < maxfd; fd++) if (fd != keep_fd) close(fd);
}


static bool ui_is_nc(const char *s) { return s && !strcmp(s, "notcurses"); }

/* The commands, each with the line the suggestions under the input field show for it. */
static const struct { const char *name, *desc; } SLASH_CMDS[] = {
    { "/help", "commands, keys and input tricks" },
    { "/model", "pick a model from a menu, anthropic:NAME, tier flex|standard|priority, or add HOST URL [KEY_ENV] / remove HOST" },
    { "/models", "list the models ollama has" },
    { "/clear", "start a new conversation" },
    { "/compact", "summarise the conversation to free context" },
    { "/status", "model, context usage, settings" },
    { "/system", "extra system instructions: TEXT, or clear" },
    { "/think", "when the model thinks: on, off, auto · show or hide it" },
    { "/effort", "how hard this model thinks; /effort parallel on|off|auto|N: the sub-agents of one reply at the same time" },
    { "/advisor", "a stronger model the agent may consult: a local one, or Claude, ChatGPT, Grok by API key" },
    { "/subagent", "the model sub-agents (task) run on, and how hard it thinks" },
    { "/orchestrate", "the advisor model plans the request as tasks, this model does them, the advisor reviews each" },
    { "/plan", "the advisor plans the request in layers, you approve, and the project is built after each layer" },
    { "/goal", "candidates in git worktrees, on one or more models, race to a metric: the best score is kept" },
    { "/btw", "a side question: answered from the conversation, and not kept in it" },
    { "/workers", "how many tasks of /orchestrate may run at the same time" },
    { "/workflow", "who does what in /orchestrate: owner, coder, tests, QA and reviewers (.agents/workflow.md)" },
    { "/mode", "permission mode: manual, accept-edits, plan, auto" },
    { "/yolo", "auto mode on or off: every tool call approved" },
    { "/tools", "tool calling on or off" },
    { "/web", "web_search and web_fetch: on, off, engine URL" },
    { "/index", "semantic repository index: status, rebuild, on, off, map on|off, embed MODEL|off, clear" },
    { "/max_iters", "tool rounds before the loop guard asks the model to review" },
    { "/ui", "the screen: ansi, or notcurses (restarts into this session); theme: the colours" },
    { "/ctx", "context window: a size, max, default — or a picker" },
    { "/temp", "temperature (-1 = the server's default)" },
    { "/host", "the ollama host" },
    { "/keepalive", "how long ollama keeps the model loaded" },
    { "/save", "save the transcript as markdown" },
    { "/history", "the last queries" },
    { "/cd", "change the working directory" },
    { "/pwd", "show the working directory" },
    { "/skills", "list the skills · reload · new NAME" },
    { "/memory", "the project memory: on, off, clear, update, every N, idle N" },
    { "/suggest", "the next message proposed at the prompt: on, off" },
    { "/resume", "continue an earlier session" },
    { "/hooks", "shell commands for this project: before or after a tool call, at start and at the end of a request" },
    { "/mcp", "MCP servers: tools from external programs over stdio (add, remove, reconnect; /mcp alone lists them)" },
    { "/agents", "sub-agent files: roles the main agent starts by name with task (reload; /agents alone lists them)" },
    { "/config", "display settings: show or hide the model's bash commands, and the results of read_file, grep, list_dir, web_fetch and web_search (alone lists them)" },
    { "/sandbox", "the model's shell commands in bubblewrap: the project writable, the rest read-only (on, off; alone shows it)" },
    { "/title", "the terminal window's title is the folder's name, with 🟢 ready, 🟠 working or 🟡 waiting in front; iTerm2 shows the state as its status line and tab dot instead (on, off; alone shows it)" },
    { "/permissions", "the project's saved rules: always-allow ones, and deny/ask guards on a tool and a pattern: add, remove, clear" },
    { "/init", "have the model write AGENTS.md for this project" },
    { "/cost", "tokens, model calls and time of this session" },
    { "/usage", "tokens per model, the advisor's too, and the estimated cost of the hosted ones" },
    { "/gzip", "gzipped request bodies: which providers take them; probe NAME [MODEL] checks one (two small calls)" },
    { "/banner", "the Corbie Nest box again, as a window: close it with its X or Esc" },
    { "/diff", "the working-tree diff, without sending it to the model" },
    { "/rewind", "go back to an earlier request: files, conversation or both" },
    { "/quit", "leave" },
    { "/exit", "leave" },
};

/* What a command takes as its next word, for the same list: "word:what it does", '|' between
 * them. The key is the command line up to the word being typed. (/effort and /cd are worked
 * out in suggest(): the levels are the model's, the directories the disk's.) */
static const struct { const char *after, *opts; } SLASH_ARGS[] = {
    { "/ui", "ansi:the ANSI screen (default)|notcurses:the notcurses screen: planes, true colour (needs notcurses installed at build time)|theme:the colour theme: a list to pick from, or a name" },
    { "/goal", "min:a lower score is better|max:a higher score is better (the default)|-n:rounds, 1 to 10|-k:candidates, 2 to 8|-m:models, a,b,c (round-robin)" },
    { "/mode", "manual:ask before every edit and command|accept-edits:file edits go ahead, commands still ask|plan:read-only: the model proposes a plan|auto:nothing asks (dangerous)" },
    { "/think", "on:think on every call|off:do not think|auto:think once per request, not after every tool result|show:show the thinking|hide:hide the thinking" },
    { "/effort parallel", "on:the task calls of one reply run as sub-agents at the same time|off:one sub-agent after another (the default)|auto:how many at once follows the size of the reply, 2 to 8 (the default when on)|4:a number, 1 to 20: that many sub-agents at once" },
    { "/yolo", "on:approve every tool call (dangerous)|off:back to manual confirmations" },
    { "/tools", "on:the model may call tools|off:chat only" },
    { "/web", "on:the model may search and read the web|off:no web access|engine:the search engine: a URL with %s for the query, or default" },
    { "/web engine", "default:back to the built-in engine" },
    { "/index", "status:show indexed files, symbols, edges and cache size|rebuild:force a full re-index|on:enable smart read_file (>800L outlines) and symbol-annotated grep|off:disable smart read_file outlines and grep annotations|map:retained config flag (no repo map is injected)|embed:set an embedding model for hybrid BM25 + vector search (or off)|clear:remove the persisted index cache for this project" },
    { "/index map", "on:retained config flag (no repo map is injected)|off:retained config flag (no repo map is injected)" },
    { "/index embed", "off:disable dense vector embeddings (keep offline BM25)" },
    { "/memory", "on:keep the project memory up to date|off:stop updating it|update:run the pending update now|clear:remove the memory file|every:update every N requests|idle:update after N seconds idle at the prompt" },
    { "/suggest", "on:propose the next message after each reply|off:no proposed message at the prompt" },
    { "/memory idle", "off:wait for the next update or the exit instead" },
    { "/hooks", "add:a hook line: pre|post TOOL COMMAND, start|stop COMMAND|remove:remove hook N|clear:remove them all" },
    { "/agents", "reload:read the agent files again" },
    { "/workflow", "new:write a starter .agents/workflow.md" },
    { "/config", "bash:show or hide the model's bash commands and their output|read:show or hide the results of read_file|grep:show or hide the results of grep|list:show or hide the results of list_dir|index:show or hide legacy code_* index tool output|fetch:show or hide the results of web_fetch|search:show or hide the results of web_search|edit:show or hide the diff of edit_file|write:show or hide the preview of write_file" },
    { "/config index", "show:print legacy code_* tool results (the default)|hide:keep the call line, drop the result (an error still shows)" },
    { "/config bash", "show:print the commands as now (the default)|hide:print no bash command and no output (a denial or error still shows)" },
    { "/config read", "show:print what read_file returned (the default)|hide:keep the call line, drop the result (an error still shows)" },
    { "/config grep", "show:print what grep found (the default)|hide:keep the call line, drop the result (an error still shows)" },
    { "/config list", "show:print what list_dir returned (the default)|hide:keep the call line, drop the result (an error still shows)" },
    { "/config fetch", "show:print the page web_fetch returned (the default)|hide:keep the call line, drop the result (an error still shows)" },
    { "/config search", "show:print what web_search found (the default)|hide:keep the call line, drop the result (an error still shows)" },
    { "/sandbox", "on:run the model's shell commands in bwrap|off:run them without it" },
    { "/title", "on:show ready/working/waiting in the terminal's title|off:leave the title alone" },
    { "/mcp", "add:a server: [-g] NAME COMMAND [ARGS…] (-g for every project)|remove:remove a server by name|reconnect:start them again" },
    { "/permissions", "add:save a rule: edit, bash WORDS, fetch HOST, or deny|ask TOOL PATTERN|remove:remove rule N|clear:remove them all" },
    { "/permissions add", "edit:file edits|bash:a command, by its leading words|fetch:a host|deny:stop a tool on a pattern (* any text)|ask:ask before a tool on a pattern" },
    { "/advisor", "off:no advisor|guidance:how much the agent leans on it|effort:how hard it thinks|window:minutes after which a long request gets its consultations again|ctx:its context window" },
    { "/subagent", "default:the model doing the work|effort:how hard the sub-agents' model thinks" },
    { "/advisor guidance", "light:consulted rarely|normal:the default — and brought in when tool calls keep failing|strong:also reviews a request that changed a lot before it ends|max:also reviews any change, and checks the first change before it is made" },
    { "/advisor ctx", "auto:the main window, within the advisor's bounds" },
    { "/advisor window", "15:the default, a quarter of an hour|off:never: the limit holds for the whole request" },
    { "/usage", "price:what a model costs per million tokens — MODEL IN OUT, or MODEL default" },
    { "/gzip", "probe:check a provider takes gzipped bodies (PROVIDER [MODEL]; two small calls)|on:gzip on for a provider|off:gzip off for a provider" },
    { "/skills", "reload:read the SKILL.md files again|new:scaffold a skill: /skills new NAME" },
    { "/system", "clear:remove the extra instructions" },
    { "/keepalive", "default:the server's own|30m:half an hour|-1:forever|0:unload right away" },
    { "/ctx", "max:the largest the model takes|default:back to the default size" },
    { "/model tier", "flex:half price, may queue under load (Google's default)|standard:regular price and latency|priority:fastest, costs more" },
    { "/resume", "all:sessions of every directory, not only this one" },
};


/* the advisor's window as it is said: "15 minutes", "90 seconds" */
static const char *fmt_window(void) {
    static char buf[32];
    if (g_cfg.advisor_window % 60) snprintf(buf, sizeof buf, "%d second%s", g_cfg.advisor_window, g_cfg.advisor_window == 1 ? "" : "s");
    else snprintf(buf, sizeof buf, "%d minute%s", g_cfg.advisor_window / 60, g_cfg.advisor_window == 60 ? "" : "s");
    return buf;
}


/* ---------- how full the context is ----------
 * Ollama reports prompt_eval_count, but only for calls that have already happened: everything
 * appended since — an assistant reply, a 64 KB tool result — is unmeasured, and that is exactly
 * when the window overflows. So the unmeasured part is estimated from its byte count, with
 * bytes-per-token calibrated on the last measured call (code and prose differ far too much for
 * a fixed 4). Overflowing matters because Ollama does not refuse an over-long prompt: it drops
 * whole messages from the front until the rest fits, and once the user's own request has fallen
 * off, the model is answering a conversation that no longer contains the question (qwen3.8 is
 * the one that says so out loud: "no user query found in messages"). */
static double g_bytes_per_token = 3.5;   /* calibrated below; only the starting guess */
static size_t g_sys_bytes = 0;           /* system prompt as last built (messages_with_system) */
static size_t g_tools_bytes = 0;         /* tool definitions as JSON (measured once) */
/* the tool list again: the built-in tools and the MCP servers' (the model sees a change at its next call) */
static void tools_rebuild(void) { cJSON_Delete(g_tools); g_tools = tools_definitions(); mcp_add_tools(g_tools); g_tools_bytes = 0; }
static size_t g_measured_bytes = 0;      /* prompt bytes of the last measured call */

/* bytes of a conversation as sent (content plus the tool-call JSON; the template's own tags and
 * the tool definitions are not counted, which the calibrated ratio absorbs) */
static size_t conv_bytes(cJSON *msgs) {
    size_t n = 0;
    cJSON *m;
    cJSON_ArrayForEach(m, msgs) {
        cJSON *c = cJSON_GetObjectItemCaseSensitive(m, "content");
        if (cJSON_IsString(c)) n += strlen(c->valuestring);
        cJSON *tc = cJSON_GetObjectItemCaseSensitive(m, "tool_calls");
        if (tc) { char *t = cJSON_PrintUnformatted(tc); if (t) { n += strlen(t); free(t); } }
    }
    return n;
}

/* the tool definitions go into every prompt too, and they are far from free (a few KB) */
static size_t tools_bytes(void) {
    if (g_cfg.no_tools || !g_model_tools) return 0;
    if (!g_tools_bytes && g_tools) { char *t = cJSON_PrintUnformatted(g_tools); if (t) { g_tools_bytes = strlen(t); free(t); } }
    return g_tools_bytes;
}

/* everything the next call would send */
static size_t prompt_bytes(void) { return g_sys_bytes + tools_bytes() + conv_bytes(g_messages); }

/* prompt tokens the next call would use: the last measured figure plus everything added since */
static int ctx_estimate(void) {
    size_t now = prompt_bytes();
    if (g_session.last_prompt_tokens > 0 && now >= g_measured_bytes)
        return g_session.last_prompt_tokens + (int)((double)(now - g_measured_bytes) / g_bytes_per_token);
    return (int)((double)now / g_bytes_per_token);   /* nothing measured yet, or the conversation shrank */
}

/* usage as a percentage of the window (0 when num_ctx is left to the server) */
static int ctx_pct(void) { return g_cfg.num_ctx > 0 ? (int)(100.0 * ctx_estimate() / g_cfg.num_ctx) : 0; }

/* a call came back with a real prompt_eval_count: re-calibrate on it */
static void ctx_measured(int prompt_tokens, size_t sent_bytes) {
    if (prompt_tokens <= 0) return;
    double r = (double)sent_bytes / prompt_tokens;
    if (r > 1.0 && r < 12.0) g_bytes_per_token = r;
    g_measured_bytes = sent_bytes;
}

/* ---------- context hygiene: elide old tool results ----------
 * Tool results (file contents, command output, grep hits) are the bulk of a long
 * conversation and are re-sent with every model call, but they go stale fast: once the model
 * has acted on them, the assistant's own text carries what mattered. So when the context is
 * ELIDE_PCT% full, tool results from requests *before the previous one* are replaced in place
 * by a short stub (the tool name and the first line, so the model still sees what it looked
 * at). The model can always call the tool again; the previous request's results stay intact
 * because "now apply that" style follow-ups still need them. This is far cheaper than
 * compaction (no model call) and usually postpones it for a long time. */
#define ELIDE_PCT  50      /* context usage (% of num_ctx) from which elision kicks in */
#define ELIDE_KEEP 160     /* bytes of the original kept in the stub */
#define ELIDE_MIN  400     /* smaller results are not worth eliding */
static const char ELIDE_MARK[] = "[earlier output elided to save context";
int g_prev_request_first = -1;   /* where the most recent finished request started */

/* Replace every tool result before `upto` with its stub; returns how many were elided.
 * *first, when given, is the index of the first one rewritten (-1 when nothing was). */
static int elide_tool_results(cJSON *msgs, int upto, int *first) {
    int n = 0; size_t saved = 0;
    if (first) *first = -1;
    for (int i = 0; i < upto && i < cJSON_GetArraySize(msgs); i++) {
        cJSON *m = cJSON_GetArrayItem(msgs, i);
        cJSON *role = cJSON_GetObjectItemCaseSensitive(m, "role"), *c = cJSON_GetObjectItemCaseSensitive(m, "content");
        if (!cJSON_IsString(role) || strcmp(role->valuestring, "tool") || !cJSON_IsString(c)) continue;
        const char *txt = c->valuestring; size_t len = strlen(txt);
        if (len < ELIDE_MIN || !strncmp(txt, ELIDE_MARK, sizeof ELIDE_MARK - 1)) continue;
        cJSON *tn = cJSON_GetObjectItemCaseSensitive(m, "tool_name");
        size_t keep = utf8_cut(txt, len, ELIDE_KEEP);   /* UTF-8 boundary */
        sbuf b; sb_init(&b);
        sb_printf(&b, "%s; %s returned %zu bytes, call it again if you need the details]\n", ELIDE_MARK, cJSON_IsString(tn) ? tn->valuestring : "the tool", len);
        sb_append(&b, txt, keep); if (keep < len) sb_puts(&b, "…");
        cJSON_SetValuestring(c, b.data); sb_free(&b);
        if (first && *first < 0) *first = i;
        n++; saved += len - keep;
    }
    if (n) {
        if (msgs == g_messages) tools_read_cache_clear();
        printf(C_GRAY "⋯ elided %d old tool result%s (~%zu KB) to save context" C_RESET "\n", n, n == 1 ? "" : "s", saved / 1024);
    }
    return n;
}

/* the conversation, when it is worth it. *first is the first result rewritten, or -1. */
static int elide_old_tool_results(int upto, int *first) {
    if (first) *first = -1;
    if (g_cfg.num_ctx <= 0 || ctx_pct() < ELIDE_PCT) return 0;
    return elide_tool_results(g_messages, upto, first);
}

/* A thinking block Claude signed is valid only while the system prompt, the tools and the messages
 * before it are unchanged. The fingerprint is the first two (the messages are the history itself);
 * it is saved with the session, and a resumed session that has none is treated as changed. */
char *g_think_fp;
static void note_thinking_dropped(int n);
static void guard_thinking(void);
static void drop_edited_thinking(cJSON *msgs, int first_elided);

/* /ctx given while a request is in flight: the running turn keeps the window it started with (Ollama
 * reloads the model for a new num_ctx, and the calls of this turn would each pay for it). begin_request()
 * applies it when the next request starts. */
static int g_pending_ctx = -1;
/* /advisor guidance given while a request is in flight: the guidance is in the system prompt, so the
 * change waits for the next request like the window does (see g_pending_ctx) */
static int g_pending_guidance = -1;
/* settings given while busy that change the prompt or the tool list (/think, /effort, /mode, /advisor window, /advisor effort LEVEL before the advisor's levels are read):
 * the lines are run, in the order typed, when the next request starts (run_slash_while_busy) */
static char **g_pending_lines = NULL;
static int g_pending_n = 0;
static int handle_slash(char *line);

/* the settings given while a request was in flight take effect now, between two requests: when the turn
 * ends (so they are not lost if the user quits first) and again when the next one starts (a no-op if none) */
static void apply_pending(void) {
    if (g_pending_ctx >= 0 || g_pending_guidance >= 0) {   /* /ctx and /advisor guidance given during the last request */
        if (g_pending_ctx >= 0) { g_cfg.num_ctx = g_pending_ctx; g_pending_ctx = -1; }
        if (g_pending_guidance >= 0) { g_cfg.advisor_guidance = g_pending_guidance; g_pending_guidance = -1; }
        config_save();
    }
    char **lines = g_pending_lines; int n = g_pending_n;
    g_pending_lines = NULL; g_pending_n = 0;
    for (int i = 0; i < n; i++) { handle_slash(lines[i]); free(lines[i]); }
    free(lines);
}

/* a user request starts: remember where it begins in the conversation (for /rewind, memory) */
int begin_request(void) {
    apply_pending();
    /* a conversation that came from a stopped request (or a session saved by one) may hold calls without
     * results and text the server refuses: mend it before the next request goes out */
    int mended = messages_repair(g_messages);
    if (mended) {
        printf(C_GRAY "⋯ mended the conversation: %d fix%s (unanswered tool calls, invalid UTF-8)" C_RESET "\n", mended, mended == 1 ? "" : "es");
        /* a repaired message sits in front of whatever was signed after it */
        note_thinking_dropped(messages_drop_thinking(g_messages, 0));
    }
    int first = cJSON_GetArraySize(g_messages), first_elided = -1;
    if (g_prev_request_first >= 0 && g_prev_request_first <= first) elide_old_tool_results(g_prev_request_first, &first_elided);
    guard_thinking();   /* a changed prompt or tool list invalidates every saved block */
    drop_edited_thinking(g_messages, first_elided);   /* and so does a tool result rewritten above */

    g_prev_request_first = first;
    g_advisor_uses = 0; g_advisor_since = time(NULL); g_advisor_reviewed = g_advisor_checked = g_advisor_stepped_in = false;
    g_fail_rounds = 0;
    tools_checkpoint_turn(first);
    return first;
}

static bool g_sug_due = false;    /* a reply finished: the next prompt's idle moment proposes the next message (suggest_next) */
int g_sug_seen = -1;              /* the conversation's length when a suggestion was last tried (one try per reply) */

/* The model that does the work is a local one, or a hosted one that can (provider_works): Anthropic (anthropic:MODEL / claude:MODEL),
 * OpenAI, xAI or Google (google:MODEL / gemini:MODEL). DeepSeek, Kimi and the hosts a user adds stay advisors here: a turn never sends
 * their prefix to Ollama, and the sub-agents and /model do not offer them. The workers of /goal may be any of them (worker_remote()).
 * model_messages() is the narrower question — the Messages API, whose thinking blocks and signatures the conversation carries. */
static bool model_messages(const char *name) {
    const provider_def *p = name ? provider_find(name, NULL) : NULL;
    return p && p->style == PROVIDER_MESSAGES;
}
static bool model_works(const char *name) { return provider_works(name ? provider_find(name, NULL) : NULL); }
bool model_hosted(void) { return model_works(g_cfg.model); }
/* "" is the working model when none is chosen yet (no Ollama model, no provider key): the screen starts and
 * says so, and nothing is sent until /model picks one. NULL is "not read yet" (refresh_model_caps picks). */
bool model_set(void) { return g_cfg.model && *g_cfg.model; }

static cJSON *model_chat(cJSON *messages, cJSON *tools, chat_stats *stats, bool *aborted) {
    const char *model = ollama_call.model ? ollama_call.model : g_cfg.model;
    if (!model || !*model) {   /* no model yet: nothing is sent (g_model_err says how to get one) */
        *aborted = false;
        if (stats) memset(stats, 0, sizeof *stats);
        snprintf(ollama_error, sizeof ollama_error, "%s", g_model_err);
        printf(C_RED "✗ %s" C_RESET "\n", g_model_err);
        return NULL;
    }
    const provider_def *p = provider_find(model, NULL);
    if (provider_works(p)) return provider_turn(messages, tools, stats, aborted);
    if (p) {
        *aborted = false;
        if (stats) memset(stats, 0, sizeof *stats);
        snprintf(ollama_error, sizeof ollama_error, "%s is an advisor — use /advisor %s", p->label, model);
        printf(C_RED "✗ %s" C_RESET "\n", ollama_error);
        return NULL;
    }
    return ollama_chat(messages, tools, stats, aborted);
}


/* /config: a tool whose result is left out of the transcript (read_file, grep, list_dir, web_fetch, web_search; bash hides its header too, see its own code) */
static void stream_flush(void);
bool tool_output_hidden(const char *name) {
    return (!strcmp(name, "read_file") && !g_cfg.show_read) || (!strcmp(name, "grep") && !g_cfg.show_grep) || (!strcmp(name, "bash") && !g_cfg.show_bash) ||
           (!strcmp(name, "list_dir") && !g_cfg.show_list) || (!strcmp(name, "web_fetch") && !g_cfg.show_fetch) || (!strcmp(name, "web_search") && !g_cfg.show_search) ||
           (!strcmp(name, "edit_file") && !g_cfg.show_edit) || (!strcmp(name, "write_file") && !g_cfg.show_write) ||
           ((!strcmp(name, "code_outline") || !strcmp(name, "code_search") || !strcmp(name, "code_symbol")) && !g_cfg.show_index);
}

/* ---------- /diff: what changed in the working tree (not sent to the model) ---------- */
#define DIFF_MAX_LINES 400
/* Run git with an explicit argv (no shell), capturing stdout+stderr into out (capped at cap bytes). */
static int run_git_argv(char *const argv[], sbuf *out, size_t cap) {
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    int maxfd = compute_maxfd();
    int wfd = pfd[1];
    if (wfd <= 2) {
        int nfd = fcntl(wfd, F_DUPFD_CLOEXEC, 3);
        if (nfd < 0) { close(pfd[0]); close(pfd[1]); return -1; }
        close(wfd);
        wfd = nfd;
    }
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(wfd); return -1; }
    if (pid == 0) {
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) { dup2(dn, STDIN_FILENO); if (dn > 2) close(dn); }
        dup2(wfd, STDOUT_FILENO);
        dup2(wfd, STDERR_FILENO);
        close_fds_except(-1, maxfd);
        execvp("git", argv);
        _exit(127);
    }
    close(wfd);
    char buf[4096];
    for (;;) {
        ssize_t k = read(pfd[0], buf, sizeof buf);
        if (k < 0) { if (errno == EINTR) continue; break; }
        if (k == 0) break;
        if (out && out->len < cap) {
            size_t take = (size_t)k;
            if (out->len + take > cap) take = cap - out->len;
            sb_append(out, buf, take);
        }
    }
    close(pfd[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void print_diff_text(const char *text, int w, int *n, int *hidden, bool *any, const char *prefix) {
    if (!text) return;
    const char *p = text;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t l = nl ? (size_t)(nl - p) : strlen(p);
        if (l && p[l - 1] == '\r') l--;
        if (!l && !*any) { if (!nl) break; p = nl + 1; continue; }
        if (prefix && strncmp(p, "?? ", 3) != 0) { if (!nl) break; p = nl + 1; continue; }
        *any = true;
        if (++(*n) > DIFF_MAX_LINES) { (*hidden)++; if (!nl) break; p = nl + 1; continue; }
        sbuf clean; sb_init(&clean);
        if (prefix) { sb_puts(&clean, prefix); sb_put_clean(&clean, p + 3, l - 3, SAN_KEEP_TAB); }
        else sb_put_clean(&clean, p, l, SAN_KEEP_TAB);
        const char *line = clean.data ? clean.data : "";
        const char *col = "";
        if (!strncmp(line, "+++", 3) || !strncmp(line, "---", 3)) col = C_BOLD;
        else if (line[0] == '+') col = C_GREEN;
        else if (line[0] == '-') col = C_RED;
        else if (!strncmp(line, "@@", 2)) col = C_CYAN;
        else if (!strncmp(line, "diff --git", 10)) col = C_BOLD C_YELLOW;
        else if (!strncmp(line, "untracked:", 10)) col = C_MAGENTA;
        int vis = 0; size_t i = 0;
        while (line[i] && vis < w - 1) { i++; while (((unsigned char)line[i] & 0xC0) == 0x80) i++; vis++; }
        printf("%s%.*s%s" C_RESET "\n", col, (int)i, line, line[i] ? "…" : "");
        sb_free(&clean);
        if (!nl) break;
        p = nl + 1;
    }
}

static void cmd_diff(const char *arg) {
    char *chk[] = { "git", "rev-parse", "--is-inside-work-tree", NULL };
    if (run_git_argv(chk, NULL, 0) != 0) { printf(C_DIM "not inside a git repository" C_RESET "\n"); return; }
    char *extra[32]; int ne = 0;
    char *copy = arg && *arg ? xstrdup(arg) : NULL;
    if (copy) {
        for (char *s = copy; *s; ) {
            while (*s == ' ' || *s == '\t') s++;
            if (!*s) break;
            if (ne >= 32) { printf(C_RED "✗ too many arguments for /diff" C_RESET "\n"); free(copy); return; }
            extra[ne++] = s;
            while (*s && *s != ' ' && *s != '\t') s++;
            if (*s) *s++ = 0;
        }
    }
    char *av[40]; int k;
    sbuf stat_out, diff_out, unt_out;
    sb_init(&stat_out); sb_init(&diff_out); sb_init(&unt_out);
    k = 0; av[k++] = "git"; av[k++] = "--no-pager"; av[k++] = "diff"; av[k++] = "--stat";
    for (int i = 0; i < ne; i++) av[k++] = extra[i];
    av[k] = NULL;
    run_git_argv(av, &stat_out, 512 * 1024);
    k = 0; av[k++] = "git"; av[k++] = "--no-pager"; av[k++] = "diff";
    for (int i = 0; i < ne; i++) av[k++] = extra[i];
    av[k] = NULL;
    run_git_argv(av, &diff_out, 2 * 1024 * 1024);
    if (!ne) {
        char *sav[] = { "git", "status", "--short", "--untracked-files=all", NULL };
        run_git_argv(sav, &unt_out, 512 * 1024);
    }
    int n = 0, hidden = 0, w = term_width(); bool any = false;
    print_diff_text(stat_out.data, w, &n, &hidden, &any, NULL);
    if (stat_out.len && diff_out.len && n < DIFF_MAX_LINES) { printf("\n"); n++; }
    print_diff_text(diff_out.data, w, &n, &hidden, &any, NULL);
    if (!ne) print_diff_text(unt_out.data, w, &n, &hidden, &any, "untracked: ");
    if (!any) printf(C_DIM "no changes%s" C_RESET "\n", arg && *arg ? "" : " (working tree clean)");
    if (hidden) {
        sbuf clean_arg; sb_init(&clean_arg);
        if (arg && *arg) sb_put_clean(&clean_arg, arg, strlen(arg), SAN_KEEP_TAB);
        printf(C_DIM "… %d more lines (run !git diff %s for everything)" C_RESET "\n", hidden, clean_arg.data ? clean_arg.data : "");
        sb_free(&clean_arg);
    }
    sb_free(&stat_out); sb_free(&diff_out); sb_free(&unt_out); free(copy);
}


/* ---------- /permissions ---------- */
/* /config [bash|read|grep|list|fetch|search|edit|write [show|hide]]: display settings: whether the model's bash commands and their output, and the
 * results of read_file, grep, list_dir, web_fetch and web_search, the diff of edit_file and the preview of write_file, are in the transcript. (bash hides the command line too; the others keep the call line and drop the result.)
 * A command the user is asked about is always shown in the question; a denial or an error always shows. */
static void cmd_config(const char *arg) {
    static const struct { const char *name; bool *flag; const char *what, *hidden_note; } ITEMS[] = {
        { "bash", &g_cfg.show_bash, "bash commands and their output", "no command line and no output; a command you are asked about is still in the question, a denial or an error still shows" },
        { "read", &g_cfg.show_read, "read_file results", "the read_file call line stays, its result does not; an error still shows" },
        { "grep", &g_cfg.show_grep, "grep results", "the grep call line stays, its result does not; an error still shows" },
        { "list", &g_cfg.show_list, "list_dir results", "the list_dir call line stays, its result does not; an error still shows" },
        { "fetch", &g_cfg.show_fetch, "web_fetch results", "the web_fetch call line stays, its result does not; an error still shows" },
        { "search", &g_cfg.show_search, "web_search results", "the web_search call line stays, its result does not; an error still shows" },
        { "edit", &g_cfg.show_edit, "edit_file diffs", "the edit_file call line stays, its diff and its result do not; an edit you are asked about still shows its diff in the question, a denial or an error still shows" },
        { "write", &g_cfg.show_write, "write_file previews", "the write_file call line stays, its preview and its result do not; a write you are asked about still shows its preview in the question, a denial or an error still shows" },
        { "index", &g_cfg.show_index, "code_outline / code_search / code_symbol results", "the call line stays, its result does not; an error still shows" },
    };
    enum { N_ITEMS = sizeof ITEMS / sizeof ITEMS[0] };
    if (arg && *arg) {
        int i = 0;
        size_t l = strcspn(arg, " ");
        while (i < N_ITEMS && !(strlen(ITEMS[i].name) == l && !strncmp(arg, ITEMS[i].name, l))) i++;
        if (i == N_ITEMS) { printf("usage: /config [bash|read|grep|list|index|fetch|search|edit|write [show|hide]]\n"); return; }
        const char *v = arg + l; while (*v == ' ') v++;
        if (*v) {
            if (!strcmp(v, "show") || !strcmp(v, "on")) *ITEMS[i].flag = true;
            else if (!strcmp(v, "hide") || !strcmp(v, "off")) *ITEMS[i].flag = false;
            else { printf("usage: /config %s [show|hide]\n", ITEMS[i].name); return; }
            config_save();
            if (*ITEMS[i].flag) printf(C_GREEN "✓ %s shown" C_RESET "\n", ITEMS[i].what);
            else printf(C_GREEN "✓ %s hidden" C_RESET C_DIM " — %s" C_RESET "\n", ITEMS[i].what, ITEMS[i].hidden_note);
            return;
        }
        printf(C_BOLD "%-6s " C_RESET "%s" C_DIM "  — /config %s show|hide" C_RESET "\n", ITEMS[i].name, *ITEMS[i].flag ? "shown" : "hidden", ITEMS[i].name);
        return;
    }
    for (int i = 0; i < N_ITEMS; i++)
        printf(C_BOLD "%-6s " C_RESET "%s" C_DIM "  — %s · /config %s show|hide" C_RESET "\n", ITEMS[i].name, *ITEMS[i].flag ? "shown" : "hidden", ITEMS[i].what, ITEMS[i].name);
}

/* /sandbox: the model's shell commands in bubblewrap (tools.c: what it does) */
static void cmd_sandbox(const char *arg) {
    if (!arg || !*arg) {
        if (!g_cfg.sandbox) { printf(C_DIM "sandbox off · /sandbox on runs the model's shell commands in bwrap (the project writable, the rest read-only)" C_RESET "\n"); return; }
        if (sandbox_available()) printf(C_GREEN "sandbox on" C_RESET C_DIM " — %s" C_RESET "\n", sandbox_why());
        else printf(C_YELLOW "sandbox on, but not usable here" C_RESET C_DIM " — %s; the commands run without it" C_RESET "\n", sandbox_why());
        return;
    }
    if (!strcmp(arg, "on") || !strcmp(arg, "bwrap")) {
        g_cfg.sandbox = true; config_save();
        printf(C_GREEN "✓ sandbox on" C_RESET "\n");
        if (!sandbox_available()) printf(C_YELLOW "  but not usable here: %s" C_RESET "\n", sandbox_why());
        return;
    }
    if (!strcmp(arg, "off")) { g_cfg.sandbox = false; config_save(); printf(C_GREEN "✓ sandbox off" C_RESET "\n"); return; }
    printf("usage: /sandbox [on|off]\n");
}

/* /title: the terminal window's title says what the program does (term.c: term_title_set) */
static void cmd_title(const char *arg) {
    if (!arg || !*arg) {
        printf(C_DIM "title %s — the window title is the folder's name, with 🟢 ready / 🟠 working / 🟡 waiting in front; iTerm2 shows the state as its status line and tab dot (/title on|off)" C_RESET "\n", g_cfg.title ? "on" : "off");
        return;
    }
    if (strcmp(arg, "on") && strcmp(arg, "off")) { printf("usage: /title [on|off]\n"); return; }
    bool on = !strcmp(arg, "on");
    if (!on) term_title_set(0);   /* the title as it was, and no status on the tab */
    g_cfg.title = on; config_save();
    if (on) term_title_set(term_is_ready() ? 1 : 2);
    printf(C_GREEN "✓ title %s" C_RESET "\n", on ? "on" : "off");
}

/* /agents: the sub-agent files this project and the user have (agents.c reads them) */
static void cmd_agents(const char *arg) {
    if (arg && !strcmp(arg, "reload")) { printf(C_GREEN "✓ %d sub-agent%s" C_RESET "\n", agents_load(), agents_count() == 1 ? "" : "s"); return; }
    if (arg && *arg) { printf("usage: /agents [reload]\n"); return; }
    if (!agents_count()) { printf(C_DIM "  no sub-agent files. Add NAME.md to .agents/agents/ (this project) or %s/agents/ (yours): frontmatter name, description, tools, model; the body is its role" C_RESET "\n", config_dir()); return; }
    for (int i = 0; i < agents_count(); i++) {
        const agent_t *a = agent_get(i);
        printf("  %2d. " C_BOLD "%s" C_RESET " — %s\n", i + 1, a->name, a->description);
        const char *mo = agent_model_override(a);
        char mt[160];
        if (mo) snprintf(mt, sizeof mt, "%s", mo);
        else if (a->model && *a->model) snprintf(mt, sizeof mt, "the sub-agents' model (%s)", a->model);
        else snprintf(mt, sizeof mt, "the sub-agents' model");
        printf(C_DIM "      tools: %s%s · model: %s · %s" C_RESET "\n", a->tools && *a->tools ? a->tools : "all sub-agent tools",
               agent_has_usable_tools(a) ? "" : " (none usable)", mt, a->path);
    }
}

/* /mcp: the servers (mcp.c keeps them and talks to them). The arguments of add are split on spaces: no quoting. */
static void cmd_mcp(const char *arg) {
    if (arg && (!strncmp(arg, "add ", 4) || !strcmp(arg, "add"))) {
        char *w = xstrdup(arg + 3);
        char *tok[64]; int nt = 0; bool global = false;
        for (char *t = strtok(w, " "); t && nt < 64; t = strtok(NULL, " ")) { if (nt == 0 && !strcmp(t, "-g")) { global = true; continue; } tok[nt++] = t; }
        if (nt < 2) { printf("usage: /mcp add [-g] NAME COMMAND [ARGS…]\n"); free(w); return; }
        if (!mcp_config_add(tok[0], tok[1], tok + 2, nt - 2, global)) printf(C_DIM "%s is already a server here" C_RESET "\n", tok[0]);
        else { printf(C_GREEN "✓ MCP server %s added (%s)" C_RESET "\n", tok[0], global ? "every project" : "this project"); mcp_load(); tools_rebuild(); }
        free(w);
        return;
    }
    if (arg && !strncmp(arg, "remove ", 7)) {
        const char *name = arg + 7; while (*name == ' ') name++;
        if (mcp_config_remove(name, false) || mcp_config_remove(name, true)) { printf(C_GREEN "✓ MCP server %s removed" C_RESET "\n", name); mcp_load(); tools_rebuild(); }
        else printf(C_RED "no MCP server %s" C_RESET "\n", name);
        return;
    }
    if (arg && !strncmp(arg, "reconnect", 9)) { printf(C_DIM "starting the MCP servers again…" C_RESET "\n"); mcp_load(); tools_rebuild(); mcp_list(); return; }
    if (arg && *arg) { printf("usage: /mcp [add [-g] NAME COMMAND [ARGS…] | remove NAME | reconnect]\n"); return; }
    mcp_list();
}

/* /hooks: the project's hooks, as tools.c keeps them (see there for what a line means) */
static void cmd_hooks(const char *arg) {
    if (arg && !strncmp(arg, "add ", 4)) {
        const char *r = arg + 4; while (*r == ' ') r++;
        const char *sp = strchr(r, ' ');
        size_t el = sp ? (size_t)(sp - r) : strlen(r);
        bool ev = (el == 3 && !strncmp(r, "pre", 3)) || (el == 4 && !strncmp(r, "post", 4));
        bool ok = ev ? (sp && *(sp + 1) && strchr(sp + 1, ' ') && *(strchr(sp + 1, ' ') + 1))
                     : ((el == 5 && !strncmp(r, "start", 5)) || (el == 4 && !strncmp(r, "stop", 4))) && sp && *(sp + 1);
        if (!ok) { printf("usage: /hooks add pre TOOL COMMAND | post TOOL COMMAND | start COMMAND | stop COMMAND\n"); return; }
        printf(tools_hooks_add(r) ? C_GREEN "✓ hook added: %s" C_RESET "\n" : C_DIM "already there: %s" C_RESET "\n", r);
        return;
    }
    if (arg && !strncmp(arg, "remove ", 7)) {
        int i = atoi(arg + 7);
        if (tools_hooks_remove(i - 1)) printf(C_GREEN "✓ removed hook %d" C_RESET "\n", i); else printf(C_RED "no hook %d" C_RESET "\n", i);
        return;
    }
    if (arg && !strcmp(arg, "clear")) { tools_hooks_clear(); printf(C_GREEN "✓ project hooks cleared" C_RESET "\n"); return; }
    if (arg && *arg) { printf("usage: /hooks [add pre|post TOOL COMMAND | add start|stop COMMAND | remove N | clear]\n"); return; }
    int n = tools_hooks_count();
    printf(C_BOLD "project hooks" C_RESET C_DIM " (kept in %s/hooks — they run shell commands, so only what you add here runs)" C_RESET "\n", config_dir());
    if (!n) printf(C_DIM "  none — e.g. /hooks add pre bash echo \"use make\" >&2; exit 2 (exit 2 stops the call)" C_RESET "\n");
    for (int i = 0; i < n; i++) printf("  %2d. %s\n", i + 1, tools_hooks_get(i));
    if (n) printf(C_DIM "  /hooks remove N · /hooks clear" C_RESET "\n");
}

static void cmd_permissions(const char *arg) {
    if (arg && !strncmp(arg, "add ", 4)) {
        const char *r = arg + 4; while (*r == ' ') r++;
        bool guard = !strncmp(r, "deny ", 5) || !strncmp(r, "ask ", 4);   /* deny|ask bash|edit|fetch <pattern> */
        if (guard) {
            const char *g = strchr(r, ' ') + 1; while (*g == ' ') g++;
            const char *sp = strchr(g, ' ');
            bool known = (!strncmp(g, "bash ", 5) || !strncmp(g, "edit ", 5) || !strncmp(g, "fetch ", 6)) && sp && sp[1];
            if (!known) { printf("usage: /permissions add deny|ask bash|edit|fetch <pattern>   (* matches any text, ? one character)\n"); return; }
        } else if (strcmp(r, "edit") && strncmp(r, "bash ", 5) && strncmp(r, "fetch ", 6)) {
            printf("usage: /permissions add edit | add bash <leading words> | add fetch <host> | add deny|ask bash|edit|fetch <pattern>\n"); return;
        }
        printf(tools_permissions_add(r) ? C_GREEN "✓ added: %s" C_RESET "\n" : C_DIM "already there: %s" C_RESET "\n", r);
        return;
    }
    if (arg && !strncmp(arg, "remove ", 7)) {
        int i = atoi(arg + 7);
        if (tools_permissions_remove(i - 1)) printf(C_GREEN "✓ removed rule %d" C_RESET "\n", i); else printf(C_RED "no rule %d" C_RESET "\n", i);
        return;
    }
    if (arg && !strcmp(arg, "clear")) { tools_permissions_clear(); printf(C_GREEN "✓ project permissions cleared" C_RESET "\n"); return; }
    if (arg && *arg) { printf("usage: /permissions [add edit|add bash <words>|add fetch <host>|add deny|ask bash|edit|fetch <pattern>|remove N|clear]\n"); return; }
    int n = tools_permissions_count();
    printf(C_BOLD "project permissions" C_RESET C_DIM " (kept in %s/permissions — answers of \"always allow … in this project\")" C_RESET "\n", config_dir());
    if (!n) printf(C_DIM "  none — pick \"always allow … in this project\" (p) at a confirmation, or /permissions add bash git status" C_RESET "\n");
    for (int i = 0; i < n; i++) {
        const char *r = tools_permissions_get(i);
        if (!strcmp(r, "edit")) printf("  %2d. file writes and edits\n", i + 1);
        else if (!strncmp(r, "fetch ", 6)) printf("  %2d. web pages from " C_BOLD "%s" C_RESET "\n", i + 1, r + 6);
        else if (!strncmp(r, "deny ", 5) || !strncmp(r, "ask ", 4)) {   /* a guard: "deny|ask <tool> <pattern>" */
            bool deny = !strncmp(r, "deny ", 5);
            const char *t = r + (deny ? 5 : 4), *sp = strchr(t, ' ');
            if (sp) printf("  %2d. %s %.*s matching " C_BOLD "%s" C_RESET "\n", i + 1, deny ? C_RED "deny" C_RESET : C_ORANGE "ask" C_RESET, (int)(sp - t), t, sp + 1);
            else printf("  %2d. %s\n", i + 1, r);
        }
        else printf("  %2d. shell commands starting with " C_BOLD "%s" C_RESET "\n", i + 1, r + 5);
    }
    if (n) printf(C_DIM "  /permissions remove N · /permissions clear" C_RESET "\n");
}

/* ---------- system prompt ---------- */
static void load_project_instructions(void) {
    const char *names[] = { "AGENTS.md", "CORBIENEST.md", "CLAUDE.md", NULL };
    free(g_project_instructions); g_project_instructions = NULL;
    for (int i = 0; names[i]; i++) {
        if (is_file(names[i])) {
            size_t n; char *d = read_whole_file(names[i], &n, 32 * 1024);
            if (d) {
                /* the byte cap can cut a character in half, and the file may not be UTF-8 at all:
                 * the system prompt goes into a JSON body that the hosted APIs refuse when it is invalid */
                char *ok = utf8_fix(d);
                sbuf b; sb_init(&b);
                sb_printf(&b, "\n\n# Project instructions (from %s)\n%s", names[i], ok);
                g_project_instructions = sb_detach(&b);
                free(ok);
                free(d);
            }
            break;
        }
    }
}

static void load_repo_index(bool reopen, bool force, bool ensure) {
    if (!g_cfg.index) {
        tools_index_set(NULL);
        repo_index_free(g_repo_index); g_repo_index = NULL;
        return;
    }
    /* Smart read_file outlines and symbol-annotated grep parse files on demand (<1 ms/file),
     * so normal startup does zero upfront repo walking unless explicitly forced (/index rebuild)
     * or required (e.g. /index embed, --embed). */
    if (!force && !ensure && !g_repo_index) return;
    if (!g_repo_index || reopen) {
        tools_index_set(NULL);
        repo_index_free(g_repo_index);
        g_repo_index = repo_index_open(".");
        if (g_repo_index && (force || ensure)) repo_index_refresh(g_repo_index, force);
    } else {
        repo_index_refresh(g_repo_index, force);
    }
    tools_index_set(g_repo_index);
}

static repo_index *main_index_ensure(void) {
    if (!g_repo_index) load_repo_index(false, false, true);
    return g_repo_index;
}

static bool parallel_runs_here(void);
static bool batch_can_call(const char *name);
static char *build_system_prompt(void) {
    sbuf b; sb_init(&b);
    struct utsname u; uname(&u);
    time_t now = time(NULL); char date[64]; strftime(date, sizeof date, "%Y-%m-%d", localtime(&now));
    bool git = in_git_repo();
    sb_puts(&b,
        "You are Corbie Nest (corbienest), an expert software engineering assistant running as a coding agent inside the user's terminal. "
        "You help with programming tasks: exploring and understanding codebases, writing new code, editing existing code, "
        "running shell and git commands, building, testing and debugging.\n\n");
    sb_printf(&b, "# Environment\n- Working directory: %s\n- OS: %s %s\n- Shell: /bin/sh\n- Date: %s\n- Git repository: %s\n",
              g_cwd, u.sysname, u.machine, date, git ? "yes" : "no");
    if (g_model_tools && !g_cfg.no_tools) {
        sb_printf(&b,
            "\n# Tools\nYou have these tools: %s. Use them proactively "
            "instead of asking the user to paste files or run commands for you.\n", tools_summary_line());
        sb_puts(&b,
            "- Say before you act: when a message needs tool calls, open with one or two sentences in text — the answer if you already know it, "
            "or what you are about to look at or do and why — and only then call the tools. A question is answered in words first; "
            "investigate afterwards only if the answer needs it. Do not go silent between tool calls: a short note when you change direction "
            "or learn something that matters. Skip the opener for a trivial one-step request where the tool call says it all.\n");
        sb_puts(&b,
            "- Explore first: use list_dir / grep / read_file to understand relevant code before changing it.\n");
        sb_puts(&b,
            "- Batch independent calls: when you need several reads, searches or fetches that do not depend on each other's results, request them all in one reply rather than one per turn.\n"
            "- Always read a file before editing it. Use edit_file for targeted changes (old_string must match exactly); "
            "use write_file only for new files or full rewrites.\n"
            "- Use bash for shell work: git (status, diff, log, add, commit, branch...), building, running tests, "
            "package managers, find, etc. Commands run non-interactively with /bin/sh in the working directory. "
            "Never run interactive programs (editors, pagers, prompts).\n"
            "- The user must approve each write, edit, shell command and page fetch, so proceed and call the tool rather than asking permission in text.\n"
            "- After making code changes, verify them when practical (compile, run tests, or run the program).\n"
            "- Do not fabricate tool results. If a tool errors, read the error and adjust.\n");
        if (g_cfg.web) sb_puts(&b,
            "- Never guess at another project's API, options or errors: web_search for its docs, web_fetch to read "
            "them — the version this project uses (check its lockfile, manifest or image tag). Say which page you "
            "used; skip the web when the repo answers it.\n");
        sb_puts(&b,
            "- When the user says they are finished and want to leave (\"exit\", \"bye\", \"that's all\"), reply with a short goodbye and call exit in the same turn; the program ends after that reply. Do not call exit otherwise.\n"
            "- For work of three or more steps, keep a task list with todo_write: one task per step, at most one in_progress, and mark each completed as you finish it. Skip it for a single change or a question.\n"
            "- Use task to hand a broad, self-contained investigation (\"find all places that…\", \"how does X work across the code\") to a read-only sub-agent "
            "and get back a report, keeping the noise out of this conversation; give it a complete prompt, it knows nothing of this chat.\n");
        if (skills_count() > 0) sb_puts(&b, "- When one of the skills listed below describes how a task is done, name it in the task's skills argument: the sub-agent is given its full instructions.\n");
        if (parallel_runs_here()) sb_puts(&b,
            "- Parallel sub-agents are on: the task calls of one reply run at the same time, so a broad investigation goes faster as several. "
            "Split it into independent questions (one area of the code, one subsystem, one hypothesis each), give each its own complete prompt, "
            "and send all the task calls in ONE reply with no other tool call beside them: a reply that mixes in another tool runs its sub-agents one after another. "
            "Do not split what depends on an earlier answer, and do not start a second sub-agent on the same question. "
            "Sub-agents only read; make the changes yourself once their reports are in. ");
        if (parallel_runs_here()) { parallel_advice(&b); sb_putc(&b, '\n'); }
        if (g_cfg.advisor) {   /* no model name in it: changing the advisor leaves the prompt, and its cache, alone (the guidance does not) */
            const advisor_guidance_def *g = advisor_guidance();
            sb_puts(&b, "- advisor is a stronger but much slower model that is shown this whole conversation and tells you how to proceed. ");
            if (g_cfg.advisor_guidance == GUIDANCE_LIGHT)
                sb_puts(&b, "Consult it only when you are stuck: when the same error has survived two fixes or a result makes no sense. ");
            else if (g_cfg.advisor_guidance == GUIDANCE_NORMAL)
                sb_puts(&b, "Use it — a wrong turn costs more than a question. Consult it "
                    "before you commit to an approach for a non-trivial change (explore first, then ask — put your plan in the question — then edit), as soon as a fix of yours has not worked "
                    "or a result makes no sense, and before you call a difficult task done (after the build or the tests have run, so it sees their output). "
                    "It is brought in by itself when your tool calls keep failing. ");
            else
                sb_printf(&b, "Lean on it — it is there to be used, and a wrong turn costs more than a question: once you have read the code involved, ask before you commit to an approach "
                    "(put your plan in the question), again before each non-trivial change, and as soon as a build, a test or a command fails in a way you do not understand at once — "
                    "do not try a second fix on a guess. It reviews your work by itself before a request ends in which you changed a lot (many lines or several files; at the top level, any change), "
                    "and it is brought in when your tool calls keep failing%s. ",
                    g->check_first_edit ? "; it also checks the first change of a request before it is made" : "");
            if (g->uses == 1) sb_puts(&b, "Not for what a tool call can tell you, and at most once per request");
            else sb_printf(&b, "Not for what a tool call can tell you, and at most %d times per request", g->uses);
            if (g_cfg.advisor_window > 0) sb_printf(&b, " (in a request that runs long the count starts again every %s)", fmt_window());
            sb_puts(&b, ". ");
            sb_puts(&b, "Weigh its advice seriously, but it cannot look at anything itself: "
                "where a file or a command's output contradicts it, they are right — say so and carry on.\n");
        }
    } else {
        sb_puts(&b, "\n(No tools are available in this session; if you need file contents or command output, ask the user to provide them.)\n");
    }
    sb_puts(&b,
        "\n# Style\n- Be concise and direct. Do not pad answers with pleasantries.\n"
        "- Use markdown lightly (code blocks for code, short lists). Reference code as path:line.\n"
        "- When writing code, follow the existing conventions of the project and write complete, working code.\n");
    sb_puts(&b, "\n# Options\nWhen there are two or more reasonable ways to do the work and the user should choose between them, end your reply "
                "with one fenced block named options: one line per option, the one you recommend marked [recommended], and after a dash what it does and what it costs:\n"
                "```options\n- [recommended] Advisory lock — survives a crash, needs flock\n- Lock file — simple, but a crash leaves it behind\n```\n"
                "Only for a real choice between approaches; for anything you can decide yourself, just do it. The user picks one with the arrow keys, and the choice comes back as their next message.\n");
    if (g_model_tools && !g_cfg.no_tools && g_cfg.mode != MODE_PLAN)
        sb_puts(&b,
            "\n# Finishing a task\nA report closes work you have finished; it is not how every turn ends. Before you "
            "write one, read the user's request again and check that every part of it is carried out. If anything is "
            "left — a step you skipped, a tool the user denied, a build or test that failed, work you stopped partway — "
            "then you are not finished: write no report, and say in a line or two what is done, what is not, and what "
            "comes next.\n"
            "When it is done, end your turn with a short report:\n"
            "- What was done: a few bullets — the changes you made, the files they touched (path:line), and how you "
            "verified them (build, tests, running the program) or that you did not. Never claim a check you did not run.\n"
            "- Suggestions: up to three bullets on what the user may want to do next — follow-up work you left out on "
            "purpose, a weakness you noticed nearby, something worth testing. One line each, saying what and why. "
            "Do not start on them, they are the user's to decide; leave the whole section out rather than inventing work.\n"
            "Keep the report under about ten lines. There is no report after a turn that only answered a question, or "
            "one that stops to ask the user something rather than finishing.\n");
    if (g_cfg.mode == MODE_PLAN)
        sb_puts(&b, "\n# Plan mode (read-only)\n"
            "The user has put you in plan mode. Explore the codebase with read_file, list_dir, grep and read-only shell commands, "
            "then present a concrete implementation plan or answer as text: which files to change and how, the order of steps, and any risks or open questions. "
            "Do NOT modify files in this mode — write_file and edit_file are unavailable. When the plan is approved the user will switch modes and ask you to implement it.\n");
    if (g_model_tools && !g_cfg.no_tools) { char *sk = skills_prompt_section(); if (sk) { sb_puts(&b, sk); free(sk); } char *ag = agents_prompt_section(); if (ag) { sb_puts(&b, ag); free(ag); } }
    if (g_cfg.system_prompt && *g_cfg.system_prompt) sb_printf(&b, "\n# Additional instructions from the user\n%s\n", g_cfg.system_prompt);
    if (g_project_instructions) sb_puts(&b, g_project_instructions);
    if (memory_text()) sb_printf(&b, "\n\n# Project memory (from " MEMORY_PATH ")\n"
        "Facts remembered from earlier sessions. Verify anything that names a file, function or flag before relying on it. "
        "You may edit this file with edit_file when the user asks you to remember or forget something; it is also refreshed automatically after each request.\n\n%s", memory_text());
    return sb_detach(&b);
}

/* messages array with system prompt prepended (references, so cheap). Every call that sends the conversation goes
 * through here (the turn, /btw, /compact, the suggestion), so the guard runs first: a prompt that changed since the
 * blocks were signed (a mode, the memory, the date) is refused by the server, whichever call sends it. */
static cJSON *messages_with_system(void) {
    guard_thinking();
    cJSON *arr = cJSON_CreateArray();
    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "role", "system");
    char *sp = build_system_prompt();
    cJSON_AddStringToObject(sys, "content", sp);
    g_sys_bytes = strlen(sp);
    free(sp);
    cJSON_AddItemToArray(arr, sys);
    cJSON *m; cJSON_ArrayForEach(m, g_messages) cJSON_AddItemReferenceToArray(arr, m);
    return arr;
}

/* ---------- the suggested next message ----------
 * After a reply, the prompt's idle moment (prompt_idle) asks the working model for the user's
 * likely next message; the answer is the muted placeholder of the empty prompt (term_hint_set):
 * Tab takes it, typing anything clears it. One small call per reply, made while the prompt waits,
 * so it never holds up typing; an interrupted call, a reply with tool calls, NO_SUGGESTION, or
 * anything typed meanwhile gives no placeholder. It is a call of its own: g_messages, the session
 * file and the memory are not changed by it. */
#define SUGGEST_TOKENS 60     /* a reply cap: one sentence, cut off reads as nothing (suggest_clean) */
static const char SUGGEST_ASK[] =
    "Predict the next message the user is likely to type to carry on with this work: in their own words, "
    "one sentence, at most 15 words. Reply with that message only, without quotes. "
    "If there is no obvious next message, reply with exactly NO_SUGGESTION.";

static cJSON *tools_for_mode(void);
static void suggest_next(void) {
    int total = cJSON_GetArraySize(g_messages);
    cJSON *last = total ? cJSON_GetArrayItem(g_messages, total - 1) : NULL;
    cJSON *role = last ? cJSON_GetObjectItemCaseSensitive(last, "role") : NULL;
    if (!g_cfg.suggest || !g_cfg.interactive || !model_set() || total == g_sug_seen) return;
    if (!cJSON_IsString(role) || strcmp(role->valuestring, "assistant")) return;   /* only after a reply (not after /clear, a slash command or a refused turn) */
    g_sug_seen = total;
    cJSON *msgs = messages_with_system();
    cJSON *u = cJSON_CreateObject();
    cJSON_AddStringToObject(u, "role", "user");
    cJSON_AddStringToObject(u, "content", SUGGEST_ASK);
    cJSON_AddItemToArray(msgs, u);
    /* the conversation's own prompt (system and tools), as the compaction call has it: the prefix is the one the
     * prompt cache and the server's prompt cache already hold, so the call costs what the new words cost */
    cJSON *tools = tools_for_mode();
    ollama_quiet = true;
    ollama_call.think = 0; ollama_call.followup = true; ollama_call.num_predict = SUGGEST_TOKENS; ollama_call.busy = "suggesting a message";
    chat_stats st; bool aborted = false;
    cJSON *reply = model_chat(msgs, tools, &st, &aborted);
    ollama_call_reset();
    ollama_quiet = false;
    if (tools && tools != g_tools) cJSON_Delete(tools);
    cJSON_Delete(msgs);
    account(&st);
    term_status_refresh();
    if (!reply) return;
    cJSON *calls = cJSON_GetObjectItemCaseSensitive(reply, "tool_calls");
    cJSON *c = cJSON_GetObjectItemCaseSensitive(reply, "content");
    bool cut = !strcmp(st.done_reason, "length");
    char *text = calls && cJSON_GetArraySize(calls) > 0 ? NULL : suggest_clean(cJSON_IsString(c) ? c->valuestring : NULL, cut);
    cJSON_Delete(reply);
    /* the user typed (or queued) while the call ran: that is what they are writing, not the suggestion */
    if (text && (term_typed_ahead() || term_queue_count())) { free(text); text = NULL; }
    if (text) { term_hint_set(text); free(text); }
}

/* The idle work of the prompt (term_idle_hook): the suggestion if one is due, then the memory
 * extraction if its idle time has passed (memory_idle seconds after the prompt came up, so a
 * suggestion before it does not shorten it). Then the timer is set for what is still waiting. */
static void prompt_idle(void) {
    memory_reap();
    if (g_sug_due) { g_sug_due = false; suggest_next(); }
    if (memory_due() > 0 && mono_now() >= memory_due()) memory_flush();
    prompt_arm();
}

/* How long the prompt waits before its idle work (term_idle_ms; 0 = none): the suggestion's short
 * wait when one is due, else what is left of memory's. Typing cancels it for the prompt (term.c). */
void prompt_arm(void) {
    double want = -1;
    if (g_sug_due && g_cfg.suggest) want = SUGGEST_IDLE_S;
    if (memory_due() > 0) {
        double left = memory_due() - mono_now();
        if (left < 0.001) left = 0.001;
        if (want < 0 || left < want) want = left;
    }
    term_idle_ms = want < 0 ? 0 : (int)(want * 1000) + 1;
}

/* /suggest [on|off]: the suggested next message at the prompt (one small call per reply) */
static int cmd_suggest(const char *arg) {
    if (arg && *arg) {
        if (!strcmp(arg, "on") || !strcmp(arg, "off")) {
            g_cfg.suggest = !strcmp(arg, "on");
            if (!g_cfg.suggest) term_hint_clear();
            config_save();
            printf(C_GREEN "✓ suggestions %s" C_RESET "%s\n", g_cfg.suggest ? "on" : "off",
                   g_cfg.suggest ? C_DIM " — after each reply the model proposes the next message; Tab takes it" C_RESET : "");
            return 0;
        }
        printf(C_DIM "usage: /suggest [on|off]" C_RESET "\n");
        return 0;
    }
    printf(C_DIM "suggestions %s — %s" C_RESET "\n", g_cfg.suggest ? "on" : "off",
           g_cfg.suggest ? "after each reply the model proposes the next message (one small request); Tab takes it" : "no proposed message at the prompt");
    return 0;
}

void add_message(const char *role, const char *content) {
    char *clean = utf8_fix(content);   /* a pasted or @mentioned file may not be UTF-8 */
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "role", role);
    cJSON_AddStringToObject(m, "content", clean);
    free(clean);
    cJSON_AddItemToArray(g_messages, m);
}

/* A hosted model's num_ctx is only the local budget (what is kept and sent). It is not a
 * parameter of the API. Clamp in memory when it is unset or past the model's window; a later
 * save is what persists it. */
static void clamp_ctx_budget(void) {
    if (model_hosted() && g_model_max_ctx > 0 && (g_cfg.num_ctx == 0 || g_cfg.num_ctx > g_model_max_ctx))
        g_cfg.num_ctx = g_model_max_ctx;
}

/* ---------- model info ---------- */
#define MODEL_LIST_WAIT_MS 3000   /* how long a list of models is waited for (the suggestions, the start-up check) */
#define START_CHECK_MS 5000       /* how long the start-up checks of the model wait for a silent server (main: the idle timeout while they run) */
void refresh_model_caps(bool quiet) {
    g_model_bad = false; g_model_err[0] = 0;
    if (g_cfg.model && !*g_cfg.model) return;   /* no model yet: nothing to look up */
    const provider_def *hosted = g_cfg.model ? provider_find(g_cfg.model, NULL) : NULL;
    if (hosted && !provider_works(hosted)) {
        g_model_bad = true;
        snprintf(g_model_err, sizeof g_model_err, "%s is an advisor, not the model that does the work — use /advisor %s", hosted->label, g_cfg.model);
        if (!quiet) printf(C_RED "✗ %s" C_RESET "\n", g_model_err);
        return;
    }
    if (hosted) {
        int rc = provider_model_info(g_cfg.model, &g_model_info, g_model_err, sizeof g_model_err);
        g_model_info.tools = true;   /* the endpoint does not say; a hosted model does the work with the same tools */
        g_model_tools = true;
        g_model_max_ctx = g_model_info.context_length;
        g_placement_checked = true;   /* nothing is loaded here for /api/ps to place */
        if (rc < 0) { g_model_bad = true; if (!quiet) printf(C_RED "✗ %s" C_RESET "\n", g_model_err); return; }
        if (rc > 0 && !quiet) printf(C_YELLOW "⚠ %s — using what this provider's models generally take" C_RESET "\n", g_model_err);
        clamp_ctx_budget();
        const char *saved = effort_get(g_cfg.model);
        if (saved && !quiet && !effort_resolve(&g_model_info, saved, NULL))
            printf(C_YELLOW "⚠ effort '%s' is saved for %s, which does not offer it (any more) — it is left to the model; /effort to pick one" C_RESET "\n", saved, g_cfg.model);
        return;
    }
    cJSON *list = quiet ? ollama_list_models_quiet(MODEL_LIST_WAIT_MS) : ollama_list_models();
    if (!list) return;
    bool found = false;
    cJSON *m;
    if (!g_cfg.model) {   /* pick a default: first tool-capable model */
        cJSON_ArrayForEach(m, list) {
            const char *mn = json_str(m, "name", NULL);
            if (mn && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "tools"))) { g_cfg.model = xstrdup(mn); break; }
        }
        if (!g_cfg.model && cJSON_GetArraySize(list) > 0) {
            const char *mn = json_str(cJSON_GetArrayItem(list, 0), "name", NULL);
            if (mn) g_cfg.model = xstrdup(mn);
        }
    }
    if (!g_cfg.model) { cJSON_Delete(list); return; }
    bool tag_tools = false, tag_think = false;
    cJSON_ArrayForEach(m, list) {
        const char *n = json_str(m, "name", NULL);
        if (!n) continue;
        char withtag[512]; snprintf(withtag, sizeof withtag, "%s:latest", g_cfg.model);
        if (!strcmp(n, g_cfg.model) || !strcmp(n, withtag)) {
            found = true;
            tag_tools = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "tools"));
            tag_think = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "thinking"));
            break;
        }
    }
    cJSON_Delete(list);
    /* /api/show knows the model as it is now — and knows cloud models, which /api/tags does not
     * list; the capabilities in /api/tags are only the fallback for a server too old to send them */
    bool shown = ollama_model_show(g_cfg.model, &g_model_info) == 0;
    if (!g_model_info.caps_known) { g_model_info.tools = found ? tag_tools : true; g_model_info.thinking = found && tag_think; model_think_profile(&g_model_info); }
    g_model_tools = g_model_info.tools;
    g_model_max_ctx = g_model_info.context_length;
    g_placement_checked = false;
    if (!found && !shown) {
        g_model_tools = true;   /* unknown (maybe remote/cloud); try */
        if (!quiet) printf(C_YELLOW "⚠ model '%s' not found locally — ollama may need to pull it (see /models)" C_RESET "\n", g_cfg.model);
    } else if (!g_model_tools && !quiet) {
        printf(C_YELLOW "⚠ model '%s' does not support tool calling; running in chat-only mode (no file/shell tools)" C_RESET "\n", g_cfg.model);
    }
    const char *saved = effort_get(g_cfg.model);
    if (saved && !quiet && !effort_resolve(&g_model_info, saved, NULL))
        printf(C_YELLOW "⚠ effort '%s' is saved for %s, which does not offer it (any more) — it is left to the model; /effort to pick one" C_RESET "\n", saved, g_cfg.model);
}

/* ---------- context window ---------- */
/* "32768" -> "32k", "131072" -> "128k", "1000000" -> "1M" (static buffer, 4 rotating) */
const char *fmt_ctx(int n) {
    static char bufs[4][32]; static int bi = 0;
    char *b = bufs[bi++ & 3];
    if (n <= 0) snprintf(b, 32, "default");
    else if (n % 1024 == 0 && n < 1024 * 1024) snprintf(b, 32, "%dk", n / 1024);
    else if (n % (1024 * 1024) == 0) snprintf(b, 32, "%dM", n / (1024 * 1024));
    else if (n >= 1000000 && n % 1000000 == 0) snprintf(b, 32, "%dM", n / 1000000);
    else snprintf(b, 32, "%d", n);
    return b;
}

/* Parses a context size: "65536", "64k", "512kb", "128K", "1m", "1MB", "max" (the model's trained
 * length), "default"/"0" (leave to the server). Returns -1 if unusable. */
static int parse_ctx_arg(const char *a) {
    if (!a) return -1;
    while (*a == ' ') a++;
    if (!strcasecmp(a, "default") || !strcmp(a, "0")) return 0;
    if (!strcasecmp(a, "max")) return g_model_max_ctx > 0 ? g_model_max_ctx : -1;
    char *end; double v = strtod(a, &end);
    if (end == a || v <= 0) return -1;
    while (*end == ' ') end++;
    if (*end == 'k' || *end == 'K') { v *= 1024; end++; if (*end == 'b' || *end == 'B') end++; }
    else if (*end == 'm' || *end == 'M') { v *= 1024 * 1024; end++; if (*end == 'b' || *end == 'B') end++; }
    if (*end) return -1;
    if (v < 512 || v > 64.0 * 1024 * 1024) return -1;
    return (int)v;
}

static void set_ctx(int n) {
    if (model_hosted() && g_model_max_ctx > 0 && (n == 0 || n > g_model_max_ctx)) {
        if (n > g_model_max_ctx) printf(C_YELLOW "clamped to %s, the model's window" C_RESET "\n", fmt_ctx(g_model_max_ctx));
        n = g_model_max_ctx;
    }
    if (g_while_busy) {
        g_pending_ctx = n;
        printf(C_GREEN "✓ %s: %s" C_RESET C_DIM " — from the next request" C_RESET "\n", model_hosted() ? "context budget" : "context window", n ? fmt_ctx(n) : "server default");
        return;
    }
    g_cfg.num_ctx = n; config_save();
    if (model_hosted()) {
        printf(C_GREEN "✓ context budget: %s" C_RESET "\n" C_DIM "  what is kept and sent on each call; the API has no num_ctx, and this is not sent to it" C_RESET "\n", fmt_ctx(n));
        term_status_refresh();
        return;
    }
    if (n > 0) {
        printf(C_GREEN "✓ context window: %s (num_ctx %d)" C_RESET, fmt_ctx(n), n);
        if (g_model_max_ctx > 0 && n > g_model_max_ctx) printf(C_YELLOW " — larger than the model's trained length (%s); quality may degrade" C_RESET, fmt_ctx(g_model_max_ctx));
        printf("\n" C_DIM "  takes effect on the next request; larger windows need more RAM/VRAM and reload the model" C_RESET "\n");
    } else printf(C_GREEN "✓ context window: server default" C_RESET "\n");
    term_status_refresh();
}

/* /ctx: no argument opens a picker of sizes up to the model's trained maximum;
 * /ctx N|Nk|max|default sets it directly. */
/* The context sizes worth offering for the current model: the standard powers of two up to
 * the model's trained maximum (or, with `all`, up to 1M whatever the model was trained for: a
 * local model takes any num_ctx), the maximum itself, and `extra` (the current setting; 0 = none),
 * ascending. Returns the count. */
static int ctx_size_list(int *sizes, int cap, int extra, bool all) {
    static const int STD[] = { 4096, 8192, 16384, 32768, 65536, 131072, 262144, 524288, 1048576 };
    int n = 0;
    for (size_t i = 0; i < sizeof STD / sizeof *STD && n < cap; i++)
        if (all || !g_model_max_ctx || STD[i] <= g_model_max_ctx) sizes[n++] = STD[i];
    int add[2] = { g_model_max_ctx, extra };
    for (int k = 0; k < 2; k++) {
        if (add[k] <= 0 || n >= cap) continue;
        bool has = false; for (int i = 0; i < n; i++) if (sizes[i] == add[k]) has = true;
        if (!has) sizes[n++] = add[k];
    }
    for (int i = 1; i < n; i++) for (int j = i; j > 0 && sizes[j-1] > sizes[j]; j--) { int t = sizes[j]; sizes[j] = sizes[j-1]; sizes[j-1] = t; }
    return n;
}

static void cmd_ctx(const char *arg) {
    if (arg) {
        int n = parse_ctx_arg(arg);
        if (n < 0) {
            if (!strcasecmp(arg, "max")) printf(C_YELLOW "the model's maximum context length is unknown; give a size, e.g. /ctx 64k" C_RESET "\n");
            else printf(C_RED "bad size '%s'" C_RESET " — use e.g. /ctx 32768, /ctx 64k, /ctx max, /ctx default\n", arg);
            return;
        }
        set_ctx(n);
        return;
    }
    if (!g_cfg.interactive) {
        printf("num_ctx: %d", g_cfg.num_ctx);
        if (g_model_max_ctx > 0) printf(" (model max %d)", g_model_max_ctx);
        printf("\n");
        return;
    }
    int sizes[16], n = ctx_size_list(sizes, 14, g_cfg.num_ctx, !model_hosted());
    sizes[n++] = 0;   /* server default, last */
    const char **items = xmalloc(sizeof(char*) * (size_t)n), **descs = xmalloc(sizeof(char*) * (size_t)n);
    char **own = xmalloc(sizeof(char*) * (size_t)n * 2);
    int current = -1;
    for (int i = 0; i < n; i++) {
        sbuf a; sb_init(&a); sbuf d; sb_init(&d);
        if (sizes[i] == 0) { sb_puts(&a, model_hosted() ? "model window" : "server default"); sb_puts(&d, model_hosted() ? "keep and send up to the model's own window" : "let ollama decide (usually 4k)"); }
        else {
            sb_printf(&a, "%s", fmt_ctx(sizes[i]));
            sb_printf(&d, "%d tokens", sizes[i]);
            if (sizes[i] == g_model_max_ctx) sb_puts(&d, " · model maximum");
            else if (g_model_max_ctx > 0 && sizes[i] > g_model_max_ctx) sb_puts(&d, " · beyond the model's trained length");
        }
        if (sizes[i] == g_cfg.num_ctx) { sb_puts(&d, " · current"); current = i; }
        own[2*i] = sb_detach(&a); own[2*i+1] = sb_detach(&d);
        items[i] = own[2*i]; descs[i] = own[2*i+1];
    }
    char title[128];
    if (g_model_max_ctx > 0) snprintf(title, sizeof title, "Context window (%s supports up to %s)", g_cfg.model, fmt_ctx(g_model_max_ctx));
    else snprintf(title, sizeof title, "Context window (num_ctx)");
    int r = term_select(title, items, descs, n, current);
    if (r >= 0 && sizes[r] != g_cfg.num_ctx) set_ctx(sizes[r]);
    else printf(C_DIM "context window unchanged: %s" C_RESET "\n", fmt_ctx(g_cfg.num_ctx));
    for (int i = 0; i < 2 * n; i++) free(own[i]);
    free(own); free(items); free(descs);
}

/* ---------- output helpers ---------- */
static int count_lines(const char *text) {
    int total = 0;
    for (const char *p = text; *p; p++) if (*p == '\n') total++;
    if (*text && text[strlen(text) - 1] != '\n') total++;
    return total;
}
void print_result_preview(const char *text, int max_lines) {
    int lines = 0, total = count_lines(text);
    const char *p = text;
    bool first = true;
    while (*p && lines < max_lines) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        int w = term_width() - 6; if (w < 20) w = 20;   /* "  ⎿  " prefix + ellipsis */
        size_t cut = utf8_cut(p, n, (size_t)w);   /* don't split UTF-8 */
        printf("  %s" C_DIM, first ? "⎿  " : "   ");
        for (size_t i = 0; i < cut; i++) { unsigned char c = (unsigned char)p[i]; if (c == '\t') fputs("    ", stdout); else if (c >= 32 && c != 127) fputc(c, stdout); }   /* no escapes, no carriage returns: they would move the model's cursor */
        printf("%s" C_RESET "\n", cut < n ? "…" : "");
        first = false; lines++;
        if (!e) break;
        p = e + 1;
    }
    if (total > lines) printf("     " C_DIM "… +%d lines" C_RESET "\n", total - lines);
    if (!*text) printf("  ⎿  " C_DIM "(empty)" C_RESET "\n");
}

/* A tool's result in the transcript. One line is shown as it is; more than that is folded away
 * under a line that says how much there is and how it begins — what grep, cat and a build print
 * is for the model, and the user asked for it out of the way — and a click on that line shows
 * it (term_fold_begin). Where nothing can be clicked, the first lines are shown as before. */
#define FOLD_MAX_LINES 400
/* the body of an open fold: `total` lines of plain text, at most FOLD_MAX_LINES of them */
static void fold_body(const char *text, int total) {
    int lines = 0;
    for (const char *p = text; *p && lines < FOLD_MAX_LINES; lines++) {
        size_t len = strcspn(p, "\n");
        fputs("     " C_DIM, stdout);
        for (size_t i = 0; i < len; i++) { unsigned char c = (unsigned char)p[i]; if (c == '\t') fputs("    ", stdout); else if (c >= 32 && c != 127) fputc(c, stdout); }   /* no escapes, no carriage returns: they would move the model's cursor */
        fputs(C_RESET "\n", stdout);
        p += len; if (*p == '\n') p++;
    }
    if (total > lines) printf("     " C_DIM "… +%d lines" C_RESET "\n", total - lines);
}
/* columns a string takes on the screen: its escapes do not count */
int plain_width(const char *s) {
    int w = 0;
    for (const char *p = s; *p; p++) {
        if (*p == 27) { while (*p && *p != 'm') p++; if (!*p) break; continue; }
        if (((unsigned char)*p & 0xC0) != 0x80) w++;
    }
    return w;
}
/* `lead` is what the head starts with (NULL: the usual "  ⎿  "); a bash call's result line passes its
 * header, so the call is one line with its output's fold on it */
/* A task list is shown whole, not folded: it is the state the user follows. */
/* The task list as the transcript shows it (tools_todo_render's text, which is also what the model reads and so stays
 * plain): the header bold with its count green once everything is done, and each task by its mark — done: green, its text
 * dimmed so it recedes; in progress: the accent orange, its text bold so the current one stands out; to do: grey, text as
 * it is. Basic codes, so both screens draw them in the theme's colours. A line that is none of these is printed as it is. */
static void print_task_line(const char *p, size_t l) {
    static const char DONE[] = "  ☑ ", DOING[] = "  ◐ ", TODO[] = "  ☐ ";
    int done = 0, n = 0, used = 0;
    if (l > 7 && !strncmp(p, "Tasks (", 7) && sscanf(p, "Tasks (%d of %d done)%n", &done, &n, &used) == 2 && used > 0 && (size_t)used <= l) {
        sbuf tail; sb_init(&tail);
        sb_put_clean(&tail, p + used, l - (size_t)used, SAN_KEEP_TAB);
        printf(C_BOLD "Tasks " C_RESET "(%s%d of %d done" C_RESET ")%s", n > 0 && done == n ? C_GREEN : C_BOLD, done, n, tail.data ? tail.data : "");
        sb_free(&tail);
        return;
    }
    struct { const char *mark; const char *mark_col, *text_col; } K[] = { { DONE, C_GREEN, C_DIM }, { DOING, C_ORANGE, C_BOLD }, { TODO, C_GRAY, "" } };
    for (int i = 0; i < 3; i++) {
        size_t ml = strlen(K[i].mark);
        if (l >= ml && !strncmp(p, K[i].mark, ml)) {
            sbuf body; sb_init(&body);
            sb_put_clean(&body, p + ml, l - ml, SAN_KEEP_TAB);
            printf("  %s%.*s" C_RESET " %s%s", K[i].mark_col, (int)(ml - 3), p + 2, K[i].text_col, body.data ? body.data : "");   /* (the caller ends the line with a reset) */
            sb_free(&body);
            return;
        }
    }
    sbuf raw; sb_init(&raw);
    sb_put_clean(&raw, p, l, SAN_KEEP_TAB);
    if (raw.len) fputs(raw.data, stdout);
    sb_free(&raw);
}
void print_task_lines(const char *text) {
    const char *p = text ? text : "";
    bool first = true;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t l = nl ? (size_t)(nl - p) : strlen(p);
        fputs(first ? "  ⎿  " : "     ", stdout);
        print_task_line(p, l);
        fputs(C_RESET "\n", stdout);
        first = false;
        if (!nl) break;
        p = nl + 1;
    }
}
void print_result_folded(const char *text, int preview_lines, const char *lead) {
    int total = count_lines(text);
    bool plain = !lead;
    if (plain) lead = "  ⎿  ";
    if (total < 2 && plain) { print_result_preview(text, preview_lines); return; }
    size_t n = strcspn(text, "\n");
    char count[48]; snprintf(count, sizeof count, TERM_FOLD_CLOSED " %d lines · ", total);
    int w = term_width() - plain_width(lead) - 1 - (int)strlen(count); if (w < 12) w = 12;   /* the ellipsis */
    size_t cut = utf8_cut(text, n, (size_t)w);   /* don't split UTF-8 */
    sbuf head; sb_init(&head);
    sb_printf(&head, "%s" C_DIM "%s", lead, count);
    for (size_t i = 0; i < cut; i++) sb_putc(&head, (unsigned char)text[i] < 32 || text[i] == 127 ? ' ' : text[i]);
    sb_printf(&head, "%s" C_RESET, cut < n ? "…" : "");
    bool folded = term_fold_begin(head.data);
    sb_free(&head);
    if (!folded) { if (!plain) printf("%s\n", lead); print_result_preview(text, preview_lines); return; }
    fold_body(text, total);
    term_fold_end();
}

#define AUTO_COMPACT_PCT 85   /* auto-compact once the last request used this much of num_ctx */
#define COMPACT_REQUEST_MAX 4000  /* bytes of the pending request kept when compacting mid-turn */
#define COMPACT_HINT_PCT 70   /* from here on the stats line suggests /compact */
static void print_stats(chat_stats *st) {
    if (!st->eval_tokens && !st->prompt_tokens) return;
    double tps = st->eval_seconds > 0 ? st->eval_tokens / st->eval_seconds : 0;
    printf(C_GRAY "  ↳ %d in · %d out · %.1f tok/s", st->prompt_tokens, st->eval_tokens, tps);
    if (st->prompt_seconds >= 1.0) printf(" · prefill %.1fs", st->prompt_seconds);   /* long = the prompt cache missed / cold model */
    if (st->think_chunks) { char tk[32]; fmt_tokens(st->think_chunks, tk, sizeof tk); printf(" · thought %.0fs (≈%s tok)", st->think_seconds, tk); }
    printf(" · %.1fs", st->total_seconds);
    if (g_cfg.num_ctx > 0) {
        int pct = (int)(100.0 * st->prompt_tokens / g_cfg.num_ctx);
        printf(" · ctx %d%%", pct);
        if (pct >= COMPACT_HINT_PCT && pct < AUTO_COMPACT_PCT) {   /* at AUTO_COMPACT_PCT it compacts by itself */
            if (g_model_max_ctx > g_cfg.num_ctx) printf(C_YELLOW " (near limit — /compact, or /ctx to enlarge: model supports %s)", fmt_ctx(g_model_max_ctx));
            else printf(C_YELLOW " (near limit — consider /compact)");
        }
    }
    printf(C_RESET "\n");
}

/* Once per model: ask /api/ps where it was loaded and warn when part of it sits in system
 * memory — the usual reason a local model crawls (too large a num_ctx or model for the GPU).
 * `verbose` also reports a fully-GPU model (for /status). */
static void check_model_placement(bool verbose) {
    if (model_hosted()) return;   /* a hosted model is not loaded here */
    if (!g_cfg.interactive || (g_placement_checked && !verbose)) return;
    /* a request is in flight and ollama.c's streaming callbacks are global: no second HTTP call */
    if (g_while_busy) { if (verbose) printf(C_BOLD "placement  " C_RESET C_DIM "(not checked while the model is working)" C_RESET "\n"); return; }
    g_placement_checked = true;
    double size, vram;
    if (ollama_model_placement(g_cfg.model, &size, &vram) != 0 || size <= 0) { if (verbose) printf(C_BOLD "placement  " C_RESET "(model not loaded)\n"); return; }
    if (vram >= size) { if (verbose) printf(C_BOLD "placement  " C_RESET "100%% in GPU memory (%.1f GB)\n", size / 1e9); return; }
    if (verbose) printf(C_BOLD "placement  " C_RESET);
    printf(C_YELLOW "⚠ model is only %d%% in GPU memory (%.1f of %.1f GB) — generation will be slow; try a smaller /ctx or a smaller model" C_RESET "\n",
           (int)(100.0 * vram / size + 0.5), vram / 1e9, size / 1e9);
}

/* short one-line summary of a tool call's main argument */
void tool_arg_summary(const char *name, cJSON *args, char *out, size_t n) {
    if (!n) return;
    out[0] = 0;
    const char *keys[] = { !strcmp(name, "grep") ? "pattern" : "command", "url", "query", "name", "path", "pattern", "question", NULL };
    const char *v = NULL;
    for (int i = 0; keys[i] && !v; i++) {
        cJSON *a = cJSON_GetObjectItemCaseSensitive(args, keys[i]);
        if (cJSON_IsString(a)) v = a->valuestring;
    }
    /* fit "● name(summary)" on one terminal line */
    int room = term_width() - (int)strlen(name) - 6; if (room < 20) room = 20;
    if ((size_t)room >= n) room = (int)n - 1;
    if (v) {
        size_t vl = strcspn(v, "\n");
        bool multi = v[vl] != 0;
        sbuf clean; sb_init(&clean);
        sb_put_clean(&clean, v, vl, SAN_KEEP_TAB);
        const char *cv = clean.data ? clean.data : "";
        size_t cl = clean.len;
        bool trunc = cl > (size_t)room;
        if (trunc || multi) {
            size_t max_pre = (size_t)room;
            if (max_pre + 4 > n) max_pre = n > 4 ? n - 4 : 0;   /* room for 3-byte "…" + NUL */
            if (trunc && max_pre > 0) max_pre--;
            size_t cut = utf8_cut(cv, cl, max_pre);
            memcpy(out, cv, cut);
            out[cut] = 0;
            if (cut + 4 <= n) memcpy(out + cut, "…", 4);
        } else {
            size_t cut = utf8_cut(cv, cl, (size_t)room);
            memcpy(out, cv, cut);
            out[cut] = 0;
        }
        sb_free(&clean);
    } else if (mcp_is_tool(name) && cJSON_IsObject(args) && args->child) {   /* a server's tool: its arguments, compact */
        char *j = cJSON_PrintUnformatted(args);
        if (j) {
            sbuf clean; sb_init(&clean);
            sb_put_clean(&clean, j, strlen(j), SAN_KEEP_TAB);
            size_t maxb = n > 1 ? n - 1 : 0;
            if (maxb > 80) maxb = 80;
            size_t cut = utf8_cut(clean.data ? clean.data : "", clean.len, maxb);
            if (cut) memcpy(out, clean.data, cut);
            out[cut] = 0;
            sb_free(&clean);
            free(j);
        }
    }
    if (!strcmp(name, "grep") && v) {
        cJSON *p = cJSON_GetObjectItemCaseSensitive(args, "path");
        if (cJSON_IsString(p)) {
            sbuf cp; sb_init(&cp);
            sb_put_clean(&cp, p->valuestring, strlen(p->valuestring), SAN_KEEP_TAB);
            size_t l = strlen(out);
            if (l < n - 1) snprintf(out + l, n - l, " in %s", cp.data ? cp.data : "");
            sb_free(&cp);
        }
    }
}

/* ---------- a tool result becomes a message ----------
 * The tools cap their own output (64 KB for read_file, 32 KB for bash), but a cap in bytes is
 * meaningless next to a small window: at num_ctx 8k a single full file read is the whole
 * context, and since Ollama trims an over-long prompt from the front, the result would push the
 * request that asked for it out of the prompt. So no one result may take more than
 * TOOL_RESULT_PCT of the window; the middle goes, both ends stay, and the note tells the model
 * how to get the rest. */
#define TOOL_RESULT_PCT 25
/* The result a tool call gets when it did not run because the request was interrupted (Esc or
 * Ctrl-C): the model has to know the call did not happen. */
static const char *TOOL_NOT_RUN =
    "not run: the user interrupted the work before this tool call started. The user's next message "
    "follows; call this tool again if it is still needed.";

const char *tool_call_id(cJSON *call) {
    cJSON *id = call ? cJSON_GetObjectItemCaseSensitive(call, "id") : NULL;
    return cJSON_IsString(id) && id->valuestring[0] ? id->valuestring : NULL;
}

static cJSON *tool_result_build(const char *name, const char *id, const char *res) {
    cJSON *tm = cJSON_CreateObject();
    cJSON_AddStringToObject(tm, "role", "tool");
    cJSON_AddStringToObject(tm, "tool_name", name);
    if (id && *id) cJSON_AddStringToObject(tm, "tool_call_id", id);   /* the Messages API matches a result to its call by this */
    size_t len = strlen(res);
    size_t cap = g_cfg.num_ctx > 0 ? (size_t)(g_cfg.num_ctx * (TOOL_RESULT_PCT / 100.0) * g_bytes_per_token) : 0;
    if (!cap || len <= cap) { cJSON_AddStringToObject(tm, "content", res); return tm; }
    if (name && !strcmp(name, "read_file")) tools_read_cache_drop_last();
    size_t head = utf8_cut(res, len, cap * 2 / 3), tail = cap - head;            /* UTF-8 boundaries */
    const char *t = res + len - tail;
    while (tail && ((unsigned char)*t & 0xC0) == 0x80) { t++; tail--; }
    sbuf b; sb_init(&b);
    sb_append(&b, res, head);
    sb_printf(&b, "\n\n[... %zu KB cut: this result alone would fill more than %d%% of the %s context window. "
                 "Ask for less — read_file offset/limit, a narrower grep, `| head` — if you need what is missing ...]\n\n",
              (len - head - tail) / 1024, TOOL_RESULT_PCT, fmt_ctx(g_cfg.num_ctx));
    sb_append(&b, t, tail);
    cJSON_AddStringToObject(tm, "content", b.data);
    sb_free(&b);
    printf("  ⎿  " C_GRAY "result trimmed to %zu KB: more than %d%% of the context window" C_RESET "\n", cap / 1024, TOOL_RESULT_PCT);
    return tm;
}

/* every result enters the conversation valid UTF-8: a command's output may be binary, and one bad byte
 * makes the next request body invalid JSON (see messages_repair in util.c) */
cJSON *tool_result_message(const char *name, const char *id, const char *res) {
    char *clean = utf8_fix(res);
    cJSON *tm = tool_result_build(name, id, clean);
    free(clean);
    return tm;
}

/* the name of a call as the model made it */
const char *call_name(cJSON *call) {
    cJSON *fn = call ? cJSON_GetObjectItemCaseSensitive(call, "function") : NULL;
    cJSON *nm = fn ? cJSON_GetObjectItemCaseSensitive(fn, "name") : NULL;
    return cJSON_IsString(nm) ? nm->valuestring : "?";
}
cJSON *call_args(cJSON *call, cJSON **parsed) {   /* the arguments object (parsed when the model sent a string) */
    cJSON *fn = call ? cJSON_GetObjectItemCaseSensitive(call, "function") : NULL;
    cJSON *args = fn ? cJSON_GetObjectItemCaseSensitive(fn, "arguments") : NULL;
    *parsed = cJSON_IsString(args) ? cJSON_Parse(args->valuestring) : NULL;
    return *parsed ? *parsed : args;
}

/* A reply's calls that the request stops before running: each still gets a result, so the
 * conversation stays well-formed (the server refuses a tool call without its result). */
static void answer_calls_unrun(cJSON *calls, const char *why) {
    cJSON *call;
    cJSON_ArrayForEach(call, calls) cJSON_AddItemToArray(g_messages, tool_result_message(call_name(call), tool_call_id(call), why));
}

/* tools to offer the model in the current mode (plan mode drops the mutating ones) */
static cJSON *tools_for_mode(void) {
    if (!g_model_tools || g_cfg.no_tools) return NULL;
    if (g_cfg.mode != MODE_PLAN) return g_tools;
    cJSON *arr = cJSON_CreateArray(), *t;
    cJSON_ArrayForEach(t, g_tools) {
        cJSON *fn = cJSON_GetObjectItemCaseSensitive(t, "function");
        cJSON *nm = fn ? cJSON_GetObjectItemCaseSensitive(fn, "name") : NULL;
        const char *name = cJSON_IsString(nm) ? nm->valuestring : "";
        if (!strcmp(name, "write_file") || !strcmp(name, "edit_file") || mcp_is_tool(name)) continue;   /* plan mode: a server's side effects are unknown */
        cJSON_AddItemReferenceToArray(arr, t);
    }
    return arr;
}

static void note_thinking_dropped(int n) {
    if (n <= 0) return;
    printf(C_GRAY "⋯ set aside %d thinking block%s from the earlier conversation — the request they were bound to has changed, so this one can continue" C_RESET "\n",
           n, n == 1 ? "" : "s");
}

/* FNV-1a over the system prompt and the tool list: the part of a thinking block's prefix that is
 * not the message history. A difference means every saved block would be refused. */
static uint64_t fnv_str(uint64_t h, const char *s) {
    if (!s) return h;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) { h ^= *p; h *= 1099511628211ULL; }
    return h;
}
static char *think_fingerprint(const char *sys, cJSON *tools) {
    uint64_t h = 14695981039346656037ULL;
    h = fnv_str(h, sys);
    h = fnv_str(h, "\n");
    char *t = tools ? cJSON_PrintUnformatted(tools) : NULL;
    h = fnv_str(h, t ? t : "");
    free(t);
    char buf[32]; snprintf(buf, sizeof buf, "%016llx", (unsigned long long)h);
    return xstrdup(buf);
}
/* `first_elided` is a tool result just rewritten (-1 when this call rewrote nothing). Thinking signed
 * over the old text, and every block after it, cannot be sent. A block that records its own prefix
 * (think_bind) is checked too, so an edit made on an earlier call is still caught. */
static void drop_edited_thinking(cJSON *msgs, int first_elided) {
    int cut = messages_thinking_cut(msgs);
    if (first_elided >= 0 && (cut < 0 || first_elided + 1 < cut)) cut = first_elided + 1;
    if (cut >= 0) note_thinking_dropped(messages_drop_thinking(msgs, cut));
}
static void guard_thinking(void) {
    if (!model_messages(g_cfg.model)) return;
    char *sys = build_system_prompt();
    cJSON *tools = tools_for_mode();
    char *fp = think_fingerprint(sys, tools);
    free(sys);
    if (tools && tools != g_tools) cJSON_Delete(tools);
    if (!g_think_fp || strcmp(g_think_fp, fp)) {
        note_thinking_dropped(messages_drop_thinking(g_messages, 0));
        free(g_think_fp); g_think_fp = fp;
    } else free(fp);
}

/* ---------- sub-agents (the `task` tool) ----------
 * A fresh, read-only agent loop: own message list, own short system prompt (plus the project
 * instructions), tools limited to read_file / list_dir / grep / bash, at most SUBAGENT_ITERS
 * tool rounds. Its streaming output is not shown; each tool call is echoed as one line and
 * the final report is previewed and returned to the parent as the tool result. */
/* ---------- sub-agents: the model they run on (/subagent) ----------
 * A sub-agent (task) runs on the model doing the work unless /subagent names another. That model's
 * capabilities are read once and kept, as the advisor's are; its effort is the one kept for that model. */
static model_info g_subagent_info;
static char *g_subagent_info_for = NULL;   /* the model g_subagent_info describes */
static char g_subagent_err[400];           /* why subagent_info() said no */

/* the model sub-agents run on when it is not the one doing the work, else NULL */
static const char *subagent_model(void) {
    return g_cfg.subagent && *g_cfg.subagent && !model_same(g_cfg.subagent, g_cfg.model) ? g_cfg.subagent : NULL;
}
/* what that model can be set to, asked of its server once. False: it cannot be used (g_subagent_err says why). */
static bool subagent_info_for(const char *m) {
    if (!m) return true;
    if (g_subagent_info_for && !strcmp(g_subagent_info_for, m)) return true;
    free(g_subagent_info_for); g_subagent_info_for = NULL;
    g_subagent_err[0] = 0;
    if (provider_find(m, NULL)) {
        int r = provider_model_info(m, &g_subagent_info, g_subagent_err, sizeof g_subagent_err);
        if (r < 0) return false;
        if (r > 0) return true;   /* not checked (unreachable): usable with what its provider's models take, and asked again next time */
    } else if (ollama_model_show(m, &g_subagent_info) != 0) {
        snprintf(g_subagent_err, sizeof g_subagent_err, "the server does not know a model '%s'", m);
        return false;
    }
    g_subagent_info_for = xstrdup(m);
    return true;
}
static bool subagent_info(void) { return subagent_info_for(subagent_model()); }

/* ---------- sub-agents: the log of each run (← on an empty prompt line) ----------
 * Every run keeps what it did as plain text: its task, each tool call and the head of its
 * result, the report. The live transcript shows the same lines as they come; this is what is
 * left when the turn is over, or to read a run that is still going. */
#define AGENTS_KEEP   16              /* runs the list keeps; a running one is never dropped */
#define AGENT_LOG_MAX (96 * 1024)     /* bytes of log kept per run (util.c agent_log_add) */
#define AGENT_RESULT_LINES 8          /* lines of a tool result the log keeps */
enum { AG_RUNNING, AG_DONE, AG_STOPPED, AG_FAILED };
typedef struct {
    int id;
    char *desc;
    char *name;           /* the agent file's name, or "general" */
    char *model;          /* the model the run was on, NULL = the model doing the work */
    int state, rounds;
    time_t started;
    long out_tokens;      /* generated tokens of this run (the ↓ on its row) */
    char activity[200];   /* what it is doing now, or did last */
    sbuf log;
} subagent_rec;
static subagent_rec *g_agents[AGENTS_KEEP];   /* oldest first */
static int g_agent_n = 0, g_agent_seq = 0;

static void agent_free(subagent_rec *r) { free(r->desc); free(r->name); free(r->model); sb_free(&r->log); free(r); }
static subagent_rec *agent_begin(const char *desc, const char *model, const char *name) {
    if (g_agent_n == AGENTS_KEEP) {
        int i = 0; while (i < g_agent_n && g_agents[i]->state == AG_RUNNING) i++;
        if (i == g_agent_n) return NULL;   /* (every one running: cannot happen, runs do not nest) */
        agent_free(g_agents[i]);
        memmove(g_agents + i, g_agents + i + 1, sizeof *g_agents * (size_t)(g_agent_n - i - 1));
        g_agent_n--;
    }
    subagent_rec *r = xmalloc(sizeof *r);
    memset(r, 0, sizeof *r);
    r->id = ++g_agent_seq; r->desc = xstrdup(desc ? desc : "");
    r->name = xstrdup(name && *name ? name : "general");
    r->model = model ? xstrdup(model) : NULL;
    r->state = AG_RUNNING; r->started = time(NULL); sb_init(&r->log);
    g_agents[g_agent_n++] = r;
    return r;
}
static void agent_say(subagent_rec *r, const char *text) { if (r && text) agent_log_add(&r->log, text, AGENT_LOG_MAX); }
static void agent_act(subagent_rec *r, const char *what) { if (r) snprintf(r->activity, sizeof r->activity, "%s", what); }
/* the head of a tool result, the way the transcript previews it, into the log */
static void agent_say_result(subagent_rec *r, const char *res) {
    if (!r || !res) return;
    int lines = 0; const char *p = res;
    while (*p) {
        const char *nl = strchr(p, '\n'); size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (lines == AGENT_RESULT_LINES) { agent_say(r, "    …\n"); break; }
        char line[204]; size_t cut = utf8_cut(p, len, 200);   /* not in the middle of a character */
        memcpy(line, p, cut); line[cut] = 0;
        agent_say(r, "    "); agent_say(r, line); agent_say(r, len > cut ? "…\n" : "\n");
        lines++;
        if (!nl) break;
        p = nl + 1;
    }
}
static const char *agent_state_word(const subagent_rec *r) {
    switch (r->state) {
    case AG_RUNNING: return "running";
    case AG_DONE:    return "done";
    case AG_STOPPED: return "stopped";
    default:         return "failed";
    }
}
/* ← on an empty prompt line: the sub-agents of this session, newest first, and the log of the one picked */
/* ---------- the strip: the running tasks, between the message box and the status bar ----------
 * One row each, newest first, as many as fit: ● main with the main agent's task progress, then each
 * running sub-agent (its name, the tool rounds it has used as a cyan bar, and how long it has run with
 * the tokens it generated; what it is doing is in its log and the ← list). What does not fit is a "show all" row, which opens the same list in a window that
 * scrolls. term.c keeps the selection; Enter on a task opens its log, Enter on "show all" the list. */
static int running_count(void) { int k = 0; for (int i = 0; i < g_agent_n; i++) if (g_agents[i]->state == AG_RUNNING) k++; return k; }
static const subagent_rec *running_at(int idx) {
    int k = 0;
    for (int i = g_agent_n - 1; i >= 0; i--) if (g_agents[i]->state == AG_RUNNING && k++ == idx) return g_agents[i];
    return NULL;
}
static int g_sl_rows, g_sl_shown;
static bool g_sl_main, g_sl_more;

static void one_line(char *dst, size_t n, const char *s) {
    size_t j = 0;
    if (!s) s = "";
    for (size_t i = 0; s[i] && j + 1 < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\n' || c == '\r' || c == '\t') { dst[j++] = ' '; continue; }
        if (c < 32 || c == 127) continue;
        dst[j++] = (char)c;
    }
    dst[j] = 0;
}
static void fmt_run(time_t started, char *out, size_t n) {
    long sec = (long)difftime(time(NULL), started);
    if (sec < 0) sec = 0;
    long h = sec / 3600, m = (sec % 3600) / 60, s = sec % 60;
    if (h > 0) snprintf(out, n, "%ldh %ldm %lds", h, m, s);
    else if (m > 0) snprintf(out, n, "%ldm %lds", m, s);
    else snprintf(out, n, "%lds", s);
}
static void todo_counts(int *done, int *total) {
    *done = *total = 0;
    cJSON *list = tools_todos_get();
    if (!list) return;
    cJSON *t;
    cJSON_ArrayForEach(t, list) {
        (*total)++;
        cJSON *st = cJSON_GetObjectItemCaseSensitive(t, "status");
        if (cJSON_IsString(st) && !strcmp(st->valuestring, "completed")) (*done)++;
    }
}
static int strip_name_w(bool with_main, int nagents) {
    int w = with_main ? 4 : 0;   /* "main" */
    for (int i = 0; i < nagents; i++) {
        const subagent_rec *r = running_at(i);
        int nw = r && r->name ? plain_width(r->name) : 0;
        if (nw > w) w = nw;
    }
    if (w > 22) w = 22;
    if (w < 1) w = 1;
    return w;
}
static void agent_right(const subagent_rec *r, int cols, char *dst, size_t n) {
    char el[32], tok[32];
    fmt_run(r->started, el, sizeof el);
    fmt_tokens(r->out_tokens, tok, sizeof tok);
    if (cols >= 100) snprintf(dst, n, "%s · ↓ %s tokens", el, tok);
    else snprintf(dst, n, "%s · ↓ %s", el, tok);
}
static void open_agent_log(const subagent_rec *r) {
    if (!r) return;
    char head[400];
    snprintf(head, sizeof head, "▾ sub-agent #%d %s · %s%s%s", r->id, r->desc, agent_state_word(r),
             r->model ? " · on " : "", r->model ? r->model : "");
    term_show_block(head, r->log.len ? r->log.data : "(nothing logged yet)\n");
}
static void main_row(char *out, size_t n, int cols, int name_w) {
    int done = 0, total = 0;
    todo_counts(&done, &total);   /* the main agent's own task list, when it kept one */
    strip_row(out, n, cols, STRIP_ROW_MAIN, "main", name_w, NULL, done, total, NULL);
}
/* a sub-agent's row: its tool rounds used of the SUBAGENT_ITERS it may take, as a cyan bar where its activity was (the
 * budget it has used, not how far its work is: one that reports at round 4 leaves at 4/25), the time and tokens at the right */
static void task_row(char *out, size_t n, int cols, int name_w, const subagent_rec *r) {
    char right[80], nm[80];
    one_line(nm, sizeof nm, r && r->name ? r->name : "general");
    int used = r ? r->rounds : 0;
    if (used < 0) used = 0;
    if (used > SUBAGENT_ITERS) used = SUBAGENT_ITERS;
    if (r) agent_right(r, cols, right, sizeof right); else right[0] = 0;
    strip_row_c(out, n, cols, STRIP_ROW_TASK, nm, name_w, NULL, used, SUBAGENT_ITERS, right, C_CYAN);
}
static void show_all_modal(void) {
    int n = running_count();
    if (n <= 0) return;
    int cols = term_modal_cols(), name_w = strip_name_w(true, n), rows = n + 1;
    char **lines = xmalloc(sizeof *lines * (size_t)rows);
    char line[2048];
    main_row(line, sizeof line, cols, name_w);
    lines[0] = xstrdup(line);
    for (int i = 0; i < n; i++) { task_row(line, sizeof line, cols, name_w, running_at(i)); lines[i + 1] = xstrdup(line); }
    int pick = term_scroll_modal("running tasks", (const char **)lines, rows, rows > 1 ? 1 : 0);
    for (int i = 0; i < rows; i++) free(lines[i]);
    free(lines);
    if (pick > 0) open_agent_log(running_at(pick - 1));
}
static int strip_lines(sbuf *o, int cols, int max) {
    int width = cols > 1 ? cols - 1 : 1;
    int total = running_count();
    int rows = 0, shown = 0; bool with_main = false, more = false;
    strip_layout(max, total, &rows, &shown, &with_main, &more);
    g_sl_rows = rows; g_sl_shown = shown; g_sl_main = with_main; g_sl_more = more;
    if (rows <= 0) return 0;
    int name_w = strip_name_w(with_main, total), at = 0;
    char line[2048];
    if (with_main) { main_row(line, sizeof line, width, name_w); sb_puts(o, line); at++; }
    for (int i = 0; i < shown; i++) {
        task_row(line, sizeof line, width, name_w, running_at(i));
        if (at) sb_putc(o, '\n');
        sb_puts(o, line);
        at++;
    }
    if (more) {
        char lab[64];
        snprintf(lab, sizeof lab, "show all · %d running", total);
        strip_row(line, sizeof line, width, STRIP_ROW_ALL, lab, 0, NULL, 0, 0, NULL);
        if (at) sb_putc(o, '\n');
        sb_puts(o, C_DIM);   /* no reset: that would clear the selected row's background */
        sb_puts(o, line);
    }
    return rows;
}
static void strip_open(int idx) {
    if (g_sl_more && idx == g_sl_rows - 1) { show_all_modal(); return; }
    int ai = idx - (g_sl_main ? 1 : 0);
    if (ai < 0 || ai >= g_sl_shown) return;   /* ● main has no log of its own */
    open_agent_log(running_at(ai));
}

static void agents_menu(void) {
    if (!g_agent_n) { printf(C_DIM "no sub-agents have run in this session yet" C_RESET "\n"); return; }
    int n = g_agent_n;
    const char **items = xmalloc(sizeof *items * (size_t)(n + 1)), **descs = xmalloc(sizeof *descs * (size_t)(n + 1));
    items[0] = "main agent"; descs[0] = "the conversation";
    for (int k = 1; k <= n; k++) {
        const subagent_rec *r = g_agents[n - k];
        char *label = xmalloc(64), *desc = xmalloc(320);
        snprintf(label, 64, "#%d %s", r->id, r->desc);
        if (r->state == AG_RUNNING) snprintf(desc, 320, "running · round %d · %s", r->rounds, r->activity);
        else snprintf(desc, 320, "%s · %d round%s", agent_state_word(r), r->rounds, r->rounds == 1 ? "" : "s");
        items[k] = label; descs[k] = desc;
    }
    int pick = term_select("sub-agents", items, descs, n + 1, -1);
    if (pick > 0) {
        const subagent_rec *r = g_agents[n - pick];
        char head[400];
        snprintf(head, sizeof head, "▾ sub-agent #%d %s · %s%s%s", r->id, r->desc, agent_state_word(r),
                 r->model ? " · on " : "", r->model ? r->model : "");
        term_show_block(head, r->log.len ? r->log.data : "(nothing logged yet)\n");
    }
    for (int k = 1; k <= n; k++) { free((char *)items[k]); free((char *)descs[k]); }
    free(items); free(descs);
}

/* ---------- sub-agents that write: each in a copy of the project (task with isolation=worktree) ----------
 * The working tree is snapshotted once per run of sub-agents (one task call, or a batch of them): the files as they are,
 * uncommitted and untracked ones included, in a commit made through a temporary index (worktree.c, as /goal does; the
 * user's index and HEAD are not touched). Each such sub-agent gets a detached git worktree of that commit under
 * <config>/worktrees/ID/K, made when it starts; its tool calls run in it one at a time on this thread (tools_enter_copy:
 * the working directory is the copy, write_file and edit_file refuse paths outside it and its .git, an absolute path
 * under the project is the same path in the copy, a question it asks names it). When it is done its copy is committed
 * through the git directory read when it was made, leaving out what the user's HEAD did not track and no tool call
 * wrote (a build's output), and the change from the snapshot is applied to the working tree, all or nothing, in the
 * order the model asked — checked first, each file checkpointed so /rewind undoes it. A change that does not fit any
 * more, or one of a sub-agent that failed or was stopped, or one made while the user switched to plan mode, is kept as
 * the branch corbie-sub/ID-K. A copy is removed once what it holds is applied or on a branch; one whose work could be
 * kept neither way stays where it is (a KEPT file marks its folder) and the result says where. The copies of a run that
 * was killed are swept by the next run (copies_sweep). Bash is the one escape (a command can name a path outside its
 * copy), as for /goal's candidates. */
typedef struct {
    char *top;              /* the repository's top folder (NULL: not taken yet, or not a repository) */
    char *prefix;           /* where the working directory is in it: "" or "sub/dir/" */
    char *base;             /* <config>/worktrees/ID: the copies' folder (symlinks resolved, as the working directory in a copy reads) */
    char id[64];
    char snap[WT_ID], tree[WT_ID];
    int state;              /* 0 not tried, 1 ready, -1 it could not be: why says why */
    bool kept;              /* a copy is left on disk: the folder is not removed */
    int lock;               /* the folder's LOCK, held while the run lives (fd + 1; 0: none): another session's sweep leaves it alone */
    char why[480];
} sub_copies;
typedef struct {
    char *dir, *root;       /* the worktree; where the sub-agent works in it (dir + prefix) */
    int k;
    bool made;              /* it is there */
    char gitdir[1024];      /* its git directory, read when it was made (its .git file is the sub-agent's to change) */
    const char *top;        /* the repository's top, which dir stands for (a path above the working folder is mapped too) */
    sbuf wrote;             /* the files its write_file and edit_file calls wrote, real paths, one per line */
    char who[80];           /* "sub-agent DESC", in front of its questions */
} sub_copy;

/* the copy whose tool call runs now: tools.c tells it what write_file and edit_file wrote */
static sub_copy *g_copy_cur = NULL;
static void copy_wrote(const char *path) {
    char real[PATH_MAX];
    if (!g_copy_cur || !realpath(path, real)) return;
    sb_puts(&g_copy_cur->wrote, real); sb_putc(&g_copy_cur->wrote, '\n');
}
/* wt_commit's question: is a file the user's HEAD did not track one the sub-agent wrote? (name: from the copy's top) */
static bool copy_keeps(const char *name, void *ctx) {
    sub_copy *c = ctx;
    sbuf a; sb_init(&a); sb_printf(&a, "%s/%s", c->dir, name);
    char real[PATH_MAX];
    bool keep = false;
    if (realpath(a.data, real) && c->wrote.data) {
        size_t rl = strlen(real);
        for (const char *q = c->wrote.data; (q = strstr(q, real)); q += rl)
            if ((q == c->wrote.data || q[-1] == '\n') && q[rl] == '\n') { keep = true; break; }
    }
    sb_free(&a);
    return keep;
}
/* The copies of runs that are over (killed, or the terminal closed): a run holds its folder's LOCK (flock) while it lives,
 * so a folder whose lock can be taken is no one's — whatever process or machine made it. Each copy in it is removed
 * through git (a copy of another repository fails, harmlessly), then the folder; one kept on purpose (KEPT) stays. */
static void copies_sweep(const char *folder, const char *top) {
    DIR *d = opendir(folder);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        sbuf p; sb_init(&p); sb_printf(&p, "%s/%s", folder, e->d_name);
        sbuf k; sb_init(&k); sb_printf(&k, "%s/KEPT", p.data);
        bool keep = is_file(k.data);
        sb_clear(&k); sb_printf(&k, "%s/LOCK", p.data);
        int fd = keep ? -1 : open(k.data, O_RDWR | O_CLOEXEC);
        if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0) {   /* no one's: removed while it is held, so no one starts in it meanwhile */
            DIR *cd = opendir(p.data);
            struct dirent *ce;
            while (cd && (ce = readdir(cd))) {
                if (ce->d_name[0] == '.') continue;
                sbuf c; sb_init(&c); sb_printf(&c, "%s/%s", p.data, ce->d_name);
                if (is_dir(c.data)) wt_remove(top, c.data);
                sb_free(&c);
            }
            if (cd) closedir(cd);
            sbuf c, o; sb_init(&c); sb_init(&o); bool intr = false;
            sb_puts(&c, "rm -rf "); sb_put_sh_quote(&c, p.data);
            tools_shell_hold(true);
            tools_shell_in(NULL, c.data, 300, &o, &intr, "cleaning up", "worktree");
            tools_shell_hold(false);
            sb_free(&c); sb_free(&o);
        }
        if (fd >= 0) close(fd);
        sb_free(&k); sb_free(&p);
    }
    closedir(d);
}
/* the snapshot the copies are made of, taken the first time one is wanted; false (and cs->why) when it cannot be */
static bool copies_ready(sub_copies *cs) {
    if (cs->state) return cs->state > 0;
    cs->state = -1;
    if (g_cfg.mode == MODE_PLAN) { snprintf(cs->why, sizeof cs->why, "plan mode is read-only: a sub-agent cannot change files now. Run it without isolation, or present your plan as text"); return false; }
    cs->top = wt_toplevel();
    if (!cs->top) { snprintf(cs->why, sizeof cs->why, "isolation=worktree needs a git repository, and %.120s is not in one. Run the task without isolation (read-only), or make the change yourself", g_cwd); return false; }
    cs->prefix = wt_prefix();
    if (wt_ignored(cs->top, cs->prefix)) { snprintf(cs->why, sizeof cs->why, "isolation=worktree: this folder is one the git repository at %.120s ignores, so a copy would hold nothing of it. Run the task without isolation, or make the change yourself", cs->top); return false; }
    char cfg[PATH_MAX];   /* the copies' folder as the working directory in one reads, so a path the prompt gives is the one getcwd() says */
    if (!realpath(config_dir(), cfg)) snprintf(cfg, sizeof cfg, "%s", config_dir());
    sbuf f; sb_init(&f); sb_printf(&f, "%s/worktrees", cfg);
    copies_sweep(f.data, cs->top);
    if (!wt_snapshot(cs->top, cs->tree, cs->snap)) { sb_free(&f); snprintf(cs->why, sizeof cs->why, "the working tree could not be snapshotted for a copy. Run the task without isolation, or make the change yourself"); return false; }
    static int seq = 0;
    snprintf(cs->id, sizeof cs->id, "%ld-%ld-%d", (long)time(NULL), (long)getpid(), ++seq);
    sb_printf(&f, "/%s", cs->id); cs->base = sb_detach(&f);
    mkdir_p(cs->base);
    sbuf l; sb_init(&l); sb_printf(&l, "%s/LOCK", cs->base);
    int fd = open(l.data, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    sb_free(&l);
    if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (fd >= 0) close(fd);
        snprintf(cs->why, sizeof cs->why, "the folder for the copies could not be made under %.200s. Run the task without isolation, or make the change yourself", cfg);
        return false;
    }
    cs->lock = fd + 1;
    cs->state = 1;
    return true;
}
/* where the copy of sub-agent k (1-based, the order the model asked) will be, so its prompt can say so before it is
 * made (copy_add); false with why in err when the snapshot cannot be taken */
static bool copy_plan(sub_copies *cs, int k, const char *desc, sub_copy *c, sbuf *err) {
    memset(c, 0, sizeof *c);
    if (!copies_ready(cs)) { sb_printf(err, "error: %s.", cs->why); return false; }
    sbuf d; sb_init(&d); sb_printf(&d, "%s/%d", cs->base, k);
    c->dir = sb_detach(&d);
    sbuf r; sb_init(&r); sb_puts(&r, c->dir);
    if (cs->prefix && *cs->prefix) { sb_putc(&r, '/'); sb_puts(&r, cs->prefix); while (r.len > 1 && r.data[r.len - 1] == '/') r.data[--r.len] = 0; }
    c->root = sb_detach(&r);
    c->k = k;
    c->top = cs->top;
    const char *dd = desc && *desc ? desc : "";
    size_t dl = strlen(dd), cut = utf8_cut(dd, dl, 60);
    snprintf(c->who, sizeof c->who, "sub-agent %.*s%s", (int)cut, dd, cut < dl ? "…" : "");
    return true;
}
static void copy_drop(sub_copy *c) { free(c->dir); free(c->root); c->dir = c->root = NULL; sb_free(&c->wrote); }
/* the planned copy, made now: a detached worktree of the snapshot; false with why in err (and the plan dropped) */
static bool copy_add(sub_copies *cs, sub_copy *c, sbuf *err) {
    if (c->made) return true;
    if (!wt_add(cs->top, c->dir, cs->snap)) {
        sb_puts(err, "error: the sub-agent's copy of the project (a git worktree) could not be made. Run the task without isolation, or make the change yourself.");
        copy_drop(c);
        return false;
    }
    c->made = true;
    if (!wt_gitdir(c->dir, c->gitdir, sizeof c->gitdir)) c->gitdir[0] = 0;
    if (!is_dir(c->root)) mkdir_p(c->root);   /* a working directory git has no file in */
    return true;
}
/* the names of a list (one per line) as "a, b, c" */
static void names_joined(const char *names, sbuf *out) {
    for (const char *q = names; q && *q; ) {
        const char *e = strchr(q, '\n'); size_t len = e ? (size_t)(e - q) : strlen(q);
        if (len) { if (out->len) sb_puts(out, ", "); sb_append(out, q, len); }
        if (!e) break;
        q = e + 1;
    }
}
/* A sub-agent's copy when it is done: what it changed, applied to the working tree when it fits — unless held says why
 * not (it did not finish, the user stopped it) or plan mode is on now — else kept as a branch. The copy is removed once
 * its work is applied or on a branch, and left where it is otherwise. What came of it is appended to note, for its task
 * result. */
static void copy_merge(sub_copies *cs, sub_copy *c, const char *held, sbuf *note) {
    if (!c->dir) return;
    if (!c->made) { copy_drop(c); return; }   /* never started: nothing to collect */
    if (!held && g_cfg.mode == MODE_PLAN) held = "plan mode is on now, so nothing was applied";
    char commit[WT_ID] = "", all[WT_ID] = "";
    sbuf names, left; sb_init(&names); sb_init(&left);
    int n = wt_commit(c->dir, c->gitdir[0] ? c->gitdir : NULL, cs->snap, copy_keeps, c, &left, all, commit) ? wt_changed(cs->top, cs->snap, commit, &names) : -1;
    char branch[128]; snprintf(branch, sizeof branch, "corbie-sub/%s-%d", cs->id, c->k);
    bool safe = n == 0;   /* what the copy holds is applied, or on a branch, or nothing: it may go */
    bool all_kept = true;   /* the whole copy, what was left out included, is on a branch when anything was left out */
    char branch_all[160] = "";
    if (left.len && all[0]) { snprintf(branch_all, sizeof branch_all, "%s-all", branch); all_kept = wt_branch(cs->top, branch_all, all); }
    if (n < 0) sb_puts(note, "\n\n[its copy: what it changed could not be collected; nothing was applied");
    else if (n == 0) sb_puts(note, "\n\n[its copy: no file was changed");
    else {
        sbuf list; sb_init(&list);
        names_joined(names.data, &list);
        sbuf why; sb_init(&why);
        bool applied = false;
        if (!held && wt_apply_check(cs->top, cs->snap, commit, &why)) {
            for (char *q = names.data; q && *q; ) {   /* each file is saved first, so /rewind undoes it */
                char *e = strchr(q, '\n'); size_t len = e ? (size_t)(e - q) : strlen(q);
                if (len) { sbuf a; sb_init(&a); sb_printf(&a, "%s/%.*s", cs->top, (int)len, q); tools_checkpoint_path(a.data); sb_free(&a); }
                if (!e) break;
                q = e + 1;
            }
            sb_clear(&why);
            applied = wt_apply(cs->top, cs->snap, commit, &why);
        }
        if (applied) { safe = true; sb_printf(note, "\n\n[its changes are applied to the working tree (uncommitted): %d file%s — %s", n, n == 1 ? "" : "s", list.data); }
        else {
            safe = wt_branch(cs->top, branch, commit);
            sb_printf(note, "\n\n[its changes (%d file%s — %s): %s", n, n == 1 ? "" : "s", list.data, held ? held : "they no longer fit the working tree, so nothing was applied");
            if (why.len) { char *w = xstrdup(why.data); for (char *x = w; *x; x++) if (*x == '\n') *x = ' '; sb_printf(note, " (git: %.300s)", w); free(w); }
            if (safe) sb_printf(note, "; they are kept as the branch %s, on a snapshot of the working tree (git diff %.12s %s shows them)", branch, cs->snap, branch);
            else sb_puts(note, "; the branch to keep them could not be made");
        }
        sb_free(&why); sb_free(&list);
    }
    if (left.len) {   /* build output and the like: not the sub-agent's change */
        sbuf l; sb_init(&l); names_joined(left.data, &l);
        sb_printf(note, ". Left out, as new files no write_file or edit_file wrote (a build's output): %.600s%s", l.data, l.len > 600 ? "…" : "");
        if (all_kept && branch_all[0]) sb_printf(note, "; the copy with them is the branch %s", branch_all);
        sb_free(&l);
    }
    if (!all_kept) safe = false;
    if (safe) wt_remove(cs->top, c->dir);
    else {   /* the only place its work is: it stays, and the sweep of a later run leaves it alone */
        cs->kept = true;
        sbuf k; sb_init(&k); sb_printf(&k, "%s/KEPT", cs->base);
        write_whole_file(k.data, "a sub-agent's copy whose changes could not be applied or kept as a branch\n", 75);
        sb_free(&k);
        sb_printf(note, "; its copy is left at %s", c->dir);
    }
    sb_puts(note, "]");
    sb_free(&names); sb_free(&left);
    copy_drop(c);
}
/* the run is over: its folder, and git's record of the copies, go — unless a copy was left in it */
static void copies_end(sub_copies *cs) {
    if (cs->base && !cs->kept) {
        sbuf c, o; sb_init(&c); sb_init(&o); bool intr = false;
        sb_puts(&c, "rm -rf "); sb_put_sh_quote(&c, cs->base);
        tools_shell_hold(true);
        tools_shell_in(NULL, c.data, 120, &o, &intr, "cleaning up", "worktree");
        tools_shell_hold(false);
        sb_free(&c); sb_free(&o);
    }
    if (cs->lock) close(cs->lock - 1);   /* (each copy was removed by git itself: nothing to prune, and a prune would touch the user's own worktrees too) */
    free(cs->top); free(cs->prefix); free(cs->base);
    memset(cs, 0, sizeof *cs);
}
/* The isolation a task asks for (its argument, its agent file's key): 1 a copy, 0 none, -1 not understood or not
 * possible (err says). *from_file: only the agent file asked for it, so the task cannot turn it off. */
static int subagent_isolation(const char *arg, const agent_t *ag, bool *from_file, sbuf *err) {
    int iso = task_isolation(arg, ag ? ag->isolation : NULL);
    *from_file = iso == 1 && task_isolation(arg, NULL) != 1;
    if (iso < 0) sb_printf(err, "error: isolation is \"worktree\" (the sub-agent changes files in a copy of its own) or left out (it only reads); not \"%s\"%s.",
                           arg && *arg && strcasecmp(arg, "worktree") && strcasecmp(arg, "none") ? arg : ag && ag->isolation ? ag->isolation : "",
                           !(arg && *arg && strcasecmp(arg, "worktree") && strcasecmp(arg, "none")) && ag ? " (in its agent file)" : "");
    else if (iso == 1 && ag && !agent_allows(ag, "write_file") && !agent_allows(ag, "edit_file")) {
        sb_printf(err, "error: sub-agent %s works in a copy to change files, but its file gives it neither write_file nor edit_file (its tools: %s). Fix its file, or run a general sub-agent.", ag->name, ag->tools);
        iso = -1;
    }
    return iso;
}
/* a copy could not be had: say so, and why the task cannot simply run without it when its agent file asks for it */
static void copy_unavailable(const agent_t *ag, bool from_file, sbuf *err) {
    if (from_file && ag) sb_printf(err, " (sub-agent %s always works in a copy: its file says isolation: worktree; it cannot run here — use a general sub-agent to read, or do the work yourself)", ag->name);
}

static int run_subagent_as(const char *description, const char *prompt, const agent_t *ag, const char *model, const char *skills_text, int iso, sbuf *out);
/* task: a general sub-agent, or the one a file names (agents.c): its tools and role, and its model when it names one. The
 * model is a parameter of the run, not a setting: /subagent and the config are not touched. */
/* the agent a task names (none: a general sub-agent): 0 when it may run, else 1 with what went wrong in out */
static int subagent_resolve(const char *agent_name, const agent_t **ag_out, sbuf *out) {
    const agent_t *ag = NULL;
    *ag_out = NULL;
    if (agent_name && *agent_name) {
        ag = agent_find(agent_name);
        if (!ag) {
            sb_printf(out, "error: no sub-agent named %s. The ones defined for this project:", agent_name);
            for (int k = 0; k < agents_count(); k++) sb_printf(out, " %s", agent_get(k)->name);
            if (!agents_count()) sb_puts(out, " none");
            sb_puts(out, ". Start one of these, or do the task yourself.");
            return 1;
        }
        if (!agent_has_usable_tools(ag)) {
            sb_printf(out, "error: sub-agent %s has no tools a sub-agent can use (its tools: %s). Fix its file, or do the task yourself.", ag->name, ag->tools);
            return 1;
        }
    }
    *ag_out = ag;
    return 0;
}
/* The skills a sub-agent is given: the ones its agent file names and the ones the task names, each once, their full text
 * (skill_expand, no arguments: the task is the prompt) cut to a size, in text for the sub-agent's system prompt. 0 when
 * there is nothing wrong; else 1, with what went wrong in err (a skill that is not there: the task does not run). */
#define SUBAGENT_SKILLS_MAX 6               /* skills one sub-agent may be given */
#define SUBAGENT_SKILL_BYTES (16 * 1024)    /* of each one's text */
static int subagent_skills(const agent_t *ag, const char *asked, sbuf *text, sbuf *err) {
    sbuf names; sb_init(&names);
    if (ag && ag->skills) sb_printf(&names, "%s", ag->skills);
    if (asked && *asked) sb_printf(&names, "%s%s", names.len ? "," : "", asked);
    const skill_t *got[SUBAGENT_SKILLS_MAX]; int ng = 0;
    sbuf missing; sb_init(&missing);
    bool too_many = false;
    for (const char *p = names.data ? names.data : ""; *p; ) {
        while (*p == ',' || *p == ' ' || *p == '\t' || *p == '\n') p++;
        const char *e = p; while (*e && *e != ',' && *e != ' ' && *e != '\t' && *e != '\n') e++;
        if (e > p) {
            char *nm = xstrndup(p, (size_t)(e - p));
            const skill_t *sk = skill_find(nm);
            if (!sk) sb_printf(&missing, "%s/%s", missing.len ? ", /" : "", *nm == '/' ? nm + 1 : nm);
            else {
                bool dup = false; for (int i = 0; i < ng; i++) if (got[i] == sk) dup = true;
                if (!dup) { if (ng < SUBAGENT_SKILLS_MAX) got[ng++] = sk; else too_many = true; }
            }
            free(nm);
        }
        p = e;
    }
    int rc = 0;
    if (missing.len || too_many) {
        if (missing.len) sb_printf(err, "error: no skill named %s. The skills there are:", missing.data);
        else sb_printf(err, "error: a sub-agent can be given at most %d skills.", SUBAGENT_SKILLS_MAX);
        if (missing.len) { for (int i = 0; i < skills_count(); i++) sb_printf(err, " /%s", skill_get(i)->name); if (!skills_count()) sb_puts(err, " none"); }
        sb_puts(err, missing.len ? ". Name one of these, or run the task without it." : " Give it fewer.");
        rc = 1;
    } else if (ng) {
        sb_puts(text, "\n\nSkills you were given: follow them for this task, as the instructions of the user who set it up.\n");
        for (int i = 0; i < ng; i++) {
            char *x = skill_expand(got[i], "");
            size_t xl = strlen(x);
            if (xl > SUBAGENT_SKILL_BYTES) { x[utf8_cut(x, xl, SUBAGENT_SKILL_BYTES)] = 0; sb_puts(text, x); sb_printf(text, "\n[the skill /%s is cut here: read %s for the rest]\n", got[i]->name, got[i]->path); }
            else sb_printf(text, "%s\n", x);
            free(x);
        }
    }
    sb_free(&names); sb_free(&missing);
    return rc;
}
static int run_subagent(const task_req *t, sbuf *out) {
    const agent_t *ag = NULL;
    if (subagent_resolve(t->agent, &ag, out)) return 1;
    bool from_file = false;
    int iso = subagent_isolation(t->isolation, ag, &from_file, out);
    if (iso < 0) return 1;
    if (iso && from_file) iso = 2;
    sbuf st; sb_init(&st);
    if (subagent_skills(ag, t->skills, &st, out)) { sb_free(&st); return 1; }
    int rc = run_subagent_as(t->description, t->prompt, ag, ag ? agent_model_override(ag) : NULL, st.data, iso, out);
    sb_free(&st);
    return rc;
}
static bool tool_offered(cJSON *tools, const char *name) {
    cJSON *t;
    cJSON_ArrayForEach(t, tools) {
        cJSON *fn = cJSON_GetObjectItemCaseSensitive(t, "function");
        cJSON *nm = fn ? cJSON_GetObjectItemCaseSensitive(fn, "name") : NULL;
        if (cJSON_IsString(nm) && !strcmp(nm->valuestring, name)) return true;
    }
    return false;
}
/* the tool calls of one sub-agent reply, run on this thread; each result is appended to msgs in the order asked.
 * offered: the tools this sub-agent was given; a call to any other is answered with an error, not run.
 * quiet: print nothing (a batch of sub-agents runs at once and prints its results when it ends).
 * copy: the copy of the project it works in (isolation=worktree; NULL: it only reads): each call runs in it. */
static void subagent_calls(subagent_rec *rec, cJSON *msgs, cJSON *calls, cJSON *offered, bool quiet, sub_copy *copy) {
    cJSON *call;
    cJSON_ArrayForEach(call, calls) {
        const char *name = call_name(call);
        cJSON *parsed = NULL;
        cJSON *args = call_args(call, &parsed);
        char summ[160]; tool_arg_summary(name, args, summ, sizeof summ);
        if (!quiet) printf("    " C_DIM "⎿ %s%s%s%s" C_RESET "\n", name, summ[0] ? "(" : "", summ, summ[0] ? ")" : "");
        agent_say(rec, "› "); agent_say(rec, name); agent_say(rec, summ[0] ? "(" : ""); agent_say(rec, summ); agent_say(rec, summ[0] ? ")\n" : "\n");
        char act[200]; snprintf(act, sizeof act, "%s%s%s%s", name, summ[0] ? "(" : "", summ, summ[0] ? ")" : "");
        agent_act(rec, act);
        sbuf o; sb_init(&o);
        g_session.tool_calls++;
        tool_status ts;
        bool writes = !strcmp(name, "write_file") || !strcmp(name, "edit_file");
        if (!strcmp(name, "task") || (writes && !copy)) { sb_printf(&o, "error: %s is not available to a sub-agent (read-only)", name); ts = TOOL_ERROR; }
        else if (!strcmp(name, "advisor")) { sb_puts(&o, "error: the advisor is not available to a sub-agent (it would be shown the wrong conversation); report what you found"); ts = TOOL_ERROR; }
        else if (!tool_offered(offered, name)) { sb_printf(&o, "error: %s is not available to this sub-agent", name); ts = TOOL_ERROR; }
        else if (copy && !tools_enter_copy(copy->root, g_cwd, copy->top, copy->dir, copy->who, quiet)) { sb_puts(&o, "error: the sub-agent's copy of the project cannot be entered; report what you have"); ts = TOOL_ERROR; }
        else {
            if (copy) { g_copy_cur = copy; tools_copy_wrote = copy_wrote; }
            bool prev_rf = tools_read_cache_enable(false);
            ts = tools_execute(name, args, &o);
            tools_read_cache_enable(prev_rf);
            if (copy) { tools_leave(); g_copy_cur = NULL; tools_copy_wrote = NULL; }
        }   /* one call at a time in the copy: the strip, the bar and the session see the real directory between them */
        (void)ts;
        agent_say_result(rec, o.data);
        cJSON_AddItemToArray(msgs, tool_result_message(name, tool_call_id(call), o.data ? o.data : ""));
        sb_free(&o);
        if (parsed) cJSON_Delete(parsed);
    }
}

/* a sub-agent's conversation (its system prompt and the task) and the tools it may call: the same for a run on its own
 * and for a run of several at once. *sp_bytes_out is the size of the system prompt in it, which the window is kept inside. */
static void subagent_setup(const agent_t *ag, const char *prompt, const char *skills_text, const char *root, cJSON **msgs_out, cJSON **tools_out, size_t *sp_bytes_out) {
    cJSON *msgs = cJSON_CreateArray();
    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "role", "system");
    cJSON *tools = cJSON_CreateArray(), *t;
    cJSON_ArrayForEach(t, g_tools) {
        cJSON *fn = cJSON_GetObjectItemCaseSensitive(t, "function");
        cJSON *nm = fn ? cJSON_GetObjectItemCaseSensitive(fn, "name") : NULL;
        const char *name = cJSON_IsString(nm) ? nm->valuestring : "";
        if ((!strcmp(name, "read_file") || !strcmp(name, "list_dir") || !strcmp(name, "grep") || !strcmp(name, "bash") ||
            !strcmp(name, "code_outline") || !strcmp(name, "code_search") || !strcmp(name, "code_symbol") ||
            !strcmp(name, "web_fetch") || !strcmp(name, "web_search") ||
            (root && (!strcmp(name, "write_file") || !strcmp(name, "edit_file")))) && (!ag || agent_allows(ag, name))) cJSON_AddItemReferenceToArray(tools, t);
    }
    sbuf have; sb_init(&have);   /* the tools it was given, as the prompt names them: an agent file may leave some out */
    { const char *nms[16]; int nn = 0;
      cJSON_ArrayForEach(t, tools) {
          cJSON *fn = cJSON_GetObjectItemCaseSensitive(t, "function"), *nm = fn ? cJSON_GetObjectItemCaseSensitive(fn, "name") : NULL;
          if (cJSON_IsString(nm) && strncmp(nm->valuestring, "web_", 4) && nn < 16) nms[nn++] = nm->valuestring;
      }
      for (int k = 0; k < nn; k++) sb_printf(&have, "%s%s", k == 0 ? "" : k == nn - 1 ? " and " : ", ", nms[k]); }
    sbuf sp; sb_init(&sp);
    if (root) sb_printf(&sp, "You are a sub-agent of Corbie Nest (corbienest), a terminal coding agent. The main agent delegated one self-contained change to you.\n"
                   "You work in a copy of the user's project: a git worktree made for you from their files as they are now (uncommitted changes included; files git ignores, such as build output and installed dependencies, are not there).\n"
                   "Working directory: %s — it stands for %s: a path there is the same path here. Use relative paths.\n"
                   "You have %s%s (bash runs in this copy only: builds and tests are fine here, changing anything outside it is not; no interactive programs)%s. "
                   "Make the whole change the task asks for, and check it (build, run the tests) where that is possible in this copy. "
                   "When you report, what you changed here is applied to the user's working tree — all of it, or, when it no longer fits there, none, kept as a git branch; files git ignores are not carried over, and neither is a new file that a command made (build output): create new files with write_file. Do not commit; the copy is collected for you. "
                   "Batch independent calls: when you need several reads or searches that do not depend on each other's results, request them all in one reply rather than one per turn. "
                   "Finish with ONE final message: what you changed, file by file, and how you checked it — the main agent sees only that final message, nothing else you did. "
                   "Do not ask questions; make reasonable assumptions and state them.",
                   root, g_cwd, have.data ? have.data : "read_file", strstr(have.data ? have.data : "", "write_file") || strstr(have.data ? have.data : "", "edit_file") ? "" : " (no write_file or edit_file: report the change you would make)",
                   g_cfg.web ? ", and web_search/web_fetch for the documentation of external projects" : "");
    else sb_printf(&sp, "You are a sub-agent of Corbie Nest (corbienest), a terminal coding agent. The main agent delegated one self-contained task to you.\n"
                   "Working directory: %s\n"
                   "You have read-only tools: read_file, list_dir, grep, bash (for read-only shell commands such as git log, find, wc; do not modify files, do not run interactive programs)%s. "
                   "Batch independent calls: when you need several reads, searches or fetches that do not depend on each other's results, request them all in one reply rather than one per turn. "
                   "Do the research thoroughly, then finish with ONE final message: a clear, complete report with concrete file paths, line numbers and code snippets where useful — "
                   "the main agent sees only that final message, nothing else you did. Do not ask questions; make reasonable assumptions and state them.",
                   g_cwd,
                   g_cfg.web ? " and web_search/web_fetch for the documentation of external projects" : "");
    if (ag) sb_printf(&sp, "\n\nYour role (from %s):\n%s", ag->path, ag->body);
    if (skills_text) sb_puts(&sp, skills_text);
    if (g_project_instructions) sb_puts(&sp, g_project_instructions);
    *sp_bytes_out = sp.len;
    sb_free(&have);
    cJSON_AddStringToObject(sys, "content", sp.data); sb_free(&sp);
    cJSON_AddItemToArray(msgs, sys);
    cJSON *u = cJSON_CreateObject(); cJSON_AddStringToObject(u, "role", "user"); cJSON_AddStringToObject(u, "content", prompt);
    cJSON_AddItemToArray(msgs, u);
    *msgs_out = msgs;
    *tools_out = tools;
}

/* Shared context-hygiene check for sub-agents and orchestrate workers. */
void maybe_elide_worker(cJSON *msgs, size_t sp_bytes, int round_first) {
    if (round_first > 0 && g_cfg.num_ctx > 0 &&
        (double)(sp_bytes + tools_bytes() + conv_bytes(msgs)) / g_bytes_per_token > g_cfg.num_ctx * (ELIDE_PCT / 100.0)) {
        int first = -1;
        elide_tool_results(msgs, round_first, &first);
        drop_edited_thinking(msgs, first);
    }
}

static int run_subagent_as(const char *description, const char *prompt, const agent_t *ag, const char *model, const char *skills_text, int iso, sbuf *out) {   /* iso: 1 in a copy, 2 the same because its agent file says so */
    if (ag) printf("  " C_CYAN "⤷ sub-agent %s" C_RESET " " C_BOLD "%s" C_RESET "\n", ag->name, description);
    else printf("  " C_CYAN "⤷ sub-agent" C_RESET " " C_BOLD "%s" C_RESET "\n", description);
    const char *sm = model ? (model_same(model, g_cfg.model) ? NULL : model) : subagent_model();
    subagent_rec *rec = agent_begin(description, sm, ag ? ag->name : NULL);
    agent_say(rec, "task: "); agent_say(rec, prompt); agent_say(rec, "\n");
    if (sm) {
        if (!subagent_info_for(sm)) {
            sb_printf(out, "error: the sub-agents' model %s cannot be used: %s. Do the task with the tools yourself, or say what is missing.", sm, g_subagent_err);
            agent_say(rec, out->data); if (rec) rec->state = AG_FAILED;
            printf("    " C_RED "⎿ %s" C_RESET "\n", out->data);
            return 1;
        }
        printf(C_DIM "    on %s (/subagent)" C_RESET "\n", sm);
    }
    sub_copies cs; memset(&cs, 0, sizeof cs);
    sub_copy copy; memset(&copy, 0, sizeof copy);
    if (iso) {   /* it writes: in a copy of the project of its own, made now */
        if (!copy_plan(&cs, 1, description, &copy, out) || !copy_add(&cs, &copy, out)) {
            copy_unavailable(ag, iso == 2, out);
            agent_say(rec, out->data); if (rec) rec->state = AG_FAILED;
            printf("    " C_RED "⎿ %s" C_RESET "\n", out->data);
            copies_end(&cs);
            return 1;
        }
        printf(C_DIM "    in a copy of the project (a git worktree): its changes are applied when it reports" C_RESET "\n");
        agent_say(rec, "works in a copy: "); agent_say(rec, copy.root); agent_say(rec, "\n");
    }
    cJSON *msgs = NULL, *tools = NULL;
    size_t sp_bytes = 0;
    subagent_setup(ag, prompt, skills_text, iso ? copy.root : NULL, &msgs, &tools, &sp_bytes);
    int rc = 1, tool_rounds = 0, round_first = -1;
    bool interrupted = false;     /* the user stopped it (Esc / Ctrl-C) */
    const char *final = NULL;
    for (int iter = 0; iter <= SUBAGENT_ITERS; iter++) {
        /* the sub-agent has its own conversation and up to SUBAGENT_ITERS rounds of results in
         * it: keep it inside the window the same way, on bytes (nothing here is measured) */
        maybe_elide_worker(msgs, sp_bytes, round_first);
        chat_stats st; bool aborted = false;
        if (rec) rec->rounds = tool_rounds + 1;
        agent_act(rec, "waiting for the model");
        char label[48]; snprintf(label, sizeof label, "sub-agent · round %d", tool_rounds + 1);
        ollama_quiet = true; ollama_call.busy = label;
        ollama_call.followup = iter > 0;   /* think=auto: think about the task once, not after every tool result */
        if (sm) { ollama_call.model = sm; ollama_call.info = &g_subagent_info; }
        cJSON *reply = model_chat(msgs, g_model_tools ? tools : NULL, &st, &aborted);
        ollama_call_reset(); ollama_quiet = false;
        account_as(sm ? sm : g_cfg.model, &st);   /* its own model's tokens: /usage prices them as that model's */
        if (rec) rec->out_tokens += st.eval_tokens;
        term_status_refresh();
        if (!reply) { sb_puts(out, aborted ? "error: sub-agent interrupted by the user" : "error: sub-agent model call failed"); interrupted = aborted; break; }
        cJSON_AddItemToArray(msgs, reply);
        messages_note_thinking(msgs, cJSON_GetArraySize(msgs) - 1);
        cJSON *calls = cJSON_GetObjectItemCaseSensitive(reply, "tool_calls");
        cJSON *content = cJSON_GetObjectItemCaseSensitive(reply, "content");
        if (aborted) { sb_puts(out, "error: sub-agent interrupted by the user"); interrupted = true; break; }
        if (!calls || cJSON_GetArraySize(calls) == 0) { final = cJSON_IsString(content) ? content->valuestring : ""; rc = 0; break; }
        if (iter == SUBAGENT_ITERS) { sb_printf(out, "error: sub-agent stopped after %d tool rounds without a report", SUBAGENT_ITERS); if (cJSON_IsString(content) && content->valuestring[0]) sb_printf(out, "\nIts last message:\n%s", content->valuestring); break; }
        round_first = cJSON_GetArraySize(msgs);
        subagent_calls(rec, msgs, calls, tools, false, iso ? &copy : NULL);
        tool_rounds++;
        if (term_poll_interrupt()) { sb_puts(out, "error: sub-agent interrupted by the user"); interrupted = true; break; }
    }
    if (rc == 0) {
        sb_printf(out, "%s", final && *final ? final : "(the sub-agent returned an empty report)");
        printf("    " C_DIM "⎿ report after %d tool round%s:" C_RESET "\n", tool_rounds, tool_rounds == 1 ? "" : "s");
        print_result_preview(final && *final ? final : "(empty)", 8);
    } else printf("    " C_RED "⎿ %s" C_RESET "\n", out->data ? out->data : "sub-agent failed");
    if (iso) {   /* what it changed: applied when it reported, else kept as a branch; the copy goes */
        sbuf note; sb_init(&note);
        copy_merge(&cs, &copy, rc == 0 && !interrupted ? NULL : interrupted ? "the user stopped it, so nothing was applied" : "it did not finish, so nothing was applied", &note);
        copies_end(&cs);
        if (note.len) { sb_puts(out, note.data); printf("    " C_DIM "⎿ %s" C_RESET "\n", note.data + 2); }
        sb_free(&note);
    }
    if (rec) {
        rec->state = interrupted ? AG_STOPPED : rc == 0 ? AG_DONE : AG_FAILED;
        agent_say(rec, rc == 0 ? "report:\n" : "result:\n");
        agent_say(rec, out->data ? out->data : "");
        agent_say(rec, "\n");
        rec->activity[0] = 0;
    }
    cJSON_Delete(tools);
    cJSON_Delete(msgs);
    return rc;
}

/* ---------- parallel sub-agents (/effort parallel on) ----------
 * A reply whose calls are all task calls, on local models, runs its sub-agents at the same time: each
 * sub-agent's model call goes out on a thread of its own (http_job, as /orchestrate's workers do) and the
 * main thread does everything else — it starts the calls, runs their tools (subagent_calls, quiet), reads the
 * answers and keeps the strip's rows. Nothing else prints while the batch runs; each report is printed when
 * the batch ends, in the order the model asked, and every call gets its result. Up to parallel_slots() run at
 * once (/effort parallel: 2 to 8 by the size of the reply, or a number the user fixed). The model may be a local one (Ollama's /api/chat) or an Anthropic one (a non-streamed Messages call, as
 * the workers of /goal make; not gzipped, so a refused body has no restart to keep). A reply that mixes tools,
 * or whose calls are on different models, runs one sub-agent after another (run_subagent). */
enum { SR_WAITING, SR_RUNNING, SR_DONE };
typedef struct {
    int state;
    int rc;                 /* 0: out is the report; else out says why it did not run or failed */
    sbuf out;               /* the task call's result */
    char desc[120];         /* the task's description, for its header */
    subagent_rec *rec;      /* its row in the strip and its log */
    const agent_t *ag;
    const char *sm;         /* the model its calls go to (NULL: the main model) */
    const provider_def *prov;   /* the hosted provider of that model (a Messages call), NULL for Ollama */
    cJSON *msgs, *tools;
    size_t sp_bytes;
    int iter, tool_rounds, round_first;
    http_job *job;
    bool interrupted;
    sub_copies *cs;         /* the batch's copies (isolation=worktree), and this one's: dir NULL when it only reads */
    sub_copy copy;
} sub_run;

static bool same_model(const char *a, const char *b) { return (!a && !b) || (a && b && !strcmp(a, b)); }
static const char *arg_str(cJSON *args, const char *key) {
    cJSON *v = args ? cJSON_GetObjectItemCaseSensitive(args, key) : NULL;
    return cJSON_IsString(v) ? v->valuestring : NULL;
}
/* the model a task's sub-agent runs on: the same rule as run_subagent_as (NULL: the main model) */
static const char *batch_model_of(const agent_t *ag) {
    const char *model = ag ? agent_model_override(ag) : NULL;
    return model ? (model_same(model, g_cfg.model) ? NULL : model) : subagent_model();
}
/* whether /effort parallel is on and a batch can run on the model the sub-agents use: what the system prompt tells the model */
static bool parallel_runs_here(void) {
    if (!g_cfg.parallel_tasks) return false;
    const char *sm = batch_model_of(NULL);
    return batch_can_call(sm ? sm : g_cfg.model);
}
/* whether a model can be called by a batch: one of Ollama's, or a provider's that can do the work (what model_chat accepts too) */
static bool batch_can_call(const char *name) {
    if (!name || !*name) return false;
    const provider_def *p = provider_find(name, NULL);
    return !p || provider_works(p);
}
/* whether a reply's calls can run as one batch: all task calls, at least two, all on the same model */
static bool tasks_batchable(cJSON *calls) {
    if (!g_cfg.parallel_tasks || cJSON_GetArraySize(calls) < 2) return false;
    const char *first_sm = NULL; bool first = true;
    cJSON *c;
    cJSON_ArrayForEach(c, calls) {
        if (strcmp(call_name(c), "task")) return false;
        cJSON *parsed = NULL;
        cJSON *args = call_args(c, &parsed);
        const char *an = arg_str(args, "agent");
        const agent_t *ag = an && *an ? agent_find(an) : NULL;
        const char *sm = batch_model_of(ag);
        const char *name = sm ? sm : g_cfg.model;
        bool usable = batch_can_call(name);
        if (parsed) cJSON_Delete(parsed);
        if (!usable) return false;
        if (first) { first_sm = sm; first = false; } else if (!same_model(first_sm, sm)) return false;
    }
    return true;
}

/* Shared async job starter for sub-agents and orchestrate workers (Ollama or hosted provider).
 * Caller must set ollama_call fields before calling; this resets ollama_call. */
http_job *start_model_job(const char *model, cJSON *msgs, cJSON *tools, bool allow_gzip, bool *gz_out, char **plain_out, char *why, size_t why_n) {
    if (why_n) why[0] = 0;
    if (gz_out) *gz_out = false;
    if (plain_out) { free(*plain_out); *plain_out = NULL; }
    const provider_def *p = provider_find(model, NULL);
    http_job *job = NULL;
    char *body = NULL;
    if (p) {
        const char *hdrs[4]; sbuf keep; bool gz = false;
        body = provider_turn_request(msgs, tools);
        bool ok = body && provider_call_headers(model, hdrs, &keep, why, why_n);
        if (ok && plain_out) *plain_out = xstrdup(body);
        job = ok ? provider_turn_start(p, body, hdrs, allow_gzip, &gz) : NULL;
        if (gz_out) *gz_out = gz;
        if (ok) sb_free(&keep);
    } else {
        body = ollama_chat_request(msgs, tools);
        job = body ? http_job_start(g_cfg.host, "/api/chat", body, NULL) : NULL;
    }
    ollama_call_reset();
    free(body);
    return job;
}

/* one sub-agent's next model call goes out on a thread; false (and its result says why) if it could not */
static bool sub_run_start(sub_run *r) {
    maybe_elide_worker(r->msgs, r->sp_bytes, r->round_first);
    if (r->copy.dir && !r->copy.made && !copy_add(r->cs, &r->copy, &r->out)) {   /* a sub-agent that writes: its copy is made when it starts */
        r->rc = 1; r->state = SR_DONE;
        if (r->rec) { r->rec->state = AG_FAILED; agent_say(r->rec, r->out.data); }
        return false;
    }
    if (r->sm) { ollama_call.model = r->sm; ollama_call.info = &g_subagent_info; }
    ollama_call.followup = r->iter > 0;
    char why[512] = "";
    const char *model = r->sm ? r->sm : g_cfg.model;
    cJSON *tools = r->prov ? r->tools : (g_model_tools ? r->tools : NULL);
    r->job = start_model_job(model, r->msgs, tools, false, NULL, NULL, why, sizeof why);
    if (!r->job) {
        sb_printf(&r->out, "error: sub-agent model call could not be started%s%s", why[0] ? ": " : "", why);
        r->rc = 1; r->state = SR_DONE;
        if (r->rec) r->rec->state = AG_FAILED;
        return false;
    }
    r->state = SR_RUNNING;
    if (r->rec) { r->rec->rounds = r->tool_rounds + 1; agent_act(r->rec, "waiting for the model"); }
    return true;
}

/* a sub-agent's call has come back on the main thread: its answer, or its tools to run and the next call */
static void sub_run_collect(sub_run *r) {
    sbuf body; sb_init(&body); http_result res;
    int rc = http_job_finish(r->job, &body, &res);
    r->job = NULL;
    const char *model = r->sm ? r->sm : g_cfg.model;
    ratelimit_set(model, &res.rl);
    if (rc == 0 && r->prov && flex_refused(res.status, body.data)) {   /* a model without Flex: the call goes out again at Standard (the body is built anew) */
        const char *mid = model; provider_find(model, &mid);
        if (provider_flex_refuse(r->prov, mid, false)) { sb_free(&body); sub_run_start(r); return; }
    }
    chat_stats st; char err[512] = "";
    cJSON *reply = rc != 0 ? NULL : r->prov ? provider_turn_reply(model, body.data, res.status, &st, err, sizeof err)
                                            : ollama_chat_reply(body.data, res.status, true, &st, err, sizeof err);
    if (rc != 0) snprintf(err, sizeof err, "%s", res.err);
    sb_free(&body);
    if (!reply) {
        sb_printf(&r->out, "error: sub-agent model call failed: %s", err[0] ? err : "no answer");
        r->rc = 1; r->state = SR_DONE;
        if (r->rec) r->rec->state = AG_FAILED;
        return;
    }
    account_as(model, &st);
    if (r->rec) r->rec->out_tokens += st.eval_tokens;
    term_status_refresh();
    cJSON_AddItemToArray(r->msgs, reply);
    messages_note_thinking(r->msgs, cJSON_GetArraySize(r->msgs) - 1);
    cJSON *calls = cJSON_GetObjectItemCaseSensitive(reply, "tool_calls");
    cJSON *content = cJSON_GetObjectItemCaseSensitive(reply, "content");
    if (!calls || cJSON_GetArraySize(calls) == 0) {
        const char *final = cJSON_IsString(content) ? content->valuestring : "";
        sb_printf(&r->out, "%s", *final ? final : "(the sub-agent returned an empty report)");
        r->rc = 0; r->state = SR_DONE;
        return;
    }
    if (r->iter == SUBAGENT_ITERS) {
        sb_printf(&r->out, "error: sub-agent stopped after %d tool rounds without a report", SUBAGENT_ITERS);
        r->rc = 1; r->state = SR_DONE;
        return;
    }
    r->round_first = cJSON_GetArraySize(r->msgs);
    subagent_calls(r->rec, r->msgs, calls, r->tools, true, r->copy.dir ? &r->copy : NULL);
    r->tool_rounds++; r->iter++;
    r->state = SR_WAITING;
}

/* runs the batch of a reply's task calls; every call gets its result, in order. Returns true when the user
 * stopped it (the results are still all there: the conversation stays valid). *failed: a sub-agent failed. */
static bool tasks_batch(cJSON *calls, bool *failed) {
    int n = cJSON_GetArraySize(calls);
    sub_run *rs = xmalloc(sizeof *rs * (size_t)n);
    memset(rs, 0, sizeof *rs * (size_t)n);
    sub_copies cs; memset(&cs, 0, sizeof cs);   /* one snapshot for the batch, taken when the first that writes is seen */
    tools_in_subagent(true);
    int i = 0;
    cJSON *c;
    cJSON_ArrayForEach(c, calls) {
        sub_run *r = &rs[i++];
        sb_init(&r->out);
        r->round_first = -1;
        cJSON *parsed = NULL;
        cJSON *args = call_args(c, &parsed);
        const char *desc = arg_str(args, "description");
        const char *prompt = arg_str(args, "prompt");
        const char *an = arg_str(args, "agent");
        snprintf(r->desc, sizeof r->desc, "%s", desc && *desc ? desc : "sub-agent");
        if (prompt == NULL) prompt = "";
        sbuf skills_text; sb_init(&skills_text);
        char *asked = tools_arg_list(args, "skills");
        r->cs = &cs;
        int iso = 0; bool from_file = false;
        if (subagent_resolve(an, &r->ag, &r->out) || (iso = subagent_isolation(arg_str(args, "isolation"), r->ag, &from_file, &r->out)) < 0 ||
            subagent_skills(r->ag, asked, &skills_text, &r->out)) { r->rc = 1; r->state = SR_DONE; }
        else if (iso && !copy_plan(&cs, i, r->desc, &r->copy, &r->out)) { copy_unavailable(r->ag, from_file, &r->out); r->rc = 1; r->state = SR_DONE; }
        else {
            r->sm = batch_model_of(r->ag);
            r->prov = provider_find(r->sm ? r->sm : g_cfg.model, NULL);
            if (r->ag) printf("  " C_CYAN "⤷ sub-agent %s" C_RESET " " C_BOLD "%s" C_RESET "\n", r->ag->name, r->desc);
            else printf("  " C_CYAN "⤷ sub-agent" C_RESET " " C_BOLD "%s" C_RESET "\n", r->desc);
            r->rec = agent_begin(r->desc, r->sm, r->ag ? r->ag->name : NULL);
            agent_say(r->rec, "task: "); agent_say(r->rec, prompt); agent_say(r->rec, "\n");
            if (r->copy.dir) { agent_say(r->rec, "works in a copy: "); agent_say(r->rec, r->copy.root); agent_say(r->rec, "\n"); }
            subagent_setup(r->ag, prompt, skills_text.data, r->copy.root, &r->msgs, &r->tools, &r->sp_bytes);
            r->state = SR_WAITING;
        }
        free(asked); sb_free(&skills_text);
        if (parsed) cJSON_Delete(parsed);
    }
    /* the model the batch runs on, checked once, as run_subagent_as checks it */
    const char *sm = NULL; bool any = false;
    for (i = 0; i < n && !any; i++) if (rs[i].state == SR_WAITING) { sm = rs[i].sm; any = true; }
    if (any && sm) {
        if (subagent_info_for(sm)) printf(C_DIM "    on %s (/subagent)" C_RESET "\n", sm);
        else for (i = 0; i < n; i++) {
            sub_run *r = &rs[i];
            if (r->state != SR_WAITING) continue;
            sb_printf(&r->out, "error: the sub-agents' model %s cannot be used: %s. Do the task with the tools yourself, or say what is missing.", sm, g_subagent_err);
            r->rc = 1; r->state = SR_DONE;
            if (r->rec) r->rec->state = AG_FAILED;
        }
    }
    int maxpar = parallel_slots(g_cfg.parallel_n, n);   /* /effort parallel: a fixed number, or by the size of the reply */
    bool aborted = false;
    char label[64] = "";
    for (;;) {
        int running = 0, waiting = 0;
        for (i = 0; i < n; i++) { if (rs[i].state == SR_RUNNING) running++; if (rs[i].state == SR_WAITING) waiting++; }
        if (!running && !waiting) break;
        for (i = 0; i < n && running < maxpar; i++)
            if (rs[i].state == SR_WAITING && sub_run_start(&rs[i])) running++;
        if (running) {
            char now[64];
            snprintf(now, sizeof now, running == 1 ? "sub-agent · 1 running" : "sub-agents · %d running", running);
            if (strcmp(now, label)) { snprintf(label, sizeof label, "%s", now); term_busy(label); }
        }
        bool stepped = false;
        for (i = 0; i < n; i++)
            if (rs[i].state == SR_RUNNING && http_job_done(rs[i].job)) { sub_run_collect(&rs[i]); stepped = true; label[0] = 0; }   /* (a sub-agent's bash or web call took the bar, term_busy(NULL): say it again, or the spinner, the strip's clocks and the typed text stop being drawn) */
        if (stepped) continue;
        if (term_poll_interrupt()) { aborted = true; break; }
        term_busy_tick();
        nanosleep(&(struct timespec){ 0, 50 * 1000 * 1000 }, NULL);
    }
    term_busy(NULL);
    if (aborted) {
        for (i = 0; i < n; i++) if (rs[i].state == SR_RUNNING) http_job_cancel(rs[i].job);
        for (i = 0; i < n; i++) {
            sub_run *r = &rs[i];
            if (r->state == SR_RUNNING) {
                http_result res; http_job_finish(r->job, NULL, &res); r->job = NULL;
                sb_puts(&r->out, "error: sub-agent interrupted by the user");
                r->interrupted = true;
            } else if (r->state == SR_WAITING) {
                sb_puts(&r->out, "error: not started: the user stopped the sub-agents");
            } else continue;
            r->rc = 1; r->state = SR_DONE;
        }
        printf(C_YELLOW "⏹ the sub-agents were stopped" C_RESET "\n");
    }
    tools_in_subagent(false);
    /* the results, in the order the model asked; the changes of the ones that write are applied in that order too */
    i = 0;
    cJSON_ArrayForEach(c, calls) {
        sub_run *r = &rs[i++];
        if (r->copy.dir) {
            sbuf note; sb_init(&note);
            copy_merge(&cs, &r->copy, aborted ? "the user stopped the sub-agents, so nothing was applied"
                                     : r->rc != 0 ? "it did not finish, so nothing was applied" : NULL, &note);
            sb_puts(&r->out, note.data ? note.data : "");
            sb_free(&note);
        }
        const char *res = r->out.data ? r->out.data : "";
        if (r->rec) {
            r->rec->state = r->interrupted ? AG_STOPPED : r->rc == 0 ? AG_DONE : AG_FAILED;
            agent_say(r->rec, r->rc == 0 ? "report:\n" : "result:\n");
            agent_say(r->rec, res); agent_say(r->rec, "\n");
            r->rec->activity[0] = 0;
        }
        printf(C_GREEN "●" C_RESET " " C_BOLD "task" C_RESET C_DIM "(%s)" C_RESET "\n", r->desc);
        if (r->rc != 0) { fputs("  ⎿  " C_RED, stdout); fputs_clean(res, stdout, true); fputs(C_RESET "\n", stdout); }
        else print_result_folded(res, 8, NULL);
        if (tool_result_failed("task", res, r->rc != 0)) *failed = true;
        g_session.tool_calls++;
        cJSON_AddItemToArray(g_messages, tool_result_message("task", tool_call_id(c), res));
        stream_flush();
        if (r->msgs) cJSON_Delete(r->msgs);
        if (r->tools) cJSON_Delete(r->tools);
        sb_free(&r->out);
    }
    copies_end(&cs);
    free(rs);
    return aborted;
}

/* ---------- the advisor (/advisor, the `advisor` tool) ----------
 * A stronger model the agent may consult when the work is hard — a bigger local model, one of
 * Ollama's cloud models (NAME-cloud, which the local server relays once `ollama signin` is done),
 * or a hosted API (xai:MODEL, openai:MODEL, anthropic:MODEL — provider.c). It is not part of the
 * conversation: it is *shown* it, as one quoted text (transcript_text()) with the agent's question
 * under it, has no tools, and what comes back is advice — the tool result. A weak model writes a
 * poor brief, which is why the transcript goes along whatever the question says.
 *
 * What it costs is time, and on one machine more than that: a second local model may push the
 * main one out of memory, and the main model's next call then reloads it and reads the whole
 * conversation again. Hence a limit per request (the guidance's), a window of its own (a 70B
 * model pays several times the memory per token of context that a small one does) and
 * keep_alive 0, so that its memory is free again when the main model wants it back. Its tokens
 * are counted in the session totals, but never in the context estimate: that is another
 * model's prompt.
 *
 * How much it is leaned on is /advisor guidance (ADVISOR_GUIDANCE in util.c): from strong up,
 * corbienest consults it as well — it reviews a request that changed a lot before the request
 * ends (any change at max), and at max it checks the request's first change before the change is made. Those two
 * come as a tool call of the agent's own (advisor_inject()), so the conversation keeps the shape
 * every chat template knows, and they do not count against the agent's consultations. */
static const char *effort_label(const char *model, const model_info *mi);
static void effort_command(const char *who, const char *model, const model_info *mi, const char *arg);
#define ADVISOR_IDLE_MS (30 * 60 * 1000)   /* a cold 30B model loading and then reading 12k tokens on a CPU is past http.c's ten minutes */
model_info g_advisor_info;
static char *g_advisor_info_for = NULL;   /* the model g_advisor_info describes (fetched on first use; per host) */
char g_advisor_err[400];           /* why advisor_info() said no — or, when it said yes, why the model could not be checked */

static bool advisor_is_main(void) { return model_same(g_cfg.advisor, g_cfg.model); }

/* What the advisor model can be set to: /api/show, or a hosted API's model endpoint. False when
 * it cannot be used (the server does not know it; a hosted API without a key, refusing the key,
 * or without such a model) — g_advisor_err says which. */
bool advisor_info(void) {
    if (g_advisor_info_for && !strcmp(g_advisor_info_for, g_cfg.advisor)) return true;
    free(g_advisor_info_for); g_advisor_info_for = NULL;
    g_advisor_err[0] = 0;
    if (provider_find(g_cfg.advisor, NULL)) {
        int r = provider_model_info(g_cfg.advisor, &g_advisor_info, g_advisor_err, sizeof g_advisor_err);
        if (r < 0) return false;
        if (r > 0) return true;   /* not checked (unreachable): usable with what its provider's models take, and asked again next time */
    } else if (ollama_model_show(g_cfg.advisor, &g_advisor_info) != 0) {
        snprintf(g_advisor_err, sizeof g_advisor_err, "the server does not know a model '%s'", g_cfg.advisor);
        return false;
    }
    g_advisor_info_for = xstrdup(g_cfg.advisor);
    return true;
}
static void advisor_plan_now(advisor_plan *p) {
    bool known = g_cfg.advisor && g_advisor_info_for && !strcmp(g_advisor_info_for, g_cfg.advisor);   /* /advisor ctx may come before any advisor is chosen */
    advisor_plan_for(g_cfg.advisor, known ? g_advisor_info.context_length : 0, p);
}

/* What a model other than the advisor can be set to: a workflow role's reviewer (/orchestrate). The advisor's own is
 * advisor_info(); the others are asked once and kept, a few of them (a hosted API's model endpoint, or /api/show).
 * NULL when the model cannot be used; err says why. */
#define ROLE_INFO_MAX 8
static struct { char *model; model_info info; } g_role_info[ROLE_INFO_MAX];
static int g_role_info_n = 0;
const model_info *role_model_info(const char *model, char *err, size_t n) {
    err[0] = 0;
    if (g_cfg.advisor && model_same(model, g_cfg.advisor)) {
        if (!advisor_info()) { snprintf(err, n, "%s", g_advisor_err); return NULL; }
        return &g_advisor_info;
    }
    for (int i = 0; i < g_role_info_n; i++) if (!strcmp(g_role_info[i].model, model)) return &g_role_info[i].info;
    model_info mi; memset(&mi, 0, sizeof mi);
    if (provider_find(model, NULL)) {
        int r = provider_model_info(model, &mi, err, n);
        if (r < 0) return NULL;
    } else if (ollama_model_show(model, &mi) != 0) {
        snprintf(err, n, "the server does not know a model '%s'", model);
        return NULL;
    }
    int at = g_role_info_n < ROLE_INFO_MAX ? g_role_info_n++ : 0;   /* a ninth model replaces the first */
    if (at == 0 && g_role_info_n == ROLE_INFO_MAX) free(g_role_info[0].model);
    g_role_info[at].model = xstrdup(model); g_role_info[at].info = mi;
    return &g_role_info[at].info;
}
static void role_info_clear(void) {   /* another host: what its server said of a model no longer holds */
    for (int i = 0; i < g_role_info_n; i++) free(g_role_info[i].model);
    g_role_info_n = 0;
}

/* its system prompt: only ever sent to the advisor, so it may follow the guidance freely */
static void advisor_system(sbuf *b) {
    const advisor_guidance_def *g = advisor_guidance();
    sb_puts(b,
        "You are the advisor to a coding agent called Corbie Nest. A smaller, faster model is doing the work in the user's terminal — "
        "reading and editing files, running commands — and has stopped to consult you, because you are the stronger model. "
        "You are shown its conversation so far: what the user asked for, what the agent said, the tools it called and what they returned "
        "(long outputs are cut in the middle, and old messages may be left out). You have no tools and see nothing beyond that transcript, "
        "so never claim to have checked a file or run anything.\n\n");
    sb_printf(b, "Answer the agent, not the user. Be concrete and brief — under about %d words, since your answer goes straight into the agent's small context:\n", g->words);
    sb_puts(b,
        "- Start with the verdict: whether the agent is on the right track, and which approach you recommend. Then the steps, in order, naming the files, functions and commands.\n"
        "- If the agent is on the wrong track, misread an error, or skipped a check, say so plainly. Do not agree with it because it sounds sure of itself.\n"
        "- If the transcript does not tell you enough, say exactly what the agent should read or run to find out — do not guess at what a file contains.\n"
        "- Keep to the project's rules when they are shown to you; advice that breaks them is of no use to the agent.\n"
        "- If the work looks finished and correct, say so in a sentence and name what is still worth verifying.\n");
    if (g_cfg.advisor_guidance >= GUIDANCE_STRONG)
        sb_puts(b, "- The agent is a much smaller model: it follows exact steps far better than general advice. Give each step its file and function, "
                   "and where a change is small, write it out — the lines to replace and what replaces them.\n");
    sb_puts(b, "No preamble, and no recap of the transcript.");
}

enum { CONSULT_ASKED, CONSULT_REVIEW, CONSULT_CHECK };                /* the agent asked; corbienest did (guidance strong/max) */

/* One toolless call to the advisor model — a hosted API or a model on the Ollama server — with
 * a system prompt and one user message, accounted to it. The answer, malloc'd, or NULL: then
 * `r` says whether the user stopped it, or why it failed. */
char *advisor_call_for(const char *model, const model_info *info, const char *sys, const char *user, const advisor_plan *plan, bool known, int reply, const char *label, advisor_reply *r) {
    memset(r, 0, sizeof *r);
    char *answer = NULL;
    if (plan->api) {
        provider_request rq = { sys, user, reply, effort_get(model), label, ADVISOR_IDLE_MS };
        if (known) answer = provider_chat(model, info, &rq, &r->st, &r->aborted, r->err, sizeof r->err);
        else { snprintf(r->err, sizeof r->err, "%s", g_advisor_err); r->unusable = true; }   /* no key, the key refused, no such model */
    } else {
        cJSON *msgs = cJSON_CreateArray();
        cJSON *m = cJSON_CreateObject(); cJSON_AddStringToObject(m, "role", "system"); cJSON_AddStringToObject(m, "content", sys); cJSON_AddItemToArray(msgs, m);
        m = cJSON_CreateObject(); cJSON_AddStringToObject(m, "role", "user"); cJSON_AddStringToObject(m, "content", user); cJSON_AddItemToArray(msgs, m);
        ollama_quiet = true;
        ollama_call.busy = label; ollama_call.num_predict = reply; ollama_call.idle_ms = ADVISOR_IDLE_MS;
        ollama_call.model = model; ollama_call.info = known ? info : NULL;
        ollama_call.num_ctx = plan->send_ctx; ollama_call.keep_alive = plan->keep_alive;
        cJSON *rep = ollama_chat(msgs, NULL, &r->st, &r->aborted);
        ollama_call_reset(); ollama_quiet = false;
        cJSON_Delete(msgs);
        cJSON *c = rep ? cJSON_GetObjectItemCaseSensitive(rep, "content") : NULL;
        if (rep) answer = xstrdup(cJSON_IsString(c) ? c->valuestring : "");
        else { snprintf(r->err, sizeof r->err, "%s", ollama_error[0] ? ollama_error : "request failed"); r->not_found = strstr(ollama_error, "not found") != NULL; r->signin = strcasestr(ollama_error, "unauthorized") != NULL; }
        if (rep) cJSON_Delete(rep);
    }
    account_as(model, &r->st);
    g_session.advisor_tokens += r->st.prompt_tokens + r->st.eval_tokens; g_session.advisor_seconds += r->st.total_seconds;
    g_session.advisor_eval_tokens += r->st.eval_tokens; g_session.advisor_eval_seconds += r->st.eval_seconds;
    term_status_refresh();
    return answer;
}

static char *advisor_call(const char *sys, const char *user, const advisor_plan *plan, bool known, int reply, const char *label, advisor_reply *r) {
    return advisor_call_for(g_cfg.advisor, &g_advisor_info, sys, user, plan, known, reply, label, r);
}

/* " · ≈ $0.03" for a call to a model that has a price (estimated as /usage does), else nothing */
void cost_note(const char *model, const chat_stats *st, char *out, size_t n) {
    double pi, po; out[0] = 0;
    int known = model_price(model, &pi, &po);
    if (!known) return;
    double f = known == 1 ? provider_cost_factor(model) : 1;   /* a Flex call is billed at half of the list price */
    char usd[32]; fmt_usd(((double)st->prompt_tokens * pi + (double)st->eval_tokens * po) * f / 1e6, usd, sizeof usd);
    snprintf(out, n, " · ≈ %s", usd);
}

/* One consultation. Prints the ⤷ line, then for ADVICE_GIVEN the advice as a fold (its head says how
 * long it is; a click shows it, the preview where there are no folds) and for anything else one ⎿
 * line for whatever comes of it; the advice (for ADVICE_GIVEN) goes into `advice`, and for
 * ADVICE_NONE the tool result that says why there is none into `why`. `what` is the middle of
 * the ⤷ line ("consultation 1 of 3 in this request"). */
static int consult(const char *question, const char *what, sbuf *advice, sbuf *why) {
    bool known = advisor_info();
    advisor_plan plan; advisor_plan_now(&plan);
    const advisor_guidance_def *g = advisor_guidance();
    struct utsname un; uname(&un);
    sbuf env; sb_init(&env);
    sb_printf(&env, "Working directory: %s · %s %s · git repository: %s", g_cwd, un.sysname, un.machine, in_git_repo() ? "yes" : "no");
    sbuf sys; sb_init(&sys); advisor_system(&sys);
    /* after a compaction in mid-turn nothing points at the request any more: it is in message 0, under the summary */
    char *brief = advisor_brief(g_messages, g_prev_request_first >= 0 ? g_prev_request_first : 0, plan.budget > sys.len + 2048 ? plan.budget - sys.len : 2048,
                                env.data, g_cfg.mode == MODE_PLAN, g_project_instructions, question, g->words);
    sb_free(&env);
    printf("  " C_CYAN "⤷ advisor" C_RESET " " C_BOLD "%s" C_RESET C_DIM " · %s · %zu KB of the conversation · esc skips it" C_RESET "\n",
           g_cfg.advisor, what, (strlen(brief) + 1023) / 1024);
    /* another local model may push the main one out of memory; say so when it did, since the
     * wait that follows would otherwise look like a fault */
    double sz, vram; bool watch = !plan.same && !plan.cloud && g_cfg.interactive;
    bool main_was_loaded = watch && ollama_model_placement(g_cfg.model, &sz, &vram) == 0;

    char label[96]; snprintf(label, sizeof label, "advisor · %.70s", g_cfg.advisor);
    advisor_reply ar;
    char *answer = advisor_call(sys.data, brief, &plan, known, plan.reply, label, &ar);   /* NULL: it failed, and ar says why */
    chat_stats st = ar.st;
    bool aborted = ar.aborted, not_found = ar.not_found, signin = ar.signin, unusable = ar.unusable;
    const char *err = ar.err;
    free(brief); sb_free(&sys);

    int res = ADVICE_NONE;
    const char *text = strip_think_block(answer ? answer : "");
    bool cut = !strcmp(st.done_reason, "length");
    if (aborted) {
        printf("    " C_RED "⎿ interrupted" C_RESET "\n");
        res = ADVICE_SKIPPED;
    } else if (!answer && not_found) {
        sb_printf(why, "error: the advisor model %s is not installed on %s. Carry on without it.", g_cfg.advisor, g_cfg.host);
        printf("    " C_YELLOW "⎿ advisor '%s' not found — /advisor picks another, /advisor off stops offering it" C_RESET "\n", g_cfg.advisor);
    } else if (!answer) {
        sb_printf(why, "error: the advisor (%s) %s: %s. Carry on without it.", g_cfg.advisor, unusable ? "cannot be used" : "could not be reached", err);
        if (signin) printf("    " C_YELLOW "⎿ a cloud model needs an account: run \"ollama signin\" in a shell, then ask again" C_RESET "\n");
        else printf("    " C_RED "⎿ no advice: %s" C_RESET "\n", err);
        if (plan.api && effort_get(g_cfg.advisor) && strstr(err, "answered 400")) printf(C_DIM "      if it is the effort the model does not take: /advisor effort default leaves it to the model" C_RESET "\n");
    } else if (!*text) {
        sb_printf(why, "error: the advisor gave no answer%s. Carry on without it, or ask something narrower.", cut ? " — it was still thinking when it ran out of tokens" : "");
        printf("    " C_RED "⎿ no answer" C_RESET C_DIM "%s" C_RESET "\n", cut ? " — it ran out of tokens while still thinking: lower /advisor effort, or enlarge /advisor ctx" : "");
    } else {
        g_session.advisor_calls++;
        sb_puts(advice, text);
        if (cut) sb_puts(advice, "\n[… the answer was cut off here: the advisor ran out of tokens]");
        char tk[32]; fmt_tokens(st.prompt_tokens + st.eval_tokens, tk, sizeof tk);
        char cost[48]; cost_note(g_cfg.advisor, &st, cost, sizeof cost);   /* a model with a price: what this one consultation came to */
        sbuf info; sb_init(&info);   /* the head: plain text, so it can be cut to the width */
        sb_printf(&info, "advice · %s tokens · %.0fs%s%s · %d lines", tk, st.total_seconds, cost, st.load_seconds >= 1 ? " (of which loading the model)" : "", count_lines(advice->data));
        int w = term_width() - 8; if (w < 20) w = 20;   /* "    ▸ " prefix */
        size_t cut = utf8_cut(info.data, info.len, (size_t)w);   /* don't split UTF-8 */
        sbuf head; sb_init(&head);
        sb_printf(&head, "    %s " C_DIM "%.*s%s" C_RESET, TERM_FOLD_CLOSED, (int)cut, info.data, cut < info.len ? "…" : "");
        if (term_fold_begin(head.data)) { fold_body(advice->data, count_lines(advice->data)); term_fold_end(); }   /* a click shows the advice */
        else { printf("    " C_DIM "%.*s%s" C_RESET "\n", (int)cut, info.data, cut < info.len ? "…" : ""); print_result_preview(text, 12); }   /* no folds here: as before */
        sb_free(&head); sb_free(&info);
        res = ADVICE_GIVEN;
    }
    if (main_was_loaded && !aborted && ollama_model_placement(g_cfg.model, &sz, &vram) != 0)
        printf("    " C_YELLOW "⎿ %s was unloaded to make room: its next reply reloads it and reads the conversation again" C_RESET "\n", g_cfg.model);
    free(answer);
    return res;
}

/* The tool. Every outcome is one ⎿ line (run_turn prints nothing more for this tool) and one
 * result for the model; none of them ends the turn. */
/* The limit is per request, and a request can run for an hour: what was a fair number for a
 * question is then far too few for the job. So the count — and with it the one stepping-in —
 * starts again every g_cfg.advisor_window seconds of a request (/advisor window; 0 = never).
 * Bounded by the clock, it still cannot become two models talking to each other. */
static void advisor_window_roll(void) {
    time_t now = time(NULL);
    if (g_cfg.advisor_window <= 0 || now - g_advisor_since < g_cfg.advisor_window) return;
    g_advisor_uses = 0; g_advisor_stepped_in = false; g_advisor_since = now;
}

static int run_advisor(const char *question, sbuf *out) {
    g_advisor_said = true;
    int most = advisor_guidance()->uses;
    advisor_window_roll();
    if (g_advisor_uses >= most) {   /* the tool stays on offer: taking it away would change the prompt, and with it the cache */
        char again[96] = "";
        if (g_cfg.advisor_window > 0) {
            long left = (long)g_cfg.advisor_window - (long)(time(NULL) - g_advisor_since), mins = (left + 59) / 60;
            snprintf(again, sizeof again, " It can be asked again in about %ld minute%s.", mins < 1 ? 1 : mins, mins <= 1 ? "" : "s");
        }
        sb_printf(out, "error: the advisor has been consulted %d time%s in this request, which is the limit.%s Carry on with the advice you have; if you are still stuck, tell the user where and why.", most, most == 1 ? "" : "s", again);
        printf("  " C_DIM "⎿ not asked: %d consultation%s per request is the limit%s (/advisor guidance, /advisor window)" C_RESET "\n", most, most == 1 ? "" : "s", again[0] ? " for now" : "");
        return 1;
    }
    int k = ++g_advisor_uses;   /* whatever comes of it: a consultation that ends in nothing took its minutes as well */
    char what[64]; snprintf(what, sizeof what, "consultation %d of %d in this request", k, most);
    sbuf advice, why; sb_init(&advice); sb_init(&why);
    int rc = 1;
    switch (consult(question, what, &advice, &why)) {
    case ADVICE_GIVEN:
        sb_printf(out, "%s\n\n[advice from %s — consultation %d of %d in this request. Weigh it seriously, but where the files or a command's output contradict it, they are right: say so and adapt.]",
                  advice.data, g_cfg.advisor, k, most);
        rc = 0; break;
    case ADVICE_SKIPPED:
        sb_puts(out, "error: the consultation was interrupted by the user — carry on without it, and do not consult the advisor again for this request unless the user asks");
        break;
    default:
        sb_puts(out, why.data ? why.data : "error: no advice. Carry on without it.");
    }
    sb_free(&advice); sb_free(&why);
    return rc;
}

/* An advisor call the agent did not make, put into the conversation as if it had: its reply
 * `reply` (already in g_messages) gets the call, and the advice follows as the call's result. A
 * conversation of that shape is one every chat template renders, and the advice is a tool result
 * like any other advice — where a note from the "user" would be neither. */
static void advisor_inject(cJSON *reply, const char *label, const char *result) {
    static int seq;   /* restarts at 0 in every process, and a resumed conversation may hold call_adv_1 already */
    char id[48]; snprintf(id, sizeof id, "call_adv_%d_%d", (int)getpid(), ++seq);
    cJSON *calls = cJSON_GetObjectItemCaseSensitive(reply, "tool_calls");
    if (!calls) calls = cJSON_AddArrayToObject(reply, "tool_calls");
    cJSON *call = cJSON_CreateObject(), *fn = cJSON_AddObjectToObject(call, "function");
    cJSON_AddStringToObject(call, "id", id);
    cJSON_AddStringToObject(fn, "name", "advisor");
    cJSON *a = cJSON_AddObjectToObject(fn, "arguments"); cJSON_AddStringToObject(a, "question", label);
    cJSON_AddItemToArray(calls, call);
    /* Append tool_use in place: thinking blocks must remain verbatim on the active assistant turn,
     * otherwise the Anthropic Messages API refuses the next call in thinking mode. */
    cJSON *pc = cJSON_GetObjectItemCaseSensitive(reply, "provider_content");
    if (cJSON_IsArray(pc)) {
        cJSON *b = cJSON_CreateObject(), *in = cJSON_CreateObject();
        cJSON_AddStringToObject(b, "type", "tool_use");
        cJSON_AddStringToObject(b, "id", id);
        cJSON_AddStringToObject(b, "name", "advisor");
        cJSON_AddStringToObject(in, "question", label);
        cJSON_AddItemToObject(b, "input", in);
        cJSON_AddItemToArray(pc, b);
    }
    cJSON_AddItemToArray(g_messages, tool_result_message("advisor", id, result));
}

/* guidance strong and up: before a request that changed a lot ends, the advisor looks at it. Strong reviews one
 * that changed ADVISOR_REVIEW_LINES lines or ADVISOR_REVIEW_FILES files; max any change. Tool calls alone are not a change: git work and
 * a reading run are not reviewed. Edits made by a shell command (sed, a script) are not checkpoints, so they are not
 * counted. */
static bool advisor_review_due(void) {
    if (!(g_cfg.advisor && advisor_guidance()->review && !g_advisor_reviewed && g_model_tools && !g_cfg.no_tools
          && g_cfg.mode != MODE_PLAN && g_prev_request_first >= 0)) return false;
    if (tools_checkpoint_files(g_prev_request_first, NULL) == 0) return false;
    if (advisor_guidance()->review_any) return true;
    int lines = 0, files = tools_request_changes(g_prev_request_first, &lines);
    return files >= ADVISOR_REVIEW_FILES || lines >= ADVISOR_REVIEW_LINES;
}

/* normal and up: the tool calls have failed ADVISOR_FAIL_ROUNDS rounds in a row. A small model
 * goes on guessing at this point far more often than it asks, and each guess is a round of its
 * time — so the advisor is asked for it. Once per request: if its advice does not help, the
 * agent can still ask again itself, and the request cannot turn into a dialogue of two models. */
static bool advisor_step_in_due(void) {
    advisor_window_roll();
    return g_cfg.advisor && advisor_guidance()->step_in && !g_advisor_stepped_in && g_fail_rounds >= ADVISOR_FAIL_ROUNDS
        && g_model_tools && !g_cfg.no_tools;
}
static void advisor_step_in(cJSON *reply) {
    g_advisor_stepped_in = true;
    sbuf advice, why; sb_init(&advice); sb_init(&why);
    int r = consult("The agent's tool calls have failed for " "two" " rounds in a row — the calls and their results are the last things in the conversation above. "
                    "It has not asked you; you are brought in because it may be guessing. What is going wrong, and what exactly should it do next? "
                    "If its approach is the problem, say which to take instead.",
                    "steps in: the tool calls keep failing", &advice, &why);
    if (r == ADVICE_GIVEN) {
        sbuf res; sb_init(&res);
        sb_printf(&res, "%s\n\n[the advisor (%s) was brought in because your tool calls failed %d rounds in a row — corbienest asked it, not you. Act on what it says, "
                        "or where the files or a command's output show it is wrong, say so.]", advice.data, g_cfg.advisor, ADVISOR_FAIL_ROUNDS);
        advisor_inject(reply, "(the tool calls keep failing)", res.data);
        sb_free(&res);
    }
    sb_free(&advice); sb_free(&why);
}

/* The review. True when it found something: the advice is in the conversation and the agent
 * gets another round to act on it. Once per request, whatever comes of it. */
static bool advisor_review(cJSON *reply) {
    g_advisor_reviewed = true;
    printf("\n");
    sbuf advice, why; sb_init(&advice); sb_init(&why);
    int r = consult("The agent has ended its turn with the reply above, and the request goes back to the user unless you object. "
                    "Review the work against what the user asked for: is it done, correct, and verified (built, tested) where it can be? "
                    "If nothing needs to change, answer with " ADVISOR_REVIEW_OK " alone. Otherwise say what is wrong or missing, and what the agent should do about it.",
                    "reviews the work before the request ends", &advice, &why);
    bool more = r == ADVICE_GIVEN && !advisor_approves(advice.data);
    if (more) {
        sbuf res; sb_init(&res);
        sb_printf(&res, "%s\n\n[the advisor (%s) reviewed the work before the request ended — corbienest asked it, not you. Act on what it says, "
                        "or where the files or a command's output show it is wrong, say so; then finish.]", advice.data, g_cfg.advisor);
        advisor_inject(reply, "(review of the work before the request ends)", res.data);
        sb_free(&res);
        printf("\n");
    } else if (r == ADVICE_GIVEN) printf("    " C_GREEN "⎿ nothing to change" C_RESET "\n");
    sb_free(&advice); sb_free(&why);
    return more;
}

/* guidance max: the first change of a request is looked at before it is made */
static bool advisor_check_due(const char *tool) {
    return g_cfg.advisor && advisor_guidance()->check_first_edit && !g_advisor_checked && g_cfg.mode != MODE_PLAN
        && (!strcmp(tool, "write_file") || !strcmp(tool, "edit_file"));
}

/* The check. ADVICE_GIVEN with objections: the change is held back and *out is the tool result
 * that says why; anything else: go ahead. */
static int advisor_check(const char *tool, cJSON *args, sbuf *out) {
    g_advisor_checked = true;
    char *a = args ? cJSON_PrintUnformatted(args) : xstrdup("{}");
    sbuf q; sb_init(&q);
    sb_printf(&q, "The agent is about to make the first change of this request: the last tool call in the transcript, %s. It has not been made yet. "
                  "Is it the right change, in the right place, and complete? If it is, answer with " ADVISOR_REVIEW_OK " alone. "
                  "If not, say what is wrong and what to do instead.\nThe call in full: ", tool);
    sb_put_cut(&q, a, 3000);
    free(a);
    sbuf advice, why; sb_init(&advice); sb_init(&why);
    int r = consult(q.data, "checks the first change before it is made", &advice, &why);
    sb_free(&q);
    if (r == ADVICE_GIVEN && !advisor_approves(advice.data))
        sb_printf(out, "not applied: the advisor (%s) checked this change before it was made — corbienest asked it, not you — and says:\n%s\n\n"
                       "[Reconsider, then make the change you settle on: this one again if the files or a command's output show the advisor is wrong.]", g_cfg.advisor, advice.data);
    else if (r == ADVICE_GIVEN) { printf("    " C_GREEN "⎿ go ahead" C_RESET "\n"); r = ADVICE_NONE; }
    else r = ADVICE_NONE;
    sb_free(&advice); sb_free(&why);
    return r;
}

/* what an advisor can be and how each kind is set up — a hosted one needs a key in the
 * environment, which nothing else on screen would tell — and what guidance and effort do to it.
 * Says whether a key is there, never the key. */
static void advisor_howto(void) {
    printf(C_DIM "  a stronger model the agent may consult when the work is hard — /advisor MODEL, where MODEL is\n"
                 "    a bigger local model    as /models lists it\n"
                 "    an Ollama cloud model   like gpt-oss:120b-cloud — run `ollama signin` once\n"
                 "    a hosted API            PROVIDER:MODEL — export its key before starting corbienest (it is never saved)\n" C_RESET);
    const provider_def *p;
    for (int i = 0; (p = provider_at(i)); i++) {
        char name[96]; snprintf(name, sizeof name, "%s:%s", p->name, p->example ? p->example : "MODEL");   /* a host added with /model add has no example */
        const char *key = getenv(p->key_env); bool set = key && *key;
        printf(C_DIM "      %-24s %-18s" C_RESET "%s%s" C_RESET "\n", name, p->key_env, set ? C_GREEN : C_DIM, set ? "set" : "not set");
    }
    printf(C_DIM "    another endpoint for a provider: its …_BASE_URL (https, unless it is this machine)\n"
                 "  /advisor guidance LEVEL — how much the agent leans on it" C_RESET "\n");
    for (int i = 0; i < GUIDANCE_COUNT; i++)
        printf(C_DIM "    %-7s %s%s" C_RESET "\n", ADVISOR_GUIDANCE[i].name, ADVISOR_GUIDANCE[i].desc, &ADVISOR_GUIDANCE[i] == advisor_guidance() ? " · current" : "");
    printf(C_DIM "    from normal up it is also brought in, unasked, when tool calls keep failing" C_RESET "\n");
    printf(C_DIM "  /advisor window MINUTES — a request that runs long gets its consultations again after that long (now %s; off = never)" C_RESET "\n", g_cfg.advisor_window > 0 ? fmt_window() : "off");
    printf(C_DIM "  /advisor effort LEVEL — how hard the advisor itself thinks, once one is set: the levels are the model's own\n"
                 "    (off, on, or low … max), bare it lists them, and default leaves it to the model" C_RESET "\n");
}

static void advisor_report(void) {
    const advisor_guidance_def *g = advisor_guidance();
    if (!g_cfg.advisor) { printf("advisor: " C_DIM "none" C_RESET "\n"); advisor_howto(); return; }
    printf("advisor: " C_BOLD "%s" C_RESET, g_cfg.advisor);
    if (g_advisor_info_for && !strcmp(g_advisor_info_for, g_cfg.advisor)) printf(C_DIM " · effort %s" C_RESET, effort_label(g_cfg.advisor, &g_advisor_info));
    else if (effort_get(g_cfg.advisor)) printf(C_DIM " · effort %s" C_RESET, effort_get(g_cfg.advisor));
    advisor_plan p; advisor_plan_now(&p);
    printf(C_DIM " · ctx %s%s · guidance %s · %d consultation%s this session · at most %d per request%s%s" C_RESET "\n", p.cloud ? "its own" : fmt_ctx(p.send_ctx > 0 ? p.send_ctx : g_cfg.num_ctx),
           p.api ? " (a hosted API)" : p.same ? " (the main model's)" : p.cloud ? " (a cloud model)" : g_cfg.advisor_ctx > 0 ? "" : " (auto)", g->name,
           g_session.advisor_calls, g_session.advisor_calls == 1 ? "" : "s", g->uses, g_cfg.advisor_window > 0 ? ", again every " : "", g_cfg.advisor_window > 0 ? fmt_window() : "");
}

/* what this advisor costs, said once when it is chosen */
static void advisor_caveat(void) {
    advisor_plan p; advisor_plan_now(&p);
    const provider_def *pv = provider_find(g_cfg.advisor, NULL);
    if (p.same) printf(C_DIM "  it is the model doing the work: a second opinion, not a stronger one — and each consultation makes its next reply read the conversation again (one prompt cache)" C_RESET "\n");
    else if (pv) printf(C_DIM "  a hosted model: the conversation is sent to %s with each consultation, billed to the key in %s" C_RESET "\n", provider_base_url(pv), pv->key_env);
    else if (p.cloud) printf(C_DIM "  a cloud model: the conversation is sent to ollama.com with each consultation, and the Ollama daemon has to be signed in (ollama signin)" C_RESET "\n");
    else printf(C_DIM "  a local advisor may push %s out of memory: its next call then reloads it and reads the conversation again" C_RESET "\n", g_cfg.model);
}

/* the tool list is built once and the running turn holds it: rebuild it so the model sees (or stops seeing) the advisor */
static void advisor_tools_changed(void) { tools_rebuild(); }

static void advisor_set(const char *model) {
    if (!model) {
        if (!g_cfg.advisor) { printf(C_DIM "no advisor was set" C_RESET "\n"); return; }
        free(g_cfg.advisor); g_cfg.advisor = NULL; free(g_advisor_info_for); g_advisor_info_for = NULL; config_save(); advisor_tools_changed();
        printf(C_GREEN "✓ advisor off" C_RESET "\n");
        return;
    }
    char *old = g_cfg.advisor; g_cfg.advisor = xstrdup(model);
    bool hosted = provider_find(model, NULL) != NULL;
    if (!advisor_info()) {   /* /api/show knows cloud models too, which /models does not list */
        if (hosted) printf(C_RED "✗ %s" C_RESET "\n", g_advisor_err);
        else printf(C_RED "✗ the server does not know a model '%s'" C_RESET C_DIM " — /models lists what is installed; a cloud model is named like gpt-oss:120b-cloud, a hosted one like xai:grok-4.7" C_RESET "\n", model);
        free(g_cfg.advisor); g_cfg.advisor = old;
        return;
    }
    free(old); config_save(); advisor_tools_changed();
    printf(C_GREEN "✓ advisor: %s" C_RESET C_DIM " · effort %s%s" C_RESET "\n", g_cfg.advisor, effort_label(g_cfg.advisor, &g_advisor_info),
           g_model_tools && !g_cfg.no_tools ? "" : " · idle for now: the agent needs tools to ask it");
    if (g_advisor_err[0]) printf(C_YELLOW "  not checked: %s" C_RESET C_DIM " — it is tried at the first consultation" C_RESET "\n", g_advisor_err);
    const advisor_guidance_def *g = advisor_guidance();
    printf(C_DIM "  consulted through the advisor tool, at most %d time%s per request%s%s · guidance %s (/advisor guidance)" C_RESET "\n", g->uses, g->uses == 1 ? "" : "s",
           g_cfg.advisor_window > 0 ? ", and again every " : "", g_cfg.advisor_window > 0 ? fmt_window() : "", g->name);
    advisor_caveat();
}

static void guidance_set(int n) {
    if (g_while_busy) {
        g_pending_guidance = n;
        printf(C_GREEN "✓ advisor guidance: %s" C_RESET C_DIM " — from the next request" C_RESET "\n", ADVISOR_GUIDANCE[n].name);
        return;
    }
    g_cfg.advisor_guidance = n; config_save();
    const advisor_guidance_def *g = advisor_guidance();
    printf(C_GREEN "✓ advisor guidance: %s" C_RESET C_DIM " — %s" C_RESET "\n", g->name, g->desc);
    if (!g_cfg.advisor) printf(C_DIM "  no advisor is set yet: /advisor MODEL" C_RESET "\n");
    else if (cJSON_GetArraySize(g_messages) > 0) printf(C_DIM "  the agent's instructions say how to use it, so its next reply reads the conversation again" C_RESET "\n");
}

static void cmd_advisor_guidance(const char *v) {
    if (*v) {
        int n = advisor_guidance_parse(v);
        if (n < 0) { printf("usage: /advisor guidance light|normal|strong|max   (how much the agent leans on the advisor)\n"); return; }
        guidance_set(n);
        return;
    }
    if (!g_cfg.interactive || g_while_busy) {
        printf("advisor guidance: " C_BOLD "%s" C_RESET C_DIM " — %s" C_RESET "\n", advisor_guidance()->name, advisor_guidance()->desc);
        for (int i = 0; i < GUIDANCE_COUNT; i++) printf(C_DIM "  %-7s %s" C_RESET "\n", ADVISOR_GUIDANCE[i].name, ADVISOR_GUIDANCE[i].desc);
        return;
    }
    const char *names[GUIDANCE_COUNT], *descs[GUIDANCE_COUNT]; char dbuf[GUIDANCE_COUNT][200];
    for (int i = 0; i < GUIDANCE_COUNT; i++) {
        names[i] = ADVISOR_GUIDANCE[i].name;
        snprintf(dbuf[i], sizeof dbuf[i], "%s%s", ADVISOR_GUIDANCE[i].desc, i == g_cfg.advisor_guidance ? " · current" : "");
        descs[i] = dbuf[i];
    }
    int r = term_select("Advisor guidance: how much the agent leans on it", names, descs, GUIDANCE_COUNT, g_cfg.advisor_guidance);
    if (r < 0) printf(C_DIM "advisor guidance unchanged: %s" C_RESET "\n", advisor_guidance()->name);
    else guidance_set(r);
}

static void cmd_advisor(const char *arg) {
    if (arg && (!strcmp(arg, "off") || !strcmp(arg, "none"))) { advisor_set(NULL); return; }
    if (arg && !strncmp(arg, "guidance", 8) && (arg[8] == ' ' || !arg[8])) {
        const char *v = arg + 8; while (*v == ' ') v++;
        cmd_advisor_guidance(v);
        return;
    }
    if (arg && !strncmp(arg, "effort", 6) && (arg[6] == ' ' || !arg[6])) {
        const char *v = arg + 6; while (*v == ' ') v++;
        if (!g_cfg.advisor) { printf(C_DIM "no advisor is set — /advisor MODEL first" C_RESET "\n"); return; }
        if (g_while_busy && !(g_advisor_info_for && !strcmp(g_advisor_info_for, g_cfg.advisor))) {
            printf(C_DIM "the advisor's levels are not read while the model works — /advisor effort LEVEL is run when the next request starts" C_RESET "\n"); return;
        }
        if (!advisor_info()) {
            if (provider_find(g_cfg.advisor, NULL)) printf(C_RED "✗ %s" C_RESET "\n", g_advisor_err);
            else printf(C_RED "✗ the server does not know the advisor model '%s'" C_RESET "\n", g_cfg.advisor);
            return;
        }
        effort_command("advisor ", g_cfg.advisor, &g_advisor_info, *v ? v : NULL);
        if (*v && advisor_is_main()) printf(C_DIM "  (the advisor is the model doing the work: this is its effort there too)" C_RESET "\n");
        return;
    }
    if (arg && !strncmp(arg, "window", 6) && (arg[6] == ' ' || !arg[6])) {
        const char *v = arg + 6; while (*v == ' ') v++;
        char *end = NULL; double m = !strcmp(v, "off") ? 0 : strtod(v, &end);
        if (!*v) { printf("advisor window: %s" C_DIM " — a request's count of consultations (%d at guidance %s) starts again after that long; /advisor window MINUTES|off" C_RESET "\n",
                          g_cfg.advisor_window > 0 ? fmt_window() : "off", advisor_guidance()->uses, advisor_guidance()->name); return; }
        if ((end && (*end || end == v)) || m < 0 || m > 24 * 60) { printf("usage: /advisor window MINUTES|off   (after that long a request gets its consultations again; default %d, off = never)\n", ADVISOR_WINDOW_DEFAULT / 60); return; }
        g_cfg.advisor_window = (int)(m * 60 + 0.5); config_save();
        if (g_cfg.advisor_window > 0) printf(C_GREEN "✓ advisor window: %s" C_RESET C_DIM " — up to %d consultation%s per request, and again every %s of one that runs long" C_RESET "\n",
                                             fmt_window(), advisor_guidance()->uses, advisor_guidance()->uses == 1 ? "" : "s", fmt_window());
        else printf(C_GREEN "✓ advisor window: off" C_RESET C_DIM " — %d consultation%s per request, however long it runs" C_RESET "\n", advisor_guidance()->uses, advisor_guidance()->uses == 1 ? "" : "s");
        if (g_cfg.advisor && cJSON_GetArraySize(g_messages) > 0) printf(C_DIM "  the agent's instructions say so, so its next reply reads the conversation again" C_RESET "\n");
        return;
    }
    if (arg && !strncmp(arg, "ctx", 3) && (arg[3] == ' ' || !arg[3])) {
        const char *v = arg + 3; while (*v == ' ') v++;
        int n = !strcmp(v, "auto") ? 0 : parse_ctx_arg(v);
        if (!*v || n < 0 || (n > 0 && n < ADVISOR_CTX_MIN)) { printf("usage: /advisor ctx N|Nk|auto   (the context window of a consultation, %s at least; auto = the main window, at most %s)\n", fmt_ctx(ADVISOR_CTX_MIN), fmt_ctx(ADVISOR_CTX_AUTO)); return; }
        g_cfg.advisor_ctx = n; config_save();
        advisor_plan p; advisor_plan_now(&p);
        printf(C_GREEN "✓ advisor context window: %s%s" C_RESET "%s\n", n ? fmt_ctx(n) : "auto", n && p.send_ctx > 0 && p.send_ctx != n ? " (the model takes less)" : "",
               p.same ? C_DIM " — not used while the advisor is the main model: it keeps the main window" C_RESET : p.cloud ? C_DIM " — not used with a model that is not on this machine: it has its own" C_RESET : "");
        return;
    }
    if (arg) { advisor_set(arg); return; }
    if (!g_cfg.interactive || g_while_busy) { advisor_report(); return; }
    cJSON *list = ollama_list_models();
    if (!list) { advisor_report(); return; }
    int n = cJSON_GetArraySize(list);
    const char **names = xmalloc(sizeof(char*) * (size_t)(n + 1)), **descs = xmalloc(sizeof(char*) * (size_t)(n + 1));
    char **own = xmalloc(sizeof(char*) * (size_t)(n + 1));
    names[0] = "No advisor"; descs[0] = g_cfg.advisor ? "the agent works by itself" : "the agent works by itself · current"; own[0] = NULL;
    int current = 0;
    for (int i = 0; i < n; i++) {
        cJSON *mo = cJSON_GetArrayItem(list, i);
        const char *nm = json_str(mo, "name", NULL);
        if (!nm) { names[i + 1] = ""; own[i + 1] = NULL; descs[i + 1] = ""; continue; }
        names[i + 1] = nm;
        bool cur = g_cfg.advisor && !strcmp(names[i + 1], g_cfg.advisor);
        sbuf d; sb_init(&d);
        sb_printf(&d, "%-7s%s%s%s", json_str(mo, "size", ""),
                  cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(mo, "thinking")) ? " · thinking" : "",
                  g_cfg.model && !strcmp(names[i + 1], g_cfg.model) ? " · the model doing the work" : "", cur ? " · current" : "");
        own[i + 1] = sb_detach(&d); descs[i + 1] = own[i + 1];
        if (cur) current = i + 1;
    }
    advisor_howto();
    int r = term_select("Select advisor", names, descs, n + 1, current);
    if (r < 0) printf(C_DIM "advisor unchanged: %s" C_RESET "\n", g_cfg.advisor ? g_cfg.advisor : "none");
    else if (r == 0) advisor_set(NULL);
    else advisor_set(names[r]);
    for (int i = 1; i <= n; i++) free(own[i]);
    free(own); free(names); free(descs); cJSON_Delete(list);
}


/* ---------- queued messages ---------- */
/* Echo a message the user queued while the model was busy, the way it would have
 * looked had they typed it at the prompt. */
void echo_queued(const char *text) {
    char *b = term_user_band(C_BOLD C_ORANGE "› " C_RESET, text);   /* a user message: on the user's ground, text as typed (not dim) */
    fputs(b, stdout);
    free(b);
}

/* Deliver plain messages queued while the model was working (Claude Code style): they are
 * appended as user messages so the model sees them on its next call. Slash / ! lines stay
 * queued for the REPL to run after the turn, but they do not hold the messages behind them
 * back — those are what the model is waiting for. A queued message never stops work in flight;
 * one that arrives mid-turn goes in before the turn's next model call, the rest wait for the REPL.
 * Returns the number of messages injected. */
static int inject_queued(void) {
    int n = 0;
    char *text;
    while ((text = term_queue_pop_plain())) {
        echo_queued(text);
        char *msg = expand_mentions(text);
        typed_note(text, msg);
        add_message("user", msg);
        free(msg); free(text); n++;
    }
    if (n) { g_advisor_uses = 0; g_advisor_since = time(NULL); term_status_refresh(); printf("\n"); }   /* the user spoke: the advisor's budget is new, as it would be at the prompt */
    return n;
}

/* The loop guard's question, as the next user message (after the results of the round that crossed the limit). It asks
 * for a short review and for what should change, and says the work is not over: the model's answer is shown like any text. */
static void add_loop_note(int rounds) {
    char note[1024];
    snprintf(note, sizeof note, LOOP_NOTE_PREFIX "This request has now used %d tool rounds. Nothing has been stopped. "
             "Before you continue, answer briefly, in two or three sentences: are you making progress on the user's request, "
             "or are you repeating yourself or stuck? If something should change — your approach, a command, a file, an "
             "assumption, or something you need from the user — say what, and make that change. Then carry on with the work. "
             "If you are blocked on something only the user can give, say so and end your reply with a question instead of "
             "calling a tool.", rounds);
    add_message("user", note);
}

/* ---------- the agent loop ---------- */
static bool maybe_auto_compact(bool resuming, const char *request);
static bool compact_conversation(bool resuming, const char *request);
static bool cmd_compact(void) { return compact_conversation(false, NULL); }

/* The request the current turn is working on, as the user wrote it. A compaction in the
 * middle of a turn summarises it away, so it is handed back verbatim — a summary of the
 * work is not the same as the ask itself. NULL when there is nothing to point at (a second
 * compaction within one turn: the first one already reset g_prev_request_first). */
static const char *pending_request(void) {
    if (g_prev_request_first < 0 || g_prev_request_first >= cJSON_GetArraySize(g_messages)) return NULL;
    cJSON *m = cJSON_GetArrayItem(g_messages, g_prev_request_first);
    cJSON *r = cJSON_GetObjectItemCaseSensitive(m, "role"), *c = cJSON_GetObjectItemCaseSensitive(m, "content");
    if (!cJSON_IsString(r) || strcmp(r->valuestring, "user") || !cJSON_IsString(c) || !c->valuestring[0]) return NULL;
    return c->valuestring;
}

/* Keep the next call inside the window. A whole tool round lands between two calls, so this
 * works on the estimate rather than on what was measured last: elide the tool results older
 * than the round the model is about to reason about (free), and compact only if that was not
 * enough. `keep_from` is the first message of that round. Returns true when it compacted —
 * the conversation was replaced, so every index into it is stale. */
static bool shrink_context(int keep_from, bool first_call) {
    /* Eliding rewrites tool results the later thinking blocks were signed over. Drop those blocks
     * before the next call; keeping them is what makes a long tool run die with an invalid signature. */
    int first = -1;
    elide_old_tool_results(keep_from, &first);
    drop_edited_thinking(g_messages, first);
    /* A request this big (a pasted block, expanded) is sent as it is, before the first call of its turn: a summary
     * would be made from the paste first and lose what the request asks. The reply comes, then the compaction
     * at the end of the turn (run_turn_body) takes over. */
    const char *req = pending_request();
    if (first_call && req && strlen(req) > COMPACT_REQUEST_MAX) return false;
    return maybe_auto_compact(true, req);
}

/* An assistant turn with neither text nor a tool call: the model generated tokens the server
 * delivered as nothing at all. Ollama's tool-call parser swallowing a call the model rendered
 * badly looks exactly like this, and it rarely repeats. */
static bool reply_is_empty(cJSON *reply) {
    cJSON *calls = cJSON_GetObjectItemCaseSensitive(reply, "tool_calls");
    if (calls && cJSON_GetArraySize(calls) > 0) return false;
    cJSON *c = cJSON_GetObjectItemCaseSensitive(reply, "content");
    return !cJSON_IsString(c) || !c->valuestring[0];
}

/* Returns true if the user interrupted the turn. */
static bool g_turn_failed = false;   /* the last turn ended on an error (no reply from the model): -p exits 1 */
static bool run_turn_body(void);
/* The provider refused a replayed thinking block: the signature no longer matches the conversation. */
static bool thinking_block_error(const char *err) {
    if (!err || !strstr(err, "thinking")) return false;
    return strstr(err, "signature") || strstr(err, "cannot be modified") || strstr(err, "must contain thinking") || strstr(err, "redacted_thinking");
}
/* ---------- stream-json: the conversation as JSON lines, as it happens ----------
 * --output-format stream-json writes one JSON object per line to the real stdout: a system line first, then each message
 * of the conversation as it is added (the prompt, each model reply with its tool calls, each tool result), then a result
 * line for each request. What the run prints for people goes to /dev/null, as in json mode. */
static int g_stream_fd = -1;    /* the real stdout, while stream-json is on */
static int g_stream_seen = 0;   /* messages of g_messages already written */
static stream_st g_stream;      /* the tool calls not yet answered (stream.c) */
static void stream_flush(void) {
    if (g_stream_fd < 0) return;
    sbuf b; sb_init(&b);
    stream_messages(&g_stream, g_messages, g_stream_seen, g_session_id, &b);
    g_stream_seen = cJSON_GetArraySize(g_messages);
    if (b.len) { ssize_t w = write(g_stream_fd, b.data, b.len); (void)w; }
    sb_free(&b);
}
static void stream_line(cJSON *o) {   /* the result line, written where the others are */
    char *t = cJSON_PrintUnformatted(o);
    if (g_stream_fd >= 0 && t) { if (write(g_stream_fd, t, strlen(t)) < 0 || write(g_stream_fd, "\n", 1) < 0) {} }
    free(t); cJSON_Delete(o);
}

/* a request is over: the stop hooks run, once the turn has ended however it ended */
static bool run_turn(void) {
    bool aborted = run_turn_body();
    stream_flush();
    tools_hook_event("stop");
    return aborted;
}
static bool run_turn_body(void) {
    g_turn_failed = false;
    if (!model_set() || g_model_bad) {   /* no model yet, or the configured one cannot be used: say why, and take the message back out of the conversation */
        g_turn_failed = true;
        printf(C_YELLOW "%s" C_RESET "\n", g_model_err);
        size_t n = cJSON_GetArraySize(g_messages);
        cJSON *last = n ? cJSON_GetArrayItem(g_messages, (int)n - 1) : NULL;
        cJSON *role = last ? cJSON_GetObjectItemCaseSensitive(last, "role") : NULL;
        if (role && cJSON_IsString(role) && !strcmp(role->valuestring, "user")) cJSON_DeleteItemFromArray(g_messages, (int)n - 1);
        notice_add(true, g_model_err);
        return false;
    }
    int iters = 0, shrinks = 0, empties = 0, think_retries = 0;
    int total_rounds = 0, guard_checks = 0;   /* rounds of the whole request; how often the loop guard asked the model to review */
    bool guard_note = false;                  /* the guard fired on this round: its note goes in once the round's results are in */
    int round_first = -1;   /* where this round's tool results start (-1 before the first round) */
    g_session.turns++;
    for (;;) {
        if (shrink_context(round_first >= 0 ? round_first : cJSON_GetArraySize(g_messages), iters == 0 && round_first < 0)) round_first = -1;
        cJSON *msgs = messages_with_system();   /* guards the thinking blocks: a change mid-run (mode, memory, the date) invalidates them */
        cJSON *tools = tools_for_mode();
        size_t sent = prompt_bytes();
        chat_stats st; bool aborted = false;
        /* think=auto: let a thinking model think about the request once, not again after every
         * tool result — that is where most of a task's wall time goes on local models
         * (think_decide() knows when that is not an option) */
        ollama_call.followup = iters > 0;
        cJSON *reply = model_chat(msgs, tools, &st, &aborted);
        ollama_call_reset();
        if (tools && tools != g_tools) cJSON_Delete(tools);
        cJSON_Delete(msgs);
        if (st.prompt_tokens) { g_session.last_prompt_tokens = st.prompt_tokens; ctx_measured(st.prompt_tokens, sent); }
        account(&st);
        term_status_refresh();
        if (!reply) {
            /* The provider refused a replayed thinking block (its signature is for a different
             * prefix). Drop every one and ask once more; the turns' text and tool calls stay. */
            if (!aborted && think_retries < 1 && thinking_block_error(ollama_error)) {
                int n = messages_drop_thinking(g_messages, 0);
                if (n) { think_retries++; note_thinking_dropped(n); continue; }
            }
            /* The prompt did not fit and Ollama dropped messages from the front until the user's
             * own request was gone (see "how full the context is"): the estimate was too low, so
             * shrink for real and retry rather than losing the turn — first by eliding every tool
             * result, then, when there is nothing left to elide, by compacting. Editing a result
             * invalidates the thinking signed over it. */
            if (!aborted && shrinks < 2 && ollama_error[0] && (strstr(ollama_error, "no user query") || strstr(ollama_error, "prompt is too long") || strstr(ollama_error, "too many tokens") || strstr(ollama_error, "exceed context"))) {
                shrinks++;
                printf(C_YELLOW "⚠ the conversation no longer fits in %s of context — shrinking it and retrying" C_RESET "\n", fmt_ctx(g_cfg.num_ctx));
                int first = -1, n = elide_tool_results(g_messages, cJSON_GetArraySize(g_messages), &first);
                drop_edited_thinking(g_messages, first);
                if (n || compact_conversation(true, pending_request())) { round_first = -1; continue; }
            }
            /* On failure, keep the conversation as is; the user can retry. What the user was told (the API credit is used up, a key
             * that is refused) is kept with the session, so that /resume shows why the conversation stops here. */
            if (!aborted) notice_add(false, ollama_error);
            g_turn_failed = !aborted;
            return aborted;
        }
        cJSON_AddItemToArray(g_messages, reply);
        messages_note_thinking(g_messages, cJSON_GetArraySize(g_messages) - 1);   /* the prefix this reply's thinking was signed against */
        cJSON *calls = cJSON_GetObjectItemCaseSensitive(reply, "tool_calls");
        if (aborted || !calls || cJSON_GetArraySize(calls) == 0) {
            /* Nothing to show and nothing to run would end the request in silence, and the user
             * reads whatever was printed last — the stats line, the placement warning — as the
             * reason it stopped. Say it, and ask once more. The empty message stays out of the
             * conversation: it says nothing the model can build on, and every later call would
             * have to carry it — an assistant turn the chat template still has to render. */
            if (!aborted && reply_is_empty(reply)) {
                cJSON_DeleteItemFromArray(g_messages, cJSON_GetArraySize(g_messages) - 1);
                g_stream_seen = cJSON_GetArraySize(g_messages);   /* the retry's reply lands at this index and must be written */
                print_stats(&st);
                if (++empties < 2) {
                    printf(C_YELLOW "⚠ empty reply: %d token%s generated, delivered as neither text nor a tool call — asking again" C_RESET "\n",
                           st.eval_tokens, st.eval_tokens == 1 ? "" : "s");
                    continue;
                }
                printf(C_YELLOW "⚠ empty reply again — stopping here" C_RESET "\n");
                notice_add(true, "empty reply again — stopping here: the model generated neither text nor a tool call, and nothing was added to the conversation");
                g_turn_failed = true;
                printf(C_DIM "  nothing was added to the conversation; send another message to continue, or /model to try a different one" C_RESET "\n");
                return false;
            }
            stream_flush();
            if (aborted && calls && cJSON_GetArraySize(calls) > 0) answer_calls_unrun(calls, TOOL_NOT_RUN);
            print_stats(&st);
            /* guidance strong and up: the advisor looks at a request that changed a lot before it
             * ends (any change at max); what it finds goes to the agent, which gets another round for it */
            if (!aborted && advisor_review_due() && advisor_review(reply)) { round_first = cJSON_GetArraySize(g_messages) - 1; inject_queued(); continue; }
            if (!aborted) { check_model_placement(false); maybe_auto_compact(false, NULL); }
            return aborted;
        }
        stream_flush();
        iters++; total_rounds++;
        if (iters > g_cfg.max_iters) {
            /* The guard does not stop the work: the round runs, and the model is asked how it is going and whether anything
             * should change, then it carries on with a new count. Only a request that has been asked LOOP_GUARD_CHECKS
             * times and is still going is stopped, so a model that ignores the question cannot run for ever. */
            if (++guard_checks > LOOP_GUARD_CHECKS) {
                printf(C_YELLOW "⚠ stopped after %d tool rounds (loop guard: the model was asked %d times to review its progress and is still going). Send a message to continue." C_RESET "\n",
                       total_rounds - 1, LOOP_GUARD_CHECKS);
                /* the reply that asked for these calls is already in the conversation: answer them, or the next request is refused */
                answer_calls_unrun(calls, "not run: this request reached its tool-round limit (/max_iters) before the call ran. "
                                          "The user's next message follows; call the tool again if it is still needed.");
                { char nt[160]; snprintf(nt, sizeof nt, "stopped after %d tool rounds (loop guard: the model was asked %d times to review its progress and is still going)", total_rounds - 1, LOOP_GUARD_CHECKS); notice_add(true, nt); }
                return false;
            }
            printf(C_YELLOW "⚠ %d tool rounds so far (loop guard): asking the model to review its progress; the work goes on" C_RESET "\n", total_rounds - 1);
            guard_note = true; iters = 1;
        }
        cJSON *call;
        round_first = cJSON_GetArraySize(g_messages);
        bool failed = false;   /* a call of this round failed (see advisor_step_in) */
        if (tasks_batchable(calls)) {   /* /effort parallel on: the sub-agents of this reply run at the same time */
            bool stopped = tasks_batch(calls, &failed);
            g_fail_rounds = failed ? g_fail_rounds + 1 : 0;
            session_save();   /* every call of the round is answered: the conversation up to here can be resumed if the program dies */
            if (advisor_step_in_due()) { advisor_step_in(reply); session_save(); }
            printf("\n");
            if (stopped) return true;
            if (guard_note) { add_loop_note(total_rounds); guard_note = false; }
            inject_queued();
            continue;
        }
        cJSON_ArrayForEach(call, calls) {
            const char *name = call_name(call);
            cJSON *parsed = NULL;
            cJSON *args = call_args(call, &parsed);
            char summ[160]; tool_arg_summary(name, args, summ, sizeof summ);
            /* a bash call is one line, grey: its header goes with its result (the fold's head), after the approval;
             * short of that the usual header comes first. The summary is kept to half the width, for the output's count. */
            bool bashline = !strcmp(name, "bash");
            bool bash_hidden = bashline && !g_cfg.show_bash;   /* /config bash hide: no header, no output; a denial or an error still shows */
            char lead[480] = "";
            if (bash_hidden) {}
            else if (bashline) {
                char head[300];
                int room = term_width() / 2 - 10; if (room < 20) room = 20;
                snprintf(head, sizeof head, "%s", summ);
                if ((int)strlen(head) > room) { size_t cut = utf8_cut(head, strlen(head), (size_t)room - 1); snprintf(head + cut, sizeof head - cut, "…"); }
                snprintf(lead, sizeof lead, C_GRAY "● bash(%s)" C_RESET "  ", head);
            } else {
                printf(C_GREEN "●" C_RESET " " C_BOLD "%s" C_RESET, name);
                if (summ[0]) printf(C_DIM "(%s)" C_RESET, summ);
                printf("\n");
            }
            sbuf out; sb_init(&out);
            if (advisor_check_due(name)) {   /* guidance max: the advisor looks at the request's first change before it is made */
                int v = advisor_check(name, args, &out);
                if (v != ADVICE_NONE) {
                    printf("  ⎿  " C_YELLOW "held back — the advisor sees a problem with it" C_RESET "\n");
                    cJSON_AddItemToArray(g_messages, tool_result_message(name, tool_call_id(call), out.data)); stream_flush();
                    sb_free(&out);
                    if (parsed) cJSON_Delete(parsed);
                    continue;
                }
            }
            g_session.tool_calls++;
            g_advisor_said = false;
            tool_status ts = tools_execute(name, args, &out);
            const char *res = out.data ? out.data : "";
            if (g_advisor_said) {}   /* run_advisor() has said what came of it: the advice is not shown twice */
            else if (ts == TOOL_DENIED) printf("%s" C_RED "denied" C_RESET "\n", bashline && !bash_hidden ? lead : "  ⎿  ");
            else if (ts == TOOL_ERROR) { printf("%s" C_RED, bashline && !bash_hidden ? lead : "  ⎿  "); fputs_clean(res, stdout, true); fputs(C_RESET "\n", stdout); }
            else if (tool_output_hidden(name)) {}   /* bash: header and result both; read_file, grep: the result only */
            else if (!strcmp(name, "todo_write") && !bashline) print_task_lines(res);
            else print_result_folded(res, (!strcmp(name, "read_file") || !strcmp(name, "web_fetch")) ? 3 : 8, bashline ? lead : NULL);
            if (tool_result_failed(name, res, ts == TOOL_ERROR)) failed = true;
            cJSON_AddItemToArray(g_messages, tool_result_message(name, tool_call_id(call), res)); stream_flush();
            sb_free(&out);
            if (parsed) cJSON_Delete(parsed);
        }
        g_fail_rounds = failed ? g_fail_rounds + 1 : 0;
        session_save();   /* a checkpoint: a crash or a closed terminal later in the request no longer loses the rounds so far (/resume) */
        if (advisor_step_in_due()) advisor_step_in(reply);
        printf("\n");
        if (guard_note) { add_loop_note(total_rounds); guard_note = false; }
        inject_queued();   /* messages the user queued meanwhile go in before the next model call (they never stop a call) */
    }
}

/* ---------- @file mentions ---------- */
/* Append file/directory body while replacing embedded NULs with U+FFFD and neutralizing closing tag. */
static void sb_put_xml_body(sbuf *b, const char *s, size_t n, const char *close_tag) {
    size_t tl = strlen(close_tag);
    for (size_t i = 0; i < n; ) {
        if (s[i] == '\0') { sb_puts(b, "\xef\xbf\xbd"); i++; continue; }
        if (s[i] == '<' && i + tl <= n && !strncasecmp(s + i, close_tag, tl)) {
            sb_puts(b, "<\\/");
            sb_append(b, s + i + 2, tl - 2);
            i += tl;
            continue;
        }
        sb_putc(b, s[i++]);
    }
}

char *expand_mentions(const char *input) {
    if (!input) return xstrdup("");
    sbuf extra; sb_init(&extra);
    const char *p = input;
    while (*p) {
        if (*p == '@' && (p == input || isspace((unsigned char)p[-1])) && p[1] && !isspace((unsigned char)p[1])) {
            const char *s = p + 1, *e = s;
            while (*e && !isspace((unsigned char)*e)) e++;
            while (e > s && strchr(",.;:)!?", e[-1])) e--;
            char *path = xstrndup(s, (size_t)(e - s));
            char *fp = expand_home(path);
            if (!is_file(fp) && !is_dir(fp)) {   /* not a path from here: the one file by that name, when there is just one */
                int hits = 0; sbuf names; sb_init(&names);
                char *found = file_find_named(path, &hits, &names);
                if (found) { free(fp); free(path); path = found; fp = xstrdup(found); }
                else if (hits > 1) printf(C_DIM "  (@%s could be %s%s — give more of the path)" C_RESET "\n", path, names.data, hits > 5 ? ", …" : "");
                sb_free(&names);
            }
            if (is_file(fp)) {
                size_t n; char *d = read_whole_file(fp, &n, 128 * 1024);
                if (d) {
                    sb_puts(&extra, "\n\n<file path=\"");
                    sb_put_xml_attr(&extra, path);
                    sb_puts(&extra, "\">\n");
                    sb_put_xml_body(&extra, d, n, "</file>");
                    if (n >= 128 * 1024) sb_puts(&extra, "\n[truncated]");
                    sb_puts(&extra, "\n</file>");
                    printf(C_DIM "  (attached %s, %zu bytes)" C_RESET "\n", path, n);
                    free(d);
                }
            } else if (is_dir(fp)) {
                cJSON *a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", fp);
                sbuf o; sb_init(&o); tools_execute("list_dir", a, &o);
                sb_puts(&extra, "\n\n<directory path=\"");
                sb_put_xml_attr(&extra, path);
                sb_puts(&extra, "\">\n");
                if (o.data) sb_put_xml_body(&extra, o.data, o.len, "</directory>");
                sb_puts(&extra, "</directory>");
                printf(C_DIM "  (attached listing of %s)" C_RESET "\n", path);
                sb_free(&o); cJSON_Delete(a);
            }
            free(fp); free(path);
            p = e;
            continue;
        }
        p++;
    }
    if (!extra.len) { sb_free(&extra); return xstrdup(input); }
    sbuf r; sb_init(&r); sb_puts(&r, input); sb_append(&r, extra.data, extra.len);
    sb_free(&extra);
    return sb_detach(&r);
}

/* Expand @mentions only in user-supplied arguments, never inside the skill template body. */
static char *expand_skill_prompt(const skill_t *sk, const char *arg) {
    char *exp_arg = expand_mentions(arg && *arg ? arg : "");
    char *msg = skill_expand(sk, exp_arg);
    free(exp_arg);
    return msg;
}

double mono_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9; }

/* ---------- /btw: a side question, answered from the conversation and not kept in it ----------
 * The question goes to the model with the conversation so far as its context (the same prefix, so the
 * prompt cache serves most of it), and the answer is printed. Nothing joins g_messages, the session is
 * not saved and the memory is not updated for it. Tools are offered as in a turn, so the prompt is the
 * same, but a tool call in the answer is not run: the answer is text. */
static int cmd_btw(const char *arg) {
    if (!arg || !*arg) { printf(C_DIM "usage: /btw QUESTION — a side question: the model answers from the conversation so far, and the answer is not kept in it" C_RESET "\n"); return 0; }
    cJSON *msgs = messages_with_system();
    sbuf q; sb_init(&q);
    sb_puts(&q, "(A side question, asked aside. Answer it briefly, from what has been done so far. Do not call tools.)\n\n");
    sb_puts(&q, arg);
    cJSON *u = cJSON_CreateObject();
    cJSON_AddStringToObject(u, "role", "user");
    cJSON_AddStringToObject(u, "content", q.data);
    sb_free(&q);
    cJSON_AddItemToArray(msgs, u);
    cJSON *tools = g_model_tools && !g_cfg.no_tools ? tools_for_mode() : NULL;
    printf(C_CYAN "? " C_RESET C_BOLD "%s" C_RESET "\n", arg);
    chat_stats st; bool aborted = false;
    ollama_call.busy = "side question";
    cJSON *reply = model_chat(msgs, tools, &st, &aborted);
    ollama_call_reset();
    if (tools && tools != g_tools) cJSON_Delete(tools);
    cJSON_Delete(msgs);
    account(&st);
    term_status_refresh();
    if (!reply) {
        if (!aborted) printf(C_RED "✗ no answer" C_RESET "\n");
        return aborted ? -1 : 0;
    }
    cJSON *content = cJSON_GetObjectItemCaseSensitive(reply, "content");
    cJSON *calls = cJSON_GetObjectItemCaseSensitive(reply, "tool_calls");
    if (calls && cJSON_GetArraySize(calls) > 0) printf(C_DIM "(it asked for a tool; /btw answers in text, so none was run)" C_RESET "\n");
    else if (!cJSON_IsString(content) || !content->valuestring[0]) printf(C_DIM "(no answer)" C_RESET "\n");
    cJSON_Delete(reply);
    print_stats(&st);
    return 0;
}

/* ---------- /init: have the model write AGENTS.md ---------- */
static int cmd_init(void) {
    const char *existing = is_file("AGENTS.md") ? "AGENTS.md" : is_file("CORBIENEST.md") ? "CORBIENEST.md" : is_file("CLAUDE.md") ? "CLAUDE.md" : NULL;
    sbuf b; sb_init(&b);
    sb_puts(&b, "Please analyze this codebase and create an AGENTS.md file, which will be given to you (and future instances of you) as project instructions at the start of every session in this directory.\n\n"
                "What to add:\n"
                "1. Commands that will be commonly used, such as how to build, lint, and run tests — including how to run a single test.\n"
                "2. High-level code architecture and structure that requires reading multiple files to understand: the main components, how they fit together, where things live. Do not list every file.\n"
                "3. Project conventions worth knowing (style, naming, patterns, things to avoid).\n\n"
                "Usage notes:\n"
                "- Explore first: list the directory, read the README, build files (Makefile, package.json, Cargo.toml, pyproject.toml, go.mod …), CI config and the main entry points before writing anything.\n"
                "- Keep it concise (aim for well under 100 lines); prefer facts that are not obvious from a glance at the tree.\n"
                "- Do not repeat instructions that are already covered by an existing rules file, and do not make things up: only include commands you have verified exist.\n"
                "- Write the file with write_file, then summarise what you put in it in one short paragraph.\n");
    if (existing) sb_printf(&b, "\nNote: a %s already exists in this directory. Read it first and improve it in place (keep what is right, fix what is wrong, fill the gaps) — write AGENTS.md only if you would otherwise clobber a hand-written %s.\n", existing, existing);
    printf(C_DIM "  /init: analysing the project and writing AGENTS.md…" C_RESET "\n");
    int first = begin_request();
    typed_note("/init", b.data);
    add_message("user", b.data); sb_free(&b);
    bool aborted = run_turn();
    session_save();
    memory_note(first, aborted);
    apply_pending();
    load_project_instructions();   /* pick up the new file right away */
    if (!aborted && g_project_instructions) printf(C_GREEN "✓ project instructions loaded" C_RESET "\n");
    return aborted ? -1 : 0;
}

/* ---------- /skills ---------- */
static void cmd_skills(const char *arg) {
    if (arg && !strncmp(arg, "new", 3) && (arg[3] == ' ' || arg[3] == 0)) {
        const char *name = arg + 3; while (*name == ' ') name++;
        if (!*name) { printf("usage: /skills new NAME\n"); return; }
        char path[1200];
        int rc = skill_scaffold(name, path, sizeof path);
        if (rc == 1) printf(C_YELLOW "%s already exists" C_RESET "\n", path);
        else if (rc < 0) printf(C_RED "✗ cannot create skill '%s': %s" C_RESET "\n", name, strerror(errno));
        else printf(C_GREEN "✓ created %s" C_RESET " — edit it, then run it with /%s [args]\n", path, name);
        skills_load();
        return;
    }
    if (arg && !strcmp(arg, "reload")) skills_load();
    int n = skills_count();
    if (!n) {
        printf(C_DIM "no skills found." C_RESET "\n"
               "  put a SKILL.md in .agents/skills/NAME/ (project) or %s/skills/NAME/ (user), or run " C_BOLD "/skills new NAME" C_RESET "\n", config_dir());
        return;
    }
    int w = term_width();
    printf(C_BOLD "%d skill%s" C_RESET " " C_DIM "(run with /NAME [args] · /skills reload · /skills new NAME)" C_RESET "\n", n, n == 1 ? "" : "s");
    int nw = 8; for (int i = 0; i < n; i++) { int l = (int)strlen(skill_get(i)->name) + 1; if (l > nw && l < 32) nw = l; }
    for (int i = 0; i < n; i++) {
        const skill_t *s = skill_get(i);
        int room = w - nw - 14; if (room < 20) room = 20;
        printf("  " C_ORANGE "/%-*s" C_RESET " %.*s%s " C_DIM "[%s]" C_RESET "\n", nw - 1, s->name, room, s->desc, (int)strlen(s->desc) > room ? "…" : "", s->source);
    }
}

/* /workflow [NAME]: the workflow /orchestrate would use, slot by slot; /workflow new [NAME] writes a starter file */
static void cmd_workflow(const char *arg) {
    char name[80] = ""; bool make = false;
    if (arg) {
        const char *a = arg;
        if (!strncmp(a, "new", 3) && (a[3] == ' ' || !a[3])) { make = true; a += 3; while (*a == ' ') a++; }
        snprintf(name, sizeof name, "%.*s", (int)strcspn(a, " "), a);
    }
    if (make) {
        char path[200];
        if (name[0]) { for (const char *c = name; *c; c++) if (!isalnum((unsigned char)*c) && *c != '-' && *c != '_') { printf("usage: /workflow new [NAME]   (letters, digits, - and _)\n"); return; } snprintf(path, sizeof path, ".agents/workflows/%s.md", name); }
        else snprintf(path, sizeof path, ".agents/workflow.md");
        if (is_file(path)) { printf(C_YELLOW "%s already exists" C_RESET "\n", path); return; }
        if (mkdir_p(name[0] ? ".agents/workflows" : ".agents") != 0) { printf(C_RED "✗ cannot create %s: %s" C_RESET "\n", path, strerror(errno)); return; }
        static const char starter[] =
            "# Who does what in /orchestrate\n"
            "# One line per part: `part: skill` (a skill is a role: its instructions, and its model: line), `part: default` for the built-in\n"
            "# instructions, `part: skill on MODEL` to give it a model, and `part: none` to leave it out. A part not named here is left out,\n"
            "# except the owner and the coder. Skills live in .agents/skills (see /skills).\n"
            "#\n"
            "# owner         plans the request, reviews each coder task, and reports to you at the end (default: the /advisor model)\n"
            "# coder         the workers that do the tasks\n"
            "# tests         a worker that writes the tests for the change\n"
            "# qa            a worker that builds, runs the tests and tries the change; it ends with VERDICT: PASS or FAIL\n"
            "# code-review   a reviewer that reads the diff for bugs, security and style\n"
            "# product-review a reviewer that checks the change is what you asked for\n"
            "# ux-review     a reviewer of the experience of whoever uses it (it reads the diff; it cannot run it)\n"
            "owner: default\n"
            "coder: default\n"
            "tests: default\n"
            "qa: default\n"
            "code-review: default\n"
            "product-review: default\n"
            "ux-review: none\n";
        if (write_whole_file(path, starter, sizeof starter - 1) != 0) { printf(C_RED "✗ cannot write %s: %s" C_RESET "\n", path, strerror(errno)); return; }
        printf(C_GREEN "✓ created %s" C_RESET " — edit it; /orchestrate uses it from now on%s\n", path, name[0] ? C_DIM " (as /orchestrate -w NAME)" C_RESET : "");
        return;
    }
    char *path = workflow_find(name[0] ? name : NULL);
    if (!path) {
        printf(C_DIM "no workflow%s%s: /orchestrate plans and reviews with the advisor alone" C_RESET "\n  write one with " C_BOLD "/workflow new [NAME]" C_RESET ", or by hand in .agents/workflow.md (this project) or ~/.agents/workflow.md (every project)\n",
               name[0] ? " named " : "", name);
        return;
    }
    size_t n; char *text = read_whole_file(path, &n, 64 * 1024);
    workflow wf; int set = text ? workflow_parse(text, &wf) : 0;
    if (!text || !set) { printf("%s" C_DIM " — names no slot of a workflow" C_RESET "\n", path); free(text); free(path); if (text) workflow_free(&wf); return; }
    printf(C_BOLD "workflow" C_RESET " %s%s\n", path, name[0] ? "" : C_DIM " (what /orchestrate uses here; -w none leaves it out)" C_RESET);
    for (int i = 0; i < WF_SLOTS; i++) {
        const wf_slot *ws = &wf.slot[i];
        bool must = i == WF_OWNER || i == WF_CODER;
        if (!ws->set && !must) { printf("  %-15s " C_DIM "—  left out" C_RESET "\n", workflow_slot_name(i)); continue; }
        const skill_t *sk = ws->skill ? skill_find(ws->skill) : NULL;
        const char *m = slot_model(&wf, i);
        printf("  " C_ORANGE "%-15s" C_RESET " %s%s%s  " C_DIM "model: %s%s" C_RESET "\n", workflow_slot_name(i), ws->skill ? ws->skill : "default",
               ws->skill && !sk ? C_YELLOW " (not a skill here: the built-in instructions)" C_RESET : "", "", m ? m : (i == WF_OWNER || i >= WF_CODE_REVIEW ? (g_cfg.advisor ? g_cfg.advisor : "no advisor set") : "the model in use"),
               m ? (ws->model ? " (the workflow)" : " (the skill's)") : "");
    }
    if (wf.unknown[0]) printf(C_YELLOW "  not a slot: %s" C_RESET "\n", wf.unknown);
    workflow_free(&wf); free(text); free(path);
}

/* ---------- slash commands ---------- */
static void cmd_help(void) {
    printf(C_BOLD "corbienest %s" C_RESET " — chat with local Ollama models, or Anthropic (anthropic:MODEL), with file & shell tools\n\n", CORBIE_VERSION);
    printf(C_BOLD "Commands\n" C_RESET
           "  /help                 this help\n"
           "  /model [name]         the model that does the work: a local one, or anthropic:MODEL / claude:MODEL (ANTHROPIC_API_KEY);\n"
           "                        the name completes as you type; no argument opens the local-model menu (saved as the default);\n"
           "                        /model tier [flex|standard|priority] sets Google's service tier (saved as service_tier.google)\n"
           "  /models               list models available in ollama\n"
           "  /clear                start a new conversation\n"
           "  /compact              summarise the conversation to free context\n"
           "  /memory [on|off|clear|update|every N|idle N]  show the project memory (" MEMORY_PATH ", curated by the model every N requests, after N seconds idle at the prompt, and at exit; default every 5 / 15s idle), toggle it, run the update now, set the cadence, or delete it\n"
           "  /status               show model, context usage, settings\n"
           "  /cost                 tokens, model calls, model time and wall time of this session\n"
           "  /usage                tokens per model in this session — the advisor's too — and the estimated cost of the hosted ones;\n"
           "                        /usage price MODEL IN OUT sets a price (USD per million tokens), /usage price MODEL default takes the built-in one\n"
           "  /diff [git args]      show the working-tree diff (stat + patch + untracked), without sending it to the model; e.g. /diff --staged\n"
           "  /rewind               (or Esc Esc at an empty prompt) go back to an earlier request: undo the file changes since, the conversation, or both\n"
           "  /subagent [MODEL|default]  the model sub-agents (task) run on — the one doing the work, unless set here; /subagent effort LEVEL sets how hard it thinks\n"
           "  /system [text|clear]  show/set extra system instructions\n"
           "  /think on|off|auto    when a thinking-capable model thinks: on = every call, auto = only the first call of a request (default), off\n"
           "  /think show|hide      show or hide thinking tokens\n"
           "  /effort [LEVEL]       how hard this model thinks, in the levels it has (gpt-oss: low medium high · qwen3.8: off low medium high · most others: off on);\n"
           "                        no argument opens a picker, default leaves it to the model. Kept per model; a level is sent with every call\n"
           "  /effort parallel [on|off|auto|N]  the task calls of one reply run as sub-agents at the same time (off by default: one after another); auto: 2 to 8 at once by the size of the reply, N: a fixed number\n"
           "                        a task with isolation=worktree changes files in a git copy of its own; its change is applied when it reports\n"
           "  /orchestrate REQUEST  the advisor model in charge: it plans the request as tasks, this model does them as workers with a fresh context\n"
           "                        each — those that do not wait for each other at the same time — and the advisor reviews every task's report and diff.\n"
           "                        With a workflow (.agents/workflow.md) tests, QA and reviews follow, each by its role; -w NAME picks another, -w none leaves it out\n"
           "  /workflow [NAME|new]  who does what in /orchestrate: owner, coder, tests, qa, code-review, product-review, ux-review (see the file, or write a starter)\n"
           "  /plan REQUEST         /orchestrate with the plan in layers (LAYER: n): you approve it, then each layer runs and the project is built before the next.\n"
           "                        Build command: build=CMD in the config; else mvn, gradle or make, by the build file. Not the plan mode of shift+tab\n"
           "  /goal \"METRIC\" [min|max] [-n R] [-k K] [-m MODEL,...] GOAL\n"
           "                        candidates in git worktrees race to the goal, each on its model; the metric's best is kept as uncommitted changes\n"
           "  /btw QUESTION         a side question: the model answers from the conversation so far; the answer is printed, not kept in it\n"
           "  /workers [N]          how many tasks of /orchestrate may run at the same time (the model calls, each on a thread; default 3, at most 20, 1 = in turn)\n"
           "  /advisor [MODEL|off]  a stronger model the agent may consult when the work is hard (the advisor tool): a bigger local model, a cloud one\n"
           "                        (NAME-cloud, after `ollama signin`) or a hosted API: xai:MODEL, openai:MODEL, anthropic:MODEL (key from XAI_API_KEY,\n"
           "                        OPENAI_API_KEY, ANTHROPIC_API_KEY). It is shown the conversation and answers with advice; it has no tools.\n"
           "                        /advisor guidance light|normal|strong|max (how much the agent leans on it: consultations per request, how\n"
           "                        detailed; from normal it is brought in, unasked, when tool calls keep failing; strong+ also reviews a request that\n"
           "                        changed a lot (40 lines or 3 files) before it ends; max reviews any change, and checks the first change)\n"
           "                        /advisor effort [LEVEL] (how hard it thinks) · /advisor ctx N|auto (its context window; auto = the main one, at most 16k)\n"
           "                        /advisor window MINUTES|off (a request that runs long gets its consultations again after that long; default 15)\n"
           "  /skills [reload|new NAME]  list skills (SKILL.md files); run one with /NAME [args]\n"
           "  /init                 have the model explore the project and write an AGENTS.md (project instructions)\n"
           "  /mode [name]          permission mode: manual · accept-edits · plan · auto (or press shift+tab to cycle)\n"
           "  /permissions [...]    list the project's saved \"always allow\" rules (kept in the config directory, not in the project); add/remove/clear\n"
           "  /web [on|off|engine URL]  let the model look documentation up with web_search/web_fetch (on by default); set the search engine\n"
           "  /index [status|rebuild|on|off|map on|off|embed MODEL|off|clear]  smart read_file (>800L outlines), symbol-annotated grep, and repository index\n"
           "  /yolo [on|off]        shortcut for /mode auto / /mode manual (dangerous!)\n"
           "  /tools on|off         enable/disable tool calling\n"
           "  /max_iters [N]        tool rounds before the loop guard asks the model to review its progress and carry on (default 100; it stops a request only after three such questions); takes effect at once, even mid-turn\n"
           "  /ui [ansi|notcurses]  the screen: ansi (default) or notcurses (needs notcurses installed at build time); restarts into this session\n"
           "  /ctx [N|Nk|max]       context window: no argument opens a size picker; N/64k/max/default set it\n"
           "  /temp X               set temperature (-1 = server default)\n"
           "  /host URL             set ollama host (default http://127.0.0.1:11434)\n"
           "  /keepalive DUR        how long ollama keeps the model loaded between requests (default 30m; -1 = forever, 0 = unload, default = server's)\n"
           "  /save [file]          save transcript as markdown\n"
           "  /resume [ID|all]      pick an earlier session to continue (sessions are saved after every request; also --continue / --resume)\n"
           "  /history [N]          show the last N queries (default 20; the latest 100 are kept across sessions)\n"
           "  /cd DIR, /pwd         change / show working directory\n"
           "  /quit, /exit          leave (also Ctrl-D)\n\n"
           C_BOLD "Input\n" C_RESET
           "  !cmd                  run a shell command yourself; output is added to the conversation. Its words are completed as\n"
           "                        in a shell: programs from $PATH where a command goes, files and directories elsewhere\n"
           "  @path                 attach a file (or directory listing) to your message — while you type, the files matching the name\n"
           "                        so far are listed under the input field (@term finds src/term.c; @../lib/pa looks below ../lib)\n"
           "  # fact                remember something: appended to " MEMORY_PATH " (pick the section from a menu), no model call\n"
           "  Enter                 send  ·  Alt+Enter / Ctrl+J / trailing \\ : newline\n"
           "  Enter while busy      queue a message for the model (added between tool rounds or after the turn; Ctrl-C hands it back)\n"
           "                        commands that only report or set something run at once instead: /help /status /cost /usage /diff /history /pwd\n"
           "                        /skills /memory /mode /yolo /permissions /tools /web /max_iters /think /effort /advisor /temp /keepalive\n"
           "  Ctrl-C                cancel generation / clear line (twice: quit)  ·  Ctrl-L clear screen\n"
           "  click on a ▸ line      a tool result of more than one line is folded: the line says how long it is and how it begins,\n"
           "                        and a click on it shows the rest (▾), another hides it again\n"
           "  mouse wheel, PgUp/PgDn  scroll back through the conversation, also while the model works (at the prompt ↑/↓ and Home/End\n"
           "                        scroll too; Esc/Enter return); a line under it says where you are, the status bar stays as it is.\n"
           "                        The wheel does nothing over the input field: there ↑/↓ are the keys.\n"
           "                        Selecting text with the mouse needs Shift held down (in tmux too)\n"
           "  ←  on an empty line    the sub-agents of this session and what each did (the main agent is the list's first line)\n"
           "  status bar            bottom row shows the permission mode, model, session tokens and context usage\n"
           "  / @ and !             the commands (and their options), files, or programs and paths matching what you typed are listed\n"
           "                        under the input field, also while the model works: Tab completes, ↓ steps into the list, Enter\n"
           "                        takes the highlighted one, Esc closes it\n"
           "  ↑/↓                   history  ·  Ctrl-R search history\n\n"
           C_BOLD "Tools the model can call\n" C_RESET "  %s\n"
           "  write/edit/bash ask for confirmation: pick with ↑/↓ + enter, or press y (once), a (always this session), p (always in this project), n (deny, with optional reason)\n"
           "  modes: manual asks for everything · accept-edits auto-approves file edits · plan is read-only (model proposes a plan) · auto approves all\n",
           tools_summary_line());
}

/* " · effort high" for the model in use, when one is set: it came along with the model */
static const char *model_effort_note(void) {
    static char b[64];
    const char *e = effort_resolve(&g_model_info, effort_get(g_cfg.model), NULL);
    if (e) snprintf(b, sizeof b, C_DIM " · effort %s" C_RESET, e); else b[0] = 0;
    return b;
}

static void cmd_models(void) {
    cJSON *list = ollama_list_models();
    if (!list) return;
    cJSON *m;
    printf(C_BOLD "%-52s %-8s %s" C_RESET "\n", "model", "size", "capabilities");
    cJSON_ArrayForEach(m, list) {
        const char *n = json_str(m, "name", NULL);
        if (!n) continue;
        bool cur = g_cfg.model && (!strcmp(n, g_cfg.model));
        printf("%s%-52s" C_RESET " %-8s %s%s\n", cur ? C_GREEN "▸ " : "  ", n,
               json_str(m, "size", ""),
               cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "tools")) ? C_CYAN "tools " C_RESET : C_DIM "chat-only " C_RESET,
               cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "thinking")) ? C_MAGENTA "thinking" C_RESET : "");
    }
    printf(C_DIM "switch with /model <name>; models without 'tools' cannot use files/shell" C_RESET "\n");
    cJSON_Delete(list);
}

static cJSON *model_list_get(int slot, const provider_def *p, const char **why);
static int provider_slot_of(const provider_def *p) { int slot = 1; while (provider_at(slot - 1) != p) slot++; return slot; }

/* /gzip: which providers' request bodies go gzipped (a body over 4 KB, to a provider that takes it).
 * /gzip probe NAME [MODEL] checks it with two small calls (plain, then gzipped) and saves what the server said;
 * /gzip NAME on|off sets it by hand. Ollama is never gzipped: it is this machine's server. */
static void cmd_gzip(const char *arg) {
    char buf[256] = "";
    if (arg) snprintf(buf, sizeof buf, "%s", arg);
    char *w[3] = { NULL, NULL, NULL }; int nw = 0;
    for (char *s = buf; nw < 3;) {
        while (*s == ' ') s++;
        if (!*s) break;
        w[nw++] = s;
        while (*s && *s != ' ') s++;
        if (*s) *s++ = 0;
    }
    if (nw == 0) {
        printf(C_BOLD "gzip request bodies" C_RESET C_DIM "  (a body over 4 KB; Ollama is never gzipped)" C_RESET "\n");
        if (!gzip_available()) printf(C_DIM "  this build has no zlib (ZLIB=0): nothing is gzipped" C_RESET "\n");
        for (int i = 0; provider_at(i); i++) {
            const provider_def *p = provider_at(i);
            bool on = false, saved = gzip_get(p->name, &on);
            const char *state = !saved ? "not probed" : on ? "on" : "off";
            if (saved && on && gzip_available() && !provider_gzip_wanted(p)) state = "on (refused this session)";
            else if (saved && on && !gzip_available()) state = "on (no zlib in this build)";
            const char *key = getenv(p->key_env);
            printf("  %-12s %-14s %s%s" C_RESET "  %s %s\n", p->name, p->label, saved && on ? C_GREEN : C_DIM, state,
                   p->key_env, key && *key ? "set" : "not set");
        }
        printf(C_DIM "  /gzip probe NAME [MODEL] checks one (two small calls); /gzip NAME on|off sets it" C_RESET "\n");
        return;
    }
    if (!strcmp(w[0], "probe")) {
        if (nw < 2) { printf(C_DIM "  /gzip probe NAME [MODEL]" C_RESET "\n"); return; }
        const provider_def *p = NULL;
        for (int i = 0; (p = provider_at(i)) != NULL; i++) if (!strcmp(p->name, w[1])) break;
        if (!p) { printf(C_RED "✗ no provider named %s (/advisor lists them)" C_RESET "\n", w[1]); return; }
        const char *model = nw == 3 ? w[2] : p->example;
        if (!model) { printf(C_RED "✗ %s needs a model to probe with: /gzip probe %s MODEL" C_RESET "\n", p->name, p->name); return; }
        if (http_busy()) { printf(C_RED "✗ a request is in flight: /gzip probe when it is done" C_RESET "\n"); return; }
        char advisor[200]; snprintf(advisor, sizeof advisor, "%s:%s", p->name, model);
        printf(C_DIM "  probing %s with %s: two calls of one token each" C_RESET "\n", p->name, model);
        char said[512] = "";
        int v = provider_gzip_probe(advisor, said, sizeof said);
        if (v < 0) { printf(C_YELLOW "  %s: %s — nothing saved" C_RESET "\n", p->name, said); return; }
        gzip_set(p->name, v == 1);
        config_save();
        printf("  %s: %s — gzip %s for %s, saved\n", p->name, said, v == 1 ? C_GREEN "on" C_RESET : "off", p->name);
        return;
    }
    if (nw == 2 && (!strcmp(w[1], "on") || !strcmp(w[1], "off"))) {
        const provider_def *p = NULL;
        for (int i = 0; (p = provider_at(i)) != NULL; i++) if (!strcmp(p->name, w[0])) break;
        if (!p) { printf(C_RED "✗ no provider named %s (/advisor lists them)" C_RESET "\n", w[0]); return; }
        bool on = !strcmp(w[1], "on");
        gzip_set(p->name, on);
        config_save();
        printf("  gzip %s for %s, saved%s\n", on ? "on" : "off", p->name,
               on && !gzip_available() ? " (this build has no zlib: nothing is compressed)" : on ? " — a refusal still falls back to plain" : "");
        return;
    }
    printf(C_DIM "  /gzip — the list · /gzip probe NAME [MODEL] · /gzip NAME on|off" C_RESET "\n");
}

/* `/model add ...`, `/model remove ...`, and `/model tier ...`: a word, so a model named "add" or "tier" would still be `/model tier:tag` */
static bool host_command(const char *arg) {
    return (!strncmp(arg, "add", 3) && (!arg[3] || arg[3] == ' ')) || (!strncmp(arg, "remove", 6) && (!arg[6] || arg[6] == ' '));
}
static bool tier_command(const char *arg) {
    return !strncmp(arg, "tier", 4) && (!arg[4] || arg[4] == ' ');
}

static void tier_apply(const char *tier) {
    service_tier_set("google", tier);
    provider_tier_reset();
    config_save();
    printf(C_GREEN "✓ service tier: %s" C_RESET C_DIM " (google)" C_RESET "\n", tier);
    const provider_def *pv = g_cfg.model && *g_cfg.model ? provider_find(g_cfg.model, NULL) : NULL;
    if (!pv || strcmp(pv->name, "google"))
        printf(C_DIM "  applies to google: models; the model in use is %s" C_RESET "\n",
               g_cfg.model && *g_cfg.model ? g_cfg.model : "(none)");
}

static void cmd_model_tier(const char *v) {
    while (*v == ' ') v++;
    char buf[64];
    snprintf(buf, sizeof buf, "%s", v);
    size_t len = strlen(buf);
    while (len && buf[len - 1] == ' ') buf[--len] = 0;
    static const struct { const char *name, *desc; } TIERS[] = {
        { "flex",     "half price, may queue under load (Google's default)" },
        { "standard", "regular price and latency" },
        { "priority", "fastest, costs more" },
    };
    enum { N_TIERS = sizeof TIERS / sizeof TIERS[0] };
    const char *saved = service_tier_saved("google");
    const char *cur = saved ? saved : "flex";
    if (buf[0]) {
        if (!service_tier_ok(buf)) { printf("usage: /model tier [flex|standard|priority]\n"); return; }
        tier_apply(buf);
        return;
    }
    if (!g_cfg.interactive || g_while_busy) {
        printf("service tier (google): " C_BOLD "%s" C_RESET "%s\n", cur, saved ? "" : C_DIM " (default)" C_RESET);
        for (int i = 0; i < N_TIERS; i++)
            printf(C_DIM "  %-8s %s" C_RESET "\n", TIERS[i].name, TIERS[i].desc);
        return;
    }
    const char *items[N_TIERS], *descs[N_TIERS];
    char dbuf[N_TIERS][160];
    int cur_idx = 0;
    for (int i = 0; i < N_TIERS; i++) {
        items[i] = TIERS[i].name;
        bool is_cur = !strcmp(TIERS[i].name, cur);
        if (is_cur) cur_idx = i;
        snprintf(dbuf[i], sizeof dbuf[i], "%s%s", TIERS[i].desc, is_cur ? " · current" : "");
        descs[i] = dbuf[i];
    }
    int r = term_select("Google service tier", items, descs, N_TIERS, cur_idx);
    if (r < 0) printf(C_DIM "service tier unchanged: %s" C_RESET "\n", cur);
    else tier_apply(items[r]);
}

/* /model add HOST URL [KEY_ENV] and /model remove HOST. A host is an OpenAI-compatible API (Chat Completions at
 * URL/chat/completions, its models at URL/models): an advisor, and a worker of /goal — as xAI and OpenAI are. The
 * model doing the work stays a local one or anthropic:. Saved in the config as host.NAME=URL|KEY_ENV; the key is
 * read from KEY_ENV at each call and never saved. A name must not be one an installed Ollama model already has
 * (qwen3 when qwen3:8b is installed), because NAME:TAG would then be read as that host. */
static void cmd_model_host(const char *arg) {
    char buf[1024]; snprintf(buf, sizeof buf, "%s", arg);
    char *w[4] = { NULL, NULL, NULL, NULL }; int nw = 0;
    for (char *s = buf; nw < 4;) {
        while (*s == ' ') s++;
        if (!*s) break;
        w[nw++] = s;
        while (*s && *s != ' ') s++;
        if (*s) *s++ = 0;
    }
    if (!strcmp(w[0], "remove")) {
        if (nw != 2) { printf(C_DIM "  /model remove HOST — the hosts /advisor lists" C_RESET "\n"); return; }
        if (!provider_host_remove(w[1])) { printf(C_RED "✗ no host named %s (/model add adds one)" C_RESET "\n", w[1]); return; }
        config_save();
        printf(C_GREEN "✓ removed host %s" C_RESET "\n", w[1]);
        size_t hl = strlen(w[1]);
        if (g_cfg.advisor && !strncasecmp(g_cfg.advisor, w[1], hl) && g_cfg.advisor[hl] == ':')
            printf(C_DIM "  the advisor is still %s: /advisor to choose another" C_RESET "\n", g_cfg.advisor);
        return;
    }
    if (nw < 3 || nw > 4) {
        printf(C_DIM "  /model add HOST URL [KEY_ENV] — an OpenAI-compatible API, e.g.\n"
                     "    /model add openrouter https://openrouter.ai/api/v1 OPENROUTER_API_KEY" C_RESET "\n");
        return;
    }
    if (http_busy()) { printf(C_RED "✗ a request is in flight: /model add when it is done" C_RESET "\n"); return; }
    char err[200] = "";
    if (!provider_name_ok(w[1], err, sizeof err)) { printf(C_RED "✗ %s" C_RESET "\n", err); return; }
    cJSON *list = ollama_list_models_quiet(MODEL_LIST_WAIT_MS);   /* NULL: the server is down, and the check is skipped */
    size_t hl = strlen(w[1]);
    for (int i = 0; list && i < cJSON_GetArraySize(list); i++) {
        cJSON *nm = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(list, i), "name");
        if (cJSON_IsString(nm) && !strncasecmp(nm->valuestring, w[1], hl) && nm->valuestring[hl] == ':') {
            printf(C_RED "✗ %s is an installed model's name (%s): %s:TAG would be read as the host — choose another name" C_RESET "\n", w[1], nm->valuestring, w[1]);
            cJSON_Delete(list);
            return;
        }
    }
    cJSON_Delete(list);
    if (provider_host_add(w[1], w[2], nw == 4 ? w[3] : NULL, err, sizeof err) != 0) { printf(C_RED "✗ %s" C_RESET "\n", err); return; }
    config_save();
    const provider_def *p = NULL;
    for (int i = 0; (p = provider_at(i)) != NULL; i++) if (p->host && !strcmp(p->name, w[1])) break;
    if (!p) return;
    const char *key = getenv(p->key_env);
    printf(C_GREEN "✓ host %s: %s, key from %s (%s)" C_RESET "\n", p->name, p->url, p->key_env, key && *key ? "set" : "not set");
    printf(C_DIM "  use it as /advisor %s:MODEL, or a /goal worker; %s must be exported before corbienest starts (it is never saved)" C_RESET "\n", p->name, p->key_env);
}

/* /model's picker: the Ollama server's models, then the hosted ones that can do the work ("anthropic:ID", "openai:ID",
 * "google:ID", "xai:ID"): Anthropic's always, so that it says why when its key is missing, and those of the others whose key is in the
 * environment. Their lists hold every model a provider serves, so embeddings, images and speech are left out (provider_model_chat).
 * A list that cannot be had says why, under the menu's place; the menu is empty only when all are. */
static void cmd_model_picker(void) {
    cJSON *list = ollama_list_models();   /* NULL: the server is down, and it has said so */
    const provider_def *p;
    const provider_def *hp[8]; cJSON *hl[8]; int nhp = 0, nh = 0;
    sbuf nokey; sb_init(&nokey);   /* the providers that could do the work if their key were set: said below, once, with how to set it */
    const char *nokey_env = "API_KEY";   /* the first of their variables, as the example */
    for (int i = 0; (p = provider_at(i)) && nhp < 8; i++) {
        const char *key = getenv(p->key_env);
        if (!provider_works(p)) continue;
        if (!(key && *key)) { if (!nokey.len) nokey_env = p->key_env; sb_printf(&nokey, "%s%s (%s)", nokey.len ? ", " : "", p->label, p->key_env); continue; }
        const char *why = NULL;
        cJSON *l = model_list_get(provider_slot_of(p), p, &why);
        if (!l && why) printf(C_DIM "%s models: %s" C_RESET "\n", p->label, why);
        hp[nhp] = p; hl[nhp] = l; nhp++;
        nh += l ? cJSON_GetArraySize(l) : 0;
    }
    int nl = list ? cJSON_GetArraySize(list) : 0, n = nl + nh;
    if (nokey.len)
        printf(C_YELLOW "no API key for %s" C_RESET C_DIM " — before starting corbienest: `export %s=…` (never saved)" C_RESET "\n",
               nokey.data, nokey_env);
    sb_free(&nokey);
    if (n == 0) { if (list) printf(C_YELLOW "no models installed — run: ollama pull <model>" C_RESET "\n"); cJSON_Delete(list); return; }
    const char **names = xmalloc(sizeof(char*) * (size_t)n);
    const char **descs = xmalloc(sizeof(char*) * (size_t)n);
    char **own = xmalloc(sizeof(char*) * (size_t)n * 2);   /* what this function allocated: descriptions, and the hosted names */
    int nown = 0, current = -1;
    int k = 0;
    for (int i = 0; i < nl; i++) {
        cJSON *m = cJSON_GetArrayItem(list, i);
        const char *mn = json_str(m, "name", NULL);
        if (!mn) continue;
        names[k] = mn;
        bool tools = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "tools"));
        bool think = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(m, "thinking"));
        const char *size = json_str(m, "size", "");
        sbuf d; sb_init(&d);
        sb_printf(&d, "%-7s %s%s", size, tools ? "tools" : "chat-only", think ? " · thinking" : "");
        char *dt = sb_detach(&d); own[nown++] = dt; descs[k] = dt;
        if (g_cfg.model && !strcmp(names[k], g_cfg.model)) current = k;
        k++;
    }
    for (int h = 0; h < nhp; h++) {
        cJSON *m;
        cJSON_ArrayForEach(m, hl[h]) {
            cJSON *id = cJSON_GetObjectItemCaseSensitive(m, "id"), *name = cJSON_GetObjectItemCaseSensitive(m, "name");
            if (!cJSON_IsString(id) || !provider_model_chat(hp[h], id->valuestring)) continue;
            sbuf nm; sb_init(&nm); sb_printf(&nm, "%s:%s", hp[h]->name, id->valuestring);
            char *nt = sb_detach(&nm); own[nown++] = nt; names[k] = nt;
            sbuf d; sb_init(&d);
            sb_printf(&d, "%s%s%s", hp[h]->label, cJSON_IsString(name) ? " · " : "", cJSON_IsString(name) ? name->valuestring : "");
            char *dt = sb_detach(&d); own[nown++] = dt; descs[k] = dt;
            if (g_cfg.model && !strcmp(names[k], g_cfg.model)) current = k;
            k++;
        }
    }
    n = k;
    int r = n > 0 ? term_select("Select model", names, descs, n, current) : -1;
    if (r >= 0) {
        free(g_cfg.model); g_cfg.model = xstrdup(names[r]);
        refresh_model_caps(false); config_save();
        printf(C_GREEN "✓ model set to %s" C_RESET "%s%s\n", g_cfg.model, g_model_tools ? "" : C_DIM " (chat-only: no tool support)" C_RESET, model_effort_note());
    } else printf(C_DIM "model unchanged: %s" C_RESET "\n", g_cfg.model);
    for (int i = 0; i < nown; i++) free(own[i]);
    free(own); free(names); free(descs); cJSON_Delete(list);   /* (the hosted lists are the cache's: not freed here) */
}

/* ---------- /effort: how hard a model thinks ----------
 * /think says *when* the model thinks (every call, the first call of a request, never); /effort
 * says how hard, in the levels that model has — see model_info and think_decide(). It is kept
 * per model, and the same command serves the advisor's model (/advisor effort). */
static const char *effort_in_use(const char *model, const model_info *mi) {   /* what is sent; NULL = left to the model */
    return effort_resolve(mi, effort_get(model), NULL);
}

/* "off · low · medium · high" */
static void effort_choices(const model_info *mi, sbuf *b) {
    if (mi->think_off) sb_puts(b, "off");
    if (mi->think_on) sb_printf(b, "%son", b->len ? " · " : "");
    for (int i = 0; i < mi->n_think_levels; i++) sb_printf(b, "%s%s", b->len ? " · " : "", mi->think_levels[i]);
}

static const char *effort_label(const char *model, const model_info *mi) {
    static char b[96];
    const char *e = effort_in_use(model, mi);
    if (!mi->thinking) snprintf(b, sizeof b, "none (the model cannot think)");
    else if (e) snprintf(b, sizeof b, "%s", e);
    else snprintf(b, sizeof b, "default%s%s%s", mi->think_default[0] ? " (" : "", mi->think_default, mi->think_default[0] ? ")" : "");
    return b;
}

static const char *think_label(void) {
    static char b[160];
    const char *base = g_cfg.think < 0 ? "auto (first call of a request only)" : g_cfg.think ? "on (every call)" : "off";
    const char *e = effort_in_use(g_cfg.model, &g_model_info);
    bool own = e && strcmp(e, "off") && strcmp(e, "on") && effort_supported(&g_model_info, e) == 1;
    if (own && g_cfg.think < 0) snprintf(b, sizeof b, "auto — but effort %s goes with every call (see /effort)", e);
    else if (e && g_cfg.think) snprintf(b, sizeof b, "%s · effort %s", base, e);
    else snprintf(b, sizeof b, "%s", base);
    return b;
}

static void effort_report(const char *who, const char *model, const model_info *mi) {
    if (!mi->thinking) { printf("%seffort: " C_DIM "%s cannot think, so there is nothing to set — models that can are marked 'thinking' in /models" C_RESET "\n", who, model); return; }
    sbuf c; sb_init(&c); effort_choices(mi, &c);
    printf("%seffort: " C_BOLD "%s" C_RESET C_DIM " · %s offers: %s%s" C_RESET "\n", who, effort_label(model, mi), model, c.data ? c.data : "",
           mi->think_declared || mi->n_think_levels ? "" : " (no levels of its own, as far as the server says)");
    sb_free(&c);
}

/* Set it, or say why not. Returns true when something was set. */
static bool effort_apply(const char *who, const char *model, const model_info *mi, const char *level) {
    if (!strcmp(level, "default") || !strcmp(level, "reset")) {
        effort_set(model, NULL); config_save();
        printf(C_GREEN "✓ %seffort: %s" C_RESET C_DIM " — left to %s" C_RESET "\n", who, effort_label(model, mi), model);
        return true;
    }
    bool mapped = false;
    const char *sent = mi->thinking ? effort_resolve(mi, level, &mapped) : NULL;
    int ok = sent ? (mapped ? 1 : effort_supported(mi, level)) : 0;
    if (ok == 0) {
        sbuf c; sb_init(&c); effort_choices(mi, &c);
        if (!mi->thinking) printf(C_RED "%s cannot think" C_RESET " — there is no effort to set for it\n", model);
        else if (!strcmp(level, "off") && !mi->think_off) printf(C_RED "%s cannot stop thinking" C_RESET " — its levels: %s\n", model, c.data ? c.data : "");
        else printf(C_RED "%s has no effort '%s'" C_RESET " — it offers: %s · default\n", model, level, c.data ? c.data : "");
        sb_free(&c);
        return false;
    }
    effort_set(model, level);
    bool woke = false;   /* a level is no use to the model doing the work while /think is off; another model's call never reads /think */
    if (strcmp(level, "off") && g_cfg.think == 0 && model_same(model, g_cfg.model)) { g_cfg.think = -1; woke = true; }
    config_save();
    printf(C_GREEN "✓ %seffort: %s" C_RESET C_DIM " for %s%s" C_RESET "\n", who, level, model, woke ? " · /think was off: now auto" : "");
    if (mapped) printf(C_DIM "  sent as %s, its strongest level" C_RESET "\n", sent);
    if (ok < 0) printf(C_DIM "  %s is not known to act on levels: the server takes '%s' as plain on" C_RESET "\n", model, level);
    else if (strcmp(level, "off") && strcmp(level, "on") && g_cfg.think < 0 && !*who)
        printf(C_DIM "  sent with every model call: the level is written into the top of the prompt, so dropping it for the tool rounds (/think auto) would make the server read the conversation again each time" C_RESET "\n");
    return true;
}

static void effort_command(const char *who, const char *model, const model_info *mi, const char *arg) {
    if (arg) { effort_apply(who, model, mi, arg); return; }
    if (!mi->thinking || !g_cfg.interactive || g_while_busy) { effort_report(who, model, mi); return; }
    const char *items[EFFORT_LEVELS_MAX + 3], *descs[EFFORT_LEVELS_MAX + 3];
    char dbuf[EFFORT_LEVELS_MAX + 3][160];
    const char *cur = effort_in_use(model, mi);
    int n = 0, current = 0;
    #define ITEM(name, ...) do { items[n] = (name); snprintf(dbuf[n], sizeof dbuf[n], __VA_ARGS__); \
        if (mi->think_default[0] && !strcmp(mi->think_default, (name))) strncat(dbuf[n], " · what the model does by itself", sizeof dbuf[n] - strlen(dbuf[n]) - 1); \
        if (cur && !strcmp(cur, (name))) { strncat(dbuf[n], " · current", sizeof dbuf[n] - strlen(dbuf[n]) - 1); current = n; } \
        descs[n] = dbuf[n]; n++; } while (0)
    ITEM("default", "leave it to the model%s%s%s", mi->think_default[0] ? " (" : "", mi->think_default, mi->think_default[0] ? ")" : "");
    if (!cur) strncat(dbuf[0], " · current", sizeof dbuf[0] - strlen(dbuf[0]) - 1);
    if (mi->think_off) ITEM("off", "no thinking: fastest");
    if (mi->think_on) ITEM("on", mi->n_think_levels ? "think" : "think — this model has no levels");
    for (int i = 0; i < mi->n_think_levels; i++)
        ITEM(mi->think_levels[i], "%s", i == 0 ? "the least thinking" : i == mi->n_think_levels - 1 ? "the most thinking: slowest" : "");
    #undef ITEM
    char title[256]; snprintf(title, sizeof title, "%s%sffort for %s", who, *who ? "e" : "E", model);
    int r = term_select(title, items, descs, n, current);
    if (r < 0) printf(C_DIM "%seffort unchanged: %s" C_RESET "\n", who, effort_label(model, mi));
    else effort_apply(who, model, mi, items[r]);
}
/* /effort parallel [on|off|auto|N]: whether the task calls of one reply run as sub-agents at the same time (tasks_batch) */
static bool effort_is_parallel(const char *arg) { return arg && !strncmp(arg, "parallel", 8) && (arg[8] == ' ' || !arg[8]); }
static void effort_parallel(const char *v) {
    while (*v == ' ') v++;
    if (!*v) {
        if (!g_cfg.parallel_tasks) { printf("parallel: off" C_DIM " — the task calls of one reply run one after another; /effort parallel on to change it" C_RESET "\n"); return; }
        if (g_cfg.parallel_n > 0) printf("parallel: on" C_DIM " — the task calls of one reply run as sub-agents at the same time, %d at once" C_RESET "\n", g_cfg.parallel_n);
        else printf("parallel: on" C_DIM " — the task calls of one reply run as sub-agents at the same time, as many at once as the reply has (2 to %d)" C_RESET "\n", PARALLEL_AUTO_MAX);
        return;
    }
    bool want; int n;
    if (parallel_parse(v, &want, &n) != 0) { printf("usage: /effort parallel on|off|auto|N   (N: 1 to %d sub-agents at once; auto: by the size of the reply, 2 to %d)\n", ORCH_PARALLEL_MAX, PARALLEL_AUTO_MAX); return; }
    bool changed = want != g_cfg.parallel_tasks;
    if (want && n >= 0 && n != g_cfg.parallel_n) changed = true;
    g_cfg.parallel_tasks = want;
    if (want && n >= 0) g_cfg.parallel_n = n;
    if (changed) tools_rebuild();   /* the task tool's description says so */
    config_save();
    if (!want) printf(C_GREEN "✓ parallel = off" C_RESET C_DIM " — one sub-agent after another" C_RESET "\n");
    else if (g_cfg.parallel_n > 0) printf(C_GREEN "✓ parallel = on" C_RESET C_DIM " — the task calls of one reply run together, %d at once; each sub-agent is in the strip while it runs" C_RESET "\n", g_cfg.parallel_n);
    else printf(C_GREEN "✓ parallel = on" C_RESET C_DIM " — the task calls of one reply run together, as many at once as the reply has (2 to %d); each sub-agent is in the strip while it runs" C_RESET "\n", PARALLEL_AUTO_MAX);
}
static void cmd_effort(const char *arg) {
    if (effort_is_parallel(arg)) { effort_parallel(arg + 8); return; }
    effort_command("", g_cfg.model, &g_model_info, arg);
}

/* /subagent [MODEL|default] and /subagent effort [LEVEL|default]: the model sub-agents (task) run on, and
 * how hard it thinks. A model is asked of its server first, so a wrong name is refused there and then. */
static void subagent_report(void) {
    const char *m = subagent_model();
    printf("sub-agents run on " C_BOLD "%s" C_RESET "%s\n", m ? m : g_cfg.model ? g_cfg.model : "(no model)",
           m ? "" : C_DIM " — the model doing the work" C_RESET);
    if (m && !(g_subagent_info_for && !strcmp(g_subagent_info_for, m)))
        printf(C_DIM "  its levels are read when a sub-agent first runs on it, or with /subagent %s" C_RESET "\n", m);
    else if (g_cfg.model)
        printf(C_DIM "  effort: %s" C_RESET "\n", effort_label(m ? m : g_cfg.model, m ? &g_subagent_info : &g_model_info));
}
static void cmd_subagent(const char *arg) {
    if (!arg) { subagent_report(); return; }
    if (!strncmp(arg, "effort", 6) && (arg[6] == ' ' || !arg[6])) {
        const char *v = arg + 6; while (*v == ' ') v++;
        if (!*v) { subagent_report(); return; }
        if (!g_cfg.model) { printf(C_DIM "no model is set" C_RESET "\n"); return; }
        if (!subagent_model()) { effort_apply("subagent ", g_cfg.model, &g_model_info, v); return; }   /* the same model: its effort is the one it has */
        if (!subagent_info()) { printf(C_RED "✗ %s" C_RESET "\n", g_subagent_err); return; }
        effort_apply("subagent ", subagent_model(), &g_subagent_info, v);
        return;
    }
    if (!strcmp(arg, "default")) {
        free(g_cfg.subagent); g_cfg.subagent = NULL; free(g_subagent_info_for); g_subagent_info_for = NULL;
        config_save();
        printf(C_GREEN "✓ sub-agents run on the model doing the work" C_RESET "\n");
        return;
    }
    const provider_def *pv = provider_find(arg, NULL);
    if (pv && !provider_works(pv)) { printf(C_RED "✗ %s is an advisor only: the sub-agents need a model that does the work (a local one, or anthropic:, openai:, xai:, google:)" C_RESET "\n", pv->label); return; }
    char *prev = g_cfg.subagent;
    g_cfg.subagent = xstrdup(arg);
    if (!subagent_info()) { free(g_cfg.subagent); g_cfg.subagent = prev; printf(C_RED "✗ %s" C_RESET "\n", g_subagent_err); return; }
    free(prev); config_save();
    printf(C_GREEN "✓ sub-agents run on %s" C_RESET "%s\n", arg, model_same(arg, g_cfg.model) ? C_DIM " — the model doing the work" C_RESET : "");
}
static void cmd_status(void) {
    printf(C_BOLD "model      " C_RESET "%s%s\n", g_cfg.model, g_model_tools ? "" : C_DIM " (no tool support)" C_RESET);
    if (model_hosted()) {
        const char *mid = NULL;
        const provider_def *pv = provider_find(g_cfg.model, &mid);
        printf(C_BOLD "api        " C_RESET "%s\n", pv ? provider_base_url(pv) : "");
        if (pv && !strcmp(pv->name, "google")) {
            const char *t = provider_service_tier(pv, mid);
            printf(C_BOLD "tier       " C_RESET "%s\n", t ? t : "standard");
        }
    } else printf(C_BOLD "host       " C_RESET "%s\n", g_cfg.host);
    printf(C_BOLD "cwd        " C_RESET "%s\n", g_cwd);
    printf(C_BOLD "messages   " C_RESET "%d\n", cJSON_GetArraySize(g_messages));
    printf(C_BOLD "%s" C_RESET "last prompt %d tokens", model_hosted() ? "budget     " : "context    ", g_session.last_prompt_tokens);
    if (g_cfg.num_ctx > 0) printf(" of %d (%d%%)", g_cfg.num_ctx, (int)(100.0 * g_session.last_prompt_tokens / g_cfg.num_ctx)); else printf(" (num_ctx: server default)");
    if (g_model_max_ctx > 0) printf(" · model max %d%s", g_model_max_ctx, g_model_max_ctx > g_cfg.num_ctx ? " (/ctx to enlarge)" : "");
    printf("\n" C_BOLD "tokens     " C_RESET "%ld this session (%ld in · %ld generated)\n", g_session.prompt_tokens + g_session.eval_tokens, g_session.prompt_tokens, g_session.eval_tokens);
    printf(C_BOLD "tools      " C_RESET "%s%s\n", (g_cfg.no_tools || !g_model_tools) ? "off" : "on",
           (g_cfg.no_tools || !g_model_tools) ? "" : (g_cfg.web ? C_DIM " · web on" C_RESET : C_DIM " · web off" C_RESET));
    printf(C_BOLD "mode       " C_RESET "%s%s" C_RESET "\n", g_cfg.mode == MODE_AUTO ? C_RED : g_cfg.mode == MODE_PLAN ? C_CYAN : g_cfg.mode == MODE_ACCEPT_EDITS ? C_ORANGE : "", mode_label(g_cfg.mode));
    printf(C_BOLD "think      " C_RESET "%s, %s\n", g_cfg.think < 0 ? "auto (first call of a request only)" : g_cfg.think ? "on (every call)" : "off", g_cfg.show_thinking ? "shown" : "hidden");
    printf(C_BOLD "shown      " C_RESET "bash %s · read_file %s · grep %s · list_dir %s · index %s · web_fetch %s · web_search %s · edit_file %s · write_file %s" C_DIM " · /config" C_RESET "\n",
           g_cfg.show_bash ? "yes" : "no", g_cfg.show_read ? "yes" : "no", g_cfg.show_grep ? "yes" : "no", g_cfg.show_list ? "yes" : "no", g_cfg.show_index ? "yes" : "no", g_cfg.show_fetch ? "yes" : "no", g_cfg.show_search ? "yes" : "no", g_cfg.show_edit ? "yes" : "no", g_cfg.show_write ? "yes" : "no");
    { sbuf c; sb_init(&c); effort_choices(&g_model_info, &c);
      printf(C_BOLD "effort     " C_RESET "%s%s%s" C_RESET "\n", effort_label(g_cfg.model, &g_model_info), c.len ? C_DIM " · /effort: " : "", c.len ? c.data : ""); sb_free(&c); }
    if (g_cfg.advisor) printf(C_BOLD "advisor    " C_RESET "%s" C_DIM " · guidance %s · %d consultation%s this session%s" C_RESET "\n", g_cfg.advisor, advisor_guidance()->name,
                              g_session.advisor_calls, g_session.advisor_calls == 1 ? "" : "s", g_model_tools && !g_cfg.no_tools ? "" : " · idle: the agent has no tools to ask it with");
    printf(C_BOLD "temp       " C_RESET "%s", g_cfg.temperature < 0 ? "default\n" : ""); if (g_cfg.temperature >= 0) printf("%g\n", g_cfg.temperature);
    if (model_hosted()) {
        printf(C_BOLD "keep_alive " C_RESET C_DIM "unused — a hosted model is not kept loaded" C_RESET "\n");
        printf(C_BOLD "draft      " C_RESET C_DIM "unused — a hosted model has no draft model" C_RESET "\n");
    } else {
        printf(C_BOLD "keep_alive " C_RESET "%s\n", g_cfg.keep_alive ? g_cfg.keep_alive : "server default (5m)");
        if (g_cfg.draft >= 0) printf(C_BOLD "draft      " C_RESET "%d (draft_num_predict, %s)\n", g_cfg.draft, g_cfg.draft ? "speculative decoding / MTP" : "speculative decoding off");
        check_model_placement(true);
    }
    if (g_project_instructions) printf(C_BOLD "project    " C_RESET "instructions file loaded\n");
    if (g_cfg.index && g_repo_index) {
        idx_stats st; repo_index_stats(g_repo_index, &st);
        printf(C_BOLD "index      " C_RESET "on · %d files · %d symbols · %d refs · repo map %s", st.files, st.symbols, st.edges, g_cfg.index_map ? "on" : "off");
        if (g_cfg.index_embed && *g_cfg.index_embed) printf(" · embed %s (%d vecs)", g_cfg.index_embed, st.embed_count);
        printf("\n");
    } else printf(C_BOLD "index      " C_RESET "%s\n", g_cfg.index ? "on · smart read_file (>800L), list_dir & grouped grep" : "off");
    printf(C_BOLD "memory     " C_RESET "%s%s\n", g_cfg.memory ? "on" : "off", memory_text() ? " · " MEMORY_PATH " loaded" : "");
    if (g_session_id[0]) printf(C_BOLD "session    " C_RESET "%s · resume later with: corbienest --resume %s\n", g_session_id, g_session_id);
    else printf(C_BOLD "session    " C_RESET "(nothing saved yet)\n");
}

/* Summarise the conversation and start again from the summary. Returns true when it did.
 *
 * `resuming` says who speaks next. At the prompt (false) the compacted conversation ends with
 * an assistant turn, so whatever the user types next follows one. In the middle of a turn
 * (true) it must end with a user turn instead: the model has a job half done — a tool result
 * it never got to read, a task several rounds in — and a conversation that ends with the
 * assistant asking "how should we continue?" makes it stop and wait for an answer that is
 * never coming, dropping the work. So the summary is handed back as a request to carry on,
 * with `request` (the user's own words, if we still have them) appended. */
static bool compact_conversation(bool resuming, const char *request) {
    if (cJSON_GetArraySize(g_messages) == 0) { printf(C_DIM "nothing to compact" C_RESET "\n"); return false; }
    /* a copy: `request` points into the conversation this is about to delete */
    char *ask = NULL; bool ask_cut = false;
    if (request && *request) {
        size_t len = strlen(request), keep = utf8_cut(request, len, COMPACT_REQUEST_MAX);   /* UTF-8 boundary */
        ask = xstrndup(request, keep); ask_cut = keep < len;
    }
    memory_flush();   /* learn from the detail before it is summarised away */
    printf(C_DIM "compacting conversation…" C_RESET "\n");
    cJSON *msgs = messages_with_system();
    cJSON *u = cJSON_CreateObject();
    cJSON_AddStringToObject(u, "role", "user");
    cJSON_AddStringToObject(u, "content",
        "Write a detailed summary of our conversation so far, to be used as context for continuing the work. "
        "Include: the user's goals and requests, what has been done (files read/changed, commands run, results), key findings, "
        "decisions made, and what remains to be done. Be specific about file paths and code details. Output only the summary.");
    cJSON_AddItemToArray(msgs, u);
    chat_stats st; bool aborted;
    ollama_call.think = 0; ollama_call.followup = true; ollama_call.busy = "compacting";   /* a summary needs no thinking; keep it quick — but it is the conversation's own prompt */
    cJSON *reply = model_chat(msgs, NULL, &st, &aborted);
    ollama_call_reset();
    cJSON_Delete(msgs);
    account(&st);
    term_status_refresh();
    if (!reply || aborted) { free(ask); if (reply) cJSON_Delete(reply); printf(C_YELLOW "compact cancelled" C_RESET "\n"); return false; }
    cJSON *sc = cJSON_GetObjectItemCaseSensitive(reply, "content");
    const char *summary = cJSON_IsString(sc) ? sc->valuestring : "";
    const char *sp = summary; while (*sp == ' ' || *sp == '\n' || *sp == '\t' || *sp == '\r') sp++;
    if (!*sp) {   /* a reasoning-only or capped reply: the conversation must not be replaced by an empty summary */
        free(ask); cJSON_Delete(reply);
        printf(C_YELLOW "compact failed: the model returned no summary — the conversation is unchanged" C_RESET "\n");
        return false;
    }
    cJSON_Delete(g_messages); g_messages = cJSON_CreateArray(); g_prev_request_first = -1;
    notices_clear();   /* the messages they stood between are gone: a summary is one message */
    sbuf b; sb_init(&b);
    sb_printf(&b, "This conversation was compacted. Summary of the previous conversation:\n\n%s\n\nContinue from here.", summary);
    if (resuming) {
        sb_puts(&b, " The work in the summary is unfinished: pick it up where it left off and carry on until it is done. "
                    "Do not start over, do not summarise what happened, and do not ask what to do next — act.");
        if (ask) sb_printf(&b, "\n\nThe request you are working on, as it was made:\n\n%s%s", ask, ask_cut ? "\n[…truncated]" : "");
    }
    add_message("user", b.data);
    if (!resuming) add_message("assistant", "Understood, I have the context from the summary. How should we continue?");
    sb_free(&b); free(ask); cJSON_Delete(reply);
    g_session.last_prompt_tokens = 0;   /* unknown until the next request; also stops auto-compact re-firing */
    g_compact_tried_at = -1;
    g_sug_seen = -1;
    tools_read_cache_clear();
    g_stream_seen = cJSON_GetArraySize(g_messages);   /* the array is a new, shorter one: what follows is written, from here */
    printf(C_GREEN "✓ conversation compacted%s" C_RESET "\n", resuming ? " — continuing" : "");
    return true;
}

/* Auto-compact: once the last request used AUTO_COMPACT_PCT% or more of the context
 * window, summarise the conversation before sending anything else. A failed attempt
 * is not retried until the usage figure changes (a new request came through).
 * `resuming`/`request`: see compact_conversation(). */
static bool maybe_auto_compact(bool resuming, const char *request) {
    if (g_cfg.num_ctx <= 0) return false;
    int est = ctx_estimate(), pct = (int)(100.0 * est / g_cfg.num_ctx);
    if (pct < AUTO_COMPACT_PCT || est == g_compact_tried_at) return false;
    g_compact_tried_at = est;
    printf(C_YELLOW "⚠ context %d%% full — auto-compacting" C_RESET "\n", pct);
    return compact_conversation(resuming, request);
}

static void cmd_save(const char *arg) {
    char path[PATH_MAX];
    if (arg && *arg) snprintf(path, sizeof path, "%s", arg);
    else { time_t t = time(NULL); strftime(path, sizeof path, "corbienest-%Y%m%d-%H%M%S.md", localtime(&t)); }
    sbuf b; sb_init(&b);
    sb_printf(&b, "# corbienest transcript (%s)\n\n", g_cfg.model);
    cJSON *m; cJSON_ArrayForEach(m, g_messages) {
        const char *role = json_str(m, "role", "?");
        cJSON *c = cJSON_GetObjectItemCaseSensitive(m, "content");
        if (!strcmp(role, "tool")) { cJSON *tn = cJSON_GetObjectItemCaseSensitive(m, "tool_name"); sb_printf(&b, "<details><summary>tool result: %s</summary>\n\n```\n%s\n```\n</details>\n\n", cJSON_IsString(tn) ? tn->valuestring : "?", c && cJSON_IsString(c) ? c->valuestring : ""); continue; }
        sb_printf(&b, "## %s\n\n%s\n\n", role, c && cJSON_IsString(c) ? c->valuestring : "");
        cJSON *tc = cJSON_GetObjectItemCaseSensitive(m, "tool_calls");
        if (tc) { char *s = cJSON_PrintUnformatted(tc); if (s) { sb_printf(&b, "```json\n%s\n```\n\n", s); free(s); } }
    }
    if (write_whole_file(path, b.data, b.len) == 0) printf(C_GREEN "✓ saved %s" C_RESET "\n", path);
    else printf(C_RED "✗ cannot write %s: %s" C_RESET "\n", path, strerror(errno));
    sb_free(&b);
}

/* /history [N]: the most recent queries, oldest first (↑/↓ at the prompt recalls them) */
static void cmd_history(const char *arg) {
    int total = hist_count();
    if (!total) { printf(C_DIM "no history yet" C_RESET "\n"); return; }
    int want = arg ? atoi(arg) : 20;
    if (want <= 0) want = 20;
    if (want > total) want = total;
    printf(C_BOLD "last %d of %d quer%s" C_RESET " " C_DIM "(↑/↓ at the prompt recalls them · the latest 100 are kept)" C_RESET "\n", want, total, total == 1 ? "y" : "ies");
    int w = term_width() - 8; if (w < 20) w = 20;
    for (int i = total - want; i < total; i++) {
        const char *q = hist_get(i);
        size_t n = strcspn(q, "\n"), cut = utf8_cut(q, n, (size_t)w);
        printf(C_DIM "%4d" C_RESET "  %.*s%s\n", i + 1, (int)cut, q, cut < n || q[n] ? "…" : "");
    }
}

/* returns 1 to quit, -1 if a skill's model turn was interrupted */
static void host_warning(const char *lead);
/* the command line the program was started with: /ui starts it again with the screen changed */
static char **g_argv = NULL;
static int g_argc = 0;

/* /ui [ansi|notcurses]: the choice is saved, the session with it, and the program starts again on the
 * same session (--resume) with the other screen. Only from the prompt: a turn in flight keeps its screen. */
/* /ui theme: the picker (a modal list of the themes, the one in use marked), or /ui theme NAME. The theme is saved,
 * and the screen takes it at once: the conversation is painted again from the model, the notcurses screen draws next frame. */
static void cmd_ui_theme(const char *name) {
    int n = theme_count(), cur = 0;
    const char *items[32], *descs[32];
    if (n > 32) n = 32;
    for (int i = 0; i < n; i++) {
        items[i] = theme_name(i);
        descs[i] = !strcmp(theme_name(i), g_theme->name) ? "in use" : "";
        if (!strcmp(theme_name(i), g_theme->name)) cur = i;
    }
    if (!name) {
        int pick = term_select("Colour theme", items, descs, n, cur);
        if (pick < 0) return;
        name = items[pick];
    }
    if (!theme_set(name)) { printf("no theme named %s (themes: ", name); for (int i = 0; i < n; i++) printf("%s%s", i ? ", " : "", items[i]); printf(")\n"); return; }
    free(g_cfg.theme); g_cfg.theme = !strcmp(name, "default") ? NULL : xstrdup(name);
    config_save();
    term_repaint();
    printf("theme: %s\n", name);
}

/* The running binary's path, for a restart (/ui). /proc/self/exe exists on Linux only: on macOS it does not, the
 * exec failed, and the screen had already been given back. */
const char *self_exe_path(void) {
    static char buf[4096];
#if defined(__APPLE__)
    uint32_t n = sizeof buf;
    if (_NSGetExecutablePath(buf, &n) == 0) return buf;
#else
    ssize_t k = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (k > 0) { buf[k] = 0; return buf; }
#endif
    return g_argv[0];   /* a relative or PATH name: exec finds it as it was started */
}

static void cmd_ui(const char *arg) {
    const char *now = ui_is_nc(g_cfg.ui) ? "notcurses" : "ansi";
    if (arg && !strncmp(arg, "theme", 5) && (arg[5] == ' ' || !arg[5])) {
        const char *name = arg[5] ? arg + 5 : NULL;
        while (name && *name == ' ') name++;
        cmd_ui_theme(name && *name ? name : NULL);
        return;
    }
    if (!arg) {
        printf("screen: %s%s" C_RESET "%s\n", now, g_ui_nc ? " (running)" : "",
               nc_compiled() ? "" : C_DIM "  · notcurses is not in this build (it was not installed when built)" C_RESET);
        printf("theme: %s\n", g_theme->name);
        printf(C_DIM "  /ui ansi | /ui notcurses | /ui theme [NAME]" C_RESET "\n");
        return;
    }
    if (strcmp(arg, "ansi") && strcmp(arg, "notcurses")) { printf("usage: /ui ansi|notcurses\n"); return; }
    if (!strcmp(arg, "notcurses") && !nc_compiled()) {
        printf(C_YELLOW "the notcurses screen is not in this build: install notcurses (libnotcurses-dev) and run make again" C_RESET "\n");
        return;
    }
    if (!strcmp(arg, now) && (g_ui_nc == (!strcmp(arg, "notcurses")))) { printf("already on the %s screen\n", arg); return; }
    free(g_cfg.ui); g_cfg.ui = !strcmp(arg, "notcurses") ? xstrdup("notcurses") : NULL;
    config_save();
    if (memory_pending()) memory_flush();
    session_save();
    /* the same command line, with --ui and --resume replaced */
    char **na = xmalloc(sizeof *na * (size_t)(g_argc + 6));
    int n = 0;
    na[n++] = g_argv[0];   /* execv's argv[0] */
    for (int i = 1; i < g_argc; i++) {
        const char *a = g_argv[i];
        if (!strcmp(a, "--ui")) { i++; continue; }
        if (!strcmp(a, "--continue")) continue;
        if (!strcmp(a, "-r") || !strcmp(a, "--resume")) { if (i + 1 < g_argc && g_argv[i + 1][0] != '-') i++; continue; }
        na[n++] = g_argv[i];
    }
    na[n++] = "--ui"; na[n++] = (char *)arg;
    if (g_session_id[0]) { na[n++] = "--resume"; na[n++] = g_session_id; }   /* a session that was never saved has no id: --resume "" opens the picker */
    na[n] = NULL;
    printf(C_DIM "restarting on the %s screen, in this session…" C_RESET "\n", arg);
    fflush(stdout);
    term_restore();
    tools_bg_kill_all();   /* exec runs no atexit: the jobs and the servers are stopped here, the new process starts them again */
    mcp_shutdown();
    execv(self_exe_path(), na);
    if (!strchr(self_exe_path(), '/')) execvp(self_exe_path(), na);
    /* only reached when the restart failed: the session is saved, and the program is still running. The screen
     * was given back above, so the ANSI one takes the terminal again (a notcurses start on it would fail, and
     * the flag must not say notcurses while there is none). */
    fprintf(stderr, "corbienest: could not restart (%s); continuing on the ANSI screen%s%s\n", strerror(errno),
            g_session_id[0] ? " — restart with --resume " : "", g_session_id);
    if (g_ui_nc) { g_ui_nc = false; term_fullscreen(true); }
    mcp_load();
    tools_rebuild();
    free(na);
}


static void cmd_index(const char *arg) {
    if (!arg || !*arg || !strcmp(arg, "status")) {
        if (!g_cfg.index) { printf("index: off" C_DIM " — /index on to enable smart read_file outlines and symbol-annotated grep" C_RESET "\n"); return; }
        if (!g_repo_index) {
            printf(C_BOLD "index" C_RESET "  on · smart read_file (>800L outlines) + symbol-annotated grep (on-demand, 0 ms startup)\n");
            printf(C_DIM "  /index rebuild | on | off | clear" C_RESET "\n");
            return;
        }
        idx_stats st; repo_index_stats(g_repo_index, &st);
        printf(C_BOLD "repository index" C_RESET "  %d files · %d symbols · %d reference edges · %d search terms\n",
               st.files, st.symbols, st.edges, st.terms);
        printf(C_DIM "  last build: %.1f ms · cache: %s (%lld KB)\n" C_RESET,
               st.build_ms, st.cache_path, (st.cache_bytes + 512) / 1024);
        if (g_cfg.index_embed && *g_cfg.index_embed)
            printf(C_DIM "  embeddings: %s · %d/%d symbols cached (dim %d, %lld KB)\n" C_RESET,
                   g_cfg.index_embed, st.embed_count, st.symbols, st.embed_dim, (st.embed_bytes + 512) / 1024);
        else
            printf(C_DIM "  embeddings: off (offline BM25) · /index embed MODEL to enable hybrid vector search\n" C_RESET);
        printf(C_DIM "  /index rebuild | on | off | map on|off | embed MODEL|off | clear" C_RESET "\n");
        return;
    }
    if (!strcmp(arg, "rebuild")) {
        if (!g_cfg.index) { printf(C_YELLOW "index is off — run /index on first" C_RESET "\n"); return; }
        load_repo_index(false, true, true);
        idx_stats st; repo_index_stats(g_repo_index, &st);
        printf(C_GREEN "✓ rebuilt index: %d files, %d symbols, %d refs (%.1f ms)" C_RESET "\n", st.files, st.symbols, st.edges, st.build_ms);
        if (g_cfg.index_embed && *g_cfg.index_embed) {
            int added = 0, reused = 0; char err[512];
            if (repo_index_embed_sync(g_repo_index, g_cfg.index_embed, &added, &reused, err, sizeof err) == 0) {
                repo_index_stats(g_repo_index, &st);
                printf(C_GREEN "✓ synced embeddings (%s): %d new, %d cached (dim %d)" C_RESET "\n", g_cfg.index_embed, added, reused, st.embed_dim);
            } else {
                printf(C_YELLOW "⚠ embedding sync failed (%s): %s (falling back to BM25)" C_RESET "\n", g_cfg.index_embed, err);
            }
        }
        return;
    }
    if (!strcmp(arg, "on") || !strcmp(arg, "off")) {
        bool want = !strcmp(arg, "on");
        if (want != g_cfg.index) {
            g_cfg.index = want;
            load_repo_index(false, false, false);
            tools_rebuild();
            config_save();
        }
        printf(C_GREEN "✓ repository index %s" C_RESET "\n", g_cfg.index ? "on" : "off");
        return;
    }
    if (!strncmp(arg, "map", 3) && (arg[3] == 0 || arg[3] == ' ')) {
        const char *v = arg + 3; while (*v == ' ') v++;
        if (!*v) { printf("repo map in system prompt: %s\n", g_cfg.index_map ? "on" : "off"); return; }
        if (strcmp(v, "on") && strcmp(v, "off")) { printf("usage: /index map on|off\n"); return; }
        g_cfg.index_map = !strcmp(v, "on");
        config_save();
        printf(C_GREEN "✓ system prompt repo map %s" C_RESET "\n", g_cfg.index_map ? "on" : "off");
        return;
    }
    if (!strncmp(arg, "embed", 5) && (arg[5] == 0 || arg[5] == ' ')) {
        const char *v = arg + 5; while (*v == ' ') v++;
        if (!*v) {
            if (g_cfg.index_embed && *g_cfg.index_embed) {
                idx_stats st; repo_index_stats(g_repo_index, &st);
                printf("embeddings: " C_BOLD "%s" C_RESET " (%d/%d symbols, dim %d)\n", g_cfg.index_embed, st.embed_count, st.symbols, st.embed_dim);
            } else {
                printf("embeddings: off" C_DIM " — /index embed MODEL (e.g. nomic-embed-text, openai:text-embedding-3-small, google:gemini-embedding-001)" C_RESET "\n");
            }
            return;
        }
        if (!strcmp(v, "off") || !strcmp(v, "none")) {
            free(g_cfg.index_embed); g_cfg.index_embed = NULL;
            if (g_repo_index) repo_index_embed_clear(g_repo_index);
            config_save();
            printf(C_GREEN "✓ embeddings off" C_RESET C_DIM " — code_search uses offline BM25" C_RESET "\n");
            return;
        }
        if (!g_cfg.index) { printf(C_YELLOW "index is off — run /index on first" C_RESET "\n"); return; }
        if (!g_repo_index) load_repo_index(false, false, true);
        int added = 0, reused = 0; char err[512];
        printf(C_DIM "embedding repository symbols with %s…" C_RESET "\n", v);
        fflush(stdout);
        if (repo_index_embed_sync(g_repo_index, v, &added, &reused, err, sizeof err) != 0) {
            printf(C_RED "✗ embedding failed (%s): %s" C_RESET "\n", v, err);
            return;
        }
        free(g_cfg.index_embed); g_cfg.index_embed = xstrdup(v);
        config_save();
        idx_stats st; repo_index_stats(g_repo_index, &st);
        printf(C_GREEN "✓ embeddings active (%s): %d embedded, %d cached (dim %d, %lld KB)" C_RESET "\n",
               v, added, reused, st.embed_dim, (st.embed_bytes + 512) / 1024);
        return;
    }
    if (!strcmp(arg, "clear")) {
        if (g_repo_index) repo_index_embed_clear(g_repo_index);
        repo_index_clear_cache(".");
        printf(C_GREEN "✓ removed index cache for %s" C_RESET "\n", g_cwd);
        return;
    }
    printf("usage: /index [status|rebuild|on|off|map on|off|embed MODEL|off|clear]\n");
}

static int handle_slash(char *line) {
    char *cmd = line, *arg = strchr(line, ' ');
    if (arg) { *arg++ = 0; while (*arg == ' ') arg++; if (!*arg) arg = NULL; }
    if (!strcmp(cmd, "/help") || !strcmp(cmd, "/?")) cmd_help();
    else if (!strcmp(cmd, "/quit") || !strcmp(cmd, "/exit") || !strcmp(cmd, "/q")) return 1;
    else if (!strcmp(cmd, "/models")) cmd_models();
    else if (!strcmp(cmd, "/model")) {
        if (!arg) cmd_model_picker();
        else if (host_command(arg)) cmd_model_host(arg);
        else if (tier_command(arg)) cmd_model_tier(arg + 4);
        else {
            char *prev = g_cfg.model;
            bool prev_bad = g_model_bad;
            char prev_err[sizeof g_model_err];
            memcpy(prev_err, g_model_err, sizeof prev_err);
            g_cfg.model = xstrdup(arg);
            refresh_model_caps(false);
            if (g_model_bad) {
                printf(C_DIM "  model left as %s" C_RESET "\n", prev && *prev ? prev : "(none)");
                free(g_cfg.model); g_cfg.model = prev;
                if (prev && *prev) refresh_model_caps(true);
                else { g_model_bad = prev_bad; memcpy(g_model_err, prev_err, sizeof g_model_err); }
            } else {
                free(prev); config_save();
                printf(C_GREEN "✓ model set to %s" C_RESET "%s\n", g_cfg.model, model_effort_note());
            }
        }
    }
    else if (!strcmp(cmd, "/clear") || !strcmp(cmd, "/new")) { memory_flush(); memory_reset(); g_sug_seen = -1; g_compact_tried_at = -1; cJSON_Delete(g_messages); g_messages = cJSON_CreateArray(); free(g_think_fp); g_think_fp = NULL; typed_clear(); tools_todos_set(NULL); g_prev_request_first = -1; tools_reset_permissions(); tools_checkpoint_clear(); g_session.last_prompt_tokens = 0; g_session_id[0] = 0; load_repo_index(false, false, false); term_clear_screen(); printf(C_GREEN "✓ new conversation" C_RESET "\n"); }
    else if (!strcmp(cmd, "/compact")) { if (cmd_compact()) session_save(); }
    else if (!strcmp(cmd, "/resume")) cmd_resume(arg);
    else if (!strcmp(cmd, "/permissions")) cmd_permissions(arg);
    else if (!strcmp(cmd, "/hooks")) cmd_hooks(arg);
    else if (!strcmp(cmd, "/mcp")) cmd_mcp(arg);
    else if (!strcmp(cmd, "/agents")) cmd_agents(arg);
    else if (!strcmp(cmd, "/config")) cmd_config(arg);
    else if (!strcmp(cmd, "/sandbox")) cmd_sandbox(arg);
    else if (!strcmp(cmd, "/title")) cmd_title(arg);
    else if (!strcmp(cmd, "/cost")) cmd_cost();
    else if (!strcmp(cmd, "/usage")) cmd_usage(arg);
    else if (!strcmp(cmd, "/gzip")) cmd_gzip(arg);
    else if (!strcmp(cmd, "/banner")) cmd_banner();
    else if (!strcmp(cmd, "/diff")) cmd_diff(arg);
    else if (!strcmp(cmd, "/rewind")) return cmd_rewind();
    else if (!strcmp(cmd, "/init")) return cmd_init();
    else if (!strcmp(cmd, "/orchestrate")) return orchestrate_run(arg, false);
    else if (!strcmp(cmd, "/plan")) return orchestrate_run(arg, true);
    else if (!strcmp(cmd, "/goal")) return cmd_goal(arg);
    else if (!strcmp(cmd, "/btw")) return cmd_btw(arg);
    else if (!strcmp(cmd, "/suggest")) return cmd_suggest(arg);
    else if (!strcmp(cmd, "/status")) cmd_status();
    else if (!strcmp(cmd, "/system")) {
        if (!arg) printf("extra system prompt: %s\n", g_cfg.system_prompt ? g_cfg.system_prompt : C_DIM "(none)" C_RESET);
        else if (!strcmp(arg, "clear")) { free(g_cfg.system_prompt); g_cfg.system_prompt = NULL; printf(C_GREEN "✓ cleared" C_RESET "\n"); }
        else { free(g_cfg.system_prompt); g_cfg.system_prompt = xstrdup(arg); printf(C_GREEN "✓ set" C_RESET "\n"); }
    }
    else if (!strcmp(cmd, "/think")) {
        if (!arg) printf("think: %s, %s\n", think_label(), g_cfg.show_thinking ? "shown" : "hidden");
        else if (!strcmp(arg, "low") || !strcmp(arg, "medium") || !strcmp(arg, "high") || !strcmp(arg, "max")) { cmd_effort(arg); return 0; }   /* how hard is /effort's */
        else if (!strcmp(arg, "on") || !strcmp(arg, "off") || !strcmp(arg, "auto") || !strcmp(arg, "first")) {
            g_cfg.think = !strcmp(arg, "on") ? 1 : !strcmp(arg, "off") ? 0 : -1;
            /* asking for thinking takes back an "/effort off" for this model, or nothing would change */
            const char *e = effort_get(g_cfg.model);
            if (g_cfg.think && e && !strcmp(e, "off")) { effort_set(g_cfg.model, NULL); printf(C_DIM "  (/effort off for %s is forgotten, or nothing would change)" C_RESET "\n", g_cfg.model); }
            if (!g_cfg.think && g_model_info.thinking && !g_model_info.think_off)
                printf(C_DIM "  %s cannot stop thinking: it is sent its weakest level (%s) instead" C_RESET "\n", g_cfg.model, g_model_info.n_think_levels ? g_model_info.think_levels[0] : "none known");
        }
        else if (!strcmp(arg, "show")) g_cfg.show_thinking = true;
        else if (!strcmp(arg, "hide")) g_cfg.show_thinking = false;
        else { printf("usage: /think on|off|auto|show|hide\n  auto = think once per request, not after every tool result (default) · how hard the model thinks is /effort\n"); return 0; }
        if (arg) { config_save(); printf(C_GREEN "✓ think: %s, %s" C_RESET "\n", think_label(), g_cfg.show_thinking ? "shown" : "hidden"); }
    }
    else if (!strcmp(cmd, "/effort")) cmd_effort(arg);
    else if (!strcmp(cmd, "/advisor")) cmd_advisor(arg);
    else if (!strcmp(cmd, "/subagent")) cmd_subagent(arg);
    else if (!strcmp(cmd, "/yolo")) {
        bool on = !arg ? !YOLO() : !strcmp(arg, "on");
        g_cfg.mode = on ? MODE_AUTO : MODE_MANUAL;
        config_save();
        printf(on ? C_RED "⚠ auto (yolo) mode ON — all tool calls auto-approved" C_RESET "\n" : C_GREEN "✓ auto mode off — back to manual confirmations" C_RESET "\n");
    }
    else if (!strcmp(cmd, "/mode")) {
        if (!arg) {
            printf("mode: " C_BOLD "%s" C_RESET "\n" C_DIM "available: manual, accept-edits, plan, auto (shift+tab cycles)" C_RESET "\n", mode_label(g_cfg.mode));
        } else {
            int m = mode_parse(arg);
            if (m < 0) printf(C_RED "unknown mode '%s'" C_RESET " — use manual, accept-edits, plan or auto\n", arg);
            else { config_set_mode(m); config_save(); printf("%s✓ mode: %s" C_RESET "\n", m == MODE_AUTO ? C_RED : C_GREEN, mode_label(m)); }
        }
    }
    else if (!strcmp(cmd, "/tools")) {
        if (!arg) printf("tools: %s\n", g_cfg.no_tools ? "off" : "on"); else { g_cfg.no_tools = !strcmp(arg, "off"); printf(C_GREEN "✓ tools %s" C_RESET "\n", g_cfg.no_tools ? "off" : "on"); }
    }
    else if (!strcmp(cmd, "/web")) {
        const char *engine = g_cfg.search_url ? g_cfg.search_url : SEARCH_URL_DEFAULT;
        if (!arg) printf("web_search/web_fetch: %s\n" C_DIM "engine: %s%s" C_RESET "\n",
                         g_cfg.web ? "on" : "off", engine, g_cfg.search_url ? "" : " (default)");
        else if (!strncmp(arg, "engine", 6)) {
            const char *v = arg + 6; while (*v == ' ') v++;
            if (!*v) printf("engine: %s\n" C_DIM "  /web engine URL (%%s = the query) · /web engine default" C_RESET "\n", engine);
            else {
                free(g_cfg.search_url);
                g_cfg.search_url = strcmp(v, "default") ? xstrdup(v) : NULL;
                config_save();
                printf(C_GREEN "✓ engine: %s" C_RESET "\n", g_cfg.search_url ? g_cfg.search_url : SEARCH_URL_DEFAULT);
            }
        }
        else if (strcmp(arg, "on") && strcmp(arg, "off")) printf("usage: /web on|off|engine URL\n");
        else {
            bool want = !strcmp(arg, "on");
            if (want != g_cfg.web) {   /* the tool list is built once at startup: rebuild it so the model sees the change */
                g_cfg.web = want;
                tools_rebuild();
                config_save();
            }
            printf(C_GREEN "✓ web_search/web_fetch %s" C_RESET "\n", g_cfg.web ? "on" : "off");
        }
    }
    else if (!strcmp(cmd, "/index")) cmd_index(arg);
    else if (!strcmp(cmd, "/workers")) {
        int now = g_cfg.workers > 0 ? g_cfg.workers : ORCH_WORKERS_DEFAULT, n = arg ? atoi(arg) : 0;
        if (!arg) printf("workers: %d" C_DIM " — tasks of /orchestrate that may run at the same time, where the plan lets them (1 = one after another)" C_RESET "\n", now);
        else if (n < 1 || n > ORCH_PARALLEL_MAX) printf("usage: /workers N   (1 to %d: tasks of /orchestrate that may run at the same time)\n", ORCH_PARALLEL_MAX);
        else {
            g_cfg.workers = n; config_save();
            printf(C_GREEN "✓ workers = %d" C_RESET C_DIM "%s" C_RESET "\n", n, n > 1 ? " — whether they overlap is the server's to say too: an Ollama with one slot (OLLAMA_NUM_PARALLEL) answers them in turn" : " — one task after another");
        }
    }
    else if (!strcmp(cmd, "/ui")) cmd_ui(arg);
    else if (!strcmp(cmd, "/max_iters") || !strcmp(cmd, "/max-iters")) {
        if (!arg) printf("max_iters: %d tool rounds per request\n", g_cfg.max_iters);
        else {
            int n = atoi(arg);
            if (n < 1) printf("usage: /max_iters N   (N ≥ 1: tool rounds before the loop guard asks the model to review its progress)\n");
            else { g_cfg.max_iters = n; config_save(); printf(C_GREEN "✓ max_iters = %d" C_RESET C_DIM " tool rounds per request" C_RESET "\n", n); }
        }
    }
    else if (!strcmp(cmd, "/ctx") || !strcmp(cmd, "/context")) cmd_ctx(arg);
    else if (!strcmp(cmd, "/temp")) {
        if (!arg) printf("temperature: %g\n", g_cfg.temperature);
        else {
            char *end = NULL;
            errno = 0;
            double tv = strtod(arg, &end);
            if (errno != 0 || end == arg || *end || !isfinite(tv) || (tv < 0 && tv != -1))
                printf("usage: /temp X   (non-negative number, or -1 for server default)\n");
            else { g_cfg.temperature = tv; config_save(); printf(C_GREEN "✓ temperature = %g" C_RESET "\n", g_cfg.temperature); }
        }
    }
    else if (!strcmp(cmd, "/keepalive") || !strcmp(cmd, "/keep-alive")) {
        if (!arg) printf("keep_alive: %s\n", g_cfg.keep_alive ? g_cfg.keep_alive : "server default (5m)");
        else { free(g_cfg.keep_alive); g_cfg.keep_alive = strcmp(arg, "default") ? xstrdup(arg) : NULL; config_save();
               printf(C_GREEN "✓ keep_alive = %s" C_RESET " (applies from the next request)\n", g_cfg.keep_alive ? g_cfg.keep_alive : "server default"); }
    }
    else if (!strcmp(cmd, "/host")) {
        if (!arg) printf("host: %s\n", g_cfg.host); else { free(g_cfg.host); g_cfg.host = xstrdup(arg); config_save(); free(g_advisor_info_for); g_advisor_info_for = NULL; role_info_clear(); refresh_model_caps(false); printf(C_GREEN "✓ host = %s" C_RESET "\n", g_cfg.host); host_warning("  "); }
    }
    else if (!strcmp(cmd, "/save")) cmd_save(arg);
    else if (!strcmp(cmd, "/history")) cmd_history(arg);
    else if (!strcmp(cmd, "/pwd")) printf("%s\n", g_cwd);
    else if (!strcmp(cmd, "/cd")) {
        char *d = expand_home(arg ? arg : "~");
        memory_flush();   /* the memory file belongs to the directory we are leaving */
        if (chdir(d) == 0) { if (getcwd(g_cwd, sizeof g_cwd)) {} load_project_instructions(); load_repo_index(true, false, false); load_memory(); tools_permissions_load(); tools_hooks_load(); skills_load(); agents_load(); printf(C_GREEN "✓ %s" C_RESET "\n", g_cwd); }
        else printf(C_RED "✗ cd %s: %s" C_RESET "\n", d, strerror(errno));
        free(d);
    }
    else if (!strcmp(cmd, "/skills")) cmd_skills(arg);
    else if (!strcmp(cmd, "/workflow")) cmd_workflow(arg);
    else if (!strcmp(cmd, "/memory")) cmd_memory(arg);
    else {
        const skill_t *sk = skill_find(cmd);
        if (!sk) { printf(C_RED "unknown command %s" C_RESET " — try /help or /skills\n", cmd); return 0; }
        printf(C_DIM "  skill %s: %s" C_RESET "\n", sk->name, *sk->desc ? sk->desc : sk->path);
        char *msg = expand_skill_prompt(sk, arg);
        int first = begin_request();
        { sbuf raw; sb_init(&raw); sb_printf(&raw, "/%s%s%s", sk->name, arg && *arg ? " " : "", arg ? arg : ""); typed_note(raw.data, msg); sb_free(&raw); }
        add_message("user", msg);
        free(msg);
        bool aborted = run_turn();
        session_save();
        memory_note(first, aborted);
        apply_pending();
        if (aborted) return -1;
    }
    return 0;
}

/* ---------- slash commands that do not have to wait for the turn ----------
 * Enter while the model works normally queues a message. A command that only reports
 * state or flips a setting can just as well run there and then — that is what the user
 * expects from /status, and a permission or mode change is only useful if it lands
 * before the next tool call (Shift+Tab already works that way). To qualify a command
 * must not: touch the conversation (/clear, /compact, /rewind, /resume, /save, /system,
 * /init and skills do), start an HTTP request while one is streaming — ollama.c's
 * callbacks are global (/model, /models, /ctx, /host, /memory update), ask the user
 * anything (the pickers), or change the ground under the running turn (/cd). */
/* A setting that changes the prompt or the tool list is not applied under a request in flight: it
 * is run when the next request starts. /think show|hide only change the display, so they run now. */
static bool slash_waits_for_next(const char *cmd, const char *arg) {
    if (!arg) return false;
    if (!strcmp(cmd, "/think")) return strcmp(arg, "show") && strcmp(arg, "hide");
    if (!strcmp(cmd, "/effort")) return !effort_is_parallel(arg);   /* the toggle only decides the next reply's batch: it runs now */
    if (!strcmp(cmd, "/advisor")) {
        if (!strncmp(arg, "window", 6) && (arg[6] == ' ' || !arg[6])) return true;
        /* a level is checked against the advisor's own levels, which are asked of its server (advisor_info) and cannot
         * be while a request streams: given with those not read yet, it is run when the next request starts */
        if (!strncmp(arg, "effort", 6) && arg[6] == ' ') {
            const char *v = arg + 6; while (*v == ' ') v++;
            return *v && g_cfg.advisor && !(g_advisor_info_for && !strcmp(g_advisor_info_for, g_cfg.advisor));
        }
    }
    return false;
}

static bool slash_runs_while_busy(const char *cmd, const char *arg) {
    static const char *ok[] = {
        "/help", "/?", "/status", "/cost", "/usage", "/diff", "/history", "/pwd", "/skills",
        "/mode", "/yolo", "/permissions", "/tools", "/workers", "/max_iters", "/max-iters", "/temp",
        "/keepalive", "/keep-alive", "/memory", "/web", "/index", NULL };
    /* /web and /index with an argument change tools or rewrite state: bare only prints */
    if (!strcmp(cmd, "/web") && arg) return false;
    if (!strcmp(cmd, "/index") && arg && strcmp(arg, "status")) return false;
    /* /ctx with a size only sets the window for the next request; bare /ctx opens the picker */
    if ((!strcmp(cmd, "/ctx") || !strcmp(cmd, "/context"))) return arg != NULL;
    /* /advisor with an argument asks the server about the model and rebuilds the tool list as
     * well; bare, it only reports. /effort never needs the server: what the model offers was
     * read when it was chosen, and while busy it prints the choices instead of asking. */
    /* /advisor guidance LEVEL and /advisor effort LEVEL run at once too (the first waits for the next request);
     * the other forms of /advisor ask the server or change the advisor: not while busy */
    if (!strcmp(cmd, "/advisor"))
        return !arg || (!strncmp(arg, "guidance", 8) && (arg[8] == ' ' || !arg[8])) || (!strncmp(arg, "effort", 6) && (arg[6] == ' ' || !arg[6]))
            || (!strncmp(arg, "ctx", 3) && (arg[3] == ' ' || !arg[3]));   /* the window of a consultation: read by the next one */
    /* the bare forms report; with an argument /think, /effort and /advisor window wait (slash_waits_for_next) */
    if (!strcmp(cmd, "/think")) return !arg || !strcmp(arg, "show") || !strcmp(arg, "hide");
    if (!strcmp(cmd, "/effort")) return !arg || effort_is_parallel(arg);
    if (!strcmp(cmd, "/model") && arg && tier_command(arg)) return true;
    if (!strcmp(cmd, "/subagent")) return !arg;   /* with a model: asked of its server, so it waits for the turn to end (like /model) */
    /* /ui theme NAME only sets the palette and repaints, which a resize does mid-turn too; the bare form opens a
     * picker, and /ui ansi|notcurses restart the program: none of those while busy */
    if (!strcmp(cmd, "/ui")) return arg && !strncmp(arg, "theme ", 6) && arg[6];
    /* /memory update — and "every N" once N requests are pending — runs the extraction call;
     * "idle N" only sets the delay for the next prompt, so it is safe mid-turn */
    if (!strcmp(cmd, "/memory") && arg && strcmp(arg, "on") && strcmp(arg, "off") && strcmp(arg, "clear")
        && strncmp(arg, "idle", 4)) return false;
    for (int i = 0; ok[i]; i++) if (!strcmp(cmd, ok[i])) return true;
    return false;
}

/* term.c hands us the line typed while busy: 1 = handled here, 0 = queue it as a message.
 * Runs from inside term_poll_interrupt(), i.e. in the middle of a stream or a tool. */
static int run_slash_while_busy(const char *line) {
    char *cmd = xstrndup(line, strcspn(line, " "));
    const char *arg = line + strlen(cmd); while (*arg == ' ') arg++;
    bool later = slash_waits_for_next(cmd, *arg ? arg : NULL);
    bool ok = later || slash_runs_while_busy(cmd, *arg ? arg : NULL);
    free(cmd);
    if (!ok) return 0;
    hist_add(line); hist_save();
    term_line_break();   /* the model may be mid-sentence */
    echo_queued(line);
    if (later) {
        g_pending_lines = xrealloc(g_pending_lines, sizeof *g_pending_lines * (size_t)(g_pending_n + 1));
        g_pending_lines[g_pending_n++] = xstrdup(line);
        printf(C_GREEN "✓ %s" C_RESET C_DIM " — from the next request" C_RESET "\n", line);
        term_status_refresh();
        return 1;
    }
    char *copy = xstrdup(line);
    g_while_busy = true;
    handle_slash(copy);
    g_while_busy = false;
    free(copy);
    printf("\n");
    term_status_refresh();
    return 1;
}

/* !cmd : run shell command directly, add to context */
static void handle_bang(const char *cmd) {
    cJSON *a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "command", cmd);
    tools_no_confirm = true;   /* user typed it: no confirmation */
    sbuf out; sb_init(&out);
    printf(C_GREEN "●" C_RESET " " C_BOLD "bash" C_RESET "\n");
    tools_execute("bash", a, &out);
    tools_no_confirm = false;
    print_result_preview(out.data ? out.data : "", 40);
    sbuf m; sb_init(&m);
    sb_printf(&m, "I ran this shell command myself:\n$ %s\n\nOutput:\n%s", cmd, out.data ? out.data : "");
    { sbuf raw; sb_init(&raw); sb_printf(&raw, "!%s", cmd); typed_note(raw.data, m.data); sb_free(&raw); }
    add_message("user", m.data);
    add_message("assistant", "Noted the command output.");
    sb_free(&m); sb_free(&out); cJSON_Delete(a);
}

/* the conversation goes to the Ollama host whole: say so when that is another machine and the
 * way there is not encrypted (Ollama has no TLS of its own; a TLS proxy in front of it does) */
static void host_warning(const char *lead) {
    if (!url_cleartext(g_cfg.host) || url_is_local(g_cfg.host)) return;
    char h[256] = ""; url_hostname(g_cfg.host, h, sizeof h);
    printf("%s" C_YELLOW "⚠ plain http to %s: the conversation crosses the network unencrypted" C_RESET C_DIM " (an https:// host keeps it private)" C_RESET "\n", lead, h);
}

bool ollama_needed(void) {   /* the working model is local, or the advisor is a model on the Ollama server */
    if (!model_set()) return g_cfg.advisor && !provider_find(g_cfg.advisor, NULL);   /* no model yet: only the advisor can need it */
    return !model_hosted() || (g_cfg.advisor && !provider_find(g_cfg.advisor, NULL));
}

/* ---------- suggestions under the input field (term_suggest) ----------
 * What the word at the cursor could become: a command for "/mo", one of its options for
 * "/mode pl", a file for "@te" (see file_complete: the name is searched for below the working
 * directory, or below the directory typed in front of it), a program or a path in a "!line". */
static void sug_add(term_sug **v, int *n, const char *text, const char *desc, bool open) {
    for (int i = 0; i < *n; i++) if (!strcmp((*v)[i].text, text)) return;   /* once is enough */
    *v = xrealloc(*v, sizeof **v * (size_t)(*n + 1));
    (*v)[(*n)++] = (term_sug){ xstrdup(text), desc && *desc ? xstrdup(desc) : NULL, open };
}

/* The model lists behind /advisor's suggestions: slot 0 is the Ollama server's, 1 + i that of
 * hosted provider i. Asked for when a name is first typed and kept for a minute — an answer that
 * did not come too, so a server that is down costs one wait and not one per letter. The hook
 * runs inside the poll of a live request as well, where a second request must not start: there
 * it gets what is already known. */
#define MODEL_LIST_SECS 60
#define MODEL_LISTS (8 + PROVIDER_HOSTS_MAX)   /* the Ollama server, the built-in providers, and a slot for each host a user can add */
#define MODEL_SUG_MAX 60
static struct { cJSON *list; char *from; time_t at; char why[240]; } g_model_lists[MODEL_LISTS];   /* why: what kept a provider's list away */

static cJSON *model_list_get(int slot, const provider_def *p, const char **why) {
    if (why) *why = NULL;
    if (slot >= MODEL_LISTS) return NULL;
    const char *from = p ? provider_base_url(p) : g_cfg.host;
    bool same = g_model_lists[slot].from && !strcmp(g_model_lists[slot].from, from);
    const char *key = p ? getenv(p->key_env) : NULL;   /* a key that is missing is not an answer to keep: it costs nothing to look again */
    if (http_busy() || (same && time(NULL) - g_model_lists[slot].at <= MODEL_LIST_SECS && (!p || g_model_lists[slot].list || (key && *key)))) {
        if (why && same && g_model_lists[slot].why[0]) *why = g_model_lists[slot].why;
        return same ? g_model_lists[slot].list : NULL;
    }
    cJSON_Delete(g_model_lists[slot].list); free(g_model_lists[slot].from);
    g_model_lists[slot].why[0] = 0;
    g_model_lists[slot].list = p ? provider_list_models(p, MODEL_LIST_WAIT_MS, g_model_lists[slot].why, sizeof g_model_lists[slot].why) : ollama_list_models_quiet(MODEL_LIST_WAIT_MS);
    g_model_lists[slot].from = xstrdup(from); g_model_lists[slot].at = time(NULL);
    if (why && g_model_lists[slot].why[0]) *why = g_model_lists[slot].why;
    return g_model_lists[slot].list;
}

static void suggest_advisor(const char *word, term_sug **items, int *n, bool working) {
    size_t wl = strlen(word);
    const char *colon = strchr(word, ':');
    const provider_def *pv = NULL, *p;
    if (colon) {   /* "xai:" is a provider as much as "xai:grok" is */
        sbuf probe; sb_init(&probe); sb_append(&probe, word, (size_t)(colon - word) + 1); sb_putc(&probe, 'x');
        pv = provider_find(probe.data, NULL);
        sb_free(&probe);
        if (working && pv && !provider_works(pv)) pv = NULL;   /* an advisor only: /model does not offer it */
    }
    cJSON *m;
    if (pv) {
        int slot = 1; while (provider_at(slot - 1) != pv) slot++;
        const char *why;
        cJSON *list = model_list_get(slot, pv, &why);
        const char *rest = colon + 1; size_t rl = strlen(rest);
        if (!list && why) {   /* an empty list would look like a prefix nothing is known about: say what is in the way, on a row that changes nothing when taken */
            char *pre = xstrndup(word, (size_t)(colon - word) + 1);
            sug_add(items, n, pre, why, true);
            free(pre);
            return;
        }
        for (int pass = 0; pass < 2; pass++) cJSON_ArrayForEach(m, list) {
            const char *id_s = json_str(m, "id", NULL), *name_s = json_str(m, "name", NULL);
            if (!id_s) continue;
            bool starts = !strncasecmp(id_s, rest, rl);
            if (working && !provider_model_chat(pv, id_s)) continue;
            if (*n >= MODEL_SUG_MAX || (pass == 0 ? !starts : starts || rl < 2 || !strcasestr(id_s, rest))) continue;
            sbuf t; sb_init(&t); sb_append(&t, word, (size_t)(colon - word) + 1); sb_puts(&t, id_s);
            sug_add(items, n, t.data, name_s, false);
            sb_free(&t);
        }
        return;
    }
    for (int i = 0; (p = provider_at(i)); i++) {   /* by either name: "grok", "chatgpt" and "claude" are what people type */
        if (working && !provider_works(p)) continue;
        char pre[48], desc[160]; snprintf(pre, sizeof pre, "%s:", p->name);
        if (strncasecmp(pre, word, wl) && (!p->alias || strncasecmp(p->alias, word, wl))) continue;
        const char *key = getenv(p->key_env);
        snprintf(desc, sizeof desc, working ? "%s (%s) — the model that does the work · %s %s" : "%s (%s), a hosted API · %s %s", p->label, p->known_as ? p->known_as : "added with /model add", p->key_env, key && *key ? "set" : "not set");
        sug_add(items, n, pre, desc, true);
    }
    if (working) for (int i = 0; (p = provider_at(i)); i++) {   /* the hosted models that do the work: "anthropic:ID", found by what is typed of it */
        const char *pkey = getenv(p->key_env);
        if (!provider_works(p) || (p->style != PROVIDER_MESSAGES && !(pkey && *pkey))) continue;   /* a list is asked for only where a key is set (Anthropic's says so when it is not) */
        const char *why;
        cJSON *hl = model_list_get(provider_slot_of(p), p, &why);
        for (int pass = 0; pass < 2; pass++) cJSON_ArrayForEach(m, hl) {
            cJSON *id = cJSON_GetObjectItemCaseSensitive(m, "id"), *name = cJSON_GetObjectItemCaseSensitive(m, "name");
            if (!cJSON_IsString(id) || !provider_model_chat(p, id->valuestring)) continue;
            sbuf t; sb_init(&t); sb_printf(&t, "%s:%s", p->name, id->valuestring);
            bool starts = !strncasecmp(t.data, word, wl);
            if (*n < MODEL_SUG_MAX && (pass == 0 ? starts : !starts && wl >= 2 && strcasestr(t.data, word))) {
                char desc[160]; snprintf(desc, sizeof desc, "%s%s%s", p->label, cJSON_IsString(name) ? " · " : "", cJSON_IsString(name) ? name->valuestring : "");
                sug_add(items, n, t.data, desc, false);
            }
            sb_free(&t);
        }
    }
    cJSON *list = model_list_get(0, NULL, NULL);
    for (int pass = 0; pass < 2; pass++) cJSON_ArrayForEach(m, list) {
        const char *name = json_str(m, "name", NULL), *size = json_str(m, "size", "");
        if (!name) continue;
        bool starts = !strncasecmp(name, word, wl);
        if (*n >= MODEL_SUG_MAX || (pass == 0 ? !starts : starts || wl < 2 || !strcasestr(name, word))) continue;
        char desc[96]; snprintf(desc, sizeof desc, "%s%s%s", size, *size && model_same(name, g_cfg.model) ? " · " : "", model_same(name, g_cfg.model) ? "the model doing the work" : "");
        sug_add(items, n, name, desc, false);
    }
}

static int suggest_files(const char *typed, bool dirs_only, term_sug **items) {
    file_match *m;
    int n = file_complete(typed, dirs_only, 50, &m), k = 0;
    for (int i = 0; i < n; i++) sug_add(items, &k, m[i].path, NULL, m[i].dir);
    file_matches_free(m, n);
    return k;
}

/* A "!line" is the shell's, so its words are completed the way a shell would: where a command
 * goes, the programs in $PATH that start with what was typed; anywhere else the files and
 * directories that do — found like an "@file", wherever below the working directory they are,
 * but by the start of their name only: most words of a command are not files, and a list that
 * came up for every one of them would be in the way. First of all come the "!lines" sent
 * before that go on from what is typed (the newest first), so a bare "!" shows what was run. */
static int suggest_shell(const char *buf, size_t cur, size_t *from, term_sug **items) {
    bool command;
    long ws = shell_word(buf, cur, &command);
    if (ws < 0) return 0;
    int n = 0;
    *from = (size_t)ws;
    char *word = xstrndup(buf + ws, cur - (size_t)ws);
    size_t wl = 0;
    for (const char *p = word; *p; p++) { if (*p == '\\' && p[1]) p++; word[wl++] = *p; }   /* as the shell reads it */
    word[wl] = 0;
    for (int i = hist_count() - 1, most = wl ? 3 : 8; i >= 0 && n < most; i--) {
        const char *h = hist_get(i);
        if (h[0] == '!' && strlen(h) > cur && !strncmp(h, buf, cur) && !strchr(h, '\n')) sug_add(items, &n, h + ws, NULL, true);
    }
    bool prog = command && !strchr(word, '/');   /* a program by its name; with a '/' in it, it is a path like any other */
    const char *name = strrchr(word, '/'); name = name ? name + 1 : word;
    file_match *m = NULL;
    int k = !wl || word[0] == '-' ? 0 : prog ? command_complete(word, 50, &m) : file_complete(word, false, 50, &m);
    for (int i = 0; i < k; i++) {
        if (!prog) {   /* the last part of the path has to start with what was typed */
            const char *base = m[i].path + strlen(m[i].path) - (m[i].dir ? 1 : 0);
            while (base > m[i].path && base[-1] != '/') base--;
            if (strncasecmp(base, name, strlen(name))) continue;
        }
        char *text = shell_escape(m[i].path);
        sug_add(items, &n, text, NULL, m[i].dir);
        free(text);
    }
    file_matches_free(m, k);
    free(word);
    return n;
}

static int suggest(const char *buf, size_t cur, size_t *from, term_sug **items) {
    int n = 0;
    if (buf[0] == '!') return suggest_shell(buf, cur, from, items);
    long at = mention_start(buf, cur);
    if (at >= 0) {
        char *typed = xstrndup(buf + at, cur - (size_t)at);
        *from = (size_t)at;
        n = suggest_files(typed, false, items);
        free(typed);
        return n;
    }
    if (buf[0] != '/' || memchr(buf, '\n', cur)) return 0;
    size_t ws = cur;   /* where the word at the cursor starts */
    while (ws > 0 && buf[ws - 1] != ' ') ws--;
    char *word = xstrndup(buf + ws, cur - ws);
    size_t wl = strlen(word);
    *from = ws;
    if (ws == 0) {   /* the command: the names that start with what was typed, then those that contain it */
        int nb = (int)(sizeof SLASH_CMDS / sizeof *SLASH_CMDS), ns = skills_count();
        for (int pass = 0; pass < 2; pass++)
            for (int i = 0; i < nb + ns; i++) {
                sbuf sk; sb_init(&sk);
                if (i >= nb) sb_printf(&sk, "/%s", skill_get(i - nb)->name);
                const char *name = i < nb ? SLASH_CMDS[i].name : sk.data;
                bool starts = !strncmp(name, word, wl);
                if (pass == 0 ? starts : !starts && wl > 2 && strcasestr(name + 1, word + 1))
                    sug_add(items, &n, name, i < nb ? SLASH_CMDS[i].desc : skill_get(i - nb)->desc, false);
                sb_free(&sk);
            }
        free(word);
        return n;
    }
    size_t bl = ws;   /* an argument: the options of the command line so far */
    while (bl > 0 && buf[bl - 1] == ' ') bl--;
    char *before = xstrndup(buf, bl);
    if (!strcmp(before, "/cd")) n = suggest_files(word, true, items);
    else if (!strcmp(before, "/ui theme")) {   /* the themes by name, with what each is */
        for (int i = 0; i < theme_count(); i++)
            if (!strncmp(theme_name(i), word, wl)) sug_add(items, &n, theme_name(i), !strcmp(theme_name(i), g_theme->name) ? "in use" : "a colour theme", false);
    }
    else if (!strcmp(before, "/effort")) {
        const model_info *mi = &g_model_info;
        const char *opt[EFFORT_LEVELS_MAX + 3], *why[EFFORT_LEVELS_MAX + 3]; int no = 0;
        opt[no] = "default"; why[no++] = "leave it to the model";
        if (mi->think_off) { opt[no] = "off"; why[no++] = "no thinking: fastest"; }
        if (mi->think_on) { opt[no] = "on"; why[no++] = "think"; }
        for (int i = 0; i < mi->n_think_levels; i++) { opt[no] = mi->think_levels[i]; why[no++] = i == 0 ? "the least thinking" : i == mi->n_think_levels - 1 ? "the most thinking: slowest" : ""; }
        for (int i = 0; i < no; i++) if (!strncmp(opt[i], word, wl)) sug_add(items, &n, opt[i], why[i], false);
        if (!strncmp("parallel", word, wl)) sug_add(items, &n, "parallel", "the task calls of one reply run as sub-agents at the same time", false);
    }
    else for (size_t i = 0; i < sizeof SLASH_ARGS / sizeof *SLASH_ARGS; i++) {
        if (strcmp(SLASH_ARGS[i].after, before)) continue;
        for (const char *o = SLASH_ARGS[i].opts; *o; ) {
            size_t ol = strcspn(o, "|"), nl = strcspn(o, ":|");
            char *name = xstrndup(o, nl), *desc = xstrndup(o + (nl < ol ? nl + 1 : nl), nl < ol ? ol - nl - 1 : 0);
            if (!strncmp(name, word, wl)) sug_add(items, &n, name, desc, false);
            free(name); free(desc);
            o += ol; if (*o == '|') o++;
        }
        break;
    }
    if (!strcmp(before, "/advisor")) suggest_advisor(word, items, &n, false);
    else if (!strcmp(before, "/model")) {
        if (!strncmp("tier", word, wl)) sug_add(items, &n, "tier", "Google's service tier: flex, standard, priority", false);
        suggest_advisor(word, items, &n, true);
    }
    else if (!strcmp(before, "/subagent")) suggest_advisor(word, items, &n, true);
    free(before); free(word);
    return n;
}

/* Handle one line of user input (from the editor or the message queue).
 * Returns 1 to quit, -1 if the model turn was interrupted, 0 otherwise. */
/* The implementation options the model ended its last reply with: a fenced ```options block, one line per
 * option ("- [recommended] Title — what it does"). They are offered as a picker, with the recommended one
 * under the cursor, and the chosen one comes back as the next message: malloc'd, or NULL when there are none
 * or the user chose none. */
static char *options_choose(void) {
    static int offered_at = -1;   /* the conversation's length when its last reply's options were offered: a slash command, which adds nothing, does not offer them again */
    if (!g_cfg.interactive || !g_messages) return NULL;
    if (cJSON_GetArraySize(g_messages) == offered_at) return NULL;
    offered_at = cJSON_GetArraySize(g_messages);
    cJSON *last = NULL;
    for (int i = cJSON_GetArraySize(g_messages) - 1; i >= 0 && !last; i--) {
        cJSON *role = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(g_messages, i), "role");
        if (cJSON_IsString(role) && !strcmp(role->valuestring, "assistant")) last = cJSON_GetArrayItem(g_messages, i);
    }
    cJSON *content = last ? cJSON_GetObjectItemCaseSensitive(last, "content") : NULL;
    if (!cJSON_IsString(content)) return NULL;
    const char *head = strstr(content->valuestring, "```options");
    const char *body = head ? strchr(head, '\n') : NULL;
    if (!body) return NULL;
    body++;
    const char *end = strstr(body, "```");
    size_t blen = end ? (size_t)(end - body) : strlen(body);
    char *blk = xstrndup(body, blen);
    char *labels[12], *descs[12]; int n = 0, rec = -1;
    for (char *ln = strtok(blk, "\n"); ln && n < 12; ln = strtok(NULL, "\n")) {
        while (*ln == ' ' || *ln == '\t') ln++;
        if (!(ln[0] == '-' || ln[0] == '*') || ln[1] != ' ') continue;
        ln += 2; while (*ln == ' ') ln++;
        if (!strncmp(ln, "[recommended]", 13)) { rec = n; ln += 13; while (*ln == ' ') ln++; }
        const char *dash = strstr(ln, " — ");   /* the dash between title and what it does (an em dash, or a hyphen) */
        size_t sep = strlen(" — ");
        if (!dash) { dash = strstr(ln, " - "); sep = 3; }
        labels[n] = dash ? xstrndup(ln, (size_t)(dash - ln)) : xstrdup(ln);
        descs[n] = dash ? xstrdup(dash + sep) : xstrdup("");
        n++;
    }
    char *chosen = NULL;
    if (n >= 2) {
        /* the last row is always "chat about this": it sends nothing, and the editor is left to the user's own words */
        const char *items[13], *shown[13]; char *lbuf[13];
        for (int i = 0; i < n; i++) {   /* the recommended option says so in its title, where it is read first */
            lbuf[i] = NULL; items[i] = labels[i]; shown[i] = descs[i];
            if (i == rec) { sbuf l; sb_init(&l); sb_printf(&l, "%s  (recommended)", labels[i]); lbuf[i] = sb_detach(&l); items[i] = lbuf[i]; }
        }
        items[n] = "chat about this"; shown[n] = "talk it over with the model before choosing"; lbuf[n] = NULL;
        int r = term_select_block("Implementation options", items, shown, n + 1, rec >= 0 ? rec : 0);
        if (r == n) printf(C_DIM "  type your question or message below" C_RESET "\n");
        else if (r >= 0) {
            sbuf c; sb_init(&c); sb_printf(&c, "Go with this: %s", labels[r]);
            if (*descs[r]) sb_printf(&c, " — %s", descs[r]);
            chosen = sb_detach(&c);
        }
        for (int i = 0; i < n; i++) free(lbuf[i]);
    }
    for (int i = 0; i < n; i++) { free(labels[i]); free(descs[i]); }
    free(blk);
    return chosen;
}

static int process_input(char *line) {
    char *s = line; while (*s == ' ' || *s == '\t' || *s == '\n') s++;
    size_t n = strlen(s); while (n && (s[n-1] == ' ' || s[n-1] == '\n' || s[n-1] == '\t')) s[--n] = 0;
    if (!*s) return 0;
    if (strcmp(s, "/rewind")) { hist_add(s); hist_save(); }   /* persist as we go, so a crash or kill loses nothing */
    if (!strcasecmp(s, "exit")) return 1;   /* a typed "exit" leaves, as /quit does */
    if (*s == '/') { int q = handle_slash(s); if (q == 1) return 1; printf("\n"); term_status_refresh(); return q; }
    if (*s == '!') { handle_bang(s + 1); printf("\n"); return 0; }
    if (*s == '#' && s[1] && s[1] != '#') {   /* "# fact" -> memory (a lone "#" or "##…" is sent as text) */
        const char *f = s + 1; while (*f == ' ') f++;
        if (*f) { memory_quick_add(f); printf("\n"); return 0; }
    }
    char *msg = expand_mentions(s);
    int first = begin_request();
    typed_note(s, msg);
    add_message("user", msg);
    free(msg);
    session_save();   /* the message is on disk before the model starts: a crash during the first reply no longer loses it (/resume) */
    tools_exit_clear();
    bool aborted = run_turn();
    session_save();
    memory_note(first, aborted);
    bool leave = tools_exit_asked() && !aborted;   /* the model judged the user is leaving: the turn is over, so go */
    tools_exit_clear();
    apply_pending();
    if (leave) return 1;
    printf("\n");
    fflush(stdout);
    return aborted ? -1 : 0;
}

/* ---------- --benchmark: tokens per second ----------
 * For each context size (the /ctx list up to the model's maximum, or just -c N): a warm-up call
 * (Ollama reloads the model for the new num_ctx — its load time and GPU placement are what
 * change with the size), then `runs` timed generations of the same prompt, capped at
 * BENCH_TOKENS tokens, with no tools or system prompt. Prompt-evaluation and generation rates
 * come from Ollama's own counters in the final chunk. Nothing is saved: no session, no memory. */
#define BENCH_TOKENS 256
static const char *BENCH_PROMPT =
    "Write a long, detailed essay on the history of programming languages, from Fortran and "
    "Lisp through C, Smalltalk, Python and Java to Rust. Write flowing prose, no lists or headings.";

static cJSON *bench_call(const char *prompt, int num_predict, chat_stats *st, bool *aborted) {
    cJSON *msgs = cJSON_CreateArray();
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "role", "user"); cJSON_AddStringToObject(m, "content", prompt);
    cJSON_AddItemToArray(msgs, m);
    ollama_call.num_predict = num_predict;
    ollama_quiet = true;
    cJSON *reply = ollama_chat(msgs, NULL, st, aborted);
    ollama_quiet = false;
    ollama_call_reset();
    cJSON_Delete(msgs);
    return reply;
}

/* progress note on the current line; the result line then overwrites it (interactive only) */
static void bench_note(const char *what) {
    if (!g_cfg.interactive) return;
    printf("\r\x1b[2K" C_DIM "  %s…" C_RESET, what); fflush(stdout);
}
static void bench_note_clear(void) { if (g_cfg.interactive) fputs("\r\x1b[2K", stdout); }
static double tps(long tokens, double secs) { return secs > 0 ? (double)tokens / secs : 0; }

/* one context size; returns 0 ok, 1 failed, 130 interrupted; fills *row (JSON) when wanted */
static int bench_ctx(int num_ctx, int runs, const char *prompt, cJSON *jrow) {
    g_cfg.num_ctx = num_ctx;
    char what[64], label[16];
    snprintf(label, sizeof label, "%s", fmt_ctx(num_ctx));
    chat_stats st; bool aborted = false;
    snprintf(what, sizeof what, "ctx %s · loading", label);
    bench_note(what);
    cJSON *r = bench_call(prompt, 8, &st, &aborted);
    bench_note_clear();
    if (jrow) cJSON_AddNumberToObject(jrow, "num_ctx", num_ctx);
    if (!r) { printf(C_BOLD "  %-6s " C_RESET C_RED "%s" C_RESET "\n", label, aborted ? "interrupted" : "failed"); if (jrow) cJSON_AddStringToObject(jrow, "error", aborted ? "interrupted" : "failed"); return aborted ? 130 : 1; }
    cJSON_Delete(r);
    double load = st.load_seconds, size, vram; int placed = ollama_model_placement(g_cfg.model, &size, &vram);
    if (jrow) {
        cJSON_AddNumberToObject(jrow, "load_seconds", load);
        if (placed == 0) { cJSON_AddNumberToObject(jrow, "size_bytes", size); cJSON_AddNumberToObject(jrow, "size_vram_bytes", vram); }
    }
    cJSON *jruns = jrow ? cJSON_AddArrayToObject(jrow, "runs") : NULL;
    long tok_sum = 0, ptok_sum = 0; double gen_sum = 0, prompt_sum = 0, ttft_sum = 0, gen_min = 1e30, gen_max = 0;
    int done = 0;
    for (int i = 0; i < runs; i++) {
        snprintf(what, sizeof what, "ctx %s · run %d/%d", label, i + 1, runs);
        bench_note(what);
        r = bench_call(prompt, BENCH_TOKENS, &st, &aborted);
        bench_note_clear();
        if (!r) break;
        cJSON_Delete(r);
        double gen = tps(st.eval_tokens, st.eval_seconds), pe = tps(st.prompt_tokens, st.prompt_seconds);
        tok_sum += st.eval_tokens; gen_sum += st.eval_seconds; ptok_sum += st.prompt_tokens; prompt_sum += st.prompt_seconds;
        ttft_sum += st.load_seconds + st.prompt_seconds;
        if (gen < gen_min) gen_min = gen;
        if (gen > gen_max) gen_max = gen;
        done++;
        if (jruns) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddNumberToObject(o, "prompt_tokens", st.prompt_tokens);
            cJSON_AddNumberToObject(o, "prompt_seconds", st.prompt_seconds);
            cJSON_AddNumberToObject(o, "eval_tokens", st.eval_tokens);
            cJSON_AddNumberToObject(o, "eval_seconds", st.eval_seconds);
            cJSON_AddNumberToObject(o, "total_seconds", st.total_seconds);
            cJSON_AddNumberToObject(o, "generation_tps", gen);
            cJSON_AddNumberToObject(o, "prompt_tps", pe);
            cJSON_AddItemToArray(jruns, o);
        }
    }
    /* row: ctx · load · placement · prompt eval · generation · ttft */
    char pl[40] = ""; bool spill = placed == 0 && size > 0 && vram < size;
    if (placed == 0 && size > 0) {
        if (!spill) snprintf(pl, sizeof pl, "100%% GPU (%.1f GB)", size / 1e9);
        else snprintf(pl, sizeof pl, "%d%% GPU (%.1f/%.1f GB)", (int)(100.0 * vram / size + 0.5), vram / 1e9, size / 1e9);
    }
    char ld[16]; if (load > 0.05) snprintf(ld, sizeof ld, "%.1fs", load); else snprintf(ld, sizeof ld, "loaded");
    printf(C_BOLD "  %-6s " C_RESET "%-8s %s%-22s" C_RESET "  ", label, ld, spill ? C_YELLOW : "", pl);
    if (done) {
        printf("%5.0f tok/s   " C_ORANGE "%6.1f tok/s" C_RESET, tps(ptok_sum, prompt_sum), tps(tok_sum, gen_sum));
        if (done > 1) printf(C_DIM " (%.1f–%.1f)" C_RESET, gen_min, gen_max); else printf("            ");
        printf("   %.2fs", ttft_sum / done);
    }
    if (done < runs) printf("  " C_RED "%s after %d run%s" C_RESET, aborted ? "interrupted" : "failed", done, done == 1 ? "" : "s");
    printf("\n"); fflush(stdout);
    if (jrow) {
        cJSON_AddNumberToObject(jrow, "generation_tps", tps(tok_sum, gen_sum));
        cJSON_AddNumberToObject(jrow, "prompt_tps", tps(ptok_sum, prompt_sum));
        cJSON_AddNumberToObject(jrow, "ttft_seconds", done ? ttft_sum / done : 0);
        if (done < runs) cJSON_AddStringToObject(jrow, "error", aborted ? "interrupted" : "failed");
    }
    return aborted ? 130 : done == runs ? 0 : 1;
}

/* one request of the stream: the prompt (a skill or text, as -p takes it), its turn, its result line. Returns 1 if it failed. */
static int stream_prompt(const char *text) {
    const skill_t *sk = NULL;
    if (text[0] == '/') { char *nm = xstrndup(text, strcspn(text, " ")); sk = skill_find(nm); free(nm); }
    char *msg;
    if (sk) { const char *a = strchr(text, ' '); msg = expand_skill_prompt(sk, a ? a + 1 : ""); }
    else msg = expand_mentions(text);
    int first = begin_request();
    typed_note(text, msg);
    add_message("user", msg); free(msg);
    stream_flush();
    time_t t0 = time(NULL);
    bool aborted = run_turn();
    session_save();
    memory_note(first, aborted);
    const char *last = "";
    for (int i = cJSON_GetArraySize(g_messages) - 1; i >= 0; i--) {
        cJSON *m = cJSON_GetArrayItem(g_messages, i);
        cJSON *r = cJSON_GetObjectItemCaseSensitive(m, "role"), *c = cJSON_GetObjectItemCaseSensitive(m, "content");
        if (cJSON_IsString(r) && !strcmp(r->valuestring, "assistant")) { if (cJSON_IsString(c)) last = c->valuestring; break; }
    }
    cJSON *o = cJSON_CreateObject(), *u = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "type", "result");
    cJSON_AddStringToObject(o, "subtype", aborted ? "interrupted" : g_turn_failed ? "error" : "success");
    cJSON_AddBoolToObject(o, "is_error", aborted || g_turn_failed);
    cJSON_AddStringToObject(o, "result", last);
    cJSON_AddStringToObject(o, "session_id", g_session_id);
    cJSON_AddStringToObject(o, "model", g_cfg.model ? g_cfg.model : "");
    cJSON_AddNumberToObject(o, "num_turns", g_session.turns);
    cJSON_AddNumberToObject(o, "duration_s", difftime(time(NULL), t0));
    cJSON_AddNumberToObject(u, "input_tokens", (double)g_session.prompt_tokens);
    cJSON_AddNumberToObject(u, "output_tokens", (double)g_session.eval_tokens);
    cJSON_AddItemToObject(o, "usage", u);
    cJSON_AddNumberToObject(o, "model_calls", g_session.calls);
    cJSON_AddNumberToObject(o, "tool_calls", g_session.tool_calls);
    stream_line(o);
    return aborted || g_turn_failed;
}
/* --output-format stream-json: the system line, the prompt (if one was given) and every line of stdin (with
 * --input-format stream-json), one request each. Returns 1 if a request failed. */
static int stream_run(const char *prompt, bool input) {
    cJSON *o = cJSON_CreateObject(), *tools = cJSON_AddArrayToObject(o, "tools");
    cJSON_AddStringToObject(o, "type", "system");
    cJSON_AddStringToObject(o, "subtype", "init");
    cJSON_AddStringToObject(o, "session_id", g_session_id);
    cJSON_AddStringToObject(o, "model", g_cfg.model ? g_cfg.model : "");
    cJSON_AddStringToObject(o, "cwd", g_cwd);
    cJSON *offered = tools_for_mode(), *t;   /* the tools this mode offers the model: the same list as a request's */
    cJSON_ArrayForEach(t, offered) {
        cJSON *fn = cJSON_GetObjectItemCaseSensitive(t, "function"), *nm = fn ? cJSON_GetObjectItemCaseSensitive(fn, "name") : NULL;
        if (cJSON_IsString(nm)) cJSON_AddItemToArray(tools, cJSON_CreateString(nm->valuestring));
    }
    if (offered && offered != g_tools) cJSON_Delete(offered);
    stream_line(o);
    int failed = 0;
    g_stream_seen = cJSON_GetArraySize(g_messages);
    stream_reset(&g_stream);
    if (prompt) failed |= stream_prompt(prompt);
    if (input) {
        char *line = NULL; size_t cap = 0; ssize_t n;
        while ((n = getline(&line, &cap, stdin)) >= 0) {
            while (n > 0 && (line[n-1] == '\n' || line[n-1] == '\r')) line[--n] = 0;
            if (!*line) continue;
            char *text = stream_input_text(line);
            if (text && *text) failed |= stream_prompt(text);
            free(text);
        }
        free(line);
    }
    return failed;
}

static int run_benchmark(int runs, const char *prompt, bool ctx_given, bool json_out, int json_fd) {
    if (!prompt) prompt = BENCH_PROMPT;
    if (runs < 1) runs = 1;
    int sizes[16], n = 0;
    if (ctx_given || g_cfg.num_ctx <= 0) sizes[n++] = g_cfg.num_ctx;   /* one size (0 = the server's default) */
    else n = ctx_size_list(sizes, 16, 0, false);
    int draft = ollama_model_draft(g_cfg.model);
    printf(C_BOLD "benchmark" C_RESET "  %s · %d run%s × %d tokens per context size · ", g_cfg.model, runs, runs == 1 ? "" : "s", BENCH_TOKENS);
    if (g_cfg.draft >= 0) printf("draft %d (--draft)", g_cfg.draft);
    else if (draft > 0) printf("draft %d (model default, MTP/speculative)", draft);
    else printf("no draft/MTP");
    printf(" · %s\n", g_cfg.host);
    printf(C_DIM "  %-6s %-8s %-22s  %-14s%-27s%s" C_RESET "\n", "ctx", "load", "placement", "  prompt eval", "   generation", "first token");
    fflush(stdout);
    cJSON *jrows = json_out ? cJSON_CreateArray() : NULL;
    int rc = 0;
    for (int i = 0; i < n; i++) {
        cJSON *row = jrows ? cJSON_CreateObject() : NULL;
        rc = bench_ctx(sizes[i], runs, prompt, row);
        if (row) cJSON_AddItemToArray(jrows, row);
        if (rc) { if (rc != 130 && i + 1 < n) printf(C_DIM "  larger sizes skipped" C_RESET "\n"); break; }   /* larger sizes will not fare better */
    }
    term_restore();
    fflush(stdout);
    if (jrows) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "model", g_cfg.model);
        cJSON_AddNumberToObject(o, "draft_num_predict", g_cfg.draft >= 0 ? g_cfg.draft : draft);
        cJSON_AddNumberToObject(o, "runs_per_size", runs);
        cJSON_AddNumberToObject(o, "tokens_per_run", BENCH_TOKENS);
        cJSON_AddItemToObject(o, "sizes", jrows);
        cJSON_AddBoolToObject(o, "interrupted", rc == 130);
        char *txt = cJSON_PrintUnformatted(o);
        if (txt && json_fd >= 0) { if (write(json_fd, txt, strlen(txt)) < 0 || write(json_fd, "\n", 1) < 0) {} }
        free(txt); cJSON_Delete(o);
    }
    return rc;
}

static void usage(void) {
    printf("usage: corbienest [options] [-p PROMPT]\n"
           "  -m, --model NAME     model that does the work (default: saved / first tool-capable local model);\n"
           "                       anthropic:MODEL or claude:MODEL uses the Anthropic API (ANTHROPIC_API_KEY)\n"
           "  -H, --host URL       ollama host (default $OLLAMA_HOST or http://127.0.0.1:11434)\n"
           "  -c, --ctx N          context window (num_ctx), e.g. 32768, 64k, 128k\n"
           "      --keep-alive DUR keep the model loaded between requests (default 30m; -1 forever, 0 unload, default = server's)\n"
           "  -s, --system TEXT    extra system instructions\n"
           "  -p, --prompt TEXT    non-interactive: run one prompt and exit (implies tools need --yolo)\n"
           "      --output-format text|json|stream-json   with -p: the reply as text (default), one JSON object, or JSON lines as it happens\n"
           "      --input-format text|stream-json   with stream-json output: read requests as JSON lines from stdin\n"
           "                       {result, session_id, model, prompt_tokens, eval_tokens, model_calls, tool_calls, advisor_calls, duration_s}\n"
           "  -y, --yolo           auto-approve tool calls (same as --mode auto)\n"
           "      --mode NAME      permission mode: manual, accept-edits, plan, auto\n"
           "  -T, --no-tools       disable tool calling\n"
           "      --continue       resume the latest session started in this directory\n"
           "  -r, --resume [ID]    resume a session: by ID, or pick one from a menu\n"
           "      --no-memory      don't update " MEMORY_PATH " after requests\n"
           "      --no-web         don't offer web_search/web_fetch (the model cannot look documentation up)\n"
           "      --no-index       disable smart read_file (>800L outlines), symbol-annotated grep, and repository indexing\n"
           "      --embed MODEL    embedding model for hybrid vector + BM25 search (e.g. nomic-embed-text, openai:text-embedding-3-small; off = none)\n"
           "      --think          think on every model call (default: only the first call of a request); --no-think to disable; --show-thinking to display\n"
           "      --effort LEVEL   how hard the model thinks, one of the levels it has (see /effort): off, on, low, medium, high, …; default = the model's own\n"
           "      --advisor MODEL  a stronger model the agent may consult through the advisor tool (see /advisor); off = none;\n"
           "                       xai:MODEL, openai:MODEL, anthropic:MODEL for a hosted one (key from XAI_API_KEY, OPENAI_API_KEY, ANTHROPIC_API_KEY)\n"
           "      --advisor-guidance LEVEL   how much the agent leans on it: light, normal (default), strong, max (see /advisor guidance)\n"
           "      --advisor-window MINUTES   a request that runs long gets its consultations again after that long (default 15; off = never)\n"
           "      --draft N        draft_num_predict: speculative-decoding/MTP draft tokens per step (0 = off; default: the model's own)\n"
           "      --ui ansi|notcurses  the screen for this run (default: ui= in the config, else ansi); notcurses needs a build made with notcurses installed\n"
           "      --benchmark [N]  measure tokens per second at each context size the model supports (or just -c N):\n"
           "                       N timed runs (default 3) of a fixed prompt (or -p PROMPT) per size, then exit\n"
           "  -h, --help           this help\n");
}

/* No model in the config and none on the Ollama server: a provider that can do the work and has its key in the environment becomes
 * the working model, for this run only (it is not saved) — Anthropic first, then Google, OpenAI and xAI, by what is in the table.
 * The others are advisors. Returns false when there is no key. */
static bool hosted_fallback(bool quiet) {
    const provider_def *p = NULL;
    for (int pass = 0; pass < 2 && !p; pass++)   /* pass 0: the Messages providers; pass 1: the rest that can work */
        for (int i = 0; (p = provider_at(i)) != NULL; i++) {
            if (!provider_works(p) || (p->style == PROVIDER_MESSAGES) != (pass == 0)) continue;
            const char *key = getenv(p->key_env);
            if (key && *key) break;
        }
    if (!p) {
        snprintf(g_model_err, sizeof g_model_err, "no model yet: ollama has none at %s — ollama pull <model>, set ANTHROPIC_API_KEY (or GEMINI_API_KEY, OPENAI_API_KEY, XAI_API_KEY), or /model", g_cfg.host);
        return false;
    }
    char m[256]; snprintf(m, sizeof m, "%s:%s", p->name, p->example);
    free(g_cfg.model); g_cfg.model = xstrdup(m);
    refresh_model_caps(true);
    if (!g_model_bad) {
        if (!quiet) printf(C_DIM "no model in the config and none on ollama: using %s for this run (/model to choose another)" C_RESET "\n", m);
        return true;
    }
    /* the provider refused it: no model yet, and the reason says so (copied first: g_model_err is both) */
    char why[160]; snprintf(why, sizeof why, "%.150s", g_model_err);
    snprintf(g_model_err, sizeof g_model_err, "no model yet: %s could not be used (%s) — /model to choose one", m, why);
    free(g_cfg.model); g_cfg.model = NULL;
    g_model_bad = false;
    return false;
}

/* The skills and agents of .corbienest (this project) and of the config directory (yours) can move into .agents, the folder
 * other tools read (agents: our own convention, no standard names one). Asked once per scope, at the screen, before the
 * first prompt; a "no" is remembered per folder (<config>/migrate-declined). Only skills/ and agents/ move: memory.md,
 * commands/, hooks and the config stay. Never with -p, a pipe or a resumed session; CORBIENEST_NO_MIGRATE=1 skips it. */
static void migrate_offer(void) {
    bool changed = false;
    for (int scope = 0; scope < 2; scope++) {
        bool user = scope == 1;
        migrate_pair pr[2]; int np = migrate_pairs(user, pr);
        if (!np) continue;
        int ns = 0, na = 0;
        for (int i = 0; i < np; i++) { if (!strcmp(pr[i].kind, "skills")) ns = pr[i].n; else na = pr[i].n; }
        char what[120] = "";
        if (ns) snprintf(what, sizeof what, "%d skill%s", ns, ns == 1 ? "" : "s");
        if (na) snprintf(what + strlen(what), sizeof what - strlen(what), "%s%d agent%s", ns ? " and " : "", na, na == 1 ? "" : "s");
        char title[300], d0[600], d2[300];
        snprintf(title, sizeof title, "Move %s from %s to %s?", what, user ? "your config folder" : ".corbienest/", user ? "~/.agents/" : ".agents/");
        snprintf(d0, sizeof d0, "Skills go to %s/skills, which other tools read too; agents to %s/agents, which only Corbie Nest reads. Nothing is overwritten. Memory, commands and permissions stay%s",
                 user ? "~/.agents" : ".agents", user ? "~/.agents" : ".agents",
                 user ? "." : ". If they are tracked in git, the move shows up as changes to commit.");
        snprintf(d2, sizeof d2, "Remembered in %s/migrate-declined", config_dir());
        const char *items[3] = { "Move them", "Not now", "No, never ask about these folders" };
        const char *descs[3] = { d0, "Ask again the next time Corbie Nest starts here", d2 };
        int pick = term_select_block(title, items, descs, 3, 0);   /* blocks: the description under its title (the labels are not short) */
        if (pick == 2) { for (int i = 0; i < np; i++) migrate_decline(pr[i].key); continue; }
        if (pick != 0) continue;   /* Esc, or not now */
        int moved = 0;
        sbuf left; sb_init(&left);
        for (int i = 0; i < np; i++) {
            dir_move_result r = dir_migrate(pr[i].from, pr[i].to);
            if (r.refused) { printf(C_YELLOW "  %s was not moved: it, or its destination, is a symlink or cannot be written" C_RESET "\n", pr[i].from); continue; }
            moved += r.moved;
            if (r.names[0]) sb_printf(&left, "%s%s", left.len ? ", " : "", r.names);
        }
        if (!user) rmdir(".corbienest");   /* only when nothing else is in it */
        printf(C_GREEN "✓ moved %d item%s into %s" C_RESET "\n", moved, moved == 1 ? "" : "s", user ? "~/.agents" : ".agents");
        if (left.len) printf(C_YELLOW "  left where they were (the name is already there, or the move failed): %s" C_RESET "\n", left.data);
        sb_free(&left);
        /* a skill that names its old folder (run .corbienest/skills/x/run.sh) is broken by the move: say where */
        static const char *const old[2] = { "corbienest/skills/", "corbienest/agents/" };
        sbuf hits; sb_init(&hits);
        int nh = 0;
        for (int i = 0; i < np; i++) nh += text_mentions(pr[i].to, old, 2, &hits, 8 - nh > 0 ? 8 - nh : 0);
        if (nh) printf(C_YELLOW "  these still name the old folder, and need their paths updated:" C_RESET "\n" C_DIM "%s" C_RESET, hits.data);
        sb_free(&hits);
        changed = changed || moved > 0;
    }
    if (changed) { skills_load(); agents_load(); }
}

int main(int argc, char **argv) {
    g_argc = argc; g_argv = argv;
    setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    signal(SIGPIPE, SIG_IGN);
    tools_bg_init();
    memset(&g_cfg, 0, sizeof g_cfg);
    g_cfg.temperature = -1; g_cfg.think = -1; g_cfg.draft = -1; g_cfg.max_iters = 100; g_cfg.num_ctx = 32768; g_cfg.memory = true; g_cfg.web = true; g_cfg.index = true; g_cfg.index_map = true; g_cfg.memory_every = 5; g_cfg.memory_idle = 15; g_cfg.suggest = true; g_cfg.title = true; g_cfg.show_bash = g_cfg.show_read = g_cfg.show_grep = g_cfg.show_list = g_cfg.show_fetch = g_cfg.show_search = g_cfg.show_edit = g_cfg.show_write = g_cfg.show_index = true; g_cfg.advisor_guidance = GUIDANCE_NORMAL; g_cfg.advisor_window = ADVISOR_WINDOW_DEFAULT;
    g_cfg.keep_alive = xstrdup("30m");   /* ollama's own default unloads the model after 5 idle minutes */
    g_cfg.interactive = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
    config_load();
    if (argc == 4 && !strcmp(argv[1], "--memory-worker")) return memory_worker(argv[2], argv[3]);   /* a memory update, see memory_spawn() */
    const char *env_host = getenv("OLLAMA_HOST");
    if (env_host && *env_host && !g_cfg.host) g_cfg.host = xstrdup(env_host);
    if (!g_cfg.host) g_cfg.host = xstrdup("http://127.0.0.1:11434");
    const char *env_model = getenv("CORBIENEST_MODEL");
    if (env_model && *env_model) { free(g_cfg.model); g_cfg.model = xstrdup(env_model); }

    const char *oneshot = NULL, *resume_id = NULL, *cli_effort = NULL, *ui_arg = NULL; bool stream_out = false, stream_in = false; bool resume_latest = false, json_out = false, ctx_given = false, ctx_max = false, cli_embed = false; int bench_runs = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        #define NEEDARG() (i + 1 < argc ? argv[++i] : (usage(), exit(2), (char*)NULL))
        if (!strcmp(a, "-m") || !strcmp(a, "--model")) { free(g_cfg.model); g_cfg.model = xstrdup(NEEDARG()); }
        else if (!strcmp(a, "-H") || !strcmp(a, "--host")) { free(g_cfg.host); g_cfg.host = xstrdup(NEEDARG()); }
        else if (!strcmp(a, "-c") || !strcmp(a, "--ctx")) { const char *cv = NEEDARG(); if (!strcasecmp(cv, "max")) { ctx_max = true; ctx_given = true; } else { int n = parse_ctx_arg(cv); if (n < 0) { fprintf(stderr, "bad context size %s (use e.g. 32768, 64k, max, default)\n", cv); return 2; } g_cfg.num_ctx = n; ctx_given = true; ctx_max = false; } }
        else if (!strcmp(a, "-s") || !strcmp(a, "--system")) { free(g_cfg.system_prompt); g_cfg.system_prompt = xstrdup(NEEDARG()); }
        else if (!strcmp(a, "-p") || !strcmp(a, "--prompt")) oneshot = NEEDARG();
        else if (!strcmp(a, "-y") || !strcmp(a, "--yolo")) g_cfg.mode = MODE_AUTO;
        else if (!strcmp(a, "--mode")) { const char *mn = NEEDARG(); int m = mode_parse(mn); if (m < 0) { fprintf(stderr, "unknown mode %s\n", mn); return 2; } g_cfg.mode = m; }
        else if (!strcmp(a, "-T") || !strcmp(a, "--no-tools")) g_cfg.no_tools = true;
        else if (!strcmp(a, "--no-memory")) g_cfg.memory = false;
        else if (!strcmp(a, "--no-web")) g_cfg.web = false;
        else if (!strcmp(a, "--no-index")) g_cfg.index = false;
        else if (!strcmp(a, "--embed")) { const char *ev = NEEDARG(); free(g_cfg.index_embed); g_cfg.index_embed = strcmp(ev, "off") && strcmp(ev, "none") ? xstrdup(ev) : NULL; cli_embed = (g_cfg.index_embed != NULL); }
        else if (!strcmp(a, "--continue")) resume_latest = true;
        else if (!strcmp(a, "--output-format")) { const char *f = NEEDARG(); if (!strcmp(f, "json")) json_out = true; else if (!strcmp(f, "stream-json")) stream_out = true; else if (strcmp(f, "text")) { fprintf(stderr, "unknown output format %s (text|json|stream-json)\n", f); return 2; } }
        else if (!strcmp(a, "--input-format")) { const char *f = NEEDARG(); if (!strcmp(f, "stream-json")) stream_in = true; else if (strcmp(f, "text")) { fprintf(stderr, "unknown input format %s (text|stream-json)\n", f); return 2; } }
        else if (!strcmp(a, "-r") || !strcmp(a, "--resume")) { resume_id = (i + 1 < argc && argv[i+1][0] != '-') ? argv[++i] : ""; }
        else if (!strcmp(a, "--keep-alive")) { const char *kv = NEEDARG(); free(g_cfg.keep_alive); g_cfg.keep_alive = strcmp(kv, "default") ? xstrdup(kv) : NULL; }
        else if (!strcmp(a, "--think")) g_cfg.think = 1;
        else if (!strcmp(a, "--no-think")) g_cfg.think = 0;
        else if (!strcmp(a, "--show-thinking")) g_cfg.show_thinking = true;
        else if (!strcmp(a, "--effort")) cli_effort = NEEDARG();
        else if (!strcmp(a, "--advisor")) { const char *av = NEEDARG(); free(g_cfg.advisor); g_cfg.advisor = strcmp(av, "off") && strcmp(av, "none") ? xstrdup(av) : NULL; }
        else if (!strcmp(a, "--advisor-window")) { const char *wv = NEEDARG(); char *we = NULL; double m = !strcmp(wv, "off") ? 0 : strtod(wv, &we); if ((we && (*we || we == wv)) || m < 0 || m > 24 * 60) { fprintf(stderr, "bad advisor window %s (minutes, or off)\n", wv); return 2; } g_cfg.advisor_window = (int)(m * 60 + 0.5); }
        else if (!strcmp(a, "--advisor-guidance")) { const char *gv = NEEDARG(); int n = advisor_guidance_parse(gv); if (n < 0) { fprintf(stderr, "bad advisor guidance %s (light, normal, strong or max)\n", gv); return 2; } g_cfg.advisor_guidance = n; }
        else if (!strcmp(a, "--draft")) { const char *dv = NEEDARG(); char *de = NULL; errno = 0; long v = strtol(dv, &de, 10); if (strspn(dv, "0123456789") != strlen(dv) || !*dv || errno != 0 || !de || *de || v > INT_MAX) { fprintf(stderr, "bad draft count %s (a number of tokens, 0 = off)\n", dv); return 2; } g_cfg.draft = (int)v; }
        else if (!strcmp(a, "--benchmark")) { bench_runs = 3; if (i + 1 < argc && argv[i+1][0] >= '1' && argv[i+1][0] <= '9' && strspn(argv[i+1], "0123456789") == strlen(argv[i+1])) bench_runs = atoi(argv[++i]); }
        else if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(); return 0; }
        else if (!strcmp(a, "-v") || !strcmp(a, "--version")) { printf("corbienest %s%s\n", CORBIE_VERSION, nc_compiled() ? " (notcurses screen)" : ""); return 0; }
        else if (!strcmp(a, "--ui")) { ui_arg = NEEDARG(); if (strcmp(ui_arg, "ansi") && strcmp(ui_arg, "notcurses")) { fprintf(stderr, "unknown screen %s (ansi|notcurses)\n", ui_arg); return 2; } }
        else { fprintf(stderr, "unknown option %s\n", a); usage(); return 2; }
    }
    if (!getcwd(g_cwd, sizeof g_cwd)) snprintf(g_cwd, sizeof g_cwd, ".");
    g_session.started = time(NULL);
    /* the screen: --ui, else ui= in the config. Only an interactive session gets it: a pipe, -p and
     * --benchmark have no screen to draw, and the notcurses one would draw over their output */
    const char *want_ui = ui_arg ? ui_arg : ui_is_nc(g_cfg.ui) ? "notcurses" : "ansi";
    if (!strcmp(want_ui, "notcurses") && g_cfg.interactive && !oneshot && !bench_runs && !json_out) {
        if (nc_compiled()) g_ui_nc = true;
        else fprintf(stderr, "corbienest: this build has no notcurses screen (notcurses was not installed when it was built); using the ANSI one\n");
    }
    term_init();
    g_messages = cJSON_CreateArray(); typed_clear();
    g_tools = tools_definitions();
    if (!bench_runs) { mcp_init(); mcp_load(); mcp_add_tools(g_tools); }   /* the servers' tools, before the first request */
    tools_subagent = run_subagent;
    tools_advisor = run_advisor;
    tools_index_ensure = main_index_ensure;
    term_run_while_busy = run_slash_while_busy;
    load_project_instructions();
    if (!bench_runs) {
        load_repo_index(false, false, cli_embed);
        if (cli_embed && g_repo_index && g_cfg.index_embed) {
            char eerr[256];
            repo_index_embed_sync(g_repo_index, g_cfg.index_embed, NULL, NULL, eerr, sizeof eerr);
        }
    }
    load_memory();
    tools_permissions_load();
    tools_hooks_load();
    skills_load();
    agents_load();
    if (g_cfg.interactive && !oneshot && !bench_runs) tools_hook_event("start");   /* the start hooks: at a terminal only */
    bool quiet_caps = oneshot != NULL || bench_runs;
    if (g_cfg.model && !*g_cfg.model) { free(g_cfg.model); g_cfg.model = NULL; }   /* an empty model= in the config is no model */
    /* the screen first: the model checks below run on it (their wait shows in the status bar), not on a blank terminal */
    if (g_cfg.interactive && !oneshot && !bench_runs) term_fullscreen(true);   /* alternate screen + bottom status bar */
    /* a server that accepts the connection and says nothing is given up on after START_CHECK_MS, not after the
     * ten minutes of an ordinary request: the program starts without its model list, as with no server */
    int idle_was = http_idle_timeout_ms;
    http_idle_timeout_ms = START_CHECK_MS < idle_was ? START_CHECK_MS : idle_was;
    refresh_model_caps(quiet_caps);
    if (!g_cfg.model && !hosted_fallback(quiet_caps)) {
        /* nothing to work with yet: a one-shot run cannot do anything without a model; the screen starts and says so */
        if (quiet_caps) { fprintf(stderr, "corbienest: %s\n", g_model_err); term_restore(); return 1; }
        g_cfg.model = xstrdup("");
    }
    http_idle_timeout_ms = idle_was;
    /* a configured model that cannot be used (its key is not set, the provider refused it) stops a one-shot run only:
     * at a screen the program starts with the model as the config has it. refresh_model_caps already said why, on
     * this screen (it is drawn before the check), so it is not said again here. A send is refused (run_turn_body)
     * and /model switches. The configured name stays, so a later config save does not lose it */
    if (g_model_bad && quiet_caps) { fprintf(stderr, "corbienest: %s\n", g_model_err); term_restore(); return 1; }
    if (ctx_max) {
        if (g_model_max_ctx > 0) g_cfg.num_ctx = g_model_max_ctx;
        else if (quiet_caps) { fprintf(stderr, "corbienest: --ctx max: the model's maximum context length is unknown; give a size (e.g. 64k)\n"); term_restore(); return 2; }
        else printf(C_YELLOW "corbienest: --ctx max: the model's maximum context length is unknown yet; using default context size" C_RESET "\n");
    }
    if (cli_effort) {   /* only now is it known what the model offers */
        if (!strcmp(cli_effort, "default")) effort_set(g_cfg.model, NULL);
        else if (!effort_resolve(&g_model_info, cli_effort, NULL)) {
            sbuf c; sb_init(&c); effort_choices(&g_model_info, &c);
            if (!g_model_info.thinking) fprintf(stderr, "corbienest: --effort %s: %s cannot think, so it has no effort to set\n", cli_effort, g_cfg.model);
            else fprintf(stderr, "corbienest: --effort %s: %s offers %s, or default\n", cli_effort, g_cfg.model, c.data ? c.data : "nothing");
            sb_free(&c); term_restore(); return 2;
        } else { effort_set(g_cfg.model, cli_effort); if (strcmp(cli_effort, "off") && g_cfg.think == 0) g_cfg.think = -1; }
    }
    if (bench_runs) {
        if (provider_find(g_cfg.model, NULL)) { fprintf(stderr, "corbienest: --benchmark measures an Ollama model; %s is a hosted one\n", g_cfg.model); term_restore(); return 2; }
        int json_fd = -1;
        if (json_out) {   /* the report is dropped; only the JSON goes to the real stdout */
            fflush(stdout);
            json_fd = dup(STDOUT_FILENO);
            if (!freopen("/dev/null", "w", stdout)) { fprintf(stderr, "corbienest: cannot redirect stdout\n"); return 1; }
        }
        return run_benchmark(bench_runs, oneshot, ctx_given, json_out, json_fd);
    }
    if (json_out && !oneshot) { fprintf(stderr, "corbienest: --output-format json needs -p PROMPT\n"); return 2; }
    if (stream_in && !stream_out) { fprintf(stderr, "corbienest: --input-format stream-json needs --output-format stream-json\n"); return 2; }
    if (stream_out && !oneshot && !stream_in) { fprintf(stderr, "corbienest: --output-format stream-json needs -p PROMPT or --input-format stream-json\n"); return 2; }
    if (stream_out && json_out) { fprintf(stderr, "corbienest: choose one output format\n"); return 2; }
    /* the JSON goes to the real stdout; what the run prints for people does not. Done before a session is
     * resumed, whose "resumed session" line would otherwise land ahead of the JSON. */
    int json_fd = -1, stream_fd = -1;
    if (json_out || stream_out) {
        fflush(stdout);
        int fd = dup(STDOUT_FILENO);
        if (!freopen("/dev/null", "w", stdout)) { fprintf(stderr, "corbienest: cannot redirect stdout\n"); return 1; }
        if (json_out) json_fd = fd; else stream_fd = fd;
    }
    if (resume_latest) {
        int n; session_info *v = sessions_list(true, &n);
        if (n) session_load(v[0].id); else printf(C_DIM "no earlier session in this directory — starting fresh" C_RESET "\n");
        sessions_free(v, n);
    } else if (resume_id && *resume_id) {
        if (!session_load(resume_id)) { fprintf(stderr, "corbienest: no session %s\n", resume_id); term_restore(); return 1; }
    } else if (resume_id) {
        if (oneshot) { fprintf(stderr, "corbienest: --resume needs a session ID with -p\n"); return 2; }
        cmd_resume(NULL);
    }

    if (stream_out) {
        g_stream_fd = stream_fd;
        int rc = stream_run(oneshot, stream_in);
        g_stream_fd = -1;
        term_restore();
        return rc;
    }

    if (oneshot) {
        char *msg;
        const skill_t *sk = NULL;
        if (oneshot[0] == '/') { char *nm = xstrndup(oneshot, strcspn(oneshot, " ")); sk = skill_find(nm); free(nm); }
        if (sk) { const char *a = strchr(oneshot, ' '); msg = expand_skill_prompt(sk, a ? a + 1 : ""); }
        else msg = expand_mentions(oneshot);
        int first = begin_request();
        typed_note(oneshot, msg);
        add_message("user", msg); free(msg);
        session_save();   /* on disk before the model starts, as at the prompt */
        time_t t0 = time(NULL);
        bool aborted = run_turn();
        session_save();
        memory_note(first, aborted);
        term_restore();
        if (json_out) {
            cJSON *o = cJSON_CreateObject();
            const char *last = "";
            for (int i = cJSON_GetArraySize(g_messages) - 1; i >= 0; i--) {
                cJSON *m = cJSON_GetArrayItem(g_messages, i);
                cJSON *r = cJSON_GetObjectItemCaseSensitive(m, "role"), *c = cJSON_GetObjectItemCaseSensitive(m, "content");
                if (cJSON_IsString(r) && !strcmp(r->valuestring, "assistant")) { if (cJSON_IsString(c)) last = c->valuestring; break; }
            }
            cJSON_AddStringToObject(o, "result", last);
            cJSON_AddBoolToObject(o, "interrupted", aborted);
            cJSON_AddBoolToObject(o, "error", g_turn_failed);
            cJSON_AddStringToObject(o, "session_id", g_session_id);
            cJSON_AddStringToObject(o, "model", g_cfg.model);
            cJSON_AddNumberToObject(o, "prompt_tokens", (double)g_session.prompt_tokens);
            cJSON_AddNumberToObject(o, "eval_tokens", (double)g_session.eval_tokens);
            cJSON_AddNumberToObject(o, "model_calls", g_session.calls);
            cJSON_AddNumberToObject(o, "tool_calls", g_session.tool_calls);
            cJSON_AddNumberToObject(o, "advisor_calls", g_session.advisor_calls);
            cJSON_AddNumberToObject(o, "duration_s", difftime(time(NULL), t0));
            cJSON_AddNumberToObject(o, "num_messages", cJSON_GetArraySize(g_messages) - first);
            char *txt = cJSON_PrintUnformatted(o);
            if (txt && json_fd >= 0) { if (write(json_fd, txt, strlen(txt)) < 0 || write(json_fd, "\n", 1) < 0) {} }
            free(txt); cJSON_Delete(o);
        }
        return aborted ? 130 : g_turn_failed ? 1 : 0;   /* -p: an error (the model did not answer) is a failed run */
    }

    if (g_cfg.interactive && !resume_id && !resume_latest && !getenv("CORBIENEST_NO_MIGRATE")) migrate_offer();
    banner();
    if (term_trace_path())   /* it holds the conversation: nobody should be recording one without seeing so */
        printf(C_YELLOW "trace:" C_RESET C_DIM " everything drawn and typed in this session is written to %s" C_RESET "\n\n", term_trace_path());
    hist_load();
    term_suggest = suggest;
    term_idle_hook = prompt_idle;
    term_bg_ready = memory_done;   /* a finished memory update is collected at the prompt, typed or not (term.c: K_BG) */
    term_bg_run = memory_reap;
    term_agents_menu = agents_menu;
    term_agents_strip = strip_lines;
    term_agents_open = strip_open;
    for (;;) {
        memory_arm_idle();   /* a finished request folds itself into memory while the prompt sits idle */
        char *line = term_readline(C_BOLD C_ORANGE "› " C_RESET);
        if (!line) break;
        int rc = process_input(line);
        free(line);
        if (rc == 1) break;
        /* Messages queued while the model was busy: after an interrupt they go back to the
         * editor for the user to review; otherwise they are sent one after another. */
        while (rc == 0 && term_queue_count()) {   /* a quit (1) or an interrupt (-1) ends the drain */
            char *q = term_queue_pop();
            echo_queued(q);
            rc = process_input(q);
            free(q);
        }
        /* the options the model offered at the end of its reply: the one chosen is the next message */
        while (rc == 0 && !term_queue_count()) {
            char *pick = options_choose();
            if (!pick) break;
            rc = process_input(pick);
            free(pick);
        }
        g_sug_due = rc == 0 && g_cfg.suggest;   /* a reply that finished: the prompt that follows may propose the next message */
        if (rc == 1) break;
        if (rc == -1) term_queue_to_editor();
    }
    hist_save();
    memory_flush();   /* whatever the idle flush did not get to goes to a worker, which finishes after we leave */
    session_save();
    tools_index_set(NULL);
    repo_index_free(g_repo_index); g_repo_index = NULL;
    term_finish();    /* leaves the alternate screen: say goodbye on the normal one */
    printf(C_DIM "bye" C_RESET " · corbienest used %ld tokens this session (%ld in · %ld out) with %s\n",
           g_session.prompt_tokens + g_session.eval_tokens, g_session.prompt_tokens, g_session.eval_tokens, g_cfg.model);
    if (g_session_id[0]) printf(C_DIM "  continue it later with: corbienest --continue   (or --resume %s)" C_RESET "\n", g_session_id);
    return 0;
}

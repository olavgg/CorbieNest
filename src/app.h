/* Internal interface shared among the application-layer modules (main.c,
 * memory.c, session.c, orchestrate.c, banner.c). Not included by library
 * modules or tests/test_unit.c. */
#ifndef CORBIE_APP_H
#define CORBIE_APP_H

#include "common.h"
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#define MEMORY_PATH       ".corbienest/memory.md"
#define SUGGEST_IDLE_S    0.6    /* the prompt is idle this long before the suggestion call is made (suggest_next) */
#define SUBAGENT_ITERS    25
#define LOOP_NOTE_PREFIX  "[loop guard] "
#define LOOP_GUARD_CHECKS 3      /* the model is asked this many times in one request; a request that still runs after that is stopped */

enum { ADVICE_GIVEN, ADVICE_NONE, ADVICE_SKIPPED };  /* what came of an advisor call (ADVICE_SKIPPED: Esc or Ctrl-C) */

typedef struct { chat_stats st; bool aborted, not_found, signin, unusable; char err[512]; } advisor_reply;
typedef struct { char id[128]; char *title; char *cwd; char *model; int nmsg; time_t updated; } session_info;

/* ---------- shared state owned by main.c ---------- */
extern cJSON     *g_messages;
extern cJSON     *g_tools;
extern bool       g_model_tools;
extern bool       g_model_bad;
extern char       g_model_err[512];
extern int        g_model_max_ctx;
extern char       g_cwd[PATH_MAX];
extern char      *g_project_instructions;
extern int        g_prev_request_first;
extern char      *g_think_fp;
extern int        g_sug_seen;
extern int        g_compact_tried_at;
extern model_info g_advisor_info;
extern char       g_advisor_err[400];

/* ---------- helpers exported by main.c ---------- */
bool        in_git_repo(void);
bool        write_all_eintr(int fd, const void *buf, size_t n);
bool        read_all_eintr(int fd, void *buf, size_t n);
int         compute_maxfd(void);
void        close_fds_except(int keep_fd, int maxfd);
double      mono_now(void);
const char *self_exe_path(void);
void        prompt_arm(void);

bool        model_hosted(void);
bool        model_set(void);
bool        ollama_needed(void);
void        refresh_model_caps(bool quiet);
const char *fmt_ctx(int n);

int         begin_request(void);
void        add_message(const char *role, const char *content);
char       *expand_mentions(const char *input);
void        echo_queued(const char *text);

bool        tool_output_hidden(const char *name);
void        tool_arg_summary(const char *name, cJSON *args, char *out, size_t n);
cJSON      *tool_result_message(const char *name, const char *id, const char *res);
const char *call_name(cJSON *call);
cJSON      *call_args(cJSON *call, cJSON **parsed);
const char *tool_call_id(cJSON *call);

int         plain_width(const char *s);
void        print_result_preview(const char *text, int max_lines);
void        print_result_folded(const char *text, int preview_lines, const char *lead);
void        print_task_lines(const char *text);

void        maybe_elide_worker(cJSON *msgs, size_t sp_bytes, int round_first);
http_job   *start_model_job(const char *model, cJSON *msgs, cJSON *tools, bool allow_gzip, bool *gz_out, char **plain_out, char *why, size_t why_n);

bool              advisor_info(void);
const model_info *role_model_info(const char *model, char *err, size_t n);
char             *advisor_call_for(const char *model, const model_info *info, const char *sys, const char *user, const advisor_plan *plan, bool known, int reply, const char *label, advisor_reply *r);
void              cost_note(const char *model, const chat_stats *st, char *out, size_t n);

/* ---------- memory.c ---------- */
const char *memory_text(void);
double      memory_due(void);
int         memory_pending(void);
void        memory_reset(void);
void        memory_rewind_to(int at);
void        load_memory(void);
int         memory_worker(const char *snap_path, const char *fd_arg);
bool        memory_done(void);
void        memory_reap(void);
void        memory_flush(void);
void        memory_arm_idle(void);
void        memory_note(int first, bool aborted);
void        memory_quick_add(const char *fact);
void        cmd_memory(const char *arg);

/* ---------- session.c ---------- */
extern char g_session_id[64];

bool          valid_session_id(const char *id);
void          usage_add(const char *model, long in, long out, long cr, long cw, int calls);
void          usage_clear(void);
void          account_as(const char *model, const chat_stats *st);
void          account(const chat_stats *st);
void          fmt_usd(double v, char *out, size_t n);
void          typed_note(const char *raw, const char *msg);
void          typed_clear(void);
void          notices_clear(void);
void          notice_add(bool warn, const char *text);
void          session_save(void);
session_info *sessions_list(bool only_cwd, int *count);
void          sessions_free(session_info *v, int n);
bool          session_load(const char *id);
void          cmd_resume(const char *arg);
void          cmd_usage(const char *arg);
void          cmd_cost(void);
int           cmd_rewind(void);

/* ---------- orchestrate.c ---------- */
const char *slot_model(const workflow *wf, int slot);
int         orchestrate_run(const char *arg, bool plan);
int         cmd_goal(const char *arg);

/* ---------- banner.c ---------- */
void banner(void);
void cmd_banner(void);

#endif

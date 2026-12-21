/* /orchestrate, /plan, workflow stages, and /goal execution. */
#define _GNU_SOURCE
#include "app.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

/* ---------- /orchestrate: a strong model plans and reviews, the local one does the work ----------
 * The advisor turned round. /advisor lends the agent a stronger model's opinion; here the
 * stronger model (the same one: g_cfg.advisor — hosted, cloud or a bigger local one) is in
 * charge and the model doing the work is its hands. Three kinds of call, one after another:
 *   plan    the request, the project's instructions, a listing of the directory and the
 *           conversation so far go to the orchestrator, which answers with tasks (orch_parse_plan());
 *   work    each task runs as an agent of its own on the main model (as a sub-agent does, but
 *           with write_file/edit_file — through confirm(), so the permission mode holds) with a
 *           fresh context: the task, and the reports of the ones that were done before it;
 *   review  the orchestrator is shown the task, the worker's report and the diff of what it
 *           wrote (tools_checkpoint_diff()) and accepts it or sends it back with what to do —
 *           ORCH_ATTEMPTS times at most; a task that is still not accepted takes the tasks that
 *           wait for it with it.
 * The expensive model never sees a worker's transcript, only plans, reports and diffs — that
 * is the point: its tokens are few, the local model's are free. It has no tools (provider.c
 * asks one question and reads one answer), so it plans from what it is shown; a plan may begin
 * with a task that explores, whose report the later workers get.
 *
 * Tasks that do not wait for each other run at the same time, up to /workers of them — and what
 * runs at the same time is only what takes the time: the model calls, each a job on a thread of
 * its own (http_job_*), asked for in one piece (ollama_chat_request/_reply). Everything else is
 * done here, on the main thread, one thing at a time: a worker's tools, the confirmations, what
 * is printed, the accounting, the reviews. So the workers are state machines that orch_schedule()
 * steps whenever one's call has come back, and no global of this program needs a lock. Which
 * tasks may overlap is the planner's to say ("AFTER: none", "AFTER: 1, 2"); a plan that says
 * nothing runs in order. Whether the overlap buys time is the server's: an Ollama with one slot
 * (OLLAMA_NUM_PARALLEL) queues the calls. In the conversation the whole run is two messages —
 * the request as the user's, and what came of each task as the agent's reply — so what the
 * user says next follows it like any other turn, and /rewind undoes it as one request. */
#define ORCH_ATTEMPTS 3        /* a task is tried, and sent back at most twice */
#define ORCH_REPLY_MIN 2048    /* tokens a plan may take, whatever the guidance allows a piece of advice */
static bool g_orch_no_ask = false;   /* "run these tasks?" was answered with "don't ask again" in this session */
static bool g_plan_no_ask = false;   /* "build this plan?" was answered with "don't ask again" in this session (/plan only) */

/* The roles the planner may name: every skill is one (its instructions and its model are the worker's). */
static void orch_roles(sbuf *b) {
    int n = skills_count();
    if (!n) { sb_puts(b, "No roles are defined: leave out ROLE:.\n"); return; }
    sb_puts(b, "Roles you may name with ROLE: (a role is a skill: its instructions and model are the worker's):\n");
    for (int i = 0; i < n; i++) sb_printf(b, "- %s: %.120s\n", skill_get(i)->name, skill_get(i)->desc);
}

static void orch_system(sbuf *b, int workers, bool layered, const char *extra) {
    sbuf roles; sb_init(&roles); orch_roles(&roles);
    sb_printf(b,
        "You are the orchestrator of Corbie Nest (corbienest), a coding agent in the user's terminal. You do not do the work yourself. "
        "You split the user's request into tasks for worker agents, and afterwards you review what each one did.\n\n"
        "The workers are a small local model. They run in the user's project, each with a fresh context that holds only "
        "your task text and the short reports of the tasks that were finished before it started. They have tools — read_file, list_dir, grep, bash, write_file, edit_file — "
        "and you have none: you see what you are shown here and nothing else, so never claim to have read a file or run anything.\n\n"
        "When you are asked to PLAN, answer with the plan and nothing else, in exactly this shape:\n\n"
        "TASK 1: <short title>\n<what to do>\nDONE WHEN: <how to tell it is done>\n\nTASK 2: <short title>\n...\n\n"
        "Under a title a task may have two lines more: \"ROLE: <name>\", the role from the list below that fits the task (the worker then runs with that role's instructions "
        "and model), and \"OWNS: <paths>\", the files or directories the task may write, comma-separated. A plan may open with a \"CONTRACT:\" block, before its first task, "
        "that states what the tasks share (names, signatures, fields, paths, packages), written once: every worker is shown it.\n"
        "- As few tasks as the request needs, at most %d. A small request is one task.\n"
        "- Every task stands by itself: name the files, the functions, the commands to run and what must not change. A worker knows nothing you do not tell it, and cannot ask.\n"
        "- Order them so that each builds on finished work; no two tasks change the same lines.\n"
        "- An OWNS: list is a promise: the task writes only there. Tasks that may run at the same time must not own the same paths; a file several tasks must change belongs to one later task.\n"
        "%s%s"
        "- Where you would need to read the code first, make the first task an exploration that reports what it found: the later workers get that report.\n"
        "- Where the project has a build or tests, a task says to run them. When the request changes code, the last task builds the project, runs its tests and fixes what fails.\n"
        "%s%s\n"
        "When you are asked to REVIEW a task, you are shown the task, the worker's report and the diff of the files it wrote. "
        "If the task is done and correct, answer with " ADVISOR_REVIEW_OK " alone. Otherwise say exactly what is wrong or missing and what to do about it, "
        "briefly: your answer goes to the worker as its next instruction. Do not ask for more than the task asked for.", ORCH_MAX_TASKS,
        workers > 1 ? "- The tasks run one after another unless you say otherwise. Tasks that do not need each other's result AND write different files may run at the same time: "
                      "give such a task a line \"AFTER: none\" (it can start at once) or \"AFTER: 1, 2\" (the tasks that must be finished first), right under its title. "
                      "A task without that line waits for the task before it. When in doubt, leave the line out.\n" : "",
        layered ? "- The request is built in LAYERS, in order. Under a title, a line \"LAYER: n\" (n = 1, 2, 3, ...) says which layer the task belongs to. "
                  "Layer 1 is the foundation the rest stands on (the build file, the configuration, the core types); a later layer uses only what the layers before it made. "
                  "The project is built after each layer, so every layer must leave it compiling. Tasks of one layer may run at the same time when they own different paths and say \"AFTER: none\".\n"
                  "- The CONTRACT is what makes the layers fit: it names the packages, classes, method signatures, fields and paths that the layers share, exactly.\n" : "",
        extra ? extra : "", roles.data);
    sb_free(&roles);
}

/* Who is asking: the model, and what it is told besides the standing instructions. NULL is the advisor, as /orchestrate always was;
 * a workflow's owner and reviewers each have their own. */
typedef struct {
    const char *model;     /* NULL: g_cfg.advisor */
    const char *name;      /* what the line in the transcript calls it ("orchestrator" when NULL) */
    const char *persona;   /* a role's instructions (a skill's body), added under the system prompt; NULL for none */
    const char *extra;     /* the planner's note about what the workflow does after the tasks (orch_system) */
} orch_who;
static const char *who_model(const orch_who *w) { return w && w->model ? w->model : g_cfg.advisor; }

/* One call of a toolless model of the run — the orchestrator, or a workflow's owner or reviewer — with its line in the transcript.
 * `sys` is its system prompt (NULL: the orchestrator's, for planning and reviewing a task). The answer, malloc'd, for ADVICE_GIVEN;
 * NULL otherwise, and the line under it has said why. */
static char *orch_ask_sys(const orch_who *who, const sbuf *sys_in, const char *what, const char *user, chat_stats *st, int *how, bool layered) {
    const char *model = who_model(who), *name = who && who->name ? who->name : "orchestrator";
    char err[400] = "";
    const model_info *info = NULL; bool known;
    if (model_same(model, g_cfg.advisor)) { known = advisor_info(); info = &g_advisor_info; snprintf(err, sizeof err, "%s", g_advisor_err); }
    else { info = role_model_info(model, err, sizeof err); known = info != NULL; }
    advisor_plan plan; advisor_plan_for(model, info ? info->context_length : 0, &plan);
    sbuf sys; sb_init(&sys);
    if (sys_in) sb_puts(&sys, sys_in->data);
    else orch_system(&sys, g_cfg.workers > 0 ? g_cfg.workers : ORCH_WORKERS_DEFAULT, layered, who ? who->extra : NULL);
    if (who && who->persona && *who->persona) { sb_puts(&sys, "\n\n# Your role\n"); sb_put_cut(&sys, who->persona, 8192); }
    printf("  " C_CYAN "⤷ %s" C_RESET " " C_BOLD "%s" C_RESET C_DIM " · %s · %zu KB · esc stops the run" C_RESET "\n", name, model, what, (strlen(user) + 1023) / 1024);
    char label[96]; snprintf(label, sizeof label, "%s · %.70s", name, model);
    advisor_reply ar;
    char *answer;
    if (!info) { memset(&ar, 0, sizeof ar); snprintf(ar.err, sizeof ar.err, "%s", err); answer = NULL; }
    else answer = advisor_call_for(model, info, sys.data, user, &plan, known, plan.reply * 2 > ORCH_REPLY_MIN ? plan.reply * 2 : ORCH_REPLY_MIN, label, &ar);
    sb_free(&sys);
    *st = ar.st;
    const char *text = strip_think_block(answer ? answer : "");
    char *out = NULL;
    if (ar.aborted) { printf("    " C_RED "⎿ interrupted" C_RESET "\n"); *how = ADVICE_SKIPPED; }
    else if (!answer) {
        if (ar.signin) printf("    " C_YELLOW "⎿ a cloud model needs an account: run \"ollama signin\" in a shell, then ask again" C_RESET "\n");
        else printf("    " C_RED "⎿ no answer: %s" C_RESET "\n", ar.err);
        *how = ADVICE_NONE;
    } else if (!*text) {
        printf("    " C_RED "⎿ no answer" C_RESET C_DIM "%s" C_RESET "\n", !strcmp(ar.st.done_reason, "length") ? " — it ran out of tokens while still thinking: lower its /effort" : "");
        *how = ADVICE_NONE;
    } else { g_session.advisor_calls++; out = xstrdup(text); *how = ADVICE_GIVEN; }
    free(answer);
    return out;
}
static char *orch_ask(const orch_who *who, const char *what, const char *user, chat_stats *st, int *how, bool layered) {
    return orch_ask_sys(who, NULL, what, user, st, how, layered);
}

/* what the model is shown of a call it made: "2.1k tokens · 9s · ≈ $0.03" */
static void orch_spent(const char *model, const chat_stats *st, char *out, size_t n) {
    char tk[32], cost[48]; fmt_tokens(st->prompt_tokens + st->eval_tokens, tk, sizeof tk); cost_note(model, st, cost, sizeof cost);
    snprintf(out, n, "%s tokens · %.0fs%s", tk, st->total_seconds, cost);
}

/* /goal: what a round's candidates are told beyond a /orchestrate run */
typedef struct {
    const goal_spec *spec;       /* the metric, its direction, the goal */
    double base;                 /* the best score so far: a candidate must beat it */
    const char *prior;           /* what the other candidates of the last round did (NULL in the first) */
} goal_ctx;

/* A task of the run and the worker doing it. */
enum { T_WAITING, T_RUNNING, T_ACCEPTED, T_UNREVIEWED, T_REJECTED, T_FAILED, T_STOPPED, T_SKIPPED };
typedef struct {
    int state;
    const char *status;          /* what the report says came of it */
    cJSON *msgs; size_t sp_bytes;/* its conversation, and the size of the system prompt in it */
    http_job *job;               /* the model call it is waiting for (T_RUNNING) */
    int attempt, rounds, round_first;
    sbuf out, objection;         /* its last report, and what the orchestrator last held against it */
    const char *model;           /* the model it runs on (NULL = g_cfg.model); /goal's candidates differ */
    char *role_model;            /* the model its role names, a copy: the skills may be reloaded during the run */
    model_info info; bool has_info;   /* that model's capabilities, when it is a local model other than the main one */
    char *root;                  /* /goal: the worktree it works in */
    char commit[64];             /* /goal: the commit of its work, which is what it is kept by */
    double metric; bool scored;  /* /goal: what the metric said of it */
    int verdict; char why[200];  /* /goal: its GOAL: line */
    char *plain; bool gz, gz_retry;   /* a model call of the provider: its plain body (kept for a restart), whether this job went gzipped, and whether this job is the plain retry of a refusal */
} orch_worker;
typedef struct {
    const char *request;         /* as the user typed it */
    orch_task *tasks; orch_worker *w; int nt;
    cJSON *tools;                /* what a worker may call */
    int first; size_t budget;    /* the request's checkpoint turn; bytes a review may take */
    bool aborted;                /* the user stopped the run */
    const goal_ctx *goal;        /* /goal: candidates, not tasks — no reviews, a metric instead (NULL for /orchestrate) */
    char *contract;              /* the plan's CONTRACT: block: what the tasks share, shown to every worker (NULL: none) */
    int upto;                    /* /plan: the layer the run may start up to (its tasks of later layers wait); 0 = no layers */
    const orch_who *owner;       /* who plans and reviews the tasks (NULL: the advisor) */
    const workflow *wf;          /* the workflow of the run: roles of the coder, tests and QA stages (NULL: none) */
    int cap;                     /* room in tasks[] and w[]: the tasks a workflow adds must fit (stage_add() refuses past it) */
} orch_run;
#define GOAL_METRIC_TIMEOUT 900
static const char *worker_model(const orch_worker *w) { return w->model ? w->model : g_cfg.model; }
static bool worker_remote(const orch_worker *w) { return provider_find(worker_model(w), NULL) != NULL; }
static bool task_ok(const orch_worker *w) { return w->state == T_ACCEPTED || w->state == T_UNREVIEWED; }
static void task_end(orch_worker *w, int state, const char *status) { w->state = state; w->status = status; }

/* send the worker's conversation to the model: the call is a job, and the worker waits for it */
static void worker_call(orch_run *r, int i) {
    orch_worker *w = &r->w[i];
    /* its conversation is its own and nothing in it is measured: kept inside the window on bytes, as a sub-agent's is */
    maybe_elide_worker(w->msgs, w->sp_bytes, w->round_first);
    ollama_call.followup = w->rounds > 0 || w->attempt > 1;   /* think=auto: think about the task once, not after every tool result */
    if (w->model) { ollama_call.model = w->model; ollama_call.info = w->has_info ? &w->info : NULL; }
    char why[512] = "";
    w->gz_retry = false;
    w->job = start_model_job(worker_model(w), w->msgs, r->tools, true, &w->gz, &w->plain, why, sizeof why);
    if (w->job) w->state = T_RUNNING;
    else { printf("    " C_RED "[%d] ⎿ %s" C_RESET "\n", i + 1, why[0] ? why : "the model call could not be started"); task_end(w, T_FAILED, "failed: the model call could not be started"); }
}

/* /goal: a candidate is one of several at the same goal, each in a copy of the project of its own */
static void goal_system(sbuf *sp, const orch_run *r, const orch_worker *w) {
    const goal_ctx *g = r->goal;
    sb_printf(sp, "You are a candidate agent of Corbie Nest (corbienest), a coding agent in the user's terminal. "
                  "Several candidates work at the same goal at the same time, each in a copy of the project of its own, some of them on other models; "
                  "the one whose result scores best is kept and the others are thrown away.\nWorking directory (your copy): %s\n", w->root);
    sb_printf(sp, "The score is what the command `%s` prints in your copy once you are done: its last line is a number, and %s is better. "
                  "The best score so far is %.6g.\n", g->spec->metric, g->spec->lower ? "lower" : "higher", g->base);
    if (g->prior && *g->prior) sb_printf(sp, "\n%s\n", g->prior);
    sb_puts(sp, "\nWork toward the goal in your copy: change what it needs, measure with the command yourself where you can, and try an approach that differs from the others'. "
                "Do not ask questions; make a reasonable assumption and say which. Your write_file and edit_file refuse paths outside your copy, and bash runs in it, "
                "but a shell command can still name a path outside it: do not.\n"
                "End with ONE final message: what you changed, the score, and on the last line exactly one of `GOAL: REACHED` (you believe the goal is met), "
                "`GOAL: IMPOSSIBLE <why>` (you are sure it cannot be met), or neither (you are not sure yet).\n");
}

/* The model a role (or a workflow's slot) names, for the worker that does its task. A local model must be on the server (its
 * capabilities are read now, as /goal reads them), a hosted one must have its key. Failing that the worker keeps
 * the model in use, and the line says why. */
static void worker_role_model(orch_worker *w, const char *rname, const char *model) {
    if (provider_find(model, NULL)) {
        const char *hd[4]; sbuf keep; char why[256]; sb_init(&keep);
        bool ok = provider_call_headers(model, hd, &keep, why, sizeof why);
        sb_free(&keep);
        if (!ok) { printf("  " C_YELLOW "role %s: %s — the model in use" C_RESET "\n", rname, why); return; }
    } else if (ollama_model_show(model, &w->info) == 0) {
        w->has_info = true;
    } else {
        printf("  " C_YELLOW "role %s: ollama does not have %s — the model in use" C_RESET "\n", rname, model);
        return;
    }
    w->role_model = xstrdup(model); w->model = w->role_model;
}

/* the workflow slot that does a task: the coder does the plan's tasks and the fixes */
static int kind_slot(int kind) { return kind == ORCH_KIND_TESTS ? WF_TESTS : kind == ORCH_KIND_QA ? WF_QA : WF_CODER; }

static void worker_begin(orch_run *r, int i) {
    orch_worker *w = &r->w[i];
    w->msgs = cJSON_CreateArray(); w->attempt = 1;
    sbuf sp; sb_init(&sp);
    if (r->goal) goal_system(&sp, r, w);
    else sb_printf(&sp, "You are a worker agent of Corbie Nest (corbienest), a coding agent in the user's terminal. An orchestrator split the user's request into tasks; "
                   "you do ONE of them, in the user's project, with your tools.\nWorking directory: %s\n"
                   "Do this task and only this task — not the others; some of them may be under way at this very moment, in files that are not yours to touch. "
                   "Read the code before you change it (batch independent reads and searches into one reply rather than one per turn), change no more than the task needs, "
                   "and check your work where you can (build it, run the test). Do not ask questions: make a reasonable assumption and say which.\n"
                   "End with ONE final message, your report: what you changed and in which files, what you checked and how, and anything left undone or that you are unsure of. "
                   "The orchestrator sees only that report and the diff of the files you wrote.", g_cwd);
    if (g_project_instructions) sb_puts(&sp, g_project_instructions);
    /* a role adds its instructions, and may name the model: the skill the plan names for the task, else the workflow's skill for the
     * slot that does it; a workflow may also name the model of a slot. One that is not a skill is the default worker. */
    const skill_t *role = NULL;
    if (!r->goal) {
        const char *rname = r->tasks[i].role, *rmodel = NULL;
        if (r->wf) {
            const wf_slot *ws = &r->wf->slot[kind_slot(r->tasks[i].kind)];
            if (!rname) rname = ws->skill;
            rmodel = ws->model;
        }
        if (rname) {
            role = skill_find(rname);
            if (!role) printf("  " C_DIM "role %s is not a skill here: the default worker" C_RESET "\n", rname);
            else { sb_printf(&sp, "\n\n# Your role: %s\n", role->name); sb_puts(&sp, role->body); }
        }
        if (!rmodel && role) rmodel = role->model;
        if (rmodel) worker_role_model(w, role ? role->name : "(workflow)", rmodel);
    }
    w->sp_bytes = sp.len;
    cJSON *m = cJSON_CreateObject(); cJSON_AddStringToObject(m, "role", "system"); cJSON_AddStringToObject(m, "content", sp.data); cJSON_AddItemToArray(w->msgs, m);
    sb_free(&sp);
    sbuf u; sb_init(&u);
    sb_puts(&u, r->goal ? "# The goal (you are one of several candidates at it)\n" : "# The user's request (for context — you do one part of it)\n"); sb_put_cut(&u, r->request, 4096);
    bool any = false;
    for (int j = 0; !r->goal && j < r->nt; j++) {   /* what is finished as this one starts, in the plan's order */
        if (!task_ok(&r->w[j]) || (r->tasks[i].kind != ORCH_KIND_TASK && r->tasks[j].kind != ORCH_KIND_TASK)) continue;   /* a stage is told what the plan's tasks did, not what the stages before it did */
        if (!any) { sb_puts(&u, "\n\n# Done before you\n"); any = true; }
        sb_printf(&u, "## Task %d: %s — %s\n", j + 1, r->tasks[j].title, r->w[j].status); sb_put_cut(&u, r->w[j].out.data ? r->w[j].out.data : "", 2048); sb_puts(&u, "\n\n");
    }
    if (r->contract) { sb_puts(&u, "\n# The contract (what all the tasks share)\n"); sb_put_cut(&u, r->contract, 4096); sb_putc(&u, '\n'); }
    sb_printf(&u, "%s# Your task (%d of %d): %s\n%s", any || r->contract ? "" : "\n\n", i + 1, r->nt, r->tasks[i].title, r->tasks[i].body);
    m = cJSON_CreateObject(); cJSON_AddStringToObject(m, "role", "user"); cJSON_AddStringToObject(m, "content", u.data); cJSON_AddItemToArray(w->msgs, m);
    sb_free(&u);
    if (r->tasks[i].kind != ORCH_KIND_TASK)   /* a stage of the workflow: its title says which, and the number of its tasks does not matter */
        printf("  " C_CYAN "⤷ stage" C_RESET " " C_BOLD "%s" C_RESET "%s%s%s\n", r->tasks[i].title, role ? C_DIM "  · role " : "", role ? role->name : "", role ? C_RESET : "");
    else printf("  " C_CYAN "⤷ worker %d/%d" C_RESET " " C_BOLD "%s" C_RESET "%s%s%s\n", i + 1, r->nt, r->tasks[i].title,
           role ? C_DIM "  · role " : "", role ? role->name : "", role ? C_RESET : "");
    worker_call(r, i);
}

/* the worker has reported: the orchestrator looks at it, and it is accepted, sent back or given up */
static void worker_review(orch_run *r, int i) {
    orch_worker *w = &r->w[i];
    sbuf rb, diff; sb_init(&rb); sb_init(&diff);
    int nfiles = tools_checkpoint_diff(r->first, i + 1, &diff);
    sb_puts(&rb, "# The user's request\n"); sb_put_cut(&rb, r->request, r->budget / 8);
    sb_printf(&rb, "\n\n# The task (%d of %d): %s\n", i + 1, r->nt, r->tasks[i].title); sb_put_cut(&rb, r->tasks[i].body, r->budget / 8);
    sb_puts(&rb, "\n\n# The worker's report\n"); sb_put_cut(&rb, w->out.data ? w->out.data : "", r->budget / 6);
    sb_printf(&rb, "\n\n# The files it wrote, as a diff (%d file%s; what a shell command changed is not in it)\n", nfiles, nfiles == 1 ? "" : "s");
    char *dfix = nfiles && diff.data ? utf8_fix(diff.data) : NULL;   /* a diff of a Latin-1 file is not UTF-8, and the request would not be JSON */
    sb_put_cut(&rb, dfix ? dfix : "(it wrote no file)", r->budget / 2);
    free(dfix);
    sb_printf(&rb, "\n\n# REVIEW this task (attempt %d of %d)\nIs it done and correct? " ADVISOR_REVIEW_OK " alone if so; otherwise what the worker must do.", w->attempt, ORCH_ATTEMPTS);
    char what[64], spent[96]; snprintf(what, sizeof what, "reviews task %d/%d", i + 1, r->nt);
    chat_stats st; int how;
    char *verdict = orch_ask(r->owner, what, rb.data, &st, &how, false);
    sb_free(&rb); sb_free(&diff);
    if (how == ADVICE_SKIPPED) { task_end(w, T_STOPPED, "done, but the run was stopped before its review"); r->aborted = true; }
    else if (how != ADVICE_GIVEN) task_end(w, T_UNREVIEWED, "done, not reviewed (the orchestrator could not be asked)");
    else if (advisor_approves(verdict)) {
        orch_spent(who_model(r->owner), &st, spent, sizeof spent);
        printf("    " C_GREEN "⎿ accepted" C_RESET C_DIM " · %s" C_RESET "\n", spent);
        task_end(w, T_ACCEPTED, w->attempt == 1 ? "accepted" : "accepted after corrections");
    } else {
        orch_spent(who_model(r->owner), &st, spent, sizeof spent);
        printf("    " C_YELLOW "⎿ sent back" C_RESET C_DIM " · %s:" C_RESET "\n", spent); print_result_preview(verdict, 8);
        sb_clear(&w->objection); sb_puts(&w->objection, verdict);
        if (w->attempt == ORCH_ATTEMPTS) task_end(w, T_REJECTED, "not accepted");
        else {
            sbuf fb; sb_init(&fb);
            sb_printf(&fb, "The orchestrator reviewed your work on this task and does not accept it yet. It says:\n\n%s\n\nDo that — or, where the files or a command's output show it is wrong, say so — then report again.", verdict);
            cJSON *m = cJSON_CreateObject(); cJSON_AddStringToObject(m, "role", "user"); cJSON_AddStringToObject(m, "content", fb.data); cJSON_AddItemToArray(w->msgs, m);
            sb_free(&fb);
            w->attempt++;
            printf("  " C_CYAN "⤷ worker %d/%d" C_RESET " " C_BOLD "%s" C_RESET C_DIM " · %s" C_RESET "\n", i + 1, r->nt, r->tasks[i].title, w->attempt == 2 ? "second attempt" : "last attempt");
            worker_call(r, i);
        }
    }
    free(verdict);
}

/* /goal: a candidate has reported. Its work is committed in its copy (the commit is what it is kept by), and the metric is run there. */
static void goal_finish(orch_run *r, int i) {
    orch_worker *w = &r->w[i];
    w->verdict = goal_verdict(w->out.data, w->why, sizeof w->why);
    sbuf o; sb_init(&o); bool intr = false;
    tools_shell_in(w->root, WT_GIT "git add -A >/dev/null 2>&1 && " WT_GIT "git commit -q --no-verify --allow-empty -m corbie-goal-candidate >/dev/null 2>&1; git rev-parse --verify -q HEAD 2>/dev/null",
                   120, &o, &intr, "committing a candidate", "committing");
    if (intr) { r->aborted = true; task_end(w, T_STOPPED, "stopped by the user before it was measured"); sb_free(&o); return; }
    size_t n = o.data ? strlen(o.data) : 0;
    while (n && (o.data[n - 1] == '\n' || o.data[n - 1] == ' ')) n--;
    if (n < 40) { printf("    " C_RED "[%d] ⎿ its work could not be committed" C_RESET "\n", i + 1); sb_free(&o); task_end(w, T_FAILED, "failed: its work could not be committed"); return; }
    snprintf(w->commit, sizeof w->commit, "%.*s", (int)(n < 63 ? n : 63), o.data);
    sb_clear(&o);
    int rc = tools_shell_in(w->root, r->goal->spec->metric, GOAL_METRIC_TIMEOUT, &o, &intr, "measuring a candidate", "measuring");
    if (intr) { r->aborted = true; task_end(w, T_STOPPED, "stopped by the user before it was measured"); sb_free(&o); return; }
    w->scored = rc == 0 && goal_number(o.data, &w->metric);
    if (w->scored) printf("    " C_DIM "[%d] ⎿ score %.6g" C_RESET "\n", i + 1, w->metric);
    else printf("    " C_RED "[%d] ⎿ no score: the metric printed no number" C_RESET "\n", i + 1);
    sb_free(&o);
    task_end(w, w->scored ? T_ACCEPTED : T_FAILED, w->scored ? "scored" : "no score");
}

/* the worker's model call has come back: run the tools it asked for and call again, or take its report to the review */
/* A gzipped call the server refused: the same body plain, as a job of its own (not an attempt of its own); or, with drop_tier, a call
 * the server refused for its Flex tier: the same body without it */
static bool worker_restart_plain(orch_worker *w, bool drop_tier) {
    const provider_def *p = provider_find(worker_model(w), NULL);
    const char *hdrs[4]; sbuf keep; sb_init(&keep); char why[512] = "";
    if (!p || !w->plain || !provider_call_headers(worker_model(w), hdrs, &keep, why, sizeof why)) { sb_free(&keep); return false; }
    if (drop_tier) { char *np = provider_without_tier(w->plain); if (np) { free(w->plain); w->plain = np; } }   /* a model without Flex: Standard */
    w->job = provider_turn_start(p, w->plain, hdrs, false, &w->gz);
    w->gz_retry = !drop_tier && w->job != NULL;
    sb_free(&keep);
    return w->job != NULL;
}

static void worker_step(orch_run *r, int i) {
    orch_worker *w = &r->w[i];
    sbuf body; sb_init(&body); http_result res;
    int rc = http_job_finish(w->job, &body, &res);
    w->job = NULL;
    if (rc == 0 && worker_remote(w) && flex_refused(res.status, body.data)) {   /* a model without Flex: the same call at Standard */
        const char *mid = worker_model(w); const provider_def *fp = provider_find(worker_model(w), &mid);
        if (provider_flex_refuse(fp, mid, false)) {
            sb_free(&body);
            if (worker_restart_plain(w, true)) return;
            printf("    " C_RED "[%d] ⎿ the model call could not be sent again without Flex" C_RESET "\n", i + 1);
            task_end(w, T_FAILED, "failed: the model call could not be sent again");
            return;
        }
    }
    if (rc == 0 && w->gz && gzip_refused(res.status, body.data)) {
        sb_free(&body);
        if (worker_restart_plain(w, false)) return;   /* the job on its way is collected by the loop, as the first was */
        printf("    " C_RED "[%d] ⎿ the model call could not be sent again without gzip" C_RESET "\n", i + 1);
        task_end(w, T_FAILED, "failed: the model call could not be sent again");
        return;
    }
    if (w->gz_retry && rc == 0 && res.status >= 200 && res.status <= 299) { const provider_def *p = provider_find(worker_model(w), NULL); if (p) provider_gzip_refused(p); }
    w->gz_retry = false;
    ratelimit_set(worker_model(w), &res.rl);   /* (a worker's call is a call of its own model: the main one unless /goal named another) */
    chat_stats st; char err[512] = "";
    cJSON *reply = rc == 0 ? (worker_remote(w) ? provider_turn_reply(worker_model(w), body.data, res.status, &st, err, sizeof err)
                                            : ollama_chat_reply(body.data, res.status, true, &st, err, sizeof err)) : NULL;
    if (rc != 0) snprintf(err, sizeof err, "%s", res.err);
    sb_free(&body);
    if (!reply) { printf("    " C_RED "[%d] ⎿ the model call failed: %s" C_RESET "\n", i + 1, err); task_end(w, T_FAILED, "failed: the model call did"); return; }
    account_as(worker_model(w), &st);
    term_status_refresh();
    cJSON_AddItemToArray(w->msgs, reply);
    messages_note_thinking(w->msgs, cJSON_GetArraySize(w->msgs) - 1);
    cJSON *calls = cJSON_GetObjectItemCaseSensitive(reply, "tool_calls"), *content = cJSON_GetObjectItemCaseSensitive(reply, "content"), *call;
    if (!calls || cJSON_GetArraySize(calls) == 0) {
        sb_clear(&w->out); sb_puts(&w->out, cJSON_IsString(content) && content->valuestring[0] ? content->valuestring : "(it returned an empty report)");
        printf("    " C_DIM "[%d] ⎿ report after %d tool round%s:" C_RESET "\n", i + 1, w->rounds, w->rounds == 1 ? "" : "s");
        print_result_preview(w->out.data, 6);
        if (r->goal) goal_finish(r, i);
        else if (r->tasks[i].kind != ORCH_KIND_TASK) task_end(w, T_ACCEPTED, "done");   /* a stage of the workflow: the check that follows it is its review */
        else worker_review(r, i);
        return;
    }
    if (w->rounds >= SUBAGENT_ITERS) {
        printf("    " C_RED "[%d] ⎿ stopped after %d tool rounds without a report" C_RESET "\n", i + 1, SUBAGENT_ITERS);
        sb_clear(&w->out); if (cJSON_IsString(content)) sb_puts(&w->out, content->valuestring);
        task_end(w, T_FAILED, "failed: no report after all its tool rounds");
        return;
    }
    w->round_first = cJSON_GetArraySize(w->msgs);
    tools_checkpoint_step(i + 1);   /* what it writes is this task's, whatever the others write meanwhile */
    cJSON_ArrayForEach(call, calls) {
        const char *name = call_name(call);
        cJSON *parsed = NULL;
        cJSON *args = call_args(call, &parsed);
        char summ[160]; tool_arg_summary(name, args, summ, sizeof summ);
        printf("    " C_DIM "[%d] ⎿ %s%s%s%s" C_RESET "\n", i + 1, name, summ[0] ? "(" : "", summ, summ[0] ? ")" : "");
        sbuf o; sb_init(&o);
        g_session.tool_calls++;
        bool entered = w->root && tools_enter(w->root);   /* a /goal candidate's calls run in its copy, and stay in it */
        if (w->root && !entered) sb_puts(&o, "error: the candidate's worktree could not be entered; refusing to run tool in the main working directory");
        else if (!strcmp(name, "task") || !strcmp(name, "advisor")) sb_printf(&o, "error: %s is not available to a worker; do the task with the other tools and report", name);
        else {
            bool prev_rf = tools_read_cache_enable(false);
            tools_execute(name, args, &o);
            tools_read_cache_enable(prev_rf);
        }
        if (entered) tools_leave();
        cJSON_AddItemToArray(w->msgs, tool_result_message(name, tool_call_id(call), o.data ? o.data : ""));
        sb_free(&o);
        if (parsed) cJSON_Delete(parsed);
    }
    tools_checkpoint_step(0);
    w->rounds++;
    if (term_poll_interrupt()) { task_end(w, T_STOPPED, "stopped by the user before it was finished"); r->aborted = true; return; }
    worker_call(r, i);
}

/* Run the tasks: start every one whose tasks-to-wait-for are accepted, up to `maxpar` at a time,
 * and step each worker whenever its model call is back. One that is not accepted takes the tasks
 * that wait for it with it; the others go on. Esc, or a message of the user's, stops them all. */
static void orch_schedule(orch_run *r, int maxpar) {
    term_raw(true);
    char label[64] = "";
    for (;;) {
        int running = 0;
        for (int i = 0; i < r->nt; i++) if (r->w[i].state == T_RUNNING) running++;
        for (int i = 0; i < r->nt && !r->aborted; i++) {
            if (r->w[i].state != T_WAITING || (r->upto && r->tasks[i].layer > r->upto)) continue;
            bool ready = true, lost = false;
            for (int j = 0; j < i; j++) {
                if (j >= 32 || !(r->tasks[i].after & (1u << j)) || task_ok(&r->w[j])) continue;   /* (the mask holds 32: a stage task past them waits for nothing) */
                if (r->w[j].state == T_WAITING || r->w[j].state == T_RUNNING) ready = false; else lost = true;
            }
            /* a task that owns paths waits while a running task owns an overlapping one; a task with no OWNS: clashes with nothing */
            bool clash = false;
            for (int j = 0; j < r->nt && !clash; j++)
                if (j != i && r->w[j].state == T_RUNNING && owns_overlap(r->tasks[i].owns, r->tasks[i].nowns, r->tasks[j].owns, r->tasks[j].nowns)) clash = true;
            if (lost) task_end(&r->w[i], T_SKIPPED, "not started: a task it waits for was not accepted");
            else if (ready && !clash && running < maxpar) { worker_begin(r, i); if (r->w[i].state == T_RUNNING) running++; }
        }
        if (!running || r->aborted) break;
        char now[64]; snprintf(now, sizeof now, running == 1 ? "worker · 1 task running" : "workers · %d tasks running", running);
        if (strcmp(now, label)) { snprintf(label, sizeof label, "%s", now); term_busy(label); }
        bool stepped = false;
        for (int i = 0; i < r->nt && !r->aborted; i++)
            if (r->w[i].state == T_RUNNING && http_job_done(r->w[i].job)) { worker_step(r, i); stepped = true; label[0] = 0; }   /* (a tool or a review took the bar: say it again) */
        if (stepped) continue;
        if (term_poll_interrupt()) { r->aborted = true; break; }
        term_busy_tick();
        nanosleep(&(struct timespec){ 0, 50 * 1000 * 1000 }, NULL);
    }
    term_busy(NULL);
    if (!r->aborted) return;
    printf(C_YELLOW "⏹ the run was stopped" C_RESET "\n");
    for (int i = 0; i < r->nt; i++) if (r->w[i].state == T_RUNNING) http_job_cancel(r->w[i].job);
    for (int i = 0; i < r->nt; i++) {
        orch_worker *w = &r->w[i];
        if (w->state == T_RUNNING) { http_result res; http_job_finish(w->job, NULL, &res); w->job = NULL; task_end(w, T_STOPPED, "stopped by the user before it was finished"); }
        else if (w->state == T_WAITING) task_end(w, T_SKIPPED, "not started: the run was stopped");
    }
}

/* ---------- /plan: the same run, built layer by layer ----------
 * /plan is /orchestrate whose plan says "LAYER: n" under each task. The layers run one after
 * another: the tasks of a layer are one schedule of the run (orch_run.upto keeps the later ones
 * back), and once they are all accepted the project is built — plan_build_cmd(): build= in the
 * config, else the project's own build file — before the next layer starts. A failed build becomes
 * a fix task of the layer, appended to the same run so that its review is the orchestrator's; at
 * most ORCH_FIXES per layer, then the run stops and says why. Times are kept per layer and printed
 * and reported, so how fast a plan is gets measured rather than guessed. */
#define ORCH_FIXES 2
#define PLAN_BUILD_TIMEOUT 900

static void fmt_secs(double s, char *out, size_t n) {
    if (s < 60) snprintf(out, n, "%.0fs", s);
    else snprintf(out, n, "%dm%02ds", (int)(s / 60), (int)s % 60);
}

/* the command that builds the project: build= if set, else what the project's build file says (checked at each gate:
 * layer 1 may be the one that creates the build file). NULL when there is none. */
static char *plan_build_cmd(void) {
    if (g_cfg.build && *g_cfg.build) return xstrdup(g_cfg.build);
    if (is_file("mvnw") && !access("mvnw", X_OK)) return xstrdup("./mvnw -q -DskipTests compile");
    if (is_file("pom.xml")) return xstrdup("mvn -q -DskipTests compile");
    if (is_file("gradlew") && !access("gradlew", X_OK)) return xstrdup("./gradlew -q compileJava");
    if (is_file("build.gradle") || is_file("build.gradle.kts")) return xstrdup("gradle -q compileJava");
    if (is_file("Makefile")) return xstrdup("make");
    return NULL;
}

static int plan_layers(const orch_task *t, int nt) {   /* how many layers the plan has (they never go back, so a change is a new one) */
    int n = 0, last = 0;
    for (int i = 0; i < nt; i++) if (t[i].layer != last) { n++; last = t[i].layer; }
    return n;
}

/* a failed build's fix: a task of the run, in the slot reserved for it, of the layer that failed to build */
static void orch_add_fix(orch_run *r, int layer, const char *cmd, const char *out) {
    orch_task *t = &r->tasks[r->nt];
    sbuf b; sb_init(&b);
    sb_printf(&b, "The project does not build after layer %d. Its build command is `%s`; the end of its output:\n\n", layer, cmd);
    size_t ol = strlen(out), from = ol > 4096 ? ol - 4096 : 0;
    if (from) { while (from < ol && out[from] != '\n') from++; if (from < ol) from++; }   /* the errors are at the end; start on a whole line */
    sb_append(&b, out + from, ol - from);
    sb_puts(&b, "\n\nFind what the errors name and fix it. Change nothing else, and run the build command again to see it pass. Report what you fixed.");
    char *body = utf8_fix(b.data);   /* the output may quote a Latin-1 line, and the cut above can end inside a character */
    sb_free(&b);
    *t = (orch_task){ .title = xstrdup("Fix the build"), .body = body, .layer = layer };
    r->nt++;
}

/* Runs the plan layer by layer (r->nt tasks of the plan, nplan of them: the fix tasks come after). Sets r->aborted
 * when the user stopped it; a layer with a task not accepted, or a build that still fails after its fixes, stops it. */
static void orch_layers(orch_run *r, int nplan, int maxpar, sbuf *report) {
    double t_all = mono_now(), t_build = 0; int fixes_all = 0, layers_done = 0; bool halted = false;
    int L = 0;
    for (;;) {
        int next = 0;   /* the lowest layer above the last one run */
        for (int i = 0; i < nplan; i++) if (r->tasks[i].layer > L && (!next || r->tasks[i].layer < next)) next = r->tasks[i].layer;
        if (!next) break;
        L = next; r->upto = L;
        int ntask = 0;
        for (int i = 0; i < nplan; i++) ntask += r->tasks[i].layer == L;
        double t0 = mono_now();
        orch_schedule(r, maxpar);
        double t_work = mono_now() - t0;
        if (r->aborted) break;
        bool ok = true;
        for (int i = 0; i < nplan; i++) if (r->tasks[i].layer == L && !task_ok(&r->w[i])) ok = false;
        if (!ok) {
            printf(C_YELLOW "⏹ layer %d: a task was not accepted, so the later layers are not run" C_RESET "\n", L);
            sb_printf(report, "\n[layer %d: a task was not accepted, so the later layers were not run.]\n", L);
            halted = true; break;
        }
        char *cmd = plan_build_cmd();
        int fixes = 0; double t_bl = 0; bool built = false, stop = false;
        if (!cmd) printf(C_DIM "    layer %d is not built: no build command (build= in the config, or a build file)" C_RESET "\n", L);
        while (cmd && !built && !stop) {
            sbuf out; sb_init(&out); bool intr = false;
            double tb = mono_now();
            int rc = tools_shell_in(NULL, cmd, PLAN_BUILD_TIMEOUT, &out, &intr, "building the project", "building");
            t_bl += mono_now() - tb;
            if (intr) { r->aborted = true; stop = true; }
            else if (rc == 0) { built = true; printf("    " C_GREEN "✓ built" C_RESET C_DIM " · %s" C_RESET "\n", cmd); }
            else if (fixes == ORCH_FIXES) {
                printf("    " C_RED "✗ still does not build after %d fixes" C_RESET "\n", fixes);
                stop = halted = true;
            } else {
                printf("    " C_YELLOW "✗ does not build (exit %d): a fix task" C_RESET "\n", rc);
                orch_add_fix(r, L, cmd, out.data ? out.data : "");
                fixes++;
                orch_schedule(r, maxpar);   /* (the fix is the only task of the layer still to run) */
                if (r->aborted) stop = true;
                else if (!task_ok(&r->w[r->nt - 1])) { printf(C_YELLOW "⏹ the fix was not accepted, so the later layers are not run" C_RESET "\n"); stop = halted = true; }
            }
            sb_free(&out);
        }
        const char *bs = !cmd ? "not built" : built ? "built" : "not built";
        free(cmd);
        if (r->aborted || halted) break;
        t_build += t_bl; fixes_all += fixes; layers_done++;
        char tw[24], tb[24]; fmt_secs(t_work, tw, sizeof tw); fmt_secs(t_bl, tb, sizeof tb);
        printf("  " C_DIM "layer %d: %d task%s · %s · %s%s%s · %d fix%s" C_RESET "\n", L, ntask, ntask == 1 ? "" : "s", tw,
               bs, built ? " in " : "", built ? tb : "", fixes, fixes == 1 ? "" : "es");
        sb_printf(report, "[layer %d: %d task%s, %s; %s%s%s; %d fix%s]\n", L, ntask, ntask == 1 ? "" : "s", tw,
                  bs, built ? " in " : "", built ? tb : "", fixes, fixes == 1 ? "" : "es");
    }
    char ta[24], tbt[24]; fmt_secs(mono_now() - t_all, ta, sizeof ta); fmt_secs(t_build, tbt, sizeof tbt);
    if (layers_done || halted || r->aborted) {
        printf("  " C_DIM "total: %s · building %s · %d fix%s · %d layer%s done" C_RESET "\n", ta, tbt, fixes_all, fixes_all == 1 ? "" : "es", layers_done, layers_done == 1 ? "" : "s");
        sb_printf(report, "[total: %s, of which building %s; %d fix%s; %d layer%s done]\n", ta, tbt, fixes_all, fixes_all == 1 ? "" : "es", layers_done, layers_done == 1 ? "" : "s");
    }
}

/* ---------- /orchestrate with a workflow: who does what ----------
 * `.agents/workflow.md` names a skill for each part of the run. The owner (the advisor unless the file says otherwise) plans the
 * request and reviews each coder task, as the orchestrator always has; the coder is the worker that does the tasks. When the tasks
 * are accepted the stages begin, in this order, each one only if its slot is set:
 *   tests           a worker writes the tests for the change (a task of its own, kind ORCH_KIND_TESTS);
 *   qa              a worker builds the project, runs the tests and tries the change; its report ends in `VERDICT: PASS|FAIL why`;
 *   code-review     a reviewer is shown the diff of everything written, and the reports; `LGTM` or findings;
 *   product-review  the same, for whether the change is what the user asked for;
 *   ux-review       the same, for the experience of whoever uses it.
 * A check that finds something sends the coder a fix task (kind ORCH_KIND_FIX), at most WF_FIXES per check, and the check is run again.
 * A fix that wrote files sends the run back to QA, since the code it ran against has changed; one that did not (a fix that only
 * says "that is fine") only repeats the check that failed. The fix is not reviewed by the owner: the repeated check is its review.
 * A check that still fails after its fixes ends the run, and the findings are in the report. At the end the owner is shown the reports
 * and the checks' outcomes and writes the report to the user, which is what the conversation keeps first. Only the model calls of
 * the tasks overlap (orch_schedule()); the stages are one after another on the main thread. A reviewer is a toolless call, like the
 * orchestrator's, on its own model (a slot's `on MODEL`, or its skill's `model:`, else the advisor). */
#define WF_FIXES 2          /* fix rounds a check may ask for */
#define WF_STAGE_ROOM 20    /* tasks a workflow adds at most: the tests (1), the QA runs (1 + one per fix: 9) and the fixes (4 checks x 2 = 8) */

typedef struct {
    sbuf log;                /* one line per stage, for the report and for the owner */
    char *open;              /* the findings of the check that stopped the run (malloc'd), NULL when none did */
    int open_slot;
    int stages_failed;       /* checks that were not run (a model that could not be asked, a verdict missing) */
} wf_result;

/* add a stage task: the run has room for it, or -1 (and body is freed) */
static int stage_add(orch_run *r, int kind, int slot, const char *title, char *body) {
    if (r->nt >= r->cap) { free(body); return -1; }
    r->tasks[r->nt] = (orch_task){ .title = xstrdup(title), .body = body, .kind = kind, .slot = slot };
    return r->nt++;
}

/* run one stage task alone, to its end. -1 when there was no room for it; else its index (the caller looks at r->aborted and task_ok()) */
static int stage_do(orch_run *r, int kind, int slot, const char *title, char *body) {
    int i = stage_add(r, kind, slot, title, body);
    if (i < 0) return -1;
    orch_schedule(r, 1);
    return i;
}

/* what the plan's tasks did, as the stages are told it: the title, how it ended, and its report cut short */
static void stage_tasks_text(const orch_run *r, sbuf *b, size_t each) {
    for (int j = 0; j < r->nt; j++) {
        if (r->tasks[j].kind != ORCH_KIND_TASK) continue;
        sb_printf(b, "## Task %d: %s — %s\n", j + 1, r->tasks[j].title, r->w[j].status ? r->w[j].status : "not run");
        sb_put_cut(b, r->w[j].out.data ? r->w[j].out.data : "", each); sb_puts(b, "\n\n");
    }
}

/* the diffs of everything the run wrote, task by task (what a shell command changed is not in them) */
static int stage_diff(const orch_run *r, sbuf *diff) {
    int n = 0;
    for (int j = 0; j < r->nt; j++) n += tools_checkpoint_diff(r->first, j + 1, diff);
    return n;
}

static void stage_files(const orch_run *r, sbuf *out) {
    sbuf names; sb_init(&names);
    int nf = tools_checkpoint_files(r->first, &names);
    sb_puts(out, nf && names.data ? names.data : "(none yet)");
    sb_free(&names);
}

/* A reviewer's default instructions: the point of view of each. A role's own skill is added under them (orch_who.persona). */
static const char *check_view(int slot) {
    switch (slot) {
    case WF_CODE_REVIEW: return "the code: correctness, bugs, edge cases, error handling, security, consistency with the code around it, readability, "
                                "and whether the change has fitting tests.";
    case WF_PRODUCT_REVIEW: return "the product: does the change do what the user asked — all of it, and no more? Look for behaviour that is missing, "
                                   "a wrong reading of the request, scope that crept in, and anything left half done.";
    default: return "the experience of whoever uses the result: the command line or screen, the messages and their wording, defaults, flows, naming, "
                    "accessibility, consistency with the rest of the product, and what happens when something goes wrong. You judge it from the diff "
                    "and the reports, since you cannot run it: say what you could not judge for that reason rather than guessing.";
    }
}
static const char *check_title(int slot) { return slot == WF_CODE_REVIEW ? "code reviewer" : slot == WF_PRODUCT_REVIEW ? "product reviewer" : "UX reviewer"; }

/* The model of a slot: its `on MODEL`, else its skill's `model:`, else NULL (the caller picks the advisor, or the main model) */
const char *slot_model(const workflow *wf, int slot) {
    const wf_slot *ws = &wf->slot[slot];
    if (ws->model) return ws->model;
    const skill_t *sk = ws->skill ? skill_find(ws->skill) : NULL;
    return sk ? sk->model : NULL;
}

/* One check by a reviewer. 1: LGTM. 0: findings (malloc'd in *findings). -1: it could not be asked. -2: the user stopped the run. */
static int check_review(orch_run *r, int slot, int fixes, char **findings) {
    const workflow *wf = r->wf;
    const skill_t *sk = wf->slot[slot].skill ? skill_find(wf->slot[slot].skill) : NULL;
    const char *model = slot_model(wf, slot);
    orch_who who = { .model = model ? model : g_cfg.advisor, .name = check_title(slot), .persona = sk ? sk->body : NULL };
    if (!who.model) { printf("    " C_YELLOW "⎿ %s: no model to ask (set /advisor, or name one in the workflow)" C_RESET "\n", workflow_slot_name(slot)); return -1; }
    sbuf sys, b, diff;
    sb_init(&sys); sb_init(&b); sb_init(&diff);
    sb_printf(&sys, "You are the %s of a Corbie Nest (corbienest) workflow. A coding agent's workers made a change for the user's request, and you review it "
                    "from one point of view. You have no tools and see only what is shown here: the request, what each task did, and the files that were written, "
                    "as diffs. Never claim to have run or opened anything.\n\nYour point of view: %s\n\n"
                    "Answer " ADVISOR_REVIEW_OK " alone if nothing needs to change. Otherwise list what must change, the most important first, each with its file "
                    "and what to do about it — briefly: your answer goes to the coder as its instruction. Do not ask for more than the request asked for, and leave "
                    "to the other reviewers what is theirs.", check_title(slot), check_view(slot));
    sb_printf(&b, "# The user's request\n"); sb_put_cut(&b, r->request, r->budget / 8);
    sb_puts(&b, "\n\n# What the tasks did\n"); { sbuf t; sb_init(&t); stage_tasks_text(r, &t, 1500); sb_put_cut(&b, t.data ? t.data : "", r->budget / 4); sb_free(&t); }
    int nf = stage_diff(r, &diff);
    char *dfix = nf && diff.data ? utf8_fix(diff.data) : NULL;
    sb_printf(&b, "\n# The files written, as a diff (%d file%s)\n", nf, nf == 1 ? "" : "s"); sb_put_cut(&b, dfix ? dfix : "(no file was written)", r->budget / 2);
    free(dfix);
    sb_printf(&b, "\n\n# REVIEW the change\nCheck: %s (fix rounds so far: %d)\nIs it right from your point of view? " ADVISOR_REVIEW_OK " alone if so; otherwise what the coder must do.",
              workflow_slot_name(slot), fixes);
    char what[96], spent[96]; snprintf(what, sizeof what, "%s", workflow_slot_name(slot));
    chat_stats st; int how;
    char *verdict = orch_ask_sys(&who, &sys, what, b.data, &st, &how, false);
    sb_free(&sys); sb_free(&b); sb_free(&diff);
    int res;
    if (how == ADVICE_SKIPPED) { r->aborted = true; res = -2; }
    else if (how != ADVICE_GIVEN) res = -1;
    else {
        orch_spent(who.model, &st, spent, sizeof spent);
        if (advisor_approves(verdict)) { printf("    " C_GREEN "⎿ %s: passed" C_RESET C_DIM " · %s" C_RESET "\n", workflow_slot_name(slot), spent); res = 1; }
        else { printf("    " C_YELLOW "⎿ %s: findings" C_RESET C_DIM " · %s:" C_RESET "\n", workflow_slot_name(slot), spent); print_result_preview(verdict, 8); *findings = xstrdup(verdict); res = 0; }
    }
    free(verdict);
    return res;
}

/* the QA stage: a worker runs the project and the change, and ends with its verdict. Results as check_review(); a report with no verdict is -1 */
static int check_qa(orch_run *r, int run_no, int fixes, char **findings) {
    sbuf b, files; sb_init(&b); sb_init(&files); stage_files(r, &files);
    sb_puts(&b, "You are QA for a change that was made for the user's request below. Verify it the way someone who uses it would, and change NO file: "
                "you only look and run.\n- Build the project and run its tests, the new ones included (find the commands in the build file, the Makefile or the README).\n"
                "- Then try the change itself where you can: run the program or the command, give it the input the request is about, read what it prints. "
                "Try one input that is wrong or empty.\n- Report what you ran and what each command printed, short.\n"
                "End your report with exactly one last line: `VERDICT: PASS`, or `VERDICT: FAIL <the first thing that is wrong, in one sentence>`.\n\n# The user's request\n");
    sb_put_cut(&b, r->request, 4096);
    sb_printf(&b, "\n\n# Files written for it\n%s\n", files.data);
    if (fixes) sb_printf(&b, "\n(This is run %d: the coder has fixed what an earlier check found, %d time%s.)\n", run_no, fixes, fixes == 1 ? "" : "s");
    char title[64]; snprintf(title, sizeof title, "QA run %d", run_no);
    sb_free(&files);
    int i = stage_do(r, ORCH_KIND_QA, WF_QA, title, sb_detach(&b));
    if (i < 0) { printf("    " C_RED "⎿ no room for another QA run" C_RESET "\n"); return -1; }
    if (r->aborted) return -2;
    if (!task_ok(&r->w[i])) { printf("    " C_YELLOW "⎿ qa: the worker did not come back with a report" C_RESET "\n"); return -1; }
    char why[300]; int v = qa_verdict(r->w[i].out.data, why, sizeof why);
    if (v < 0) { printf("    " C_YELLOW "⎿ qa: no VERDICT line in its report: not counted" C_RESET "\n"); return -1; }
    if (v == 1) { printf("    " C_GREEN "⎿ qa: passed" C_RESET "\n"); return 1; }
    printf("    " C_YELLOW "⎿ qa: failed" C_RESET C_DIM " · %s" C_RESET "\n", why[0] ? why : "(no reason given)");
    sbuf f; sb_init(&f);
    sb_printf(&f, "QA says: %s\n\nIts report:\n", why[0] ? why : "it failed");
    sb_put_cut(&f, r->w[i].out.data ? r->w[i].out.data : "", 3072);
    *findings = sb_detach(&f);
    return 0;
}

static void workflow_stages(orch_run *r, int nplan, wf_result *wr) {
    const workflow *wf = r->wf;
    for (int i = 0; i < nplan; i++)
        if (!task_ok(&r->w[i])) { printf("  " C_DIM "the workflow's stages are not run: a task was not accepted" C_RESET "\n"); sb_puts(&wr->log, "- stages: not run, a task of the plan was not accepted\n"); return; }
    if (r->aborted) return;
    if (wf->slot[WF_TESTS].set) {
        sbuf b, files; sb_init(&b); sb_init(&files); stage_files(r, &files);
        sb_puts(&b, "Write the tests for the change that was made for the request below. Look first at how this project tests things (its test folder, the build file) "
                    "and write yours in the same style, in the project's test files only. Change NO other file: where a test shows a bug, say so in your report and do not fix it. "
                    "Run the tests you wrote and report what they printed.\n\n# The user's request\n");
        sb_put_cut(&b, r->request, 4096);
        sb_printf(&b, "\n\n# Files written for it\n%s\n", files.data);
        sb_free(&files);
        int i = stage_do(r, ORCH_KIND_TESTS, WF_TESTS, "Write the tests", sb_detach(&b));
        if (r->aborted) return;
        if (i < 0 || !task_ok(&r->w[i])) { sb_puts(&wr->log, "- tests: the stage did not finish\n"); wr->stages_failed++; }
        else sb_puts(&wr->log, "- tests: written\n");
    }
    int checks[4], nc = 0, qa_at = -1;
    static const int ORDER[4] = { WF_QA, WF_CODE_REVIEW, WF_PRODUCT_REVIEW, WF_UX_REVIEW };
    for (int k = 0; k < 4; k++) if (wf->slot[ORDER[k]].set) { if (ORDER[k] == WF_QA) qa_at = nc; checks[nc++] = ORDER[k]; }
    int fixes[WF_SLOTS] = { 0 }, qa_runs = 0;
    for (int c = 0; c < nc && !r->aborted; ) {
        int slot = checks[c];
        char *found = NULL;
        int v = slot == WF_QA ? check_qa(r, ++qa_runs, fixes[slot], &found) : check_review(r, slot, fixes[slot], &found);
        if (v == -2) break;
        if (v == -1) { sb_printf(&wr->log, "- %s: not run (it could not be asked, or gave no verdict)\n", workflow_slot_name(slot)); wr->stages_failed++; c++; continue; }
        if (v == 1) { sb_printf(&wr->log, "- %s: passed%s\n", workflow_slot_name(slot), fixes[slot] ? " after a fix" : ""); c++; continue; }
        if (fixes[slot] >= WF_FIXES) {
            sb_printf(&wr->log, "- %s: still failing after %d fix%s — the run stops here\n", workflow_slot_name(slot), fixes[slot], fixes[slot] == 1 ? "" : "es");
            wr->open = found; wr->open_slot = slot;
            printf(C_YELLOW "⏹ %s still finds problems after %d fixes, so the run stops" C_RESET "\n", workflow_slot_name(slot), fixes[slot]);
            break;
        }
        fixes[slot]++;
        sbuf b; sb_init(&b);
        sb_printf(&b, "A check of the workflow — %s — found problems with the change that was made for the request below. Fix exactly what it names and change nothing else. "
                      "Where the files show the finding is wrong, say so in your report and change nothing for it. Run the build or the tests where the project has them, "
                      "and report what you changed.\n\n# The user's request\n", workflow_slot_name(slot));
        sb_put_cut(&b, r->request, 4096);
        sb_puts(&b, "\n\n# What the check found\n"); sb_put_cut(&b, found, 6144);
        char title[96]; snprintf(title, sizeof title, "Fix what %s found (%d of %d)", workflow_slot_name(slot), fixes[slot], WF_FIXES);
        int fi = stage_do(r, ORCH_KIND_FIX, slot, title, sb_detach(&b));
        if (fi < 0) {
            sb_printf(&wr->log, "- %s: findings, and no room for a fix task — the run stops here\n", workflow_slot_name(slot));
            wr->open = found; wr->open_slot = slot; printf(C_YELLOW "⏹ no room for another fix task, so the run stops" C_RESET "\n"); break;
        }
        if (r->aborted) { free(found); break; }
        if (!task_ok(&r->w[fi])) {
            sb_printf(&wr->log, "- %s: the fix was not done — the run stops here\n", workflow_slot_name(slot));
            wr->open = found; wr->open_slot = slot; printf(C_YELLOW "⏹ the fix was not done, so the run stops" C_RESET "\n"); break;
        }
        free(found);
        sbuf d; sb_init(&d);
        bool touched = tools_checkpoint_diff(r->first, fi + 1, &d) > 0;
        sb_free(&d);
        sb_printf(&wr->log, "- %s: findings, fixed (%d of %d)%s\n", workflow_slot_name(slot), fixes[slot], WF_FIXES, touched ? "; files changed, so QA runs again" : "");
        if (touched && qa_at >= 0 && c > qa_at) c = qa_at;   /* the code changed under the checks that passed: from QA again */
    }
}

/* The owner reports to the user. One call, shown the plan's reports, the checks' outcomes and the files. NULL when it could not be asked. */
static char *workflow_owner_report(orch_run *r, const orch_who *owner, const wf_result *wr, const sbuf *mechanical) {
    sbuf sys, b; sb_init(&sys); sb_init(&b);
    sb_puts(&sys, "You are the product owner of a Corbie Nest (corbienest) workflow. You planned the user's request, your coder did the tasks, and the checks of the "
                  "workflow have run. Now you report to the user, in this session. Write the report: what was done, in the user's terms; whether it does what they asked; "
                  "what the checks found and what is still open or was left undone; and what you suggest next. Plain prose and a few short bullets, under 250 words, "
                  "in the user's language. Be honest: if a task was not accepted or a check still fails, say so first. Say nothing that is not in the reports below, "
                  "and never claim that anything was run that the reports do not show.");
    sb_puts(&b, "# The user's request\n"); sb_put_cut(&b, r->request, r->budget / 8);
    sb_puts(&b, "\n\n# The tasks and what each reported\n"); { sbuf t; sb_init(&t); stage_tasks_text(r, &t, 1500); sb_put_cut(&b, t.data ? t.data : "", r->budget / 3); sb_free(&t); }
    sb_puts(&b, "\n# The checks of the workflow\n"); sb_put_cut(&b, wr->log.data ? wr->log.data : "(none was run)\n", 4096);
    if (wr->open) { sb_printf(&b, "\n# Still open: what %s found last\n", workflow_slot_name(wr->open_slot)); sb_put_cut(&b, wr->open, 2048); sb_putc(&b, '\n'); }
    sb_puts(&b, "\n# The files written\n"); stage_files(r, &b);
    sb_puts(&b, "\n\n# The run, as the program counted it\n"); sb_put_cut(&b, mechanical->data ? mechanical->data : "", 3072);
    sb_puts(&b, "\n\n# REPORT to the user\nWrite your report now.");
    chat_stats st; int how;
    char *text = orch_ask_sys(owner, &sys, "reports to you", b.data, &st, &how, false);
    sb_free(&sys); sb_free(&b);
    if (how == ADVICE_SKIPPED) r->aborted = true;
    if (text) { char spent[96]; orch_spent(who_model(owner), &st, spent, sizeof spent); printf("    " C_DIM "⎿ %s" C_RESET "\n", spent); }
    return text;
}

/* the workflow's line in the transcript: the file, and who plays which slot */
static void workflow_banner(const char *path, const workflow *wf) {
    printf("  " C_DIM "workflow %s ·", path);
    for (int i = 0; i < WF_SLOTS; i++) {
        const wf_slot *ws = &wf->slot[i];
        if (!ws->set && i != WF_OWNER && i != WF_CODER) continue;
        printf(" %s%s%s", workflow_slot_name(i), ws->skill ? "=" : "", ws->skill ? ws->skill : "");
        if (ws->model) printf("@%s", ws->model);
    }
    printf(C_RESET "\n");
    for (int i = 0; i < WF_SLOTS; i++)
        if (wf->slot[i].skill && !skill_find(wf->slot[i].skill))
            printf("  " C_YELLOW "workflow: %s is not a skill here: the built-in instructions for %s" C_RESET "\n", wf->slot[i].skill, workflow_slot_name(i));
    if (wf->unknown[0]) printf("  " C_YELLOW "workflow: not a slot: %s (slots: owner, coder, tests, qa, code-review, product-review, ux-review)" C_RESET "\n", wf->unknown);
}

int orchestrate_run(const char *arg, bool plan) {
    const char *cmd = plan ? "/plan" : "/orchestrate";
    int ntcap = 0;   /* the size of the tasks array (a /plan run keeps room for its fix tasks, a workflow for its stages) */
    const char *typed_arg = arg;   /* as typed, -w and all: it is the line of the history */
    /* -w NAME (a workflow of .agents/workflows/NAME.md for this run) or -w none (no workflow): only /orchestrate has them */
    char wname[80] = ""; bool wnone = false, wflag = false;
    if (!plan && arg && !strncmp(arg, "-w", 2) && (arg[2] == ' ' || !arg[2])) {
        wflag = true; arg += 2; while (*arg == ' ') arg++;
        size_t n = strcspn(arg, " "); snprintf(wname, sizeof wname, "%.*s", (int)(n < sizeof wname - 1 ? n : sizeof wname - 1), arg);
        arg += n; while (*arg == ' ') arg++;
        wnone = !strcmp(wname, "none");
        if (!wname[0]) { printf("usage: /orchestrate -w NAME|none REQUEST\n" C_DIM "  NAME is a workflow in .agents/workflows/NAME.md; none leaves the workflow of .agents/workflow.md out of this run" C_RESET "\n"); return 0; }
    }
    if (!arg || !*arg) {
        if (plan) printf("usage: /plan REQUEST\n" C_DIM "  the advisor model (%s) plans the request in layers, and you approve the plan; then %s builds each layer as workers and the project is built before the next one. Shift+tab's plan mode is different: it only reads" C_RESET "\n",
                         g_cfg.advisor ? g_cfg.advisor : "none set: /advisor MODEL", model_set() ? g_cfg.model : "the model");
        else printf("usage: /orchestrate [-w WORKFLOW|none] REQUEST\n" C_DIM "  the advisor model (%s) plans the request as tasks, %s does them as workers — those that do not wait for each other at the same time (/workers) — and the advisor reviews each. With a workflow (.agents/workflow.md, /workflow) tests, QA and reviews follow, each by the role it names" C_RESET "\n",
               g_cfg.advisor ? g_cfg.advisor : "none set: /advisor MODEL", model_set() ? g_cfg.model : "the model");
        return 0;
    }
    /* the workflow: the file of -w, else the project's or the user's workflow.md */
    workflow wf; memset(&wf, 0, sizeof wf);
    bool wf_on = false; char *wpath = NULL;
    if (!plan && !wnone) {
        wpath = workflow_find(wflag ? wname : NULL);
        if (wflag && !wpath) { printf(C_RED "✗ no workflow named %s" C_RESET C_DIM " — it is .agents/workflows/%s.md (here, or in ~/.agents); /workflow says what there is" C_RESET "\n", wname, wname); return 0; }
        if (wpath) {
            size_t wl; char *wt = read_whole_file(wpath, &wl, 64 * 1024);
            if (wt && workflow_parse(wt, &wf) > 0) wf_on = true;
            else printf(C_DIM "  %s names no slot of a workflow: it is not used" C_RESET "\n", wpath);
            free(wt);
        }
    }
    orch_who owner; memset(&owner, 0, sizeof owner);
    sbuf extra; sb_init(&extra);
    if (wf_on) {
        const wf_slot *os = &wf.slot[WF_OWNER];
        const skill_t *osk = os->skill ? skill_find(os->skill) : NULL;
        owner.model = slot_model(&wf, WF_OWNER);   /* NULL: the advisor */
        owner.name = "product owner"; owner.persona = osk ? osk->body : NULL;
        static const int AFTER[5] = { WF_TESTS, WF_QA, WF_CODE_REVIEW, WF_PRODUCT_REVIEW, WF_UX_REVIEW };
        static const char *DOES[5] = { "a tests stage writes the tests", "QA builds, runs and tries the result", "a code review", "a product review", "a UX review" };
        int k = 0;
        for (int i = 0; i < 5; i++) if (wf.slot[AFTER[i]].set) { sb_printf(&extra, "%s%s", k++ ? "; " : "- A workflow follows your tasks: ", DOES[i]); }
        if (k) sb_puts(&extra, ". So plan only the work that makes the change: no task to write tests, to review, or to run QA, and no last task that only builds and tests. "
                               "What a check finds goes back to the coder as a fix task.\n");
        owner.extra = extra.data;
    }
    const orch_who *ow = wf_on ? &owner : NULL;
    const char *om = who_model(ow);   /* the model that plans and reviews: the owner's, else the advisor */
    if (!om) { printf(C_DIM "no advisor is set — /advisor MODEL names the model that plans and reviews (bare /advisor says what it can be)%s" C_RESET "\n", wf_on ? "; or the workflow's owner may name one: owner: SKILL on MODEL" : ""); sb_free(&extra); workflow_free(&wf); free(wpath); return 0; }
    if (!g_model_tools || g_cfg.no_tools) { printf(C_DIM "the workers are %s, and it has no tools to work with here (/tools, or another /model)" C_RESET "\n", g_cfg.model ? g_cfg.model : "the model"); sb_free(&extra); workflow_free(&wf); free(wpath); return 0; }
    const model_info *oinfo = NULL;
    if (model_same(om, g_cfg.advisor)) { if (!advisor_info()) { printf(C_RED "✗ %s" C_RESET "\n", g_advisor_err); sb_free(&extra); workflow_free(&wf); free(wpath); return 0; } oinfo = &g_advisor_info; }
    else { char oe[400]; oinfo = role_model_info(om, oe, sizeof oe); if (!oinfo) { printf(C_RED "✗ the owner's model: %s" C_RESET "\n", oe); sb_free(&extra); workflow_free(&wf); free(wpath); return 0; } }
    advisor_plan ap; advisor_plan_for(om, oinfo->context_length, &ap);
    size_t budget = ap.budget > 12288 ? ap.budget - 6144 : 6144;   /* (less the system prompt and the headings) */
    if (wf_on) workflow_banner(wpath, &wf);

    /* what the planner is shown, taken before the request joins the conversation */
    char *before = cJSON_GetArraySize(g_messages) ? transcript_text(g_messages, -1, budget / 4) : NULL;
    char *request = expand_mentions(arg);
    int first = begin_request();
    { sbuf raw; sb_init(&raw); sb_printf(&raw, "%s %s", cmd, typed_arg); typed_note(raw.data, request); sb_free(&raw); }
    add_message("user", request);
    struct utsname un; uname(&un);
    sbuf brief; sb_init(&brief);
    sb_printf(&brief, "# Where the work happens\nWorking directory: %s · %s %s · git repository: %s · the workers are the model %s\n", g_cwd, un.sysname, un.machine, in_git_repo() ? "yes" : "no", g_cfg.model);
    if (g_project_instructions) { sb_puts(&brief, "\n# The project's instructions (the workers are given them too)\n"); sb_put_cut(&brief, g_project_instructions, budget / 4); sb_putc(&brief, '\n'); }
    {   cJSON *a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", ".");
        sbuf ls; sb_init(&ls); tools_execute("list_dir", a, &ls);
        sb_puts(&brief, "\n# The working directory\n"); sb_put_cut(&brief, ls.data ? ls.data : "", 4096); sb_putc(&brief, '\n');
        sb_free(&ls); cJSON_Delete(a); }
    if (before) { sb_puts(&brief, "\n# The conversation before this request\n"); sb_puts(&brief, before); sb_putc(&brief, '\n'); free(before); }
    sb_printf(&brief, "\n# PLAN this request%s\n", plan ? " in layers (LAYER: n under each task)" : ""); sb_put_cut(&brief, request, budget / 3);

    bool aborted = false;
    sbuf report; sb_init(&report);   /* the agent's side of the conversation: what came of the run */
    wf_result wres; memset(&wres, 0, sizeof wres); sb_init(&wres.log);
    char *owner_report = NULL;       /* the owner's report to the user (a workflow's run) */
    chat_stats st; int how;
    char *plan_text = orch_ask(ow, "plans the request", brief.data, &st, &how, plan);
    sb_free(&brief);
    orch_task *tasks = NULL;
    char *contract = NULL;
    int nt = plan_text ? orch_parse_plan_ex(plan_text, &tasks, &contract) : 0, accepted = 0;
    char spent[96];
    if (how != ADVICE_GIVEN) {
        aborted = how != ADVICE_NONE;
        sb_printf(&report, "[%s: the orchestrator (%s) gave no plan — %s. Nothing was changed.]", cmd, om, aborted ? "the run was stopped" : "its call failed");
    } else if (!nt) {
        printf("    " C_RED "⎿ no tasks in its answer:" C_RESET "\n"); print_result_preview(plan_text, 8);
        sb_printf(&report, "[%s: the orchestrator (%s) answered without a plan. Nothing was changed. It said:]\n%s", cmd, om, plan_text);
    } else {
        orch_spent(om, &st, spent, sizeof spent);
        printf("    " C_DIM "⎿ plan · %d task%s%s · %s:" C_RESET "\n", nt, nt == 1 ? "" : "s", plan ? (plan_layers(tasks, nt) == 1 ? " in one layer" : "") : "", spent);
        for (int i = 0; i < nt; i++) {
            const char *title = tasks[i].title[0] ? tasks[i].title : "(untitled)";
            if (plan && (i == 0 || tasks[i].layer != tasks[i - 1].layer)) printf("    " C_CYAN "layer %d" C_RESET "\n", tasks[i].layer);
            int w = term_width() - 12 - 30; if (w < 20) w = 20;   /* "      12. " prefix + ellipsis + what it waits for */
            size_t n = strlen(title), cut = utf8_cut(title, n, (size_t)w);   /* don't split UTF-8 */
            char wait[64] = "";   /* said only where the plan departs from "one after another" */
            if (i > 0 && tasks[i].after != (1u << (i - 1))) {
                size_t wl = (size_t)snprintf(wait, sizeof wait, tasks[i].after ? "  after" : "  with the tasks before it");
                for (int j = 0; j < i && wl < sizeof wait - 8; j++) if (tasks[i].after & (1u << j)) wl += (size_t)snprintf(wait + wl, sizeof wait - wl, " %d", j + 1);
            }
            printf("      %d. %.*s%s" C_DIM "%s" C_RESET "\n", i + 1, (int)cut, title, cut < n ? "…" : "", wait);
        }
        bool go = true; char *reason = NULL;
        if (g_cfg.mode == MODE_PLAN) {
            printf(C_DIM "    plan mode: the tasks are not run — shift+tab leaves it, then %s again" C_RESET "\n", cmd);
            sb_printf(&report, "[%s in plan mode: the orchestrator (%s) planned %d task%s; none was run.]\n\n%s", cmd, om, nt, nt == 1 ? "" : "s", plan_text);
            go = false;
        } else if (plan && !g_cfg.interactive) {
            printf(C_DIM "    /plan asks before it runs, and there is no terminal to ask in" C_RESET "\n");
            sb_printf(&report, "[/plan needs a terminal to ask before it runs. Nothing was changed.]\n\n%s", plan_text);
            go = false;
        } else if (plan ? !g_plan_no_ask : (g_cfg.interactive && g_cfg.mode != MODE_AUTO && !g_orch_no_ask)) {   /* /plan asks in every mode (the approval) until told not to */
            char q[200];
            if (plan) snprintf(q, sizeof q, "Build %d task%s in %d layer%s with %.60s, building after each layer?", nt, nt == 1 ? "" : "s", plan_layers(tasks, nt), plan_layers(tasks, nt) == 1 ? "" : "s", g_cfg.model);
            else snprintf(q, sizeof q, "Run %s with %.70s%s?", nt == 1 ? "this task" : "these tasks", g_cfg.model, wf_on ? ", then the workflow's stages" : "");
            int r = term_confirm(q, "Yes, and don't ask about a plan again this session", NULL, &reason);
            if (r == 2) { if (plan) g_plan_no_ask = true; else g_orch_no_ask = true; }
            if (!r) {
                go = false;
                printf(C_DIM "    the plan was not run" C_RESET "\n");
                sb_printf(&report, "[%s: the orchestrator (%s) planned %d task%s and the user declined to run them%s%s. Nothing was changed.]\n\n%s",
                          cmd, om, nt, nt == 1 ? "" : "s", reason ? ", saying: " : "", reason ? reason : "", plan_text);
            }
        }
        free(reason);
        if (go) sb_printf(&report, "[%s: %s planned %d task%s, %s did them as workers, and %s reviewed each.]\n", cmd, om, nt, nt == 1 ? "" : "s", g_cfg.model, om);

        if (go) {
            int maxpar = g_cfg.workers > 0 ? g_cfg.workers : ORCH_WORKERS_DEFAULT;
            ntcap = (plan ? 3 * nt : nt) + (wf_on ? WF_STAGE_ROOM : 0);   /* a layered run: two fix tasks per layer at most, and there are at most nt layers; a workflow adds its stages */
            tasks = xrealloc(tasks, sizeof *tasks * (size_t)ntcap);
            memset(tasks + nt, 0, sizeof *tasks * (size_t)(ntcap - nt));
            orch_run run = { arg, tasks, xmalloc(sizeof(orch_worker) * (size_t)ntcap), nt, cJSON_CreateArray(), first, budget, false, NULL, .contract = contract, .owner = ow, .wf = wf_on ? &wf : NULL, .cap = ntcap };
            memset(run.w, 0, sizeof(orch_worker) * (size_t)ntcap);
            for (int i = 0; i < ntcap; i++) { sb_init(&run.w[i].out); sb_init(&run.w[i].objection); }
            /* what a worker may call: everything but another agent and the advisor (its reviewer is the orchestrator) */
            cJSON *t;
            cJSON_ArrayForEach(t, g_tools) {
                cJSON *fn = cJSON_GetObjectItemCaseSensitive(t, "function"), *nm = fn ? cJSON_GetObjectItemCaseSensitive(fn, "name") : NULL;
                if (cJSON_IsString(nm) && strcmp(nm->valuestring, "task") && strcmp(nm->valuestring, "advisor") && !mcp_is_tool(nm->valuestring)) cJSON_AddItemReferenceToArray(run.tools, t);
            }
            if (plan) orch_layers(&run, nt, maxpar, &report);
            else orch_schedule(&run, maxpar);
            tools_checkpoint_step(0);
            if (wf_on && !run.aborted) workflow_stages(&run, nt, &wres);
            tools_checkpoint_step(0);
            aborted = run.aborted;
            if (wf_on && !run.aborted) {   /* the owner reports to the user, while the reports of the tasks are still there to read */
                sbuf mech; sb_init(&mech);
                int acc = 0, nrun = run.nt; for (int i = 0; i < nrun; i++) acc += task_ok(&run.w[i]);
                sb_printf(&mech, "%d of %d tasks accepted or done (the plan's tasks, the tests, the QA runs and the fixes); %d check%s not run\n", acc, nrun, wres.stages_failed, wres.stages_failed == 1 ? " was" : "s were");
                owner_report = workflow_owner_report(&run, &owner, &wres, &mech);
                sb_free(&mech);
                aborted = run.aborted;
            }
            int nr = run.nt;   /* the plan's tasks and the fix tasks that were added */
            for (int i = 0; i < nr; i++) {
                orch_worker *w = &run.w[i];
                if (task_ok(w)) accepted++;
                sb_printf(&report, "\n## Task %d of %d: %s — %s\n", i + 1, nr, tasks[i].title, w->status ? w->status : "not started");
                if (w->state != T_SKIPPED) sb_put_cut(&report, w->out.data && w->out.data[0] ? w->out.data : "(no report)", 6144);
                if (!task_ok(w) && w->objection.len) { sb_puts(&report, "\n\nThe orchestrator's objection:\n"); sb_put_cut(&report, w->objection.data, 2048); }
                sb_putc(&report, '\n');
                if (w->msgs) cJSON_Delete(w->msgs);
                free(w->role_model); free(w->plain);
                sb_free(&w->out); sb_free(&w->objection);
            }
            for (int i = nr; i < ntcap; i++) { orch_worker *w = &run.w[i]; sb_free(&w->out); sb_free(&w->objection); }
            free(run.w); cJSON_Delete(run.tools);
            nt = nr;   /* (the tasks array is freed below with its room) */
            sbuf names; sb_init(&names);
            int nf = tools_checkpoint_files(first, &names);
            if (nf) sb_printf(&report, "\nFiles written: %s\n", names.data);
            if (wf_on && aborted) sb_puts(&wres.log, "- the run was stopped by the user before the workflow was done\n");
            bool clean = accepted == nt && !wres.open && !(wf_on && aborted) && !wres.stages_failed;
            char open_note[96] = "";
            if (wres.open) snprintf(open_note, sizeof open_note, " — %s still finds problems, see the report", workflow_slot_name(wres.open_slot));
            else if (wf_on && aborted) snprintf(open_note, sizeof open_note, " — stopped before the checks were done");
            else if (wres.stages_failed) snprintf(open_note, sizeof open_note, " — %d check%s could not be run, see the report", wres.stages_failed, wres.stages_failed == 1 ? "" : "s");
            printf("%s%s %s: %d of %d task%s accepted" C_RESET C_DIM "%s%s%s%s" C_RESET "\n", clean ? C_GREEN : C_YELLOW, clean ? "✓" : "!", plan ? "planned run" : "orchestrated", accepted, nt, nt == 1 ? "" : "s",
                   nf ? " · files written: " : "", nf ? names.data : "", open_note, accepted == nt ? "" : " — the tasks that are left were not run; /rewind undoes what was written");
            sb_free(&names);
            if (wf_on && wres.log.len) { sb_puts(&report, "\n[workflow]\n"); sb_puts(&report, wres.log.data); }
            if (wres.open) { sb_printf(&report, "\nStill open — what %s found last:\n", workflow_slot_name(wres.open_slot)); sb_put_cut(&report, wres.open, 2048); sb_putc(&report, '\n'); }
            if (owner_report) {   /* the owner's words to the user, in the transcript as a reply is, and first in what the conversation keeps */
                md_state m; md_init(&m);
                printf("\n" C_ORANGE "●" C_RESET " "); m.col = 2;
                md_feed(&m, owner_report, strlen(owner_report)); md_finish(&m); printf("\n");
                sbuf all; sb_init(&all);
                sb_puts(&all, owner_report); sb_puts(&all, "\n\n---\n"); sb_puts(&all, report.data ? report.data : "");
                sb_free(&report); report = all;
            }
        }
    }
    add_message("assistant", report.data ? report.data : "[/orchestrate: nothing was done]");
    sb_free(&report); free(plan_text); free(request);
    sb_free(&extra); workflow_free(&wf); free(wpath); sb_free(&wres.log); free(wres.open); free(owner_report);
    if (tasks) orch_tasks_free(tasks, ntcap ? ntcap : nt);
    free(contract);
    session_save();
    memory_note(first, aborted);
    return aborted ? -1 : 0;
}

/* ---------- /goal: candidates in git worktrees, a metric decides ----------
 * /goal "METRIC" [min|max] [-n ROUNDS] [-k CANDIDATES] [-m MODEL,...] GOAL. The metric is a shell
 * command whose last line is a number. The work is snapshotted first — the working tree as it is,
 * uncommitted and untracked files included, in a commit made through a temporary index, so neither
 * the index nor HEAD is touched — and every candidate starts from that snapshot in a git worktree of
 * its own under the config directory. The candidates of a round run on the orchestrate scheduler
 * (orch_schedule, worker_*), each on its model (-m, round-robin), with its tool calls inside its copy
 * (tools_enter). When a candidate reports, its work is committed and the metric run in its copy; the
 * best score that beats the best so far is kept and the next round starts from it, the others being told
 * what they did. The run stops at ROUNDS, when a kept candidate says GOAL: REACHED and the metric agrees,
 * or when every candidate of a round says GOAL: IMPOSSIBLE. The kept result is applied to the working
 * tree as uncommitted changes — only if the tree still is the snapshot — and is also a branch
 * (corbie-goal/ID). Every worktree is removed on the way out. Bash is the one escape: a shell command
 * can name a path outside the copy, and nothing stops it. */
static void goal_usage(void) {
    printf("usage: /goal \"METRIC\" [min|max] [-n ROUNDS] [-k CANDIDATES] [-m MODEL,MODEL,...] GOAL\n"
           C_DIM "  METRIC is a shell command whose last line is a number (higher is better; min: lower). Each round, CANDIDATES copies of the project (git worktrees)"
           " try the goal at once, on the models named (round-robin); the best score is kept. A candidate may say the goal is IMPOSSIBLE." C_RESET "\n");
}

/* git worktree remove of one copy, and nothing else */
static void goal_remove_copy(const char *top, const char *dir) { wt_remove(top, dir); }

/* the metric of a commit, in a copy of its own that is made and removed here: 1 scored, 0 not, -1 stopped */
static int goal_measure(const char *top, const char *commit, const char *dir, const goal_spec *spec, const char *what, double *v) {
    sbuf o; sb_init(&o); bool intr = false;
    if (!wt_add(top, dir, commit)) { sb_free(&o); printf("  " C_RED "⎿ cannot make a copy to measure in" C_RESET "\n"); return 0; }
    int rc = tools_shell_in(dir, spec->metric, GOAL_METRIC_TIMEOUT, &o, &intr, what, "measuring");
    int got = intr ? -1 : (rc == 0 && goal_number(o.data, v)) ? 1 : 0;
    sb_free(&o);
    goal_remove_copy(top, dir);
    return got;
}

int cmd_goal(const char *arg) {
    if (!arg || !*arg) { goal_usage(); return 0; }
    goal_spec spec; char err[200];
    if (!goal_parse(arg, &spec, err, sizeof err)) { printf(C_RED "✗ %s" C_RESET "\n", err); goal_usage(); return 0; }
    char *top = wt_toplevel();
    char rtop[PATH_MAX], rcwd[PATH_MAX];
    if (!top) { printf(C_DIM "/goal needs a git repository: its candidates are git worktrees of it" C_RESET "\n"); goal_spec_free(&spec); return 0; }
    if (!realpath(top, rtop) || !realpath(g_cwd, rcwd) || strcmp(rtop, rcwd) != 0) {
        printf(C_DIM "/goal must be run from the top of the git repository (%s)" C_RESET "\n", top);
        free(top); goal_spec_free(&spec); return 0;
    }
    if (!g_model_tools || g_cfg.no_tools) { printf(C_DIM "/goal needs tools: the candidates work with them (/tools, or another /model)" C_RESET "\n"); free(top); goal_spec_free(&spec); return 0; }
    /* every model named must be usable now: a hosted one has its key, a local one is on the server */
    model_info pre[ORCH_WORKERS_MAX];
    memset(pre, 0, sizeof pre);
    for (int k = 0; k < spec.nmodels; k++) {
        const char *m = spec.models[k];
        if (provider_find(m, NULL)) {
            const char *hd[4]; sbuf keep; char why[256]; sb_init(&keep);
            bool ok = provider_call_headers(m, hd, &keep, why, sizeof why);
            sb_free(&keep);
            if (!ok) { printf(C_RED "✗ %s: %s" C_RESET "\n", m, why); free(top); goal_spec_free(&spec); return 0; }
        } else if (ollama_model_show(m, &pre[k]) != 0) { printf(C_RED "✗ %s: ollama does not have that model" C_RESET "\n", m); free(top); goal_spec_free(&spec); return 0; }
    }

    char id[64]; snprintf(id, sizeof id, "%ld-%ld", (long)time(NULL), (long)getpid());
    sbuf rb; sb_init(&rb); sb_printf(&rb, "%s/goals/%s", config_dir(), id); char *root = sb_detach(&rb);
    int first = begin_request();
    { sbuf raw; sb_init(&raw); sb_printf(&raw, "/goal %s", arg); typed_note(raw.data, spec.task); sb_free(&raw); }
    add_message("user", spec.task);
    sbuf o, c; sb_init(&o); sb_init(&c); bool intr = false;
    sb_puts(&c, "mkdir -p "); sb_put_sh_quote(&c, root);
    tools_shell_in(NULL, c.data, 30, &o, &intr, "preparing the goal", "goal");
    sb_clear(&c); sb_clear(&o);

    /* the snapshot: the tree as it is, in a commit of its own */
    char tree[WT_ID] = "", snap[WT_ID] = "";
    bool snapped = wt_snapshot(top, tree, snap);
    sb_clear(&c); sb_clear(&o);
    if (!snapped) {
        printf(C_RED "✗ cannot snapshot the working tree of this repository" C_RESET "\n");
        sb_puts(&c, "rm -rf "); sb_put_sh_quote(&c, root); tools_shell_in(NULL, c.data, 60, &o, &intr, "cleaning up", "goal");
        sb_free(&c); sb_free(&o); free(top); free(root); goal_spec_free(&spec);
        add_message("assistant", "[/goal: the working tree could not be snapshotted; nothing was run.]");
        session_save();
        return 0;
    }
    sb_free(&c); sb_free(&o);
    printf("  " C_CYAN "⤷ goal" C_RESET " " C_BOLD "%s" C_RESET C_DIM " · %s %s · %d round%s × %d candidate%s · esc stops it" C_RESET "\n",
           spec.task, spec.lower ? "min" : "max", spec.metric, spec.rounds, spec.rounds == 1 ? "" : "s", spec.cands, spec.cands == 1 ? "" : "s");

    char dirbuf[1200];
    snprintf(dirbuf, sizeof dirbuf, "%s/base", root);
    double base = 0;
    int got = goal_measure(top, snap, dirbuf, &spec, "measuring the baseline", &base);
    bool aborted = got < 0;
    if (got == 0 && !aborted) printf(C_RED "✗ the metric printed no number on the working tree as it is" C_RESET "\n");
    if (got == 1) printf("  " C_DIM "⎿ baseline score %.6g" C_RESET "\n", base);
    double best = base, base0 = base;
    char cur[64], winner[64] = ""; snprintf(cur, sizeof cur, "%s", snap);
    sbuf prior; sb_init(&prior);
    bool stop = aborted || got != 1;
    int K = spec.cands;
    for (int round = 1; round <= spec.rounds && !stop; round++) {
        printf("  " C_CYAN "⤷ goal round %d/%d" C_RESET C_DIM " · %d candidate%s from %.12s · best %.6g" C_RESET "\n", round, spec.rounds, K, K == 1 ? "" : "s", cur, best);
        orch_task *tasks = xmalloc(sizeof *tasks * (size_t)K);
        orch_worker *ws = xmalloc(sizeof *ws * (size_t)K);
        memset(ws, 0, sizeof *ws * (size_t)K);
        char **dirs = xmalloc(sizeof *dirs * (size_t)K);
        goal_ctx gc = { &spec, best, prior.len ? prior.data : NULL };
        for (int k = 0; k < K; k++) {
            const char *model = spec.nmodels ? spec.models[k % spec.nmodels] : NULL;
            if (model && !strcmp(model, g_cfg.model)) model = NULL;
            char title[200];
            snprintf(title, sizeof title, "candidate %d of %d%s%s", k + 1, K, model ? " on " : "", model ? model : "");
            memset(&tasks[k], 0, sizeof tasks[k]);   /* a candidate has no OWNS, no ROLE and layer 1: the scheduler reads them all */
            tasks[k].layer = 1;
            tasks[k].title = xstrdup(title);
            tasks[k].body = xstrdup("Make the goal true in your copy, as the goal describes it, and report.");
            tasks[k].after = 0;
            ws[k].model = model;
            if (model && !provider_find(model, NULL)) {
                int idx = k % spec.nmodels;
                ws[k].info = pre[idx]; ws[k].has_info = true;
            }
            dirs[k] = xmalloc(1200);
            snprintf(dirs[k], 1200, "%s/r%d-%d", root, round, k + 1);
            if (!wt_add(top, dirs[k], cur)) {
                printf("  " C_RED "⎿ candidate %d: its copy could not be made" C_RESET "\n", k + 1);
                ws[k].state = T_FAILED; ws[k].status = "failed: its copy could not be made";
                free(dirs[k]); dirs[k] = NULL;
                continue;
            }
            ws[k].root = dirs[k];
        }
        orch_run run = { .request = spec.task, .tasks = tasks, .w = ws, .nt = K, .tools = cJSON_CreateArray(), .first = first, .goal = &gc };
        cJSON *t;
        cJSON_ArrayForEach(t, g_tools) {
            cJSON *fn = cJSON_GetObjectItemCaseSensitive(t, "function"), *nm = fn ? cJSON_GetObjectItemCaseSensitive(fn, "name") : NULL;
            if (cJSON_IsString(nm) && strcmp(nm->valuestring, "task") && strcmp(nm->valuestring, "advisor") && !mcp_is_tool(nm->valuestring)) cJSON_AddItemReferenceToArray(run.tools, t);
        }
        orch_schedule(&run, K);
        if (run.aborted) aborted = true;

        /* the round's outcome: the best candidate that beats the best so far, and whether all of them gave up */
        int win = -1; bool all_imp = true;
        sb_clear(&prior); sb_puts(&prior, "# The candidates of the last round (the scores are the metric's)\n");
        for (int k = 0; k < K; k++) {
            orch_worker *w = &ws[k];
            if (w->verdict != GOAL_IMPOSSIBLE) all_imp = false;
            if (w->scored && goal_better(w->metric, best, spec.lower) && (win < 0 || goal_better(w->metric, ws[win].metric, spec.lower))) win = k;
            char sc[48]; if (w->scored) snprintf(sc, sizeof sc, "score %.6g", w->metric); else snprintf(sc, sizeof sc, "no score");
            sb_printf(&prior, "- candidate %d (%s): %s", k + 1, worker_model(w), sc);
            if (w->verdict == GOAL_IMPOSSIBLE) sb_printf(&prior, ", it says the goal is impossible: %s", w->why);
            if (w->out.len) { sb_puts(&prior, " — "); sb_put_cut(&prior, w->out.data, 400); }
            sb_putc(&prior, '\n');
        }
        bool reached = false;
        if (win >= 0) {
            snprintf(winner, sizeof winner, "%s", ws[win].commit);
            snprintf(cur, sizeof cur, "%s", ws[win].commit);
            best = ws[win].metric;
            reached = ws[win].verdict == GOAL_REACHED;
            printf("  " C_GREEN "⎿ candidate %d kept: score %.6g" C_RESET "\n", win + 1, best);
        } else if (!aborted) printf("  " C_YELLOW "⎿ no candidate beat %.6g: the run stops" C_RESET "\n", best);
        if (reached) { printf("  " C_GREEN "⎿ the kept candidate says the goal is reached, and its score agrees" C_RESET "\n"); stop = true; }
        if (all_imp) { printf("  " C_YELLOW "⎿ every candidate says the goal is IMPOSSIBLE" C_RESET "\n"); stop = true; }
        if (win < 0 || aborted) stop = true;

        for (int k = 0; k < K; k++) {
            if (dirs[k]) goal_remove_copy(top, dirs[k]);
            free(dirs[k]);
            free(tasks[k].title); free(tasks[k].body);
            if (ws[k].msgs) cJSON_Delete(ws[k].msgs);
            free(ws[k].plain); free(ws[k].role_model);   /* the request body kept for a plain restart, and a role's model */
            sb_free(&ws[k].out); sb_free(&ws[k].objection);
        }
        free(dirs); free(ws); free(tasks); cJSON_Delete(run.tools);
    }

    /* the kept result: measured once more, applied as uncommitted changes if the tree is still the snapshot, and kept as a branch */
    sbuf report; sb_init(&report);
    char id_branch[96]; snprintf(id_branch, sizeof id_branch, "corbie-goal/%s", id);
    bool kept = winner[0] != 0 && !aborted;
    if (kept) {
        double again = 0;
        snprintf(dirbuf, sizeof dirbuf, "%s/check", root);
        int g2 = goal_measure(top, winner, dirbuf, &spec, "checking the kept candidate", &again);
        if (g2 == 1 && goal_better(again, base0, spec.lower)) best = again;
        else { printf("  " C_RED "⎿ the kept candidate did not hold up on the second measurement: nothing is applied" C_RESET "\n"); kept = false; }
    }
    int applied = 0;
    if (kept) {
        sb_clear(&c); sb_clear(&o);
        char now_tree[WT_ID];
        bool same = wt_tree_of_working(top, now_tree) && !strcmp(now_tree, tree) && tree[0];
        if (!same) printf("  " C_YELLOW "⎿ the working tree changed during the goal: nothing is applied; the result is branch %s" C_RESET "\n", id_branch);
        else {
            int nch = wt_changed(top, snap, winner, &o);
            if (nch < 0) { sb_clear(&o); printf("  " C_YELLOW "⎿ the files the result changes could not be listed: nothing is applied; the result is branch %s" C_RESET "\n", id_branch); }
            for (char *p = nch < 0 ? NULL : o.data; p && *p; ) {   /* each file the result changes is saved first, so /rewind undoes the goal */
                char *e = strchr(p, '\n'); size_t len = e ? (size_t)(e - p) : strlen(p);
                if (len) { char *abs = xmalloc(strlen(top) + len + 2); sprintf(abs, "%s/%.*s", top, (int)len, p); tools_checkpoint_path(abs); free(abs); }
                if (!e) break;
                p = e + 1;
            }
            sb_clear(&c); sb_clear(&o);
            if (nch >= 0 && wt_apply(top, snap, winner, NULL)) {
                applied = 1;
                printf("  " C_GREEN "✓ applied as uncommitted changes" C_RESET C_DIM " · %s" C_RESET "\n", id_branch);
            } else if (nch >= 0) printf("  " C_RED "⎿ the result did not apply cleanly: it is branch %s" C_RESET "\n", id_branch);
        }
        sb_clear(&c); sb_clear(&o);
        wt_branch(top, id_branch, winner);
    }
    printf("%s%s goal: score %.6g → %.6g%s" C_RESET "\n", aborted ? C_YELLOW : applied ? C_GREEN : C_YELLOW, aborted ? "!" : applied ? "✓" : "·",
           base0, best, aborted ? " — the run was stopped" : applied ? "" : " — nothing applied");
    sb_printf(&report, "[/goal: %s, %d round%s × %d candidate%s; the score went from %.6g to %.6g%s%s. %s]\n",
              spec.task, spec.rounds, spec.rounds == 1 ? "" : "s", K, K == 1 ? "" : "s", base0, best,
              applied ? "; the result is applied to the working tree as uncommitted changes and kept as branch " : "", applied ? id_branch : "",
              aborted ? "The run was stopped." : applied ? "" : "Nothing was applied.");
    add_message("assistant", report.data);
    sb_free(&report);

    /* cleanup on every way out: the copies, the snapshot's worktrees, the folder */
    sb_clear(&c); sb_clear(&o);
    sb_puts(&c, "git -C "); sb_put_sh_quote(&c, top); sb_puts(&c, " worktree prune >/dev/null 2>&1; rm -rf "); sb_put_sh_quote(&c, root);
    tools_shell_in(NULL, c.data, 120, &o, &intr, "cleaning up", "goal");
    sb_free(&c); sb_free(&o); sb_free(&prior);
    free(top); free(root); goal_spec_free(&spec);
    session_save();
    memory_note(first, aborted);
    return aborted ? -1 : 0;
}

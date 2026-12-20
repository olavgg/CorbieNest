#define _GNU_SOURCE
#include "common.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ---------- /orchestrate: reading the plan ---------- */
/* "TASK 3: title" at the start of a line, with whatever markdown a model puts around it ("## Task 3 —",
 * "**TASK 3.** title"): returns the title's start, NULL for any other line. A sentence of the
 * instructions that begins "Task 3 depends on …" is not one: the number must end in a separator. */
static const char *plan_header(const char *line, size_t len, size_t *title_len) {
    const char *p = line, *end = line + len;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '#' || *p == '*' || *p == '_' || *p == '-' || *p == '>')) p++;
    if (end - p < 5 || strncasecmp(p, "task", 4)) return NULL;
    p += 4;
    while (p < end && *p == ' ') p++;
    if (p == end || !isdigit((unsigned char)*p)) return NULL;
    while (p < end && isdigit((unsigned char)*p)) p++;
    while (p < end && (*p == ' ' || *p == '*' || *p == '_')) p++;
    if (p < end) {
        if (*p == ':' || *p == '.' || *p == ')' || *p == '-') p++;
        else if (!strncmp(p, "—", 3) || !strncmp(p, "–", 3)) p += 3;
        else return NULL;
    }
    while (p < end && (*p == ' ' || *p == '*' || *p == '_')) p++;
    while (end > p && (end[-1] == ' ' || end[-1] == '*' || end[-1] == '_' || end[-1] == '\r' || end[-1] == ':')) end--;
    *title_len = (size_t)(end - p);
    return p;
}

/* "AFTER: 1, 3" / "AFTER: none" among a task's instructions: which tasks it waits for, by the
 * numbers the plan gave them. Returns false for any other line; *none says the list was empty. */
static bool plan_after(const char *line, size_t len, int *nums, int *n, bool *none) {
    const char *p = line, *end = line + len;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '*' || *p == '_' || *p == '-' || *p == '>')) p++;
    if (end - p < 5 || strncasecmp(p, "after", 5)) return false;
    p += 5;
    while (p < end && (*p == ' ' || *p == '*' || *p == '_')) p++;
    if (p == end || *p != ':') return false;
    *n = 0;
    for (p++; p < end; ) {
        if (isdigit((unsigned char)*p)) { int v = 0; while (p < end && isdigit((unsigned char)*p)) v = v * 10 + (*p++ - '0'); if (*n < ORCH_MAX_TASKS) nums[(*n)++] = v; }
        else p++;
    }
    *none = *n == 0;
    return true;
}

/* "KEY: value" among a plan's lines (a task's, or the plan's): the value's span. KEY is a whole word, matched
 * without case and past the markers a model puts in front of it (bullets, bold); false for any other line. */
static bool plan_field(const char *line, size_t len, const char *key, const char **val, size_t *vlen) {
    const char *p = line, *end = line + len;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '*' || *p == '_' || *p == '-' || *p == '>' || *p == '#')) p++;
    size_t kl = strlen(key);
    if ((size_t)(end - p) < kl || strncasecmp(p, key, kl)) return false;
    p += kl;
    while (p < end && (*p == ' ' || *p == '*' || *p == '_')) p++;
    if (p == end || *p != ':') return false;
    p++;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '`' || *p == '*' || *p == '_')) p++;
    while (end > p && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '`' || end[-1] == '*' || end[-1] == '_')) end--;
    *val = p; *vlen = (size_t)(end - p);
    return true;
}

/* "OWNS: a, b": the paths a task may write, appended to its list (a literal file, or a directory prefix) */
static void plan_owns(orch_task *t, const char *v, size_t vl) {
    for (size_t i = 0; i < vl; ) {
        size_t j = i; while (j < vl && v[j] != ',') j++;
        size_t a = i, b = j;
        while (a < b && (v[a] == ' ' || v[a] == '\t')) a++;
        while (b > a && (v[b - 1] == ' ' || v[b - 1] == '\t')) b--;
        if (b > a && t->nowns < ORCH_OWNS_MAX) {
            t->owns = xrealloc(t->owns, sizeof *t->owns * (size_t)(t->nowns + 1));
            t->owns[t->nowns++] = xstrndup(v + a, b - a);
        }
        i = j + 1;
    }
}

/* An OWNS: path without its "./" in front and its "/" behind: "" is the whole project */
static char *owns_norm(const char *p) {
    while (p[0] == '.' && p[1] == '/') p += 2;
    size_t l = strlen(p);
    while (l && p[l - 1] == '/') l--;
    if (l == 1 && p[0] == '.') l = 0;
    return xstrndup(p, l);
}

/* Two OWNS: paths overlap when they are the same file, or one is a directory (a prefix up to a '/') holding the other.
 * The whole project ("." or "./") overlaps everything. */
bool owns_overlap_one(const char *a, const char *b) {
    char *x = owns_norm(a), *y = owns_norm(b);
    bool hit = false;
    if (!x[0] || !y[0]) hit = true;
    else {
        size_t lx = strlen(x), ly = strlen(y);
        if (lx > ly) { char *t = x; x = y; y = t; size_t tl = lx; lx = ly; ly = tl; }   /* x is the shorter */
        hit = !strcmp(x, y) || (!strncmp(x, y, lx) && y[lx] == '/');
    }
    free(x); free(y);
    return hit;
}

bool owns_overlap(char **a, int na, char **b, int nb) {
    for (int i = 0; i < na; i++)
        for (int j = 0; j < nb; j++)
            if (owns_overlap_one(a[i], b[j])) return true;
    return false;
}

int orch_parse_plan(const char *text, orch_task **tasks) {
    return orch_parse_plan_ex(text, tasks, NULL);
}

int orch_parse_plan_ex(const char *text, orch_task **tasks, char **contract) {
    *tasks = NULL;
    if (contract) *contract = NULL;
    int n = 0; bool in_contract = false;   /* in_contract: the CONTRACT: block before the first task */
    int num[ORCH_MAX_TASKS + 1] = { 0 };                 /* the number the plan gave each task */
    int dep[ORCH_MAX_TASKS + 1][ORCH_MAX_TASKS], ndep[ORCH_MAX_TASKS + 1]; bool said[ORCH_MAX_TASKS + 1];
    memset(ndep, 0, sizeof ndep); memset(said, 0, sizeof said);
    sbuf body, csb; sb_init(&body); sb_init(&csb);
    for (const char *p = text ? text : ""; *p; ) {
        size_t len = strcspn(p, "\n"), tl = 0;
        const char *title = plan_header(p, len, &tl);
        bool none; const char *v = NULL; size_t vl = 0;
        if (title) {
            in_contract = false;
            if (n) { (*tasks)[n - 1].body = xstrdup(body.data ? body.data : ""); trim((*tasks)[n - 1].body); }
            body.len = 0; if (body.data) body.data[0] = 0;
            if (n == ORCH_MAX_TASKS) { n++; break; }   /* (counted to say so, never stored) */
            *tasks = xrealloc(*tasks, sizeof **tasks * (size_t)(n + 1));
            const char *d = p; while (d < title && !isdigit((unsigned char)*d)) d++;
            num[n] = atoi(d);
            (*tasks)[n++] = (orch_task){ .title = xstrndup(title, tl) };
        } else if (n && plan_after(p, len, dep[n - 1], &ndep[n - 1], &none)) said[n - 1] = true;   /* (not part of the instructions) */
        else if (n && plan_field(p, len, "role", &v, &vl)) {
            free((*tasks)[n - 1].role);
            (*tasks)[n - 1].role = vl ? xstrndup(v, vl) : NULL;
        } else if (n && plan_field(p, len, "owns", &v, &vl)) plan_owns(&(*tasks)[n - 1], v, vl);
        else if (n && plan_field(p, len, "layer", &v, &vl)) {
            int lv = 0;
            for (size_t k = 0; k < vl && k < 4 && isdigit((unsigned char)v[k]); k++) lv = lv * 10 + (v[k] - '0');
            if (lv > 0) (*tasks)[n - 1].layer = lv;
        }
        else if (!n && plan_field(p, len, "contract", &v, &vl)) {
            in_contract = true;
            if (vl) { sb_append(&csb, v, vl); sb_putc(&csb, '\n'); }
        } else if (!n && in_contract) { sb_append(&csb, p, len); sb_putc(&csb, '\n'); }
        else if (n) { sb_append(&body, p, len); sb_putc(&body, '\n'); }
        p += len; if (*p == '\n') p++;
    }
    if (n > ORCH_MAX_TASKS) n = ORCH_MAX_TASKS;
    else if (n) { (*tasks)[n - 1].body = xstrdup(body.data ? body.data : ""); trim((*tasks)[n - 1].body); }
    sb_free(&body);
    if (contract && csb.len) {
        *contract = xstrdup(csb.data);
        trim(*contract);
        if (!(*contract)[0]) { free(*contract); *contract = NULL; }
    }
    sb_free(&csb);
    /* a header with nothing to it — no title and no instructions — is not a task */
    int keep = 0, at[ORCH_MAX_TASKS];   /* at[i]: where task i ended up, -1 = dropped */
    for (int i = 0; i < n; i++) {
        if (!(*tasks)[i].body) (*tasks)[i].body = xstrdup("");
        if (!(*tasks)[i].title[0] && !(*tasks)[i].body[0]) {
            free((*tasks)[i].title); free((*tasks)[i].body); free((*tasks)[i].role);
            for (int k = 0; k < (*tasks)[i].nowns; k++) free((*tasks)[i].owns[k]);
            free((*tasks)[i].owns);
            at[i] = -1; continue;
        }
        at[i] = keep; (*tasks)[keep++] = (*tasks)[i];
    }
    /* layers (/plan): a task with none is in the layer of the one before it, the first in layer 1; a layer never goes back */
    int lay = 1;
    for (int k = 0; k < keep; k++) { if ((*tasks)[k].layer > lay) lay = (*tasks)[k].layer; (*tasks)[k].layer = lay; }
    /* what each waits for: the tasks its AFTER line names — earlier ones only, so nothing can wait
     * in a circle — or, having none, the task before it: a plan that says nothing runs in order */
    for (int i = 0; i < n; i++) {
        if (at[i] < 0) continue;
        unsigned after = 0;
        if (!said[i]) { for (int j = i - 1; j >= 0; j--) if (at[j] >= 0) { after = 1u << at[j]; break; } }
        else for (int k = 0; k < ndep[i]; k++) for (int j = 0; j < i; j++) if (at[j] >= 0 && num[j] == dep[i][k]) after |= 1u << at[j];
        (*tasks)[at[i]].after = after;
    }
    if (!keep) { free(*tasks); *tasks = NULL; }
    return keep;
}

/* ---------- /orchestrate: the workflow file ---------- */
static const struct { const char *name, *alias[4]; } WF_NAMES[WF_SLOTS] = {
    [WF_OWNER]          = { "owner",          { "product-owner", "po", "product_owner", NULL } },
    [WF_CODER]          = { "coder",          { "code", "developer", "dev", NULL } },
    [WF_TESTS]          = { "tests",          { "test", "tester", "test-writer", NULL } },
    [WF_QA]             = { "qa",             { "quality", "quality-assurance", NULL } },
    [WF_CODE_REVIEW]    = { "code-review",    { "code-reviewer", "review", "reviewer", "code_review" } },
    [WF_PRODUCT_REVIEW] = { "product-review", { "product-reviewer", "product_review", NULL } },
    [WF_UX_REVIEW]      = { "ux-review",      { "ux-reviewer", "ux", "ux_review", NULL } },
};
const char *workflow_slot_name(int slot) { return slot >= 0 && slot < WF_SLOTS ? WF_NAMES[slot].name : "?"; }

static int workflow_slot_of(const char *k, size_t kl) {
    for (int i = 0; i < WF_SLOTS; i++) {
        if (strlen(WF_NAMES[i].name) == kl && !strncasecmp(k, WF_NAMES[i].name, kl)) return i;
        for (int a = 0; a < 4 && WF_NAMES[i].alias[a]; a++)
            if (strlen(WF_NAMES[i].alias[a]) == kl && !strncasecmp(k, WF_NAMES[i].alias[a], kl)) return i;
    }
    return -1;
}

int workflow_parse(const char *text, workflow *wf) {
    memset(wf, 0, sizeof *wf);
    int n = 0; size_t ul = 0; bool fm = false, first = true;
    for (const char *p = text ? text : ""; *p; ) {
        size_t len = strcspn(p, "\n");
        const char *l = p, *e = p + len;
        p += len; if (*p == '\n') p++;
        while (l < e && (*l == ' ' || *l == '\t' || *l == '-' || *l == '*' || *l == '>')) l++;
        while (e > l && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) e--;
        if (first && e - l >= 3 && !strncmp(l, "---", 3)) { fm = true; first = false; continue; }   /* a frontmatter's fences are no slot */
        first = false;
        if (l == e || *l == '#' || (fm && !memchr(l, ':', (size_t)(e - l)))) continue;
        const char *colon = memchr(l, ':', (size_t)(e - l));
        if (!colon) continue;
        const char *k = l, *ke = colon;
        while (ke > k && (ke[-1] == ' ' || ke[-1] == '*' || ke[-1] == '`' || ke[-1] == '_')) ke--;
        while (k < ke && (*k == '*' || *k == '`' || *k == '_')) k++;
        const char *v = colon + 1;
        while (v < e && (*v == ' ' || *v == '\t' || *v == '`' || *v == '*')) v++;
        const char *ve = e;
        while (ve > v && (ve[-1] == ' ' || ve[-1] == '`' || ve[-1] == '*')) ve--;
        int slot = workflow_slot_of(k, (size_t)(ke - k));
        if (slot < 0) {   /* name, description and the like: a workflow file may carry them; only a name that looks like a slot is reported */
            size_t kl = (size_t)(ke - k);
            bool word = kl > 0 && kl < 24;
            for (size_t i = 0; i < kl && word; i++) if (!isalnum((unsigned char)k[i]) && k[i] != '-' && k[i] != '_') word = false;
            if (word && strncasecmp(k, "name", kl) && strncasecmp(k, "description", kl)) {
                size_t sep = ul ? 2 : 0;   /* ", " between names; a name that does not fit whole is left out */
                if (ul + sep + kl < sizeof wf->unknown) {   /* (the NUL fits: the sum is below the size) */
                    if (sep) { memcpy(wf->unknown + ul, ", ", 2); ul += 2; }
                    memcpy(wf->unknown + ul, k, kl); ul += kl;
                    wf->unknown[ul] = 0;
                }
            }
            continue;
        }
        char *val = xstrndup(v, (size_t)(ve - v)), *model = NULL;
        char *on = strstr(val, " on ");   /* "skill on MODEL" */
        if (on) { *on = 0; char *m = on + 4; while (*m == ' ') m++; if (*m) model = xstrdup(m); trim(val); if (model) trim(model); }
        const char *none = "-", *deflt = "default";
        wf_slot *s = &wf->slot[slot];
        free(s->skill); free(s->model);
        s->skill = NULL; s->model = model;
        if (!strcasecmp(val, "none") || !strcasecmp(val, "off") || !strcmp(val, none)) { s->set = false; free(s->model); s->model = NULL; }   /* "qa: none" skips a slot */
        else { s->set = true; if (*val && strcasecmp(val, deflt)) s->skill = xstrdup(val); }
        free(val);
    }
    for (int i = 0; i < WF_SLOTS; i++) n += wf->slot[i].set;
    return n;
}

void workflow_free(workflow *wf) {
    for (int i = 0; i < WF_SLOTS; i++) { free(wf->slot[i].skill); free(wf->slot[i].model); }
    memset(wf, 0, sizeof *wf);
}

char *workflow_find(const char *name) {
    char rel[600], *cands[2];
    if (name && *name) {
        for (const char *c = name; *c; c++) if (!isalnum((unsigned char)*c) && *c != '-' && *c != '_' && *c != '.') return NULL;   /* a name, not a path */
        if (name[0] == '.') return NULL;
        snprintf(rel, sizeof rel, ".agents/workflows/%s.md", name); cands[0] = xstrdup(rel);
        snprintf(rel, sizeof rel, "~/.agents/workflows/%s.md", name); cands[1] = expand_home(rel);
    } else { cands[0] = xstrdup(".agents/workflow.md"); cands[1] = expand_home("~/.agents/workflow.md"); }
    char *hit = NULL;
    for (int i = 0; i < 2; i++) { if (!hit && cands[i] && is_file(cands[i])) hit = cands[i]; else free(cands[i]); }
    return hit;
}

/* "VERDICT: PASS" or "VERDICT: FAIL why" on a line of its own, the last one of the report (a report may quote the rule first) */
int qa_verdict(const char *report, char *why, size_t n) {
    int v = -1;
    if (why && n) why[0] = 0;
    for (const char *p = report ? report : ""; *p; ) {
        size_t len = strcspn(p, "\n");
        const char *val; size_t vl;
        if (plan_field(p, len, "verdict", &val, &vl)) {
            if (vl >= 4 && !strncasecmp(val, "pass", 4)) { v = 1; if (why && n) why[0] = 0; }
            else if (vl >= 4 && !strncasecmp(val, "fail", 4)) {
                v = 0;
                if (why && n) {
                    const char *w = val + 4; size_t wl = vl - 4;
                    while (wl && (*w == ' ' || *w == ':' || *w == '-' || *w == '.')) { w++; wl--; }
                    snprintf(why, n, "%.*s", (int)(wl < n - 1 ? wl : n - 1), w);
                }
            }
        }
        p += len; if (*p == '\n') p++;
    }
    return v;
}

void orch_tasks_free(orch_task *t, int n) {
    for (int i = 0; i < n; i++) {
        free(t[i].title); free(t[i].body); free(t[i].role);
        for (int k = 0; k < t[i].nowns; k++) free(t[i].owns[k]);
        free(t[i].owns);
    }
    free(t);
}

/* ---------- /goal: the pure half (see common.h) ---------- */
static const char *goal_skip_space(const char *p) { while (*p == ' ' || *p == '\t') p++; return p; }

bool goal_parse(const char *arg, goal_spec *g, char *err, size_t errn) {
    memset(g, 0, sizeof *g);
    g->rounds = 3; g->cands = ORCH_WORKERS_DEFAULT;
    const char *p = goal_skip_space(arg);
    if (!*p) { snprintf(err, errn, "no metric command"); return false; }
    sbuf m; sb_init(&m);
    if (*p == '"' || *p == '\'') {
        char q = *p++;
        const char *e = strchr(p, q);
        if (!e) { sb_free(&m); snprintf(err, errn, "the metric command has no closing %c", q); return false; }
        sb_append(&m, p, (size_t)(e - p)); p = e + 1;
    } else {
        const char *e = p; while (*e && *e != ' ' && *e != '\t') e++;
        sb_append(&m, p, (size_t)(e - p)); p = e;
    }
    if (!m.len) { sb_free(&m); snprintf(err, errn, "no metric command"); return false; }
    g->metric = sb_detach(&m);
    for (;;) {   /* options, in any order, before the task */
        p = goal_skip_space(p);
        const char *e = p; while (*e && *e != ' ' && *e != '\t') e++;
        size_t n = (size_t)(e - p);
        if (n == 3 && !strncmp(p, "min", 3)) { g->lower = true; p = e; continue; }
        if (n == 3 && !strncmp(p, "max", 3)) { g->lower = false; p = e; continue; }
        if (n == 2 && !strncmp(p, "-m", 2)) {
            const char *v = goal_skip_space(e), *ve = v;
            while (*ve && *ve != ' ' && *ve != '\t') ve++;
            if (ve == v) { snprintf(err, errn, "-m needs a list of models, a,b,c"); goal_spec_free(g); return false; }
            int cnt = 1; for (const char *c = v; c < ve; c++) if (*c == ',') cnt++;
            if (cnt > ORCH_WORKERS_MAX) { snprintf(err, errn, "-m: at most %d models", ORCH_WORKERS_MAX); goal_spec_free(g); return false; }
            char **list = xmalloc(sizeof *list * (size_t)cnt); int k = 0;
            for (const char *c = v; c <= ve; ) {
                const char *comma = c; while (comma < ve && *comma != ',') comma++;
                if (comma == c) { for (int j = 0; j < k; j++) free(list[j]); free(list); snprintf(err, errn, "-m: an empty model name in the list"); goal_spec_free(g); return false; }
                list[k] = xmalloc((size_t)(comma - c) + 1); memcpy(list[k], c, (size_t)(comma - c)); list[k][comma - c] = 0; k++;
                c = comma + 1;
                if (comma == ve) break;
            }
            for (int j = 0; j < g->nmodels; j++) free(g->models[j]);
            free(g->models);
            g->models = list; g->nmodels = k;
            p = ve; continue;
        }
        if (n == 2 && (!strncmp(p, "-n", 2) || !strncmp(p, "-k", 2))) {
            bool rounds = p[1] == 'n';
            const char *v = goal_skip_space(e);
            char *end; long k = strtol(v, &end, 10);
            if (end == v || (*end && *end != ' ' && *end != '\t')) { snprintf(err, errn, "%.2s needs a number", rounds ? "-n" : "-k"); goal_spec_free(g); return false; }
            if (rounds && (k < 1 || k > GOAL_ROUNDS_MAX)) { snprintf(err, errn, "-n: 1 to %d rounds", GOAL_ROUNDS_MAX); goal_spec_free(g); return false; }
            if (!rounds && (k < 2 || k > ORCH_WORKERS_MAX)) { snprintf(err, errn, "-k: 2 to %d candidates (one candidate has nothing to fight)", ORCH_WORKERS_MAX); goal_spec_free(g); return false; }
            if (rounds) g->rounds = (int)k; else g->cands = (int)k;
            p = end; continue;
        }
        break;
    }
    p = goal_skip_space(p);
    while (*p == '\n' || *p == '\r') p++;
    size_t tl = strlen(p);
    while (tl && (p[tl - 1] == ' ' || p[tl - 1] == '\t' || p[tl - 1] == '\n' || p[tl - 1] == '\r')) tl--;
    if (!tl) { snprintf(err, errn, "no goal: say what to reach after the options"); goal_spec_free(g); return false; }
    g->task = xmalloc(tl + 1); memcpy(g->task, p, tl); g->task[tl] = 0;
    return true;
}

void goal_spec_free(goal_spec *g) {
    free(g->metric); free(g->task);
    for (int i = 0; i < g->nmodels; i++) free(g->models[i]);
    free(g->models);
    memset(g, 0, sizeof *g);
}

bool goal_number(const char *out, double *v) {
    if (!out) return false;
    size_t n = strlen(out);
    while (n && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ' || out[n - 1] == '\t')) n--;
    size_t start = n;
    while (start > 0 && out[start - 1] != '\n') start--;   /* the last line */
    while (start < n && (out[start] == ' ' || out[start] == '\t')) start++;
    if (start >= n) return false;
    char line[64];
    if (n - start >= sizeof line) return false;
    memcpy(line, out + start, n - start); line[n - start] = 0;
    char *end; double d = strtod(line, &end);
    while (*end == ' ' || *end == '\t') end++;
    if (*end || end == line || d != d || d - d != 0) return false;   /* nothing after the number; not nan, not inf */
    *v = d;
    return true;
}

bool goal_better(double v, double best, bool lower) { return lower ? v < best : v > best; }

int goal_verdict(const char *report, char *why, size_t n) {
    int found = GOAL_NONE;
    if (why && n) why[0] = 0;
    if (!report) return GOAL_NONE;
    for (const char *line = report; *line; ) {
        const char *e = strchr(line, '\n'); size_t len = e ? (size_t)(e - line) : strlen(line);
        const char *p = line;
        while (p < line + len && (*p == ' ' || *p == '\t' || *p == '*' || *p == '`' || *p == '#')) p++;
        if (line + len - p >= 5 && !strncasecmp(p, "GOAL:", 5)) {
            p = goal_skip_space(p + 5);
            if (line + len - p >= 7 && !strncasecmp(p, "REACHED", 7)) { found = GOAL_REACHED; if (why && n) why[0] = 0; }
            else if (line + len - p >= 10 && !strncasecmp(p, "IMPOSSIBLE", 10)) {
                found = GOAL_IMPOSSIBLE;
                if (why && n) {
                    const char *r = goal_skip_space(p + 10);
                    while (r < line + len && (*r == ':' || *r == '-' || *r == '*' || *r == ' ')) r++;
                    const char *re = line + len;
                    while (re > r && (re[-1] == '*' || re[-1] == '`' || re[-1] == ' ' || re[-1] == '\r')) re--;
                    size_t k = (size_t)(re - r); if (k >= n) k = n - 1;
                    memcpy(why, r, k); why[k] = 0;
                }
            }
        }
        if (!e) break;
        line = e + 1;
    }
    return found;
}

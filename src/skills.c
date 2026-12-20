/* Skills: reusable instruction files (SKILL.md with a small YAML-ish
 * frontmatter), invoked as /name [args] from the prompt. Looked up in
 *   ./.corbienest/skills/<name>/SKILL.md   ./.corbienest/skills/<name>.md
 *   ./.corbienest/commands/<name>.md       ./.claude/commands/<name>.md   ~/.claude/commands/<name>.md
 *   ./.agents/skills/<name>/SKILL.md     (the cross-client convention of the Agent Skills standard, agentskills.io)
 *   ./.claude/skills/<name>/SKILL.md     (Claude Code layout, for sharing)
 *   $XDG_CONFIG_HOME/corbienest/skills/<name>/SKILL.md   (and <name>.md)
 *   ~/.agents/skills/<name>/SKILL.md     (the same convention, for every project)
 *   the bundled skills: $(PREFIX)/share/corbienest/skills (make install) and the checkout's skills/ (the build)
 *   ~/.claude/skills/<name>/SKILL.md     (Claude Code's own, read last: every other place wins over it)
 * Project skills shadow user skills, and user skills shadow the bundled ones, of the same name. The bundled
 * skills are read only: nothing is copied into the user's configuration, so an upgrade refreshes them. */
#define _GNU_SOURCE
#include "common.h"
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

static skill_t *g_skills = NULL;
static int g_nskills = 0, g_cap = 0;

static void skill_free(skill_t *s) { free(s->name); free(s->desc); free(s->path); free(s->dir); free(s->body); free(s->model); }

static void skills_clear(void) {
    for (int i = 0; i < g_nskills; i++) skill_free(&g_skills[i]);
    g_nskills = 0;
}

static char *trim_dup(const char *s, size_t n, bool strip_quotes) {
    while (n && (*s == ' ' || *s == '\t' || *s == '\r')) { s++; n--; }
    while (n && (s[n-1] == ' ' || s[n-1] == '\t' || s[n-1] == '\r' || s[n-1] == '\n')) n--;
    /* strip matching quotes when asked */
    if (strip_quotes && n >= 2 && ((s[0] == '"' && s[n-1] == '"') || (s[0] == '\'' && s[n-1] == '\''))) { s++; n -= 2; }
    return xstrndup(s, n);
}

/* Shared frontmatter parser: "---\nkey: value\n---\nbody".
 * Missing or malformed opening fence => whole file is body. Returns malloc'd body. */
char *frontmatter_parse(const char *text, bool strip_quotes, frontmatter_kv_fn on_kv, void *ctx) {
    const char *p = text ? text : "";
    if (strncmp(p, "---", 3) != 0) return xstrdup(p);
    p += 3;
    while (*p == ' ' || *p == '\t' || *p == '\r') p++;
    if (*p != '\n') return xstrdup(text ? text : "");
    p++;
    for (;;) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        /* closing fence must be exactly "---" (optional trailing blanks / CR) */
        if (n >= 3 && !strncmp(p, "---", 3)) {
            size_t j = 3;
            while (j < n && (p[j] == ' ' || p[j] == '\t' || p[j] == '\r')) j++;
            if (j == n) { p = e ? e + 1 : p + n; break; }
        }
        const char *colon = memchr(p, ':', n);
        if (colon && on_kv) {
            size_t kl = (size_t)(colon - p);
            char *k = trim_dup(p, kl, false);
            char *v = trim_dup(colon + 1, n - kl - 1, strip_quotes);
            on_kv(k, v, ctx);
            free(k); free(v);
        }
        if (!e) { p += n; break; }
        p = e + 1;
    }
    while (*p == '\n' || *p == '\r') p++;
    return xstrdup(p);
}

typedef struct { char *name, *desc, *model; } skill_fm_ctx;
static void skill_fm_kv(const char *k, const char *v, void *ud) {
    skill_fm_ctx *c = ud;
    if (!strcmp(k, "name")) { free(c->name); c->name = xstrdup(v); }
    else if (!strcmp(k, "description")) { free(c->desc); c->desc = xstrdup(v); }
    else if (!strcmp(k, "model") && v && *v) { free(c->model); c->model = xstrdup(v); }
}

/* Parse "---\nkey: value\n---\nbody". Missing frontmatter => whole file is body. */
static void parse_skill(const char *text, char **name, char **desc, char **body, char **model) {
    skill_fm_ctx c = { NULL, NULL, NULL };
    *body = frontmatter_parse(text, true, skill_fm_kv, &c);
    *name = c.name; *desc = c.desc; *model = c.model;
}

static bool valid_name(const char *n) {
    if (!n || !*n || strlen(n) > 64) return false;
    if (n[0] == '.') return false;   /* rejects ".", "..", and hidden names */
    for (const char *c = n; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '-' || *c == '_' || *c == '.')) return false;
    return true;
}

static void add_skill(const char *path, const char *dir, const char *fallback_name, const char *source) {
    size_t n; char *d = read_whole_file(path, &n, 256 * 1024);
    if (!d) return;
    char *name, *desc, *body, *model;
    parse_skill(d, &name, &desc, &body, &model);
    free(d);
    if (!name || !*name) { free(name); name = xstrdup(fallback_name); }
    if (!valid_name(name)) { free(name); free(desc); free(body); free(model); return; }
    for (int i = 0; i < g_nskills; i++)   /* first hit wins (project before user) */
        if (!strcmp(g_skills[i].name, name)) { free(name); free(desc); free(body); free(model); return; }
    char *dfx = desc ? utf8_fix(desc) : xstrdup(""); free(desc);
    char *bfx = utf8_fix(body ? body : ""); free(body);
    if (g_nskills == g_cap) { g_cap = g_cap ? g_cap * 2 : 16; g_skills = xrealloc(g_skills, sizeof(skill_t) * (size_t)g_cap); }
    skill_t *s = &g_skills[g_nskills++];
    s->name = name; s->desc = dfx; s->path = xstrdup(path); s->dir = xstrdup(dir); s->body = bfx; s->model = model; s->source = source;
}

static int cmp_name(const void *a, const void *b) { return strcmp(*(char* const*)a, *(char* const*)b); }

static void scan_dir(const char *root, const char *source) {
    DIR *dp = opendir(root);
    if (!dp) return;
    char **names = NULL; int n = 0, cap = 0;
    struct dirent *de;
    while ((de = readdir(dp))) {
        if (de->d_name[0] == '.') continue;
        if (n == cap) { cap = cap ? cap * 2 : 32; names = xrealloc(names, sizeof(char*) * (size_t)cap); }
        names[n++] = xstrdup(de->d_name);
    }
    closedir(dp);
    qsort(names, (size_t)n, sizeof(char*), cmp_name);
    for (int i = 0; i < n; i++) {
        char sub[2048], file[2100];
        int sn = snprintf(sub, sizeof sub, "%s/%s", root, names[i]);
        if (sn > 0 && (size_t)sn < sizeof sub) {
            if (is_dir(sub)) {
                int fn = snprintf(file, sizeof file, "%s/SKILL.md", sub);
                if (fn > 0 && (size_t)fn < sizeof file && is_file(file)) add_skill(file, sub, names[i], source);
            } else {
                size_t l = strlen(names[i]);
                if (l > 3 && !strcmp(names[i] + l - 3, ".md")) {
                    char *base = xstrndup(names[i], l - 3);
                    add_skill(sub, root, base, source);
                    free(base);
                }
            }
        }
        free(names[i]);
    }
    free(names);
}

int skills_load(void) {
    skills_clear();
    scan_dir(".corbienest/skills", "project");
    scan_dir(".corbienest/commands", "project");   /* Claude-Code-style flat NAME.md custom commands */
    scan_dir(".agents/skills", "project");          /* the Agent Skills standard's cross-client folder: after our own, before Claude Code's */
    scan_dir(".claude/skills", "project");
    scan_dir(".claude/commands", "project");
    char user[1200]; snprintf(user, sizeof user, "%s/skills", config_dir());
    scan_dir(user, "user");
    snprintf(user, sizeof user, "%s/commands", config_dir());
    scan_dir(user, "user");
    char *ag = expand_home("~/.agents/skills"); scan_dir(ag, "user"); free(ag);   /* the same convention, for every project */
    char *home = expand_home("~/.claude/commands"); scan_dir(home, "user"); free(home);
#ifdef BUNDLED_SKILLS_DIR
    scan_dir(BUNDLED_SKILLS_DIR, "bundled");   /* last: a user's or a project's skill of the same name wins */
#endif
#ifdef BUNDLED_SKILLS_SRC
    scan_dir(BUNDLED_SKILLS_SRC, "bundled");   /* the checkout's own: the same names as the installed ones are not added twice */
#endif
    char *cc = expand_home("~/.claude/skills"); scan_dir(cc, "user"); free(cc);   /* Claude Code's, as they are: last, so a skill of ours of the same name wins (its synced/ folder holds no SKILL.md at this level, so the Claude app's skills do not show) */
    return g_nskills;
}

int skills_count(void) { return g_nskills; }
const skill_t *skill_get(int i) { return i >= 0 && i < g_nskills ? &g_skills[i] : NULL; }
const skill_t *skill_find(const char *name) {
    if (!name) return NULL;
    if (*name == '/') name++;
    for (int i = 0; i < g_nskills; i++) if (!strcmp(g_skills[i].name, name)) return &g_skills[i];
    return NULL;
}

/* Neutralize closing/opening <skill> wrapper tags inside untrusted skill body or arguments. */
static void sb_put_skill_text(sbuf *b, const char *s, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '<') {
            if (i + 7 <= len && !strncasecmp(s + i, "</skill", 7)) {
                char c = i + 7 < len ? s[i + 7] : 0;
                if (!c || c == '>' || c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '/') {
                    sb_puts(b, "&lt;");
                    continue;
                }
            }
            if (i + 6 <= len && !strncasecmp(s + i, "<skill", 6)) {
                char c = i + 6 < len ? s[i + 6] : 0;
                if (!c || c == '>' || c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '/') {
                    sb_puts(b, "&lt;");
                    continue;
                }
            }
        }
        sb_putc(b, s[i]);
    }
}

/* Build the message sent to the model when the user runs /name args. */
char *skill_expand(const skill_t *s, const char *args) {
    sbuf b; sb_init(&b);
    sb_puts(&b, "<skill name=\""); sb_put_xml_attr(&b, s->name);
    sb_puts(&b, "\" path=\""); sb_put_xml_attr(&b, s->path);
    sb_puts(&b, "\">\n");
    const char *body = s->body ? s->body : "", *m;
    const char *arg_s = args && *args ? args : "";
    bool subst = false;
    /* Assemble the expanded body before neutralizing tags so a split "</ski" + "$ARGUMENTS"="ll>" cannot slip past. */
    sbuf raw; sb_init(&raw);
    while ((m = strstr(body, "$ARGUMENTS"))) {
        sb_append(&raw, body, (size_t)(m - body));
        sb_puts(&raw, arg_s);
        body = m + strlen("$ARGUMENTS");
        subst = true;
    }
    sb_puts(&raw, body);
    sb_put_skill_text(&b, raw.data ? raw.data : "", raw.len);
    sb_free(&raw);
    if (b.len && b.data[b.len-1] != '\n') sb_putc(&b, '\n');
    if (!subst && *arg_s) { sb_puts(&b, "\nArguments: "); sb_put_skill_text(&b, arg_s, strlen(arg_s)); sb_putc(&b, '\n'); }
    sb_puts(&b, "</skill>\n(Supporting files for this skill, if any, are in ");
    sb_put_skill_text(&b, s->dir ? s->dir : "", s->dir ? strlen(s->dir) : 0);
    sb_puts(&b, " — read them with read_file or run them with bash as the skill instructs.)");
    return sb_detach(&b);
}

/* Short listing for the system prompt, or NULL if there are no skills. */
char *skills_prompt_section(void) {
    if (!g_nskills) return NULL;
    sbuf b; sb_init(&b);
    sb_puts(&b, "\n# Skills\nSkills are reusable instruction files (SKILL.md). The user runs one with /name; "
                "if a task clearly matches a skill's description you may also read its SKILL.md with read_file and follow it. Available:\n");
    for (int i = 0; i < g_nskills; i++)
        sb_printf(&b, "- /%s — %s (%s)\n", g_skills[i].name, *g_skills[i].desc ? g_skills[i].desc : "no description", g_skills[i].path);
    sb_puts(&b, "When asked to create or extend a skill: put it in .agents/skills/<name>/SKILL.md (frontmatter with name + description, then the instructions; "
                "$ARGUMENTS is replaced by the user's arguments). Helper programs that a skill needs must be written in C (compiled with cc/make); "
                "use Rust only when third-party libraries are genuinely required; Python is a last resort only.\n");
    return sb_detach(&b);
}

/* Scaffold .agents/skills/<name>/SKILL.md; returns 0 ok, -1 error (errno) , 1 exists */
int skill_scaffold(const char *name, char *path_out, size_t n) {
    if (!valid_name(name)) { errno = EINVAL; return -1; }
    char dir[1024]; snprintf(dir, sizeof dir, ".agents/skills/%s", name);
    snprintf(path_out, n, "%s/SKILL.md", dir);
    if (is_file(path_out)) return 1;
    if (mkdir_p(dir) != 0) return -1;
    sbuf b; sb_init(&b);
    sb_printf(&b,
        "---\n"
        "name: %s\n"
        "description: One line saying when this skill applies (the model and /skills show this).\n"
        "---\n"
        "\n"
        "Instructions for the model go here. Be concrete: which files to look at, which\n"
        "commands to run, what the result should look like.\n"
        "\n"
        "Arguments given on the command line (/%s foo bar) replace $ARGUMENTS below:\n"
        "\n"
        "Task: $ARGUMENTS\n"
        "\n"
        "<!-- Helper programs for this skill live next to this file. Write them in C\n"
        "     (build with cc / a Makefile in this directory); reach for Rust only when a\n"
        "     third-party library is really needed, and Python only as a last resort. -->\n",
        name, name);
    int rc = write_whole_file(path_out, b.data, b.len);
    sb_free(&b);
    return rc == 0 ? 0 : -1;
}

/* ---------- moving the skills and agents of .corbienest into .agents ----------
 * Only the skills/ and agents/ folders move: memory.md (rewritten by the program itself), commands/, hooks and the
 * rest of the config directory stay where they are, so .corbienest is removed only when nothing is left in it.
 * Nothing is overwritten, nothing is copied, nothing is removed that is not empty. */
#include <fcntl.h>
#include <limits.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif
#endif

static int open_dir_create_nofollow(const char *path) {
    char buf[1100];
    int bn = snprintf(buf, sizeof buf, "%s", path);
    if (bn <= 0 || (size_t)bn >= sizeof buf) return -1;
    size_t len = (size_t)bn;
    while (len > 1 && buf[len - 1] == '/') buf[--len] = 0;
    if (len == 1 && buf[0] == '/')
        return open("/", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

    /* Walk backwards stripping trailing components only while ENOENT.
     * Refuse a symlink at the immediate parent (ncomps == 0), while allowing symlinked
     * ancestors above it (e.g. $HOME on NFS or /tmp on macOS) when creating missing children. */
    const char *comps[64];
    int ncomps = 0;
    int fd = -1;
    for (;;) {
        if (!strchr(buf, '/')) {
            if (ncomps >= 64) return -1;
            comps[ncomps++] = buf;
            fd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            break;
        }
        int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | (ncomps == 0 ? O_NOFOLLOW : 0);
        fd = open(buf, flags);
        if (fd >= 0) break;
        if (errno != ENOENT) return -1;
        char *sl = strrchr(buf, '/');
        if (!sl) return -1;
        if (sl == buf) {
            if (buf[1]) {
                if (ncomps >= 64) return -1;
                comps[ncomps++] = buf + 1;
            }
            fd = open("/", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            break;
        }
        *sl = 0;
        if (sl[1]) {
            if (ncomps >= 64) return -1;
            comps[ncomps++] = sl + 1;
        }
        while (sl > buf + 1 && sl[-1] == '/') *--sl = 0;
    }
    if (fd < 0) return -1;
    for (int i = ncomps - 1; i >= 0; i--) {
        if (mkdirat(fd, comps[i], 0755) != 0 && errno != EEXIST) { close(fd); return -1; }
        int nfd = openat(fd, comps[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        close(fd);
        if (nfd < 0) return -1;
        fd = nfd;
    }
    return fd;
}
/* Open (creating if missing) clean_to without following symlinks in either its parent or final component. */
static int open_dest_dir_nofollow(const char *clean_to) {
    if (!strcmp(clean_to, "/"))
        return open("/", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    char parent[1100];
    int pn = snprintf(parent, sizeof parent, "%s", clean_to);
    if (pn <= 0 || (size_t)pn >= sizeof parent) return -1;
    char *sl = strrchr(parent, '/');
    const char *base;
    int pfd;
    if (!sl) {
        base = clean_to;
        pfd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    } else {
        base = sl + 1;
        if (sl == parent) parent[1] = 0;
        else {
            *sl = 0;
            while (sl > parent + 1 && sl[-1] == '/') *--sl = 0;
        }
        pfd = open_dir_create_nofollow(parent);
    }
    if (pfd < 0) return -1;
    if (mkdirat(pfd, base, 0755) != 0 && errno != EEXIST) { close(pfd); return -1; }
    int dfd = openat(pfd, base, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    close(pfd);
    return dfd;
}
static int rename_noreplace_at(int sfd, const char *sname, int dfd, const char *dname) {
#if defined(__linux__) && defined(SYS_renameat2)
    int rc = (int)syscall(SYS_renameat2, sfd, sname, dfd, dname, (unsigned int)RENAME_NOREPLACE);
    if (rc == 0) return 0;
    if (errno != ENOSYS && errno != EINVAL && errno != EPERM) return -1;
#elif defined(__APPLE__)
    int rc = renameatx_np(sfd, sname, dfd, dname, RENAME_EXCL);
    if (rc == 0) return 0;
    if (errno != ENOTSUP && errno != EINVAL) return -1;
#endif
    /* Atomic no-replace fallback for filesystems without renameat2/renameatx_np:
     * hard-link regular files/symlinks; for directories (linkat -> EPERM/EISDIR),
     * reserve the destination name with mkdirat and rename over that empty dir. */
    if (linkat(sfd, sname, dfd, dname, 0) == 0) {
        if (unlinkat(sfd, sname, 0) != 0 && errno != ENOENT) {
            int saved = errno;
            unlinkat(dfd, dname, 0);
            errno = saved;
            return -1;
        }
        return 0;
    }
    if (errno == EEXIST) return -1;
    if (errno == EPERM || errno == EISDIR) {
        if (mkdirat(dfd, dname, 0700) != 0) return -1;   /* EEXIST -> clash */
        if (renameat(sfd, sname, dfd, dname) == 0) return 0;
        int saved = errno;
        unlinkat(dfd, dname, AT_REMOVEDIR);
        errno = saved;
        return -1;
    }
    return -1;
}
int dir_entries(const char *dir) {
    if (!dir || !*dir) return -1;
    char clean[1100];
    int cn = snprintf(clean, sizeof clean, "%s", dir);
    if (cn <= 0 || (size_t)cn >= sizeof clean) return -1;
    size_t cl = (size_t)cn;
    while (cl > 1 && clean[cl - 1] == '/') clean[--cl] = 0;   /* trailing slash would make O_NOFOLLOW follow a symlink */
    int fd = open(clean, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    DIR *dp = fdopendir(fd);
    if (!dp) { close(fd); return -1; }
    int n = 0;
    struct dirent *de;
    while ((de = readdir(dp))) if (de->d_name[0] != '.') n++;   /* as scan_dir: hidden entries are not skills */
    closedir(dp);
    return n;
}

dir_move_result dir_migrate(const char *from, const char *to) {
    dir_move_result r; memset(&r, 0, sizeof r);
    if (!from || !to || !*from || !*to) { r.refused = true; return r; }
    char clean_from[1100], clean_to[1100];
    int fn = snprintf(clean_from, sizeof clean_from, "%s", from);
    int tn = snprintf(clean_to, sizeof clean_to, "%s", to);
    if (fn <= 0 || (size_t)fn >= sizeof clean_from || tn <= 0 || (size_t)tn >= sizeof clean_to) { r.refused = true; return r; }
    size_t fl = (size_t)fn, tl = (size_t)tn;
    while (fl > 1 && clean_from[fl - 1] == '/') clean_from[--fl] = 0;   /* trailing slash would make O_NOFOLLOW follow a symlink */
    while (tl > 1 && clean_to[tl - 1] == '/') clean_to[--tl] = 0;       /* strip trailing slashes before finding parent */
    int sfd = open(clean_from, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);   /* a symlinked source may be shared: moving out of it would take files from elsewhere */
    if (sfd < 0) { r.refused = true; return r; }
    int dfd = open_dest_dir_nofollow(clean_to);   /* ... and so could a symlinked destination or parent carry them out of the project */
    if (dfd < 0) { close(sfd); r.refused = true; return r; }
    int rdfd = fcntl(sfd, F_DUPFD_CLOEXEC, 0);
    if (rdfd < 0) { close(dfd); close(sfd); r.refused = true; return r; }
    DIR *dp = fdopendir(rdfd);
    if (!dp) { close(rdfd); close(dfd); close(sfd); r.refused = true; return r; }
    char **names = NULL; int n = 0, cap = 0;
    struct dirent *de;
    while ((de = readdir(dp))) {
        if (de->d_name[0] == '.') continue;
        if (n == cap) { cap = cap ? cap * 2 : 16; names = xrealloc(names, sizeof(char*) * (size_t)cap); }
        names[n++] = xstrdup(de->d_name);
    }
    closedir(dp);
    qsort(names, (size_t)n, sizeof(char*), cmp_name);
    size_t nl = 0;
    for (int i = 0; i < n; i++) {
        bool left = false;
        if (rename_noreplace_at(sfd, names[i], dfd, names[i]) == 0) r.moved++;
        else if (errno == EEXIST) { r.clashed++; left = true; }   /* atomic no-replace: never clobber an existing entry */
        else if (errno == ENOENT) { /* another session moved it first */ }
        else { r.failed++; left = true; }   /* another filesystem (EXDEV) and the like: left where it is */
        if (left && nl + strlen(names[i]) + 3 < sizeof r.names) nl += (size_t)snprintf(r.names + nl, sizeof r.names - nl, "%s%s", nl ? ", " : "", names[i]);
        free(names[i]);
    }
    free(names);
    close(dfd);
    close(sfd);
    rmdir(clean_from);   /* only when it ended empty */
    return r;
}

static char *declined_path(void) {
    char p[1200];
    int n = snprintf(p, sizeof p, "%s/migrate-declined", config_dir());
    if (n <= 0 || (size_t)n >= sizeof p) return NULL;
    return xstrdup(p);
}
bool migrate_declined(const char *key) {
    char *p = declined_path(); if (!p) return false;
    size_t n; char *d = read_whole_file(p, &n, 64 * 1024); free(p);
    if (!d) return false;
    bool hit = false;
    char *save = NULL;
    for (char *l = strtok_r(d, "\n", &save); l && !hit; l = strtok_r(NULL, "\n", &save)) hit = !strcmp(l, key);
    free(d);
    return hit;
}
void migrate_decline(const char *key) {
    if (migrate_declined(key)) return;
    char *p = declined_path(); if (!p) return;
    size_t n = 0; char *d = read_whole_file(p, &n, 64 * 1024);
    sbuf b; sb_init(&b);
    if (d) { sb_append(&b, d, n); if (n && d[n-1] != '\n') sb_putc(&b, '\n'); }
    sb_printf(&b, "%s\n", key);
    if (write_whole_file_atomic(p, b.data, b.len) != 0)
        fprintf(stderr, "corbienest: could not save %s: %s\n", p, strerror(errno));
    sb_free(&b); free(d); free(p);
}

int migrate_pairs(bool user_scope, migrate_pair out[2]) {
    static const char *kinds[2] = { "skills", "agents" };
    char *home = expand_home("~");
    if (!user_scope) {   /* in $HOME the project's .agents IS ~/.agents: the user scope covers it */
        char cwdp[PATH_MAX], homep[PATH_MAX];   /* realpath(3) may write PATH_MAX bytes */
        if (!realpath(".", cwdp) || (home && realpath(home, homep) && !strcmp(cwdp, homep))) { free(home); return 0; }
    }
    int n = 0;
    for (int k = 0; k < 2; k++) {
        migrate_pair *p = &out[n];
        memset(p, 0, sizeof *p);
        if (user_scope) {
            snprintf(p->from, sizeof p->from, "%s/%s", config_dir(), kinds[k]);
            snprintf(p->to, sizeof p->to, "%s/.agents/%s", home ? home : "", kinds[k]);
        } else {
            snprintf(p->from, sizeof p->from, ".corbienest/%s", kinds[k]);
            snprintf(p->to, sizeof p->to, ".agents/%s", kinds[k]);
        }
        p->kind = kinds[k];
        p->n = dir_entries(p->from);
        if (p->n <= 0) continue;
        char rt[PATH_MAX], rf[PATH_MAX];
        if (!realpath(p->from, rf)) continue;
        size_t kl = strlen(rf);
        if (kl >= sizeof p->key) continue;   /* a path that long is not one we keep a decline for */
        memcpy(p->key, rf, kl + 1);
        if (realpath(p->to, rt) && !strcmp(rf, rt)) continue;   /* the same folder (a config dir that is ~/.agents) */
        if (migrate_declined(p->key)) continue;
        n++;
    }
    free(home);
    return n;
}

/* Files below dir that still name an old path: a skill that says "run .corbienest/skills/x/run.sh" is broken by the move. */
static void mentions_walk(const char *dir, int depth, const char *const *needles, int nn, sbuf *out, int *hits, int max_hits, int *files) {
    DIR *dp = opendir(dir);
    if (!dp) return;
    struct dirent *de;
    while ((de = readdir(dp)) && *hits < max_hits && *files < 400) {
        if (de->d_name[0] == '.') continue;
        char path[2300];
        int pn = snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        if (pn <= 0 || (size_t)pn >= sizeof path) continue;
        struct stat st;
        if (lstat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { if (depth < 4) mentions_walk(path, depth + 1, needles, nn, out, hits, max_hits, files); continue; }
        if (!S_ISREG(st.st_mode) || st.st_size > 256 * 1024) continue;
        (*files)++;
        size_t len; char *d = read_whole_file(path, &len, 256 * 1024);
        if (!d) continue;
        if (memchr(d, 0, len)) { free(d); continue; }   /* a binary */
        int line = 1;
        for (char *p = d; p && *p && *hits < max_hits; line++) {
            char *e = strchr(p, '\n');
            size_t ll = e ? (size_t)(e - p) : strlen(p);
            for (int i = 0; i < nn; i++) {
                size_t nl = strlen(needles[i]);
                if (!nl) continue;
                for (const char *q = p; q + nl <= p + ll; q++) if (!memcmp(q, needles[i], nl)) { sb_printf(out, "%s:%d\n", path, line); (*hits)++; goto next_line; }
            }
            next_line:
            p = e ? e + 1 : NULL;
        }
        free(d);
    }
    closedir(dp);
}
int text_mentions(const char *dir, const char *const *needles, int nn, sbuf *out, int max_hits) {
    int hits = 0, files = 0;
    mentions_walk(dir, 0, needles, nn, out, &hits, max_hits, &files);
    return hits;
}

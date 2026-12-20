#define _GNU_SOURCE
#include "common.h"
#include <ctype.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

/* ---------- finding the file a half-typed name means (@file, /cd) ----------
 * A name is rarely typed from the directory it lives in, so what is typed is taken as a hint
 * rather than as a path: "@term" finds src/term.c. The tree below the directory typed so far
 * (the working directory when there is none: "@../lib/pa" looks below ../lib) is read once,
 * breadth first — what is near comes first, and the bound on how much is read cuts off what is
 * deep — and kept for a moment, since the next letter asks about the same tree. */
/* The same words expand_mentions() (main.c) attaches, short of its search for a bare name: this
 * runs with every redraw of the input field, so it costs a stat per mention and nothing more. */
int mention_spans(const char *buf, size_t len, size_t (*spans)[2], int max) {
    int n = 0;
    for (size_t i = 0; i < len && n < max; i++) {
        if (buf[i] != '@' || (i > 0 && !isspace((unsigned char)buf[i - 1]))) continue;
        size_t s = i + 1, e = s;
        while (e < len && !isspace((unsigned char)buf[e])) e++;
        while (e > s && strchr(",.;:)!?", buf[e - 1])) e--;
        if (e == s) continue;
        char *path = xstrndup(buf + s, e - s), *fp = expand_home(path);
        if (is_file(fp) || is_dir(fp)) { spans[n][0] = i; spans[n][1] = e; n++; }
        free(path); free(fp);
        i = e - 1;
    }
    return n;
}

long mention_start(const char *buf, size_t cur) {
    size_t i = cur;
    while (i > 0 && !isspace((unsigned char)buf[i - 1])) i--;   /* start of the word the cursor is in */
    return i < cur && buf[i] == '@' ? (long)i + 1 : -1;
}

#define WALK_MAX   20000   /* entries read: what one keystroke may cost */
#define WALK_DEPTH 12
#define WALK_KEEP  2       /* seconds the listing is good for */
typedef struct { char *rel; bool dir, link; int depth; } walk_ent;
static walk_ent *g_walk = NULL;
static int g_walk_n = 0, g_walk_cap = 0;
static char *g_walk_root = NULL;
static time_t g_walk_at = 0;

static bool walk_skip(const char *name) {   /* (the directories the grep tool leaves out too) */
    static const char *SKIP[] = { ".", "..", ".git", "node_modules", ".venv", "__pycache__", ".hg", ".svn" };
    for (size_t i = 0; i < sizeof SKIP / sizeof *SKIP; i++) if (!strcmp(name, SKIP[i])) return true;
    return name[strcspn(name, " \t\r\n")] != 0;   /* a mention ends at whitespace: it could not be written */
}
static int walk_cmp(const void *a, const void *b) { return strcmp(((const walk_ent *)a)->rel, ((const walk_ent *)b)->rel); }

static void walk_tree(const char *root) {
    time_t now = time(NULL);
    char *abs = realpath(root, NULL);   /* by its real name: "." is another place after a /cd */
    if (abs && g_walk_root && !strcmp(g_walk_root, abs) && now - g_walk_at < WALK_KEEP && now >= g_walk_at) { free(abs); return; }
    for (int i = 0; i < g_walk_n; i++) free(g_walk[i].rel);
    g_walk_n = 0;
    free(g_walk_root); g_walk_root = abs; g_walk_at = now;
    if (!abs) return;   /* no such directory */
    /* the list is its own queue: entry i is read after everything that was found before it */
    for (int i = -1; i < g_walk_n && g_walk_n < WALK_MAX; i++) {
        if (i >= 0 && (!g_walk[i].dir || g_walk[i].link || g_walk[i].depth >= WALK_DEPTH)) continue;
        const char *rel = i < 0 ? "" : g_walk[i].rel;   /* (its own allocation: growing the list does not move it) */
        int depth = i < 0 ? 0 : g_walk[i].depth + 1, from = g_walk_n;
        sbuf dp; sb_init(&dp); sb_printf(&dp, "%s%s%s", abs, *rel ? "/" : "", rel);
        DIR *d = opendir(dp.data);
        struct dirent *de;
        while (d && (de = readdir(d)) && g_walk_n < WALK_MAX) {
            if (walk_skip(de->d_name)) continue;
            bool dir = de->d_type == DT_DIR, link = false;
            if (de->d_type != DT_DIR && de->d_type != DT_REG) {   /* a link, or a filesystem that does not say */
                sbuf fp; sb_init(&fp); sb_printf(&fp, "%s/%s", dp.data, de->d_name);
                struct stat st;
                bool ok = lstat(fp.data, &st) == 0;
                if (ok && S_ISLNK(st.st_mode)) { link = true; ok = stat(fp.data, &st) == 0; }   /* listed, never followed: it may point back up */
                sb_free(&fp);
                if (!ok || (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode))) continue;
                dir = S_ISDIR(st.st_mode);
            }
            if (g_walk_n == g_walk_cap) { g_walk_cap = g_walk_cap ? g_walk_cap * 2 : 512; g_walk = xrealloc(g_walk, sizeof *g_walk * (size_t)g_walk_cap); }
            sbuf r; sb_init(&r); sb_printf(&r, "%s%s%s", rel, *rel ? "/" : "", de->d_name);
            g_walk[g_walk_n++] = (walk_ent){ sb_detach(&r), dir, link, depth };
        }
        if (d) closedir(d);
        sb_free(&dp);
        if (g_walk_n > from) qsort(g_walk + from, (size_t)(g_walk_n - from), sizeof *g_walk, walk_cmp);   /* readdir's order is nobody's */
    }
}

static bool subseq(const char *hay, const char *needle) {   /* the letters of needle, in order, somewhere in hay */
    for (; *needle; needle++, hay++) {
        while (*hay && tolower((unsigned char)*hay) != tolower((unsigned char)*needle)) hay++;
        if (!*hay) return false;
    }
    return true;
}

void file_matches_free(file_match *m, int n) {
    for (int i = 0; i < n; i++) free(m[i].path);
    free(m);
}

int file_complete(const char *typed, bool dirs_only, int max, file_match **out) {
    const char *slash = strrchr(typed, '/'), *needle = slash ? slash + 1 : typed;
    char *prefix = xstrndup(typed, (size_t)(needle - typed));   /* as typed ("../lib/", "~/"): it goes back in front of what is found */
    char *root = *prefix ? expand_home(prefix) : xstrdup(".");
    size_t nl = strlen(needle);
    file_match *m = xmalloc(sizeof *m * (size_t)(max > 0 ? max : 1));
    int n = 0;
    /* What was typed is a directory as it stands ("..", "src", "~"): going into it comes first. */
    if (nl && max > 0) {
        char *self = expand_home(typed);
        if (is_dir(self)) { sbuf b; sb_init(&b); sb_printf(&b, "%s/", typed); m[n++] = (file_match){ sb_detach(&b), true }; }
        free(self);
    }
    walk_tree(root);
    /* Best first: a name in the directory itself that starts with what was typed (plain path
     * completion), a file name anywhere below that starts with it, one that contains it, and
     * last one that merely has its letters in that order. Nothing typed yet lists the directory. */
    for (int tier = 0; tier < 4 && n < max; tier++)
        for (int i = 0; i < g_walk_n && n < max; i++) {
            const walk_ent *e = &g_walk[i];
            if (dirs_only && !e->dir) continue;
            const char *base = strrchr(e->rel, '/'); base = base ? base + 1 : e->rel;
            int t = -1;
            if (!nl) { if (e->depth == 0 && base[0] != '.') t = 0; }
            else if (!strncasecmp(base, needle, nl)) t = e->depth == 0 ? 0 : 1;
            else if (strcasestr(base, needle)) t = 2;
            else if (!e->dir && nl >= 2 && subseq(base, needle)) t = 3;
            if (t != tier) continue;
            sbuf b; sb_init(&b); sb_printf(&b, "%s%s%s", prefix, e->rel, e->dir ? "/" : "");
            if (n && !strcmp(m[0].path, b.data)) { sb_free(&b); continue; }   /* the directory offered above */
            m[n++] = (file_match){ sb_detach(&b), e->dir };
        }
    free(prefix); free(root);
    *out = m;
    return n;
}

char *file_find_named(const char *name, int *count, sbuf *names) {
    *count = 0;
    while (!strncmp(name, "./", 2)) name += 2;
    if (!*name || name[0] == '/' || name[0] == '~' || !strncmp(name, "../", 3)) return NULL;   /* a place was named, and it is not there */
    size_t nl = strlen(name);
    const char *found = NULL;
    walk_tree(".");
    for (int i = 0; i < g_walk_n; i++) {
        const char *rel = g_walk[i].rel; size_t rl = strlen(rel);
        if (g_walk[i].dir || rl < nl || strcmp(rel + rl - nl, name) || (rl > nl && rel[rl - nl - 1] != '/')) continue;
        if (!found) found = rel;
        if (names && *count < 5) sb_printf(names, "%s%s", *count ? ", " : "", rel);
        ++*count;
    }
    return *count == 1 ? xstrdup(found) : NULL;
}

/* ---------- what a word of a "!line" could become ----------
 * A shell line has two kinds of word: where a command goes — the start of the line, or after
 * | ; & ( — it is one of the programs in $PATH, anywhere else it may be a path. Inside quotes it
 * is text, and nothing is offered for that. */
#define SHELL_BREAKS "|;&(<>="   /* besides whitespace: what a word ends at */
long shell_word(const char *buf, size_t cur, bool *command) {
    if (cur < 1) return -1;
    char q = 0;
    for (size_t i = 1; i < cur; i++) {
        char c = buf[i];
        if (c == '\\' && q != '\'') i++;   /* the character after it is just that character */
        else if (q) { if (c == q) q = 0; }
        else if (c == '\'' || c == '"') q = c;
    }
    if (q) return -1;
    size_t ws = cur;
    while (ws > 1) {
        char c = buf[ws - 1];
        if (!(ws > 2 && buf[ws - 2] == '\\') && (isspace((unsigned char)c) || strchr(SHELL_BREAKS, c))) break;
        ws--;
    }
    size_t p = ws;
    while (p > 1 && (buf[p - 1] == ' ' || buf[p - 1] == '\t')) p--;
    *command = p == 1 || strchr("|;&(\n", buf[p - 1]) != NULL;
    return (long)ws;
}

char *shell_escape(const char *s) {
    sbuf b; sb_init(&b); sb_append(&b, "", 0);
    if (!s) return sb_detach(&b);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '\n') { sb_puts(&b, "'\n'"); continue; }   /* \\\n is line continuation in POSIX sh */
        if (!isalnum(c) && c < 0x80 && !strchr("_-./~+:@%,", c)) sb_putc(&b, '\\');
        sb_putc(&b, (char)c);
    }
    return sb_detach(&b);
}

static int cmd_cmp(const void *a, const void *b) {   /* the short names first: "git" is meant more often than "gi-compile-repository" */
    const char *x = ((const file_match *)a)->path, *y = ((const file_match *)b)->path;
    size_t xl = strlen(x), yl = strlen(y);
    return xl != yl ? (xl < yl ? -1 : 1) : strcmp(x, y);
}

int command_complete(const char *typed, int max, file_match **out) {
    size_t tl = strlen(typed);
    file_match *m = NULL;
    int n = 0, cap = 0, k = 0;
    const char *path = getenv("PATH");
    for (const char *p = path ? path : ""; *p; p += strspn(p, ":")) {
        size_t dl = strcspn(p, ":");
        char *dir = xstrndup(p, dl);
        p += dl;
        DIR *d = opendir(dir);
        struct dirent *de;
        while (d && (de = readdir(d))) {
            if (de->d_name[0] == '.' || strncmp(de->d_name, typed, tl)) continue;
            sbuf fp; sb_init(&fp); sb_printf(&fp, "%s/%s", dir, de->d_name);
            struct stat st;
            bool ok = stat(fp.data, &st) == 0 && S_ISREG(st.st_mode) && access(fp.data, X_OK) == 0;
            sb_free(&fp);
            if (!ok) continue;
            if (n == cap) { cap = cap ? cap * 2 : 64; m = xrealloc(m, sizeof *m * (size_t)cap); }
            m[n++] = (file_match){ xstrdup(de->d_name), false };
        }
        if (d) closedir(d);
        free(dir);
    }
    if (n) qsort(m, (size_t)n, sizeof *m, cmd_cmp);
    for (int i = 0; i < n; i++) {   /* each name once (it is in /bin and in /usr/bin), and no more than asked for */
        if (k < max && (!k || strcmp(m[k - 1].path, m[i].path))) m[k++] = m[i];
        else free(m[i].path);
    }
    *out = m;
    return k;
}

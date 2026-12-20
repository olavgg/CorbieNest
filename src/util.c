#define _GNU_SOURCE
#include "common.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pwd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>


static void (*g_fatal_hook)(void) = NULL;
void util_set_fatal_hook(void (*fn)(void)) { g_fatal_hook = fn; }

static void die(const char *fmt, ...) {
    if (g_fatal_hook) g_fatal_hook();
    va_list ap; va_start(ap, fmt);
    fprintf(stderr, "corbienest: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    exit(1);
}

void *xmalloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) die("out of memory"); return p; }
void *xrealloc(void *p, size_t n) { p = realloc(p, n ? n : 1); if (!p) die("out of memory"); return p; }
char *xstrdup(const char *s) { if (!s) return NULL; char *d = strdup(s); if (!d) die("out of memory"); return d; }
char *xstrndup(const char *s, size_t n) { char *d = xmalloc(n + 1); memcpy(d, s, n); d[n] = 0; return d; }

void trim(char *s) {
    size_t n = strlen(s);
    while (n && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ' || s[n-1] == '\t')) s[--n] = 0;
}

/* Escape XML attribute quotes/angle brackets and flatten C0/DEL control bytes to spaces. */
void sb_put_xml_attr(sbuf *b, const char *s) {
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '&') sb_puts(b, "&amp;");
        else if (c == '"') sb_puts(b, "&quot;");
        else if (c == '<') sb_puts(b, "&lt;");
        else if (c == '>') sb_puts(b, "&gt;");
        else if (c < 0x20 || c == 0x7f) sb_putc(b, ' ');
        else sb_putc(b, (char)c);
    }
}

/* Safe cJSON field accessors (util.c): return default when missing or wrong type. */
const char *json_str(const cJSON *obj, const char *key, const char *def) {
    const cJSON *v = cJSON_IsObject(obj) ? cJSON_GetObjectItemCaseSensitive(obj, key) : NULL;
    return cJSON_IsString(v) ? v->valuestring : def;
}
int json_int(const cJSON *obj, const char *key, int def) {
    const cJSON *v = cJSON_IsObject(obj) ? cJSON_GetObjectItemCaseSensitive(obj, key) : NULL;
    if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble)) return def;
    if (v->valuedouble < (double)INT_MIN || v->valuedouble > (double)INT_MAX) return def;
    return (int)v->valuedouble;
}
cJSON *json_obj(const cJSON *obj, const char *key) {
    cJSON *v = cJSON_IsObject(obj) ? cJSON_GetObjectItemCaseSensitive(obj, key) : NULL;
    return cJSON_IsObject(v) ? v : NULL;
}

/* ---------- shared spinner glyph and elapsed time ---------- */
const char *spin_glyph(int frame) {
    static const char *const SPIN[] = { "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏" };
    int idx = frame % 10;
    if (idx < 0) idx += 10;
    return SPIN[idx];
}
double timeval_elapsed(const struct timeval *t0) {
    struct timeval t; gettimeofday(&t, NULL);
    return (double)(t.tv_sec - t0->tv_sec) + (double)(t.tv_usec - t0->tv_usec) / 1e6;
}

/* ---------- sbuf ---------- */
void sb_init(sbuf *b) { b->data = NULL; b->len = b->cap = 0; }
void sb_free(sbuf *b) { free(b->data); sb_init(b); }
void sb_clear(sbuf *b) { b->len = 0; if (b->data) b->data[0] = 0; }
static void sb_reserve(sbuf *b, size_t extra) {
    if (b->len >= SIZE_MAX - 1 || extra > SIZE_MAX - 1 - b->len) die("string buffer overflow");
    size_t need = b->len + extra + 1;
    if (need > b->cap) {
        size_t nc = b->cap ? b->cap : 256;
        while (nc < need) {
            if (nc > SIZE_MAX / 2) { nc = need; break; }
            nc *= 2;
        }
        b->data = xrealloc(b->data, nc);
        b->cap = nc;
    }
}
void sb_append(sbuf *b, const char *s, size_t n) {
    sb_reserve(b, n);
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = 0;
}
void sb_puts(sbuf *b, const char *s) { sb_append(b, s, strlen(s)); }
void sb_putc(sbuf *b, char c) { sb_append(b, &c, 1); }
void sb_printf(sbuf *b, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    va_list ap2; va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) { va_end(ap2); return; }
    sb_reserve(b, (size_t)n);
    vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    b->len += (size_t)n;
}
char *sb_detach(sbuf *b) {
    char *d = b->data ? b->data : xstrdup("");
    sb_init(b);
    return d;
}

/* ---------- files ---------- */
char *read_whole_file(const char *path, size_t *len_out, size_t cap) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    sbuf b; sb_init(&b);
    char tmp[8192];
    size_t n;
    while ((n = fread(tmp, 1, sizeof tmp, f)) > 0) {
        if (cap && b.len + n > cap) n = cap - b.len;
        sb_append(&b, tmp, n);
        if (cap && b.len >= cap) break;
    }
    fclose(f);
    if (len_out) *len_out = b.len;
    if (!b.data) return xstrdup("");
    return b.data;
}

int write_whole_file(const char *path, const char *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    if (len && fwrite(data, 1, len, f) != len) { fclose(f); return -1; }
    if (fclose(f) != 0) return -1;
    return 0;
}

int write_whole_file_atomic(const char *path, const char *data, size_t len) {
    char tmp[1400];
    if (snprintf(tmp, sizeof tmp, "%s.XXXXXX.tmp", path) >= (int)sizeof tmp) return -1;
    struct stat st;
    mode_t mode = (lstat(path, &st) == 0 && S_ISREG(st.st_mode)) ? (st.st_mode & 0777) : 0600;   /* keep safe mode bits */
    int fd = mkstemps(tmp, 4);   /* unique, O_CREAT | O_EXCL | O_NOFOLLOW, mode 0600 */
    if (fd < 0) return -1;
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    for (size_t off = 0; off < len; ) {
        ssize_t k = write(fd, data + off, len - off);
        if (k < 0) { if (errno == EINTR) continue; close(fd); unlink(tmp); return -1; }
        off += (size_t)k;
    }
    /* the data has to be on disk before the name points at it, or a crash between the two
     * leaves a file that is present, named right and empty */
    int bad = fsync(fd) != 0;
    if (!bad && mode != 0600 && fchmod(fd, mode) != 0) bad = 1;
    if (close(fd) != 0) bad = 1;       /* closed whatever fsync said: a failed save must not leak the descriptor */
    if (bad || rename(tmp, path) != 0) { unlink(tmp); return -1; }
    /* the rename is a change of the directory: until that is on disk too, a system crash or power cut can bring back the old
     * name (or none, for a new file) although the data is safe. Best effort: a filesystem that cannot sync a directory is no failure. */
    char dir[1400];
    if (snprintf(dir, sizeof dir, "%s", path) < (int)sizeof dir) {
        char *slash = strrchr(dir, '/');
        if (slash == dir) dir[1] = 0; else if (slash) *slash = 0; else snprintf(dir, sizeof dir, ".");
        int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd >= 0) { (void)fsync(dfd); close(dfd); }
    }
    return 0;
}

int mkdir_p(const char *path) {
    char *p = xstrdup(path);
    for (char *s = p + 1; *s; s++) {
        if (*s == '/') {
            *s = 0;
            if (mkdir(p, 0755) != 0 && errno != EEXIST) { free(p); return -1; }
            *s = '/';
        }
    }
    int r = (mkdir(p, 0755) != 0 && errno != EEXIST) ? -1 : 0;
    free(p);
    return r;
}

char *expand_home(const char *path) {
    if (path[0] == '~' && (path[1] == '/' || path[1] == 0)) {
        const char *home = getenv("HOME");
        if (!home) { struct passwd *pw = getpwuid(getuid()); home = pw ? pw->pw_dir : "/"; }
        sbuf b; sb_init(&b);
        sb_puts(&b, home); sb_puts(&b, path + 1);
        return sb_detach(&b);
    }
    return xstrdup(path);
}

/* p under the directory `from` (the directory itself, or below it) as the same path under `to`, malloc'd; NULL when p is
 * not under from. Only whole components count: /a/bc is not under /a/b. A trailing slash on from or to is ignored. */
char *copy_path_map(const char *p, const char *from, const char *to) {
    if (!p || !from || !to || p[0] != '/' || from[0] != '/') return NULL;
    size_t fl = strlen(from), tl = strlen(to);
    while (fl > 1 && from[fl - 1] == '/') fl--;
    while (tl > 1 && to[tl - 1] == '/') tl--;
    if (fl == 1) return NULL;   /* "/" stands for everything: never the copy */
    if (strncmp(p, from, fl) || (p[fl] != '/' && p[fl] != 0)) return NULL;
    sbuf b; sb_init(&b);
    sb_append(&b, to, tl); sb_puts(&b, p + fl);
    return sb_detach(&b);
}

int is_dir(const char *path) { struct stat st; return stat(path, &st) == 0 && S_ISDIR(st.st_mode); }
int is_file(const char *path) { struct stat st; return stat(path, &st) == 0 && S_ISREG(st.st_mode); }

/* glob: * and ** match any text (a / too), ? one character; the whole of s has to match. */
bool glob_match(const char *p, const char *s) {
    const char *star = NULL, *mark = NULL;   /* the last * in p, and the point in s it has taken up to */
    while (*s) {
        if (*p == '*') { while (*p == '*') p++; star = p; mark = s; continue; }
        if (*p && (*p == '?' || *p == *s)) { p++; s++; continue; }
        if (!star) return false;
        p = star; s = ++mark;   /* the last * takes one character more */
    }
    while (*p == '*') p++;
    return !*p;
}

void sb_put_sh_quote(sbuf *b, const char *s) {
    sb_putc(b, '\'');
    for (const char *p = s ? s : ""; *p; p++) {
        if (*p == '\'') sb_puts(b, "'\\''");
        else sb_putc(b, *p);
    }
    sb_putc(b, '\'');
}

char *sh_quote_single(const char *s) {
    sbuf b; sb_init(&b);
    sb_put_sh_quote(&b, s);
    return sb_detach(&b);
}

/* base64, RFC 4648 with '=' padding; the input may hold any bytes, NULs included */
char *base64_encode(const char *in, size_t n) {
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *out = malloc(((n + 2) / 3) * 4 + 1);
    if (!out) return NULL;
    size_t o = 0, i = 0;
    for (; i + 3 <= n; i += 3) {
        unsigned v = ((unsigned char)in[i] << 16) | ((unsigned char)in[i + 1] << 8) | (unsigned char)in[i + 2];
        out[o++] = T[v >> 18]; out[o++] = T[(v >> 12) & 63]; out[o++] = T[(v >> 6) & 63]; out[o++] = T[v & 63];
    }
    if (n - i == 1) {
        unsigned v = (unsigned char)in[i] << 16;
        out[o++] = T[v >> 18]; out[o++] = T[(v >> 12) & 63]; out[o++] = '='; out[o++] = '=';
    } else if (n - i == 2) {
        unsigned v = ((unsigned char)in[i] << 16) | ((unsigned char)in[i + 1] << 8);
        out[o++] = T[v >> 18]; out[o++] = T[(v >> 12) & 63]; out[o++] = T[(v >> 6) & 63]; out[o++] = '=';
    }
    out[o] = 0;
    return out;
}

/* ---------- a conversation as quoted text (for the advisor) ----------
 * The advisor is shown the conversation, it is not part of it: handing it the messages as they
 * are would make it carry on in the agent's voice — and answer tool results it has no tools
 * for. So the conversation becomes one text, a block per message. Long messages lose their
 * middle (both ends of a file or a log are what locates it); when the whole does not fit the
 * budget the newest blocks win, since that is where the agent is stuck, and `keep` — the
 * request being worked on — stays whatever happens. */
#define TRANSCRIPT_USER_CAP   6000
#define TRANSCRIPT_AGENT_CAP  4000
#define TRANSCRIPT_RESULT_CAP 3000
#define TRANSCRIPT_ARGS_CAP   600

void sb_put_cut(sbuf *b, const char *s, size_t cap) {
    size_t len = strlen(s);
    if (len <= cap) { sb_append(b, s, len); return; }
    size_t head = cap * 2 / 3, tail = cap - head;
    while (head && ((unsigned char)s[head] & 0xC0) == 0x80) head--;            /* UTF-8 boundaries */
    const char *t = s + len - tail;
    while (tail && ((unsigned char)*t & 0xC0) == 0x80) { t++; tail--; }
    sb_append(b, s, head);
    sb_printf(b, "\n[… %zu bytes cut …]\n", len - head - tail);
    sb_append(b, t, tail);
}

/* ---------- what a request body must satisfy ----------
 * The server parses the body as strict JSON: one byte of invalid UTF-8 (a cut that split a
 * character, a binary file in a command's output) makes the whole request refused. cJSON does not
 * check, so the text is made valid where it enters the conversation. */
static size_t utf8_seq_len(const unsigned char *p, size_t left) {
    unsigned char c = p[0];
    size_t n = c < 0x80 ? 1 : (c >> 5) == 0x6 && c >= 0xC2 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E && c <= 0xF4 ? 4 : 0;
    if (!n || n > left) return 0;
    if (n == 1) return 1;
    unsigned lo = 0x80, hi = 0xBF;   /* the second byte has its own bounds for E0, ED, F0, F4 */
    if (p[1] < lo || p[1] > hi) return 0;
    if (c == 0xE0) lo = 0xA0; else if (c == 0xED) hi = 0x9F; else if (c == 0xF0) lo = 0x90; else if (c == 0xF4) hi = 0x8F;
    if (p[1] < lo || p[1] > hi) return 0;
    for (size_t i = 2; i < n; i++) if (p[i] < 0x80 || p[i] > 0xBF) return 0;
    return n;
}

/* true when buf ends inside an escape sequence or a UTF-8 character: what follows it is then not
 * the rest of that sequence, so nothing may be written between the two (the stdout hook splices
 * cursor moves between chunks, and a chunk can end anywhere in a large write). */
bool tail_incomplete(const char *buf, size_t n) {
    size_t from = n > 64 ? n - 64 : 0;
    const unsigned char *b = (const unsigned char *)buf;
    /* an escape sequence that starts in the tail and has not ended */
    size_t e = n;
    for (size_t k = n; k > from; k--) if (b[k - 1] == 0x1b) { e = k - 1; break; }
    if (e < n) {
        if (e + 1 == n) return true;                              /* a lone ESC */
        unsigned char c = b[e + 1];
        if (c == '[') {                                           /* CSI: parameters, then a final byte 0x40-0x7e */
            size_t j = e + 2;
            while (j < n && b[j] >= 0x20 && b[j] <= 0x3f) j++;
            if (j == n) return true;
        } else if (c == ']') {                                    /* OSC: ends at BEL or ESC \ */
            size_t j = e + 2; bool ended = false;
            for (; j < n; j++) {
                if (b[j] == 0x07) { ended = true; break; }
                if (b[j] == 0x1b && j + 1 < n && b[j + 1] == '\\') { ended = true; break; }
            }
            if (!ended) return true;
        } else if (c >= 0x20 && c <= 0x2f) {                     /* an intermediate byte: one final byte follows */
            if (e + 2 >= n) return true;
        }
    }
    /* a UTF-8 character whose continuation bytes have not all come */
    for (size_t k = n, seen = 0; k > from && seen < 4; k--, seen++) {
        unsigned char c = b[k - 1];
        if ((c & 0xC0) == 0x80) continue;                         /* a continuation byte: look further back */
        size_t want = c >= 0xF0 && c <= 0xF4 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 1;
        return want > 1 && n - (k - 1) < want;
    }
    return false;
}

bool utf8_ok(const char *s, size_t len) {
    const unsigned char *p = (const unsigned char *)s;
    for (size_t i = 0; i < len;) {
        size_t n = utf8_seq_len(p + i, len - i);
        if (!n) return false;
        i += n;
    }
    return true;
}

char *utf8_fix(const char *s) {
    size_t len = strlen(s);
    if (utf8_ok(s, len)) return xstrdup(s);
    sbuf b; sb_init(&b);
    const unsigned char *p = (const unsigned char *)s;
    for (size_t i = 0; i < len;) {
        size_t n = utf8_seq_len(p + i, len - i);
        if (n) { sb_append(&b, s + i, n); i += n; }
        else { sb_puts(&b, "\xEF\xBF\xBD"); i++; }   /* U+FFFD for each bad byte */
    }
    return sb_detach(&b);
}

size_t utf8_cut(const char *s, size_t len, size_t cap) {
    if (cap >= len) return len;
    size_t n = cap;
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;   /* s[n] starts a character: the prefix ends on a boundary */
    return n;
}

/* ---------- the scrollback's spill file ---------- */

static bool spill_open(sb_spill *s) {
    if (s->fd > 0) return true;
    const char *dir = getenv("TMPDIR");
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/corbie-scrollback-XXXXXX", dir && *dir ? dir : "/tmp") >= (int)sizeof path) return false;
    int fd = mkstemp(path);
    if (fd < 0) return false;
    unlink(path);   /* nothing to clean up: the file goes when the program does */
    if (fd == 0) { int nfd = dup(fd); close(fd); if (nfd < 0) return false; fd = nfd; }   /* (0 means "not open" here) */
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    s->fd = fd;
    return true;
}
bool sb_spill_append(sb_spill *s, const char *line, size_t len, sb_meta m) {
    if (s->n >= SB_SPILL_MAX || !spill_open(s)) return false;
    if (s->n == s->cap) {
        int cap = s->cap ? s->cap * 2 : 4096;
        s->off = xrealloc(s->off, sizeof *s->off * (size_t)cap);
        s->meta = xrealloc(s->meta, sizeof *s->meta * (size_t)cap);
        s->cap = cap;
    }
    for (size_t done = 0; done < len; ) {
        ssize_t w = pwrite(s->fd, line + done, len - done, (off_t)(s->end + (long long)done));
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        done += (size_t)w;
    }
    s->off[s->n] = s->end;
    s->meta[s->n] = m;
    s->n++;
    s->end += (long long)len;
    return true;
}
char *sb_spill_read(const sb_spill *s, int i, sb_meta *m) {
    if (i < 0 || i >= s->n || s->fd <= 0) return NULL;
    long long a = s->off[i], b = i + 1 < s->n ? s->off[i + 1] : s->end;
    size_t len = (size_t)(b - a);
    char *buf = xmalloc(len + 1);
    for (size_t got = 0; got < len; ) {
        ssize_t r = pread(s->fd, buf + got, len - got, (off_t)(a + (long long)got));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { free(buf); return NULL; }
        got += (size_t)r;
    }
    buf[len] = 0;
    if (m) *m = s->meta[i];
    return buf;
}
void sb_spill_pop(sb_spill *s, int k) {
    if (k <= 0) return;
    if (k >= s->n) { sb_spill_reset(s); return; }
    s->n -= k;
    s->end = s->off[s->n];   /* the next append writes over what left */
}
void sb_spill_reset(sb_spill *s) {
    s->n = 0; s->end = 0;
    /* the old lines' bytes go; a file that cannot be cut is closed instead, and the next spill opens a new one (glibc
     * marks ftruncate warn_unused_result, which a (void) cast does not silence under GCC) */
    if (s->fd > 0 && ftruncate(s->fd, 0) != 0) { close(s->fd); s->fd = 0; }
}
void sb_spill_close(sb_spill *s) {
    if (s->fd > 0) close(s->fd);
    free(s->off); free(s->meta);
    memset(s, 0, sizeof *s);
}

/* ---------- fold heads: the mark and the Ctrl+O hint ---------- */

void fold_hint_put(sbuf *b, bool open) {
    sb_puts(b, "  " C_DIM);
    sb_puts(b, open ? TERM_FOLD_HINT_COLLAPSE : TERM_FOLD_HINT_EXPAND);
    sb_puts(b, C_RESET);
}

/* the first `from` in s becomes `to` (into b, with the rest); false when it is not there */
static bool fold_swap(sbuf *b, const char *s, const char *from, const char *to) {
    const char *at = strstr(s, from);
    if (!at) return false;
    sb_append(b, s, (size_t)(at - s));
    sb_puts(b, to);
    sb_puts(b, at + strlen(from));
    return true;
}
char *fold_head_turn(const char *line, bool open) {
    sbuf a, b; sb_init(&a); sb_init(&b);
    const char *s = line ? line : "";
    if (!fold_swap(&a, s, open ? TERM_FOLD_CLOSED : TERM_FOLD_OPEN, open ? TERM_FOLD_OPEN : TERM_FOLD_CLOSED)) sb_puts(&a, s);
    const char *t = a.data ? a.data : "";
    if (!fold_swap(&b, t, open ? TERM_FOLD_HINT_EXPAND : TERM_FOLD_HINT_COLLAPSE,
                   open ? TERM_FOLD_HINT_COLLAPSE : TERM_FOLD_HINT_EXPAND)) sb_puts(&b, t);
    sb_free(&a);
    return sb_detach(&b);
}

/* ---------- the running-tasks strip: one row, and how many rows fit ---------- */

/* the length of the SGR escape (ESC [ … m) at s, 0 when there is none: it takes no column */
static size_t sr_sgr(const char *s) {
    if (s[0] != 27 || s[1] != '[') return 0;
    size_t i = 2;
    while (s[i] && s[i] != 'm' && i < 32) i++;
    return s[i] == 'm' ? i + 1 : 0;
}
static int sr_cols(const char *s) {
    int w = 0;
    if (!s) return 0;
    while (*s) {
        size_t e = sr_sgr(s);
        if (e) { s += e; continue; }
        if (((unsigned char)*s & 0xC0) != 0x80) w++;
        s++;
    }
    return w;
}
/* at most `cols` columns of s. A cut ends with …, which takes one of those columns. The escapes are kept and
 * take none (a colour started before the cut is ended by whoever draws the row). */
static void sr_put(sbuf *b, const char *s, int cols, bool ellip) {
    if (cols <= 0 || !s || !*s) return;
    if (sr_cols(s) <= cols) { sb_puts(b, s); return; }
    int keep = ellip && cols >= 1 ? cols - 1 : cols;
    int got = 0;
    for (const char *p = s; *p && got < keep; ) {
        size_t e = sr_sgr(p);
        if (e) { sb_append(b, p, e); p += e; continue; }
        const char *nx = p + 1;
        while (((unsigned char)*nx & 0xC0) == 0x80) nx++;
        sb_append(b, p, (size_t)(nx - p));
        got++;
        p = nx;
    }
    if (ellip && cols >= 1) sb_puts(b, "…");
}
static void sr_pad(sbuf *b, int have, int want) {
    for (int i = have; i < want; i++) sb_putc(b, ' ');
}
static void sr_finish(char *out, size_t n, sbuf *b, int cols) {
    const char *s = b && b->data ? b->data : "";
    sbuf c; sb_init(&c);
    sr_put(&c, s, cols, true);
    size_t len = c.len;
    if (len > n - 1) {
        len = n - 1;
        while (len > 0 && c.data && ((unsigned char)c.data[len] & 0xC0) == 0x80) len--;
    }
    if (c.data && len) memcpy(out, c.data, len);
    out[len] = 0;
    sb_free(&c);
    sb_free(b);
}

void strip_row(char *out, size_t n, int cols, int kind, const char *name, int name_w,
               const char *mid, int done, int total, const char *right) {
    strip_row_c(out, n, cols, kind, name, name_w, mid, done, total, right, NULL);
}
void strip_row_c(char *out, size_t n, int cols, int kind, const char *name, int name_w,
                 const char *mid, int done, int total, const char *right, const char *bar_sgr) {
    if (out && n) out[0] = 0;
    if (!out || n < 2) return;
    if (cols < 1) cols = 1;
    if (kind == STRIP_ROW_ALL) {
        sbuf b; sb_init(&b);
        sb_puts(&b, "  ");
        sb_puts(&b, name && *name ? name : "show all");
        sr_finish(out, n, &b, cols);
        return;
    }
    if (done < 0) done = 0;
    if (total < 0) total = 0;
    if (done > total) done = total;
    bool prog = total > 0;
    const char *rt = right && *right ? right : NULL;
    const char *md = mid && *mid ? mid : NULL;
    bool trail = prog || md || rt;
    const char *prefix = kind == STRIP_ROW_MAIN ? "● " : "  ◯ ";
    if (!name) name = "";
    if (name_w < 1) name_w = sr_cols(name);

    sbuf b; sb_init(&b);
    sb_puts(&b, prefix);
    if (!trail) {
        int room = cols - sr_cols(prefix);
        sr_put(&b, name, room > 0 ? room : 0, true);
        sr_finish(out, n, &b, cols);
        return;
    }
    int nw = sr_cols(name), shown = nw > name_w ? name_w : nw;
    sr_put(&b, name, name_w, true);
    sr_pad(&b, shown, name_w);
    sb_puts(&b, "  ");
    int left = sr_cols(b.data);

    if (prog) {
        char frac[32];
        snprintf(frac, sizeof frac, "%d/%d", done, total);
        const char *on = bar_sgr && *bar_sgr ? bar_sgr : NULL;
        int fw = sr_cols(frac), avail = cols - left;
        if (avail < 1) { sr_finish(out, n, &b, cols); return; }
        /* the bar and the fraction where an activity's text goes; the time and tokens at the right edge, as on an
         * activity row (two spaces before them) */
        int rw = rt ? sr_cols(rt) : 0, rgap = rt ? 2 : 0;
        if (rt && fw + rgap + rw > avail) { rt = NULL; rw = 0; rgap = 0; }   /* no room for both: the fraction stays */
        int room = avail - 2 - fw - rgap - rw;   /* two spaces between the bar and the fraction */
        if (on) sb_puts(&b, on);
        if (fw > avail) sr_put(&b, frac, avail, true);
        else {
            if (room >= 4) {
                int barw = room < 20 ? room : 20;
                int fill = done <= 0 ? 0 : (done >= total ? barw : (done * barw) / total);
                if (done > 0 && done < total && fill == 0) fill = 1;
                if (done >= total) fill = barw;
                for (int i = 0; i < barw; i++) sb_puts(&b, i < fill ? "▰" : "▱");
                sb_puts(&b, "  ");
            }
            sb_puts(&b, frac);
        }
        if (on) sb_puts(&b, "\x1b[39m");   /* the default colour back, not a reset: a selected row keeps its band */
        if (rt) { sr_pad(&b, sr_cols(b.data), cols - rw); sb_puts(&b, rt); }
        sr_finish(out, n, &b, cols);
        return;
    }

    /* activity: the text on the left, the time and tokens at the right edge */
    int rw = rt ? sr_cols(rt) : 0, gap = rt ? 2 : 0, mid_w = cols - left - gap - rw;
    if (rt && mid_w < 0) {
        if (rw < cols - left) { sr_pad(&b, left, cols - rw); sb_puts(&b, rt); }
        else sr_put(&b, md ? md : "", cols - left, true);
        sr_finish(out, n, &b, cols);
        return;
    }
    sr_put(&b, md ? md : "", mid_w > 0 ? mid_w : 0, true);
    if (rt) { sr_pad(&b, sr_cols(b.data), cols - rw); sb_puts(&b, rt); }
    sr_finish(out, n, &b, cols);
}

void strip_layout(int room, int total, int *rows, int *shown, bool *with_main, bool *more) {
    int r = 0, s = 0; bool m = false, o = false;
    if (room < 0) room = 0;
    if (total < 0) total = 0;
    if (total > 0 && room > 0) {
        if (1 + total <= room) { m = true; s = total; r = 1 + total; }          /* ● main and every task */
        else if (total <= room) { s = total; r = total; }                        /* the tasks fill the room: no main row */
        else {
            o = true;                                                            /* the last row is "show all" */
            int body = room - 1;
            if (body >= 2) { m = true; s = body - 1; }                           /* ● main, then as many tasks as fit */
            else if (body == 1) s = 1;                                           /* one task, then "show all" */
            if (s > total) s = total;
            r = (m ? 1 : 0) + s + 1;
        }
    }
    if (rows) *rows = r;
    if (shown) *shown = s;
    if (with_main) *with_main = m;
    if (more) *more = o;
}

/* The first line of a shell command, as a fold's head: the leading blank lines and the trailing
 * whitespace go, control characters become spaces, and the line is cut to `width` columns (a
 * character is a column; the cut ends with "…"). Returns how many lines follow the first one,
 * not counting blank ones at the end: 0 means the command is one line and needs no fold. */
int cmd_head(const char *cmd, int width, char *out, size_t n) {
    size_t len = strlen(cmd), s = 0, e = len;
    while (s < len && isspace((unsigned char)cmd[s])) s++;
    while (e > s && isspace((unsigned char)cmd[e - 1])) e--;
    int more = 0;
    for (size_t i = s; i < e; i++) if (cmd[i] == '\n') more++;
    size_t fl = strcspn(cmd + s, "\n");
    if (s + fl > e) fl = e - s;
    while (fl > 0 && isspace((unsigned char)cmd[s + fl - 1])) fl--;
    int columns = 0;
    for (size_t i = 0; i < fl; i++) if (((unsigned char)cmd[s + i] & 0xC0) != 0x80) columns++;
    bool cut = columns > width;
    int limit = cut ? width - 1 : width; if (limit < 0) limit = 0;
    size_t o = 0; int cols = 0;
    if (n == 0) return more;
    for (size_t i = 0; i < fl; i++) {
        unsigned char c = (unsigned char)cmd[s + i];
        bool lead = (c & 0xC0) != 0x80;
        if (lead && cols == limit) break;
        if (lead) cols++;
        if (c < 32 || c == 127) c = ' ';
        if (o + 1 >= n) break;
        out[o++] = (char)c;
    }
    if (cut && o + 3 < n) { memcpy(out + o, "\xe2\x80\xa6", 3); o += 3; }   /* … */
    out[o] = 0;
    return more;
}

/* A tool result for a call the conversation has no answer to (see messages_repair). */
static cJSON *orphan_result(const char *name, cJSON *id) {
    cJSON *tm = cJSON_CreateObject();
    cJSON_AddStringToObject(tm, "role", "tool");
    cJSON_AddStringToObject(tm, "tool_name", name);
    if (cJSON_IsString(id) && id->valuestring[0]) cJSON_AddStringToObject(tm, "tool_call_id", id->valuestring);
    cJSON_AddStringToObject(tm, "content",
        "not run: the request stopped before this call ran (its tool round hit the limit, or was interrupted). "
        "The user's next message follows; call the tool again if it is still needed.");
    return tm;
}

static const char *msg_role(cJSON *m) {
    cJSON *r = cJSON_GetObjectItemCaseSensitive(m, "role");
    return cJSON_IsString(r) ? r->valuestring : "";
}

static bool thinking_block(cJSON *b) {
    cJSON *ty = cJSON_GetObjectItemCaseSensitive(b, "type");
    return cJSON_IsString(ty) && (!strcmp(ty->valuestring, "thinking") || !strcmp(ty->valuestring, "redacted_thinking"));
}

int messages_drop_thinking(cJSON *msgs, int from) {
    if (!cJSON_IsArray(msgs) || from < 0) return 0;
    int dropped = 0, n = cJSON_GetArraySize(msgs);
    for (int i = from; i < n; i++) {
        cJSON *m = cJSON_GetArrayItem(msgs, i);
        cJSON *pc = cJSON_GetObjectItemCaseSensitive(m, "provider_content");
        if (!cJSON_IsArray(pc)) continue;
        for (int k = cJSON_GetArraySize(pc) - 1; k >= 0; k--) {
            if (!thinking_block(cJSON_GetArrayItem(pc, k))) continue;
            cJSON_DeleteItemFromArray(pc, k);
            dropped++;
        }
        if (cJSON_GetArraySize(pc) == 0) cJSON_DeleteItemFromObject(m, "provider_content");
        cJSON_DeleteItemFromObject(m, "think_bind");   /* the signature it recorded is gone with the blocks */
    }
    return dropped;
}

static bool message_has_thinking(cJSON *m) {
    cJSON *pc = cJSON_GetObjectItemCaseSensitive(m, "provider_content"), *b;
    cJSON_ArrayForEach(b, pc) if (thinking_block(b)) return true;
    return false;
}
bool messages_has_thinking(cJSON *msgs, int from) {
    if (!cJSON_IsArray(msgs) || from < 0) return false;
    int n = cJSON_GetArraySize(msgs);
    for (int i = from; i < n; i++) if (message_has_thinking(cJSON_GetArrayItem(msgs, i))) return true;
    return false;
}

/* FNV-1a of one message, the fields the next call actually replays. think_bind itself is not part of it:
 * recording the prefix must not change the prefix. */
static uint64_t think_fnv(uint64_t h, const char *s) {
    if (!s) return h;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) { h ^= *p; h *= 1099511628211ULL; }
    return h;
}
static const char *msg_field(cJSON *m, const char *k) {
    cJSON *v = cJSON_GetObjectItemCaseSensitive(m, k);
    return cJSON_IsString(v) ? v->valuestring : "";
}
static uint64_t think_hash_message(uint64_t h, cJSON *m) {
    h = think_fnv(h, msg_field(m, "role"));
    h = think_fnv(h, "\n");
    h = think_fnv(h, msg_field(m, "content"));
    h = think_fnv(h, "\n");
    h = think_fnv(h, msg_field(m, "tool_name"));
    h = think_fnv(h, "\n");
    h = think_fnv(h, msg_field(m, "tool_call_id"));
    h = think_fnv(h, "\n");
    cJSON *tc = cJSON_GetObjectItemCaseSensitive(m, "tool_calls");
    char *t = tc ? cJSON_PrintUnformatted(tc) : NULL;
    h = think_fnv(h, t ? t : "");
    free(t);
    h = think_fnv(h, "\n");
    cJSON *pc = cJSON_GetObjectItemCaseSensitive(m, "provider_content");
    char *p = pc ? cJSON_PrintUnformatted(pc) : NULL;
    h = think_fnv(h, p ? p : "");
    free(p);
    return think_fnv(h, "\n");
}
static uint64_t think_prefix_hash(cJSON *msgs, int upto) {
    uint64_t h = 14695981039346656037ULL;
    int n = cJSON_IsArray(msgs) ? cJSON_GetArraySize(msgs) : 0;
    if (upto > n) upto = n;
    for (int i = 0; i < upto; i++) h = think_hash_message(h, cJSON_GetArrayItem(msgs, i));
    return h;
}
static void think_bind_hex(uint64_t h, char *buf, size_t n) {
    snprintf(buf, n, "%016llx", (unsigned long long)h);
}
void messages_note_thinking(cJSON *msgs, int index) {
    if (!cJSON_IsArray(msgs) || index < 0 || index >= cJSON_GetArraySize(msgs)) return;
    cJSON *m = cJSON_GetArrayItem(msgs, index);
    if (!message_has_thinking(m)) return;
    char buf[32];
    think_bind_hex(think_prefix_hash(msgs, index), buf, sizeof buf);
    cJSON *old = cJSON_GetObjectItemCaseSensitive(m, "think_bind");
    if (cJSON_IsString(old)) cJSON_SetValuestring(old, buf);
    else cJSON_AddStringToObject(m, "think_bind", buf);
}
int messages_thinking_cut(cJSON *msgs) {
    if (!messages_has_thinking(msgs, 0)) return -1;
    uint64_t h = 14695981039346656037ULL;
    int n = cJSON_GetArraySize(msgs);
    for (int i = 0; i < n; i++) {
        cJSON *m = cJSON_GetArrayItem(msgs, i);
        cJSON *b = cJSON_GetObjectItemCaseSensitive(m, "think_bind");
        if (message_has_thinking(m) && cJSON_IsString(b) && b->valuestring[0]) {
            char buf[32];
            think_bind_hex(h, buf, sizeof buf);
            if (strcmp(buf, b->valuestring)) return i;   /* this block and every later one: a gap is refused too */
        }
        h = think_hash_message(h, m);
    }
    return -1;
}

int messages_repair(cJSON *msgs) {
    int fixed = 0;
    for (int i = 0; i < cJSON_GetArraySize(msgs); i++) {
        cJSON *m = cJSON_GetArrayItem(msgs, i);
        cJSON *c = cJSON_GetObjectItemCaseSensitive(m, "content");
        if (cJSON_IsString(c) && !utf8_ok(c->valuestring, strlen(c->valuestring))) {
            char *clean = utf8_fix(c->valuestring);
            cJSON_SetValuestring(c, clean); free(clean); fixed++;
        }
        cJSON *tc = cJSON_GetObjectItemCaseSensitive(m, "tool_calls");
        if (strcmp(msg_role(m), "assistant") || !cJSON_IsArray(tc)) continue;
        /* the run of tool results that follows this reply: each call needs one of them */
        int end = i + 1;
        while (end < cJSON_GetArraySize(msgs) && !strcmp(msg_role(cJSON_GetArrayItem(msgs, end)), "tool")) end++;
        cJSON *call;
        cJSON_ArrayForEach(call, tc) {
            cJSON *id = cJSON_GetObjectItemCaseSensitive(call, "id");
            cJSON *fn = cJSON_GetObjectItemCaseSensitive(call, "function");
            cJSON *nm = fn ? cJSON_GetObjectItemCaseSensitive(fn, "name") : NULL;
            if (!cJSON_IsString(id) || !id->valuestring[0]) continue;   /* no id, nothing to match it by */
            bool answered = false;
            for (int k = i + 1; k < end && !answered; k++) {
                cJSON *rid = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(msgs, k), "tool_call_id");
                answered = cJSON_IsString(rid) && !strcmp(rid->valuestring, id->valuestring);
            }
            if (answered) continue;
            cJSON_InsertItemInArray(msgs, end, orphan_result(cJSON_IsString(nm) ? nm->valuestring : "?", id));
            end++; fixed++;
        }
        i = end - 1;
    }
    return fixed;
}

/* one message as a block, or NULL when it says nothing (an assistant turn that only called the advisor) */
static char *transcript_block(cJSON *m, size_t budget) {
    cJSON *role = cJSON_GetObjectItemCaseSensitive(m, "role"), *c = cJSON_GetObjectItemCaseSensitive(m, "content");
    const char *r = cJSON_IsString(role) ? role->valuestring : "user";
    const char *text = cJSON_IsString(c) ? c->valuestring : "";
    size_t share = budget / 4;   /* no single message may crowd the others out */
    #define CAP(n) ((size_t)(n) < share ? (size_t)(n) : share)
    sbuf b; sb_init(&b);
    if (!strcmp(r, "tool")) {
        cJSON *tn = cJSON_GetObjectItemCaseSensitive(m, "tool_name");
        sb_printf(&b, "[result of %s]\n", cJSON_IsString(tn) ? tn->valuestring : "tool");
        sb_put_cut(&b, *text ? text : "(empty)", CAP(TRANSCRIPT_RESULT_CAP));
    } else if (!strcmp(r, "assistant")) {
        sbuf calls; sb_init(&calls);
        cJSON *tc = cJSON_GetObjectItemCaseSensitive(m, "tool_calls"), *call;
        cJSON_ArrayForEach(call, tc) {
            cJSON *fn = cJSON_GetObjectItemCaseSensitive(call, "function");
            cJSON *nm = fn ? cJSON_GetObjectItemCaseSensitive(fn, "name") : NULL;
            cJSON *args = fn ? cJSON_GetObjectItemCaseSensitive(fn, "arguments") : NULL;
            if (!cJSON_IsString(nm) || !strcmp(nm->valuestring, "advisor")) continue;   /* the question is handed over separately */
            char *a = cJSON_IsString(args) ? xstrdup(args->valuestring) : args ? cJSON_PrintUnformatted(args) : xstrdup("{}");
            size_t al = strlen(a), cut = al > TRANSCRIPT_ARGS_CAP ? TRANSCRIPT_ARGS_CAP : al;
            while (cut && cut < al && ((unsigned char)a[cut] & 0xC0) == 0x80) cut--;
            sb_printf(&calls, "\n→ %s(%.*s%s)", nm->valuestring, (int)cut, a, cut < al ? "…" : "");
            free(a);
        }
        if (!*text && !calls.len) { sb_free(&calls); return NULL; }
        sb_puts(&b, "[agent]\n");
        sb_put_cut(&b, text, CAP(TRANSCRIPT_AGENT_CAP));
        if (calls.len) sb_puts(&b, *text ? calls.data : calls.data + 1);
        sb_free(&calls);
    } else {
        sb_puts(&b, "[user]\n");
        sb_put_cut(&b, *text ? text : "(empty)", CAP(TRANSCRIPT_USER_CAP));
    }
    #undef CAP
    sb_puts(&b, "\n\n");
    return sb_detach(&b);
}

char *transcript_text(cJSON *msgs, int keep, size_t budget) {
    int n = cJSON_GetArraySize(msgs), i = 0;
    char **blk = xmalloc(sizeof(char*) * (size_t)n);
    bool *in = xmalloc(sizeof(bool) * (size_t)n);
    cJSON *m;
    cJSON_ArrayForEach(m, msgs) { blk[i] = transcript_block(m, budget); in[i] = false; i++; }
    size_t used = 0;
    if (keep >= 0 && keep < n && blk[keep]) { in[keep] = true; used = strlen(blk[keep]); }
    for (i = n - 1; i >= 0; i--) {   /* newest first, and no holes: stop at the first that does not fit */
        if (in[i] || !blk[i]) continue;
        size_t l = strlen(blk[i]);
        if (used + l > budget) break;
        in[i] = true; used += l;
    }
    sbuf o; sb_init(&o); sb_append(&o, "", 0);
    int gap = 0;
    for (i = 0; i < n; i++) {
        if (!blk[i]) continue;
        if (!in[i]) { gap++; continue; }
        if (gap) { sb_printf(&o, "[… %d earlier message%s left out to fit …]\n\n", gap, gap == 1 ? "" : "s"); gap = 0; }
        sb_puts(&o, blk[i]);
    }
    for (i = 0; i < n; i++) free(blk[i]);
    free(blk); free(in);
    return sb_detach(&o);
}


/* Changed lines of a unified diff: the lines that add or remove text, not the ---/+++ headers. */
int diff_changed_lines(const char *d) {
    int n = 0;
    for (const char *p = d ? d : ""; *p; ) {
        if ((*p == '+' && strncmp(p, "+++", 3)) || (*p == '-' && strncmp(p, "---", 3))) n++;
        const char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    return n;
}

/* What counts as a tool call that failed, for the advisor stepping in: a result that is an error,
 * or a shell command whose last line says it did not exit with 0. A consultation that could not
 * be had is not one — asking the advisor about the advisor helps nobody. */
bool tool_result_failed(const char *name, const char *result, bool error) {
    if (!name || !strcmp(name, "advisor")) return false;
    if (error) return true;
    if (strcmp(name, "bash") || !result) return false;
    const char *p = NULL;
    for (const char *q = result; (q = strstr(q, "exit code: ")); q += 11) p = q;   /* the last one: the command's output may say it too */
    return p && atoi(p + 11) != 0;
}

/* ---------- how many sub-agents run at once (/effort parallel) ---------- */
int parallel_slots(int configured, int calls) {
    if (configured > 0) return configured > ORCH_PARALLEL_MAX ? ORCH_PARALLEL_MAX : configured;
    /* automatic: the model split the work into as many parts as it judged it has, so the reply's size is the measure of it */
    return calls < 2 ? 2 : calls > PARALLEL_AUTO_MAX ? PARALLEL_AUTO_MAX : calls;
}
int parallel_parse(const char *v, bool *on, int *n) {
    char w1[32] = "", w2[32] = "", extra[32] = "";
    int k = sscanf(v ? v : "", "%31s %31s %31s", w1, w2, extra);
    *on = true; *n = -1;
    if (k < 1 || k > 2) return -1;
    const char *num = w1;
    if (!strcmp(w1, "off")) { if (k != 1) return -1; *on = false; return 0; }
    if (!strcmp(w1, "on")) { if (k == 1) return 0; num = w2; }
    else if (k != 1) return -1;
    if (!strcmp(num, "auto")) { *n = 0; return 0; }
    char *end; long x = strtol(num, &end, 10);
    if (*end || end == num || x < 1 || x > ORCH_PARALLEL_MAX) return -1;
    *n = (int)x;
    return 0;
}
int task_isolation(const char *task_arg, const char *agent_key) {
    const char *v[2] = { task_arg, agent_key };
    int r = 0;
    for (int i = 0; i < 2; i++) {
        if (!v[i] || !*v[i] || !strcasecmp(v[i], "none")) continue;
        if (!strcasecmp(v[i], "worktree")) r = 1; else return -1;
    }
    return r;
}

/* "LGTM", "LGTM.", "LGTM — the change is correct and complete": nothing to act on. "LGTM, but
 * the test for X is missing" is advice all the same, and goes to the agent. Taking an approval
 * for advice costs a round of the main model, which on a small machine is minutes; taking advice
 * for an approval loses what the advisor found — so a short sentence after it is still an
 * approval, one that objects to anything is not. */

bool advisor_approves(const char *advice) {
    while (advice && (*advice == ' ' || *advice == '\n' || *advice == '*')) advice++;
    if (!advice || strncasecmp(advice, ADVISOR_REVIEW_OK, strlen(ADVISOR_REVIEW_OK))) return false;
    /* words that object, or make it conditional — not ones an approval uses as readily
     * ("the fix is right", "the tests still pass", "nothing to add") */
    static const char *OBJECTIONS[] = { "but", "however", "except", "though", "although", "once", "unless", "until", "missing", "should",
                                        "must", "need", "needs", "wrong", "not", "bug", "fails", "failing", "instead", NULL };
    int words = 0;
    for (const char *c = advice + strlen(ADVISOR_REVIEW_OK); *c; ) {
        while (*c && !isalnum((unsigned char)*c)) c++;
        const char *w = c;
        while (*c && (isalnum((unsigned char)*c) || *c == '\'')) c++;
        if (c == w) break;
        if (++words > 15) return false;
        for (int i = 0; OBJECTIONS[i]; i++)
            if ((size_t)(c - w) == strlen(OBJECTIONS[i]) && !strncasecmp(w, OBJECTIONS[i], (size_t)(c - w))) return false;
    }
    return true;
}


/* The one user message of an advisor call. What matters most stands last — the question, and
 * who the reader is: a server that has to cut an over-long prompt keeps the end of it. */
char *advisor_brief(cJSON *msgs, int keep, size_t budget, const char *env, bool plan_mode, const char *rules, const char *question, int words) {
    sbuf b; sb_init(&b);
    sb_printf(&b, "# Environment\n%s\n", env ? env : "");
    if (plan_mode) sb_puts(&b, "The agent is in plan mode: it may only read, and has to present a plan instead of changing files.\n");
    if (rules && *rules) {
        size_t cap = budget / 4 < ADVISOR_RULES_MAX ? budget / 4 : ADVISOR_RULES_MAX;
        sb_puts(&b, "\n# The project's rules (the agent works under them; so must your advice)\n");
        sb_put_cut(&b, rules, cap);
        sb_putc(&b, '\n');
    }
    if (!question) question = "";
    while (*question == ' ' || *question == '\n') question++;
    size_t qlen = strlen(question), qcap = qlen > ADVISOR_QUESTION_MAX ? ADVISOR_QUESTION_MAX : qlen;
    while (qcap && qcap < qlen && ((unsigned char)question[qcap] & 0xC0) == 0x80) qcap--;
    size_t fixed = b.len + qcap + 600;   /* the headings and the closing lines */
    char *tr = transcript_text(msgs, keep, budget > fixed + 1024 ? budget - fixed : 1024);
    sb_printf(&b, "\n# The agent's conversation so far\n"
                  "[user] is the human, [agent] the agent (→ marks a tool call), [result of …] what a tool returned; long texts lose their middle.\n\n%s", tr);
    free(tr);
    sb_puts(&b, "# What the agent asks you\n");
    if (qcap) sb_printf(&b, "%.*s%s\n", (int)qcap, question, qcap < qlen ? "…" : "");
    else sb_puts(&b, "(It did not say. Review where it stands and tell it what to do next.)\n");
    sb_printf(&b, "\nAnswer the agent now — verdict first, then the steps, under about %d words. "
                  "You are the advisor, not the agent: do not continue the conversation above and do not call tools.\n", words > 0 ? words : 400);
    return sb_detach(&b);
}

/* A model whose thinking the server does not split off writes it into the answer as
 * <think>…</think>; the agent is to get the advice, not the way there. */
const char *strip_think_block(const char *s) {
    while (*s == ' ' || *s == '\n' || *s == '\r' || *s == '\t') s++;
    if (strncmp(s, "<think>", 7)) return s;
    const char *e = strstr(s, "</think>");
    if (!e) return s + strlen(s);   /* it never finished thinking: there is no answer */
    e += 8;
    while (*e == ' ' || *e == '\n' || *e == '\r' || *e == '\t') e++;
    return e;
}

/* ---------- syntax highlighting for code in a fenced block ----------
 * Basic and by the fence's name: keywords, strings, comments and numbers, for the usual languages. The
 * escapes are the only thing added — the text, and so its columns, is what it was. `base` is the colour the
 * code is printed in: each token ends by going back to it. A language not known is left as it is. */
typedef enum { HL_NONE, HL_C, HL_PY, HL_SH, HL_JSON } hl_lang;
static hl_lang hl_language(const char *name) {
    static const struct { const char *n; hl_lang l; } NAMES[] = {
        { "c", HL_C }, { "h", HL_C }, { "cpp", HL_C }, { "c++", HL_C }, { "cc", HL_C }, { "hpp", HL_C }, { "java", HL_C },
        { "js", HL_C }, { "javascript", HL_C }, { "ts", HL_C }, { "typescript", HL_C }, { "go", HL_C }, { "rust", HL_C },
        { "rs", HL_C }, { "cs", HL_C }, { "csharp", HL_C }, { "swift", HL_C }, { "kotlin", HL_C }, { "php", HL_C }, { "scala", HL_C },
        { "py", HL_PY }, { "python", HL_PY }, { "python3", HL_PY },
        { "sh", HL_SH }, { "bash", HL_SH }, { "shell", HL_SH }, { "zsh", HL_SH }, { "console", HL_SH },
        { "json", HL_JSON }, { "jsonc", HL_JSON },
    };
    for (size_t i = 0; i < sizeof NAMES / sizeof *NAMES; i++)
        if (!strcasecmp(name, NAMES[i].n)) return NAMES[i].l;
    return HL_NONE;
}
static bool hl_keyword(hl_lang l, const char *w, size_t n) {
    static const char *const C_KW[] = { "auto", "break", "case", "catch", "char", "class", "const", "continue", "default", "do", "double",
        "else", "enum", "extern", "false", "final", "finally", "float", "for", "func", "fn", "function", "go", "if", "impl", "import",
        "in", "int", "interface", "let", "long", "match", "mut", "new", "nil", "null", "package", "private", "protected", "public",
        "return", "short", "signed", "sizeof", "static", "struct", "super", "switch", "this", "throw", "true", "try", "type", "typedef",
        "union", "unsigned", "use", "var", "void", "volatile", "while", "export", "from", "async", "await", "yield", "self",
        "bool", "string", "undefined", "pub", "mod", "where", "trait", "defer", "select", "chan", "range", "readonly", NULL };
    static const char *const PY_KW[] = { "and", "as", "assert", "async", "await", "break", "class", "continue", "def", "del", "elif",
        "else", "except", "False", "finally", "for", "from", "global", "if", "import", "in", "is", "lambda", "None", "nonlocal", "not",
        "or", "pass", "raise", "return", "True", "try", "while", "with", "yield", "self", NULL };
    static const char *const SH_KW[] = { "case", "do", "done", "elif", "else", "esac", "export", "fi", "for", "function", "if", "in",
        "local", "return", "select", "then", "until", "while", "readonly", "unset", "declare", NULL };
    static const char *const JSON_KW[] = { "true", "false", "null", NULL };
    const char *const *list = l == HL_C ? C_KW : l == HL_PY ? PY_KW : l == HL_SH ? SH_KW : JSON_KW;
    for (int i = 0; list[i]; i++) if (strlen(list[i]) == n && !strncmp(list[i], w, n)) return true;
    return false;
}

void highlight_line(const char *lang, const char *line, sbuf *out, const char *base) {
    hl_lang l = hl_language(lang ? lang : "");
    if (l == HL_NONE || !line) { sb_puts(out, line ? line : ""); return; }
    bool hash = l == HL_PY || l == HL_SH;          /* comments: '#' … the end of the line */
    bool slash = l == HL_C;                        /* comments: '//' to the end, and a block comment within the line */
    const char *p = line;
    while (*p) {
        if ((hash && *p == '#') || (slash && p[0] == '/' && p[1] == '/')) {
            sb_puts(out, C_GRAY); sb_puts(out, p); sb_puts(out, C_RESET); sb_puts(out, base); return;
        }
        if (slash && p[0] == '/' && p[1] == '*') {
            const char *e = strstr(p + 2, "*/"); size_t n = e ? (size_t)(e + 2 - p) : strlen(p);
            sb_puts(out, C_GRAY); sb_append(out, p, n); sb_puts(out, C_RESET); sb_puts(out, base);
            p += n; continue;
        }
        if (*p == '"' || *p == '\'') {
            char q = *p; const char *s = p++;
            while (*p && *p != q) { if (*p == '\\' && p[1]) p++; p++; }
            if (*p) p++;
            sb_puts(out, C_GREEN); sb_append(out, s, (size_t)(p - s)); sb_puts(out, C_RESET); sb_puts(out, base);
            continue;
        }
        if (isdigit((unsigned char)*p) && !(p > line && (isalnum((unsigned char)p[-1]) || p[-1] == '_'))) {
            const char *s = p;
            while (isalnum((unsigned char)*p) || *p == '.' || *p == '_') p++;
            sb_puts(out, C_YELLOW); sb_append(out, s, (size_t)(p - s)); sb_puts(out, C_RESET); sb_puts(out, base);
            continue;
        }
        if (isalpha((unsigned char)*p) || *p == '_') {
            const char *s = p;
            while (isalnum((unsigned char)*p) || *p == '_') p++;
            if (hl_keyword(l, s, (size_t)(p - s))) { sb_puts(out, C_MAGENTA); sb_append(out, s, (size_t)(p - s)); sb_puts(out, C_RESET); sb_puts(out, base); }
            else sb_append(out, s, (size_t)(p - s));
            continue;
        }
        sb_putc(out, *p++);
    }
}

/* ---------- the git branch of a directory (the status bar's location line) ----------
 * The .git of dir or of the nearest directory above it (a file there, as a linked worktree has, points to
 * its git directory). Writes the branch name, or the first seven digits of the commit a detached HEAD is on,
 * into out. 1 when dir is in a repository, else 0. Reads only: a few small files, so it can run at every redraw. */
int git_branch(const char *dir, char *out, size_t n) {
    char cur[4096], gitp[4200], head[4300];
    if (!dir || !*dir || strlen(dir) >= sizeof cur) return 0;
    snprintf(cur, sizeof cur, "%s", dir);
    for (;;) {
        snprintf(gitp, sizeof gitp, "%s/.git", cur);
        /* opened once and asked through the descriptor (a stat, then an open of the name, could see another file) */
        int fd = open(gitp, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            struct stat st;
            if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) { close(fd); snprintf(head, sizeof head, "%s/HEAD", gitp); }
            else {   /* "gitdir: PATH": a linked worktree */
                FILE *f = fdopen(fd, "r"); char line[1024] = "";
                if (!f) { close(fd); return 0; }
                if (!fgets(line, sizeof line, f)) line[0] = 0;
                fclose(f);
                size_t l = strlen(line); while (l && (line[l-1] == '\n' || line[l-1] == '\r')) line[--l] = 0;
                if (strncmp(line, "gitdir: ", 8)) return 0;
                if (line[8] == '/') snprintf(head, sizeof head, "%s/HEAD", line + 8);
                else snprintf(head, sizeof head, "%s/%s/HEAD", cur, line + 8);
            }
            break;
        }
        if (!strcmp(cur, "/")) return 0;   /* the root: no repository */
        char *slash = strrchr(cur, '/');
        if (!slash) return 0;   /* a relative name ("?" when getcwd failed) has nothing above it */
        if (slash == cur) strcpy(cur, "/"); else *slash = 0;
    }
    FILE *f = fopen(head, "r");
    if (!f) return 0;
    char line[512] = "";
    if (!fgets(line, sizeof line, f)) line[0] = 0;
    fclose(f);
    size_t l = strlen(line); while (l && (line[l-1] == '\n' || line[l-1] == '\r')) line[--l] = 0;
    if (!strncmp(line, "ref: refs/heads/", 16)) snprintf(out, n, "%s", line + 16);
    else if (strlen(line) >= 7) snprintf(out, n, "%.7s", line);   /* detached: the commit */
    else snprintf(out, n, "%s", "HEAD");
    return 1;
}

/* Skip an OSC/DCS/APC/PM/SOS string payload starting at byte i until BEL, ST (ESC \), UTF-8 ST (C2 9C),
 * or raw 8-bit ST (0x9C) — advancing cleanly over valid multibyte UTF-8 so embedded 0x9C bytes inside
 * valid characters (e.g. U+201C "\xe2\x80\x9c" or U+00DC "\xc3\x9c") never terminate the sequence early. */
static size_t esc_skip_string(const unsigned char *p, size_t i, size_t n) {
    while (i < n) {
        unsigned char c = p[i];
        if (c == 0x07) return i + 1;
        if (c == 0x1b && i + 1 < n && p[i + 1] == '\\') return i + 2;
        if (c == 0xc2 && i + 1 < n && p[i + 1] == 0x9c) return i + 2;
        if (c >= 0xc2 && c <= 0xf4) {
            size_t ulen = utf8_seq_len(p + i, n - i);
            if (ulen > 1) { i += ulen; continue; }
        }
        if (c == 0x9c) return i + 1;
        i++;
    }
    return n;
}

/* Return bytes consumed if s[0..n) starts with an ESC, raw C1, or UTF-8 C1 sequence; 0 otherwise. */
size_t term_esc_skip(const char *s, size_t n) {
    if (!s || n == 0) return 0;
    const unsigned char *p = (const unsigned char *)s;
    unsigned char c0 = p[0];
    if (c0 == 0x1b) {
        if (n < 2) return 1;
        unsigned char c1 = p[1];
        if (c1 == '[') {   /* CSI: params + intermediate bytes, final 0x40..0x7e */
            size_t i = 2;
            while (i < n && (p[i] < 0x40 || p[i] > 0x7e)) i++;
            return i < n ? i + 1 : n;
        }
        if (c1 == ']' || c1 == 'P' || c1 == '_' || c1 == '^' || c1 == 'X')
            return esc_skip_string(p, 2, n);
        if (c1 >= 0x80) return 1;   /* do not slice a following multibyte UTF-8 character */
        return 2;
    }
    if (c0 == 0x9b) {
        size_t i = 1;
        while (i < n && (p[i] < 0x40 || p[i] > 0x7e)) i++;
        return i < n ? i + 1 : n;
    }
    if (c0 == 0x9d || c0 == 0x90 || c0 == 0x9e || c0 == 0x9f || c0 == 0x98)
        return esc_skip_string(p, 1, n);
    if (c0 == 0xc2 && n >= 2) {
        unsigned char c1 = p[1];
        if (c1 == 0x9b) {
            size_t i = 2;
            while (i < n && (p[i] < 0x40 || p[i] > 0x7e)) i++;
            return i < n ? i + 1 : n;
        }
        if (c1 == 0x9d || c1 == 0x90 || c1 == 0x9e || c1 == 0x9f || c1 == 0x98)
            return esc_skip_string(p, 2, n);
        if (c1 >= 0x80 && c1 <= 0x9f) return 2;
    }
    return 0;
}

static bool is_sgr_seq(const char *s, size_t n) {
    if (n < 3 || (unsigned char)s[0] != 0x1b || s[1] != '[' || s[n - 1] != 'm') return false;
    for (size_t i = 2; i < n - 1; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!((c >= '0' && c <= '9') || c == ';' || c == ':')) return false;
    }
    return true;
}

/* Canonical UTF-8-preserving sanitizer for untrusted text. Always NUL-terminates `b`.
 * Strips ESC/CSI/OSC/DCS/APC/PM/SOS, raw & UTF-8 C1 controls, C0/DEL (subject to `flags`),
 * and any invalid/stray UTF-8 bytes (including 0xA0..0xBF after a truncated ESC sequence).
 * With SAN_SHOW_CTRL, control/escape/C1 bytes are rendered visibly without swallowing what follows. */
void sb_put_clean(sbuf *b, const char *s, size_t n, unsigned flags) {
    if (!b) return;
    if (!s || !n) { sb_append(b, "", 0); return; }
    bool keep_nl = (flags & SAN_KEEP_NL) != 0;
    bool keep_tab = (flags & SAN_KEEP_TAB) != 0;
    bool ctrl_space = (flags & SAN_CTRL_SPACE) != 0;
    bool keep_sgr = (flags & SAN_KEEP_SGR) != 0;
    bool show_ctrl = (flags & SAN_SHOW_CTRL) != 0;
    const unsigned char *p = (const unsigned char *)s;
    for (size_t i = 0; i < n; ) {
        unsigned char c = p[i];
        if (c == 0x1b) {
            if (show_ctrl && !keep_sgr) { sb_puts(b, "^["); i++; continue; }
            size_t sk = term_esc_skip(s + i, n - i);
            if (!sk) sk = 1;
            if (keep_sgr && is_sgr_seq(s + i, sk)) sb_append(b, s + i, sk);
            else if (show_ctrl) { sb_puts(b, "^["); sk = 1; }
            i += sk;
            continue;
        }
        if (c < 0x80) {
            if (c == '\n') {
                if (keep_nl) sb_putc(b, '\n');
                else if (show_ctrl) sb_puts(b, "^J");
                else if (ctrl_space) sb_putc(b, ' ');
                i++; continue;
            }
            if (c == '\t') {
                if (ctrl_space) sb_puts(b, "    ");
                else if (keep_tab) sb_putc(b, '\t');
                else if (show_ctrl) sb_puts(b, "^I");
                i++; continue;
            }
            if (c < 0x20 || c == 0x7f) {
                if (show_ctrl) { sb_putc(b, '^'); sb_putc(b, c == 0x7f ? '?' : (char)('@' + c)); }
                else if (ctrl_space) sb_putc(b, ' ');
                i++; continue;
            }
            sb_putc(b, (char)c);
            i++;
            continue;
        }
        if (c == 0xc2 && i + 1 < n && p[i + 1] >= 0x80 && p[i + 1] <= 0x9f) {
            if (show_ctrl) { sb_printf(b, "\\x%02x", p[i + 1]); i += 2; continue; }
            size_t sk = term_esc_skip(s + i, n - i);
            i += sk ? sk : 2;
            continue;
        }
        size_t ulen = utf8_seq_len(p + i, n - i);
        if (ulen > 1) {
            sb_append(b, s + i, ulen);
            i += ulen;
            continue;
        }
        if (c >= 0x80 && c <= 0x9f) {
            if (show_ctrl) { sb_printf(b, "\\x%02x", c); i++; continue; }
            size_t sk = term_esc_skip(s + i, n - i);
            i += sk ? sk : 1;
            continue;
        }
        if (show_ctrl) sb_printf(b, "\\x%02x", c);
        i++;   /* drop invalid lead or stray UTF-8 continuation byte (0xA0..0xBF) */
    }
    sb_append(b, "", 0);
}

/* The text goes on the end of a sub-agent's log, as plain text: escape sequences and control
 * bytes other than tab and newline are dropped (a fold body is written into the model, where a
 * CR or an ESC would move the cursor). Past `cap` bytes the front goes, cut after a line break,
 * with a note that lines were dropped. */
void agent_log_add(sbuf *log, const char *text, size_t cap) {
    static const char NOTE[] = "… earlier lines dropped\n";
    size_t nl = strlen(NOTE);
    if (text) sb_put_clean(log, text, strlen(text), SAN_KEEP_NL | SAN_KEEP_TAB);
    if (log->len <= cap) return;
    size_t keep = cap > nl ? cap - nl : 0;   /* what stays, the note included, is at most cap */
    size_t cut = log->len - keep;            /* at least one byte goes */
    while (cut < log->len && log->data[cut - 1] != '\n') cut++;
    memmove(log->data, log->data + cut, log->len - cut);
    log->len -= cut;
    sbuf b; sb_init(&b);
    sb_append(&b, NOTE, nl); sb_append(&b, log->data, log->len);
    sb_free(log); *log = b;
}

/* "[Pasted text #K +N lines]" at s[i..]: its K and N and the byte after it, or false */
static bool paste_token_at(const char *s, size_t len, size_t i, int *k, int *nl, size_t *end) {
    static const char HEAD[] = "[Pasted text #";
    size_t h = sizeof HEAD - 1;
    if (i + h > len || memcmp(s + i, HEAD, h)) return false;
    size_t p = i + h; long kv = 0, nv = 0;
    if (p >= len || s[p] < '0' || s[p] > '9') return false;
    while (p < len && s[p] >= '0' && s[p] <= '9' && kv < 100000) kv = kv * 10 + (s[p++] - '0');
    if (kv < 1 || p + 2 > len || memcmp(s + p, " +", 2)) return false;
    p += 2;
    if (p >= len || s[p] < '0' || s[p] > '9') return false;
    while (p < len && s[p] >= '0' && s[p] <= '9' && nv < 100000) nv = nv * 10 + (s[p++] - '0');
    if (nv < 1 || p + 7 > len || memcmp(s + p, " lines]", 7)) return false;
    *k = (int)kv; *nl = (int)nv; *end = p + 7;
    return true;
}
size_t paste_tokens(const char *s, size_t len, size_t (*sp)[2], int *ks, int *ns, size_t max) {
    size_t n = 0;
    for (size_t i = 0; i < len && n < max; i++) {
        int k, nl; size_t end;
        if (s[i] == '[' && paste_token_at(s, len, i, &k, &nl, &end)) {
            if (sp) { sp[n][0] = i; sp[n][1] = end; }
            if (ks) ks[n] = k;
            if (ns) ns[n] = nl;
            n++; i = end - 1;
        }
    }
    return n;
}
bool paste_is_block(const char *t, size_t n, int *lines) {
    int nl = 0;
    for (size_t i = 0; i < n; i++) if (t[i] == '\n') nl++;
    if (n && t[n - 1] != '\n') nl++;
    if (lines) *lines = nl;
    return nl > PASTE_LINES || n > PASTE_BYTES;
}

char *paste_clean(const char *s, size_t n, size_t *out_len) {
    sbuf q; sb_init(&q);
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '\r') { if (i + 1 < n && s[i + 1] == '\n') continue; c = '\n'; }
        if ((unsigned char)c < 32 && c != '\n' && c != '\t') continue;
        if (c == 127) continue;
        sb_putc(&q, c);
    }
    if (utf8_ok(q.data ? q.data : "", q.len)) {
        if (out_len) *out_len = q.len;
        return sb_detach(&q);
    }
    /* a byte that is not UTF-8 becomes U+FFFD here, as the request path would make it (messages_repair) */
    char *fixed = utf8_fix(q.data ? q.data : "");
    sb_free(&q);
    if (out_len) *out_len = strlen(fixed);
    return fixed;
}

/* The rows a pasted text shows in a window `width` columns wide: one column per code point (as the ANSI viewer always
 * counted), each line cut where the width runs out. Returns a malloc'd array of {offset, length} into t, *nout rows;
 * an empty line is one empty row. Both screens show a paste with this, so they wrap it the same way. */
static size_t paste_char_len(unsigned char c) {
    return c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
}
size_t (*paste_rows(const char *t, int width, size_t *nout))[2] {
    if (width < 1) width = 1;
    size_t cap = 64, n = 0, len = strlen(t);
    size_t (*rw)[2] = xmalloc(sizeof *rw * cap);
    for (size_t off = 0; ; ) {
        const char *nl = strchr(t + off, '\n');
        size_t ll = nl ? (size_t)(nl - (t + off)) : len - off;
        size_t st = 0;
        do {
            size_t i = st; int w = 0;
            while (i < ll && w < width) { size_t k = paste_char_len((unsigned char)t[off + i]); i += k; w++; }
            if (i > ll) i = ll;
            if (n == cap) { cap *= 2; rw = xrealloc(rw, sizeof *rw * cap); }
            rw[n][0] = off + st; rw[n][1] = i - st; n++;
            st = i;
        } while (st < ll);
        if (!nl) break;
        off += ll + 1;
    }
    *nout = n;
    return rw;
}

char *paste_expand(const char *s, size_t len, const char *const *texts, const int *lines, int n) {
    sbuf o; sb_init(&o);
    for (size_t i = 0; i < len; i++) {
        int k, nl; size_t end;
        if (s[i] == '[' && paste_token_at(s, len, i, &k, &nl, &end) && k <= n && nl == lines[k - 1]) {
            sb_puts(&o, texts[k - 1]); i = end - 1;
        } else sb_putc(&o, s[i]);
    }
    return sb_detach(&o);
}

/* A suggested next message, as the prompt shows it (see term_hint_set): the model's reply to the
 * suggestion call, cleaned. The first line only, without the quotes or the "User:" label a model
 * adds, no control byte (it is drawn raw into the field), at most SUGGEST_MAX bytes. NULL when there
 * is nothing to offer: an empty reply, NO_SUGGESTION, or a reply cut off by its token cap (cut).
 * Malloc'd. */
char *suggest_clean(const char *raw, bool cut) {
    if (!raw || cut) return NULL;
    sbuf b; sb_init(&b);
    for (const char *p = raw; *p && *p != '\n' && *p != '\r'; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 32 || c == 127) continue;
        sb_putc(&b, (char)c);
    }
    const char *s = b.data; size_t n = b.len;
    while (n && isspace((unsigned char)*s)) { s++; n--; }
    while (n && isspace((unsigned char)s[n - 1])) n--;
    if (n >= 5 && !strncasecmp(s, "user:", 5)) { s += 5; n -= 5; while (n && isspace((unsigned char)*s)) { s++; n--; } }
    while (n >= 2 && strchr("\"'`", s[0]) && s[n - 1] == s[0]) { s++; n -= 2; }
    while (n && isspace((unsigned char)*s)) { s++; n--; }
    while (n && isspace((unsigned char)s[n - 1])) n--;
    char *out = NULL;
    if (n) {
        char *line = xstrndup(s, n);
        if (!strstr(line, "NO_SUGGESTION")) out = xstrndup(line, utf8_cut(line, n, SUGGEST_MAX));
        free(line);
    }
    sb_free(&b);
    return out;
}

/* ---------- shared embedding helpers (ollama.c, provider.c) ---------- */
char *embed_build_request(const char *model, const char *const *inputs, int n) {
    cJSON *req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "model", model ? model : "");
    cJSON *arr = cJSON_AddArrayToObject(req, "input");
    for (int i = 0; i < n; i++) cJSON_AddItemToArray(arr, cJSON_CreateString(inputs[i] ? inputs[i] : ""));
    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    return body;
}

int embed_normalize_rows(cJSON *rows, int expected, bool indexed, float **vecs_out, int *dim_out, char *err, size_t err_n) {
    *vecs_out = NULL; *dim_out = 0;
    if (!cJSON_IsArray(rows) || expected <= 0 || cJSON_GetArraySize(rows) != expected) {
        if (err && err_n) snprintf(err, err_n, "expected %d embeddings, got %d", expected, cJSON_IsArray(rows) ? cJSON_GetArraySize(rows) : 0);
        return -1;
    }
    cJSON *first = cJSON_GetArrayItem(rows, 0);
    cJSON *femb = indexed ? (first ? cJSON_GetObjectItemCaseSensitive(first, "embedding") : NULL) : first;
    int dim = cJSON_IsArray(femb) ? cJSON_GetArraySize(femb) : 0;
    if (dim <= 0 || dim > 8192) {
        if (err && err_n) snprintf(err, err_n, "invalid embedding dimension %d", dim);
        return -1;
    }
    if ((size_t)expected > SIZE_MAX / (size_t)dim / sizeof(float)) {
        if (err && err_n) snprintf(err, err_n, "embedding matrix too large");
        return -1;
    }
    float *buf = xmalloc(sizeof(float) * (size_t)expected * (size_t)dim);
    bool *seen = indexed ? xmalloc(sizeof(bool) * (size_t)expected) : NULL;
    if (seen) memset(seen, 0, sizeof(bool) * (size_t)expected);
    for (int i = 0; i < expected; i++) {
        cJSON *item = cJSON_GetArrayItem(rows, i);
        int slot = i;
        cJSON *emb = item;
        if (indexed) {
            cJSON *idxv = item ? cJSON_GetObjectItemCaseSensitive(item, "index") : NULL;
            if (idxv) {
                if (!cJSON_IsNumber(idxv) || !isfinite(idxv->valuedouble) || idxv->valuedouble < 0 || idxv->valuedouble >= expected) slot = -1;
                else slot = (int)idxv->valuedouble;
            }
            emb = item ? cJSON_GetObjectItemCaseSensitive(item, "embedding") : NULL;
        }
        if (slot < 0 || slot >= expected || (seen && seen[slot]) || !cJSON_IsArray(emb) || cJSON_GetArraySize(emb) != dim) {
            if (err && err_n) snprintf(err, err_n, indexed ? "malformed embedding entry %d" : "embedding %d has mismatched dimension", i);
            free(seen); free(buf);
            return -1;
        }
        if (seen) seen[slot] = true;
        float *dst = buf + (size_t)slot * (size_t)dim;
        double norm2 = 0.0;
        int k = 0;
        cJSON *v;
        cJSON_ArrayForEach(v, emb) {
            float fv = cJSON_IsNumber(v) && isfinite(v->valuedouble) ? (float)v->valuedouble : 0.0f;
            dst[k++] = fv;
            norm2 += (double)fv * (double)fv;
        }
        if (norm2 > 1e-12) {
            float inv = (float)(1.0 / sqrt(norm2));
            for (k = 0; k < dim; k++) dst[k] *= inv;
        }
    }
    free(seen);
    *vecs_out = buf;
    *dim_out = dim;
    return 0;
}

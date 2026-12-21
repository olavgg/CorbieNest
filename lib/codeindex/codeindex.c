/* codeindex — standalone pure-C11 semantic repository indexing library.
 * Pure C11 with zero external dependencies beyond libc, POSIX, and -lm. */
#define _GNU_SOURCE
#include "codeindex.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

/* Internal shorthand aliases matching the scanner/graph implementation */
typedef codeindex    repo_index;
typedef ci_sym_kind  sym_kind;
#define SYM_FUNC       CI_SYM_FUNC
#define SYM_METHOD     CI_SYM_METHOD
#define SYM_TYPE       CI_SYM_TYPE
#define SYM_ENUM       CI_SYM_ENUM
#define SYM_MACRO      CI_SYM_MACRO
#define SYM_VAR        CI_SYM_VAR
#define SYM_SECTION    CI_SYM_SECTION
#define SYM_KIND_COUNT CI_SYM_KIND_COUNT
#define sym_kind_name        ci_sym_kind_name
#define sym_kind_parse       ci_sym_kind_parse
#define idx_gitignore_match  ci_gitignore_match
#define idx_tokenize_code    ci_tokenize_code
#define idx_rrf_merge        ci_rrf_merge
#define repo_index_refresh   codeindex_refresh
#define repo_index_embed_clear codeindex_embed_clear
#define repo_index_map       codeindex_map

/* ---------- self-contained utilities (zero external deps) ---------- */
static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) { fprintf(stderr, "codeindex: out of memory\n"); abort(); }
    return p;
}
static void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) { fprintf(stderr, "codeindex: out of memory\n"); abort(); }
    return q;
}
static char *xstrndup(const char *s, size_t n) {
    char *p = xmalloc(n + 1);
    if (n) memcpy(p, s, n);
    p[n] = 0;
    return p;
}
static char *xstrdup(const char *s) { return xstrndup(s ? s : "", s ? strlen(s) : 0); }

typedef struct { char *data; size_t len, cap; } sbuf;
static void sb_init(sbuf *b) { b->data = NULL; b->len = b->cap = 0; }
static void sb_free(sbuf *b) { free(b->data); sb_init(b); }
static void sb_reserve(sbuf *b, size_t extra) {
    if (b->len + extra + 1 > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 256;
        while (nc < b->len + extra + 1) nc *= 2;
        b->data = xrealloc(b->data, nc);
        b->cap = nc;
    }
}
static void sb_append(sbuf *b, const char *s, size_t n) {
    sb_reserve(b, n);
    if (n) memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = 0;
}
static void sb_puts(sbuf *b, const char *s) { sb_append(b, s, strlen(s)); }
static void sb_putc(sbuf *b, char c) { sb_append(b, &c, 1); }
static void sb_printf(sbuf *b, const char *fmt, ...) {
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
static char *sb_detach(sbuf *b) {
    char *d = b->data ? b->data : xstrdup("");
    sb_init(b);
    return d;
}

static char *read_fd_all(int fd, size_t *len_out, size_t cap) {
    sbuf b; sb_init(&b);
    char tmp[8192];
    for (;;) {
        size_t want = sizeof tmp;
        if (cap && b.len + want > cap) want = cap - b.len;
        if (want == 0) break;
        ssize_t n = read(fd, tmp, want);
        if (n < 0) { if (errno == EINTR) continue; sb_free(&b); return NULL; }
        if (n == 0) break;
        sb_append(&b, tmp, (size_t)n);
        if (cap && b.len >= cap) break;
    }
    if (len_out) *len_out = b.len;
    if (!b.data) return xstrdup("");
    return b.data;
}

static char *read_whole_file(const char *path, size_t *len_out, size_t cap) {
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

static int write_whole_file_atomic(const char *path, const char *data, size_t len) {
    char tmp[1400];
    if (snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, (int)getpid()) >= (int)sizeof tmp) return -1;
    struct stat st;
    mode_t mode = stat(path, &st) == 0 ? (st.st_mode & 07777) : 0600;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return -1;
    for (size_t off = 0; off < len; ) {
        ssize_t k = write(fd, data + off, len - off);
        if (k < 0) { if (errno == EINTR) continue; close(fd); unlink(tmp); return -1; }
        off += (size_t)k;
    }
    int bad = fsync(fd) != 0;
    if (close(fd) != 0) bad = 1;
    if (bad || rename(tmp, path) != 0) { unlink(tmp); return -1; }
    char dir[1400]; snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash == dir) dir[1] = 0; else if (slash) *slash = 0; else snprintf(dir, sizeof dir, ".");
    int dfd = open(dir, O_RDONLY | O_DIRECTORY);
    if (dfd >= 0) { (void)fsync(dfd); close(dfd); }
    return 0;
}

static int mkdir_p(const char *path) {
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

static bool glob_match(const char *p, const char *s) {
    const char *star = NULL, *mark = NULL;
    while (*s) {
        if (*p == '*') { while (*p == '*') p++; star = p; mark = s; continue; }
        if (*p && (*p == '?' || *p == *s)) { p++; s++; continue; }
        if (!star) return false;
        p = star; s = ++mark;
    }
    while (*p == '*') p++;
    return !*p;
}

static size_t utf8_seq_len(const unsigned char *p, size_t left) {
    unsigned char c = p[0];
    size_t n = c < 0x80 ? 1 : (c >> 5) == 0x6 && c >= 0xC2 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E && c <= 0xF4 ? 4 : 0;
    if (!n || n > left) return 0;
    if (n == 1) return 1;
    unsigned lo = 0x80, hi = 0xBF;
    if (p[1] < lo || p[1] > hi) return 0;
    if (c == 0xE0) lo = 0xA0; else if (c == 0xED) hi = 0x9F; else if (c == 0xF0) lo = 0x90; else if (c == 0xF4) hi = 0x8F;
    if (p[1] < lo || p[1] > hi) return 0;
    for (size_t i = 2; i < n; i++) if (p[i] < 0x80 || p[i] > 0xBF) return 0;
    return n;
}

static bool utf8_ok(const char *s, size_t len) {
    const unsigned char *p = (const unsigned char *)s;
    for (size_t i = 0; i < len;) {
        size_t n = utf8_seq_len(p + i, len - i);
        if (!n) return false;
        i += n;
    }
    return true;
}

static char *utf8_fix(const char *s) {
    size_t len = strlen(s);
    if (utf8_ok(s, len)) return xstrdup(s);
    sbuf b; sb_init(&b);
    const unsigned char *p = (const unsigned char *)s;
    for (size_t i = 0; i < len;) {
        size_t n = utf8_seq_len(p + i, len - i);
        if (n) { sb_append(&b, s + i, n); i += n; }
        else { sb_puts(&b, "\xEF\xBF\xBD"); i++; }
    }
    return sb_detach(&b);
}

static size_t utf8_cut(const char *s, size_t len, size_t cap) {
    if (cap >= len) return len;
    size_t n = cap;
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    return n;
}

static void resolve_cache_dir(const char *override, char *out, size_t n) {
    if (override && *override) { snprintf(out, n, "%s", override); return; }
    const char *xdg = getenv("XDG_CACHE_HOME");
    if (xdg && *xdg) { snprintf(out, n, "%s/codeindex", xdg); return; }
    const char *home = getenv("HOME");
    if (!home || !*home) { struct passwd *pw = getpwuid(getuid()); home = pw ? pw->pw_dir : NULL; }
    if (home && *home) { snprintf(out, n, "%s/.cache/codeindex", home); return; }
    snprintf(out, n, "/tmp/codeindex");
}

#define IDX_MAGIC           "CNIX"
#define IDX_VERSION         8u
#define IDX_EMB_MAGIC       "CNEB"
#define IDX_EMB_VERSION     1u
#define IDX_EMBED_BATCH     32
#define IDX_QCACHE_MAX      16
#define IDX_MAX_FILES       10000
#define IDX_MAX_SYMS        100000
#define IDX_MAX_FILE_BYTES  (1024u * 1024u)
#define IDX_MAX_DEPTH       16
#define IDX_MAX_REFS_SYM    256
#define IDX_MAX_CALLERS     64
#define IDX_MAX_CALLEES     64
#define IDX_MAX_DEPS        512
#define IDX_MAX_BODY_TOKS   128
#define IDX_MAX_CALLS_SYM   256
#define IDX_MAX_NONCALLS_SYM 128
#define IDX_MAX_USES_FILE   32768
#define IDX_MAX_BODY_LINES  100
#define IDX_MAX_BODY_BYTES  (6 * 1024)
#define IDX_SYM_TOTAL_CAP   (14 * 1024)
#define IDX_SEARCH_CAP      (5 * 1024)
#define IDX_INLINE_BODY_BYTES 1200
#define FBUF_CACHE_SLOTS    16
#define SCAN_CACHE_SLOTS    32

static long stat_mtime_nsec(const struct stat *st) {
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    return (long)st->st_mtimespec.tv_nsec;
#else
    return (long)st->st_mtim.tv_nsec;
#endif
}

enum {
    LANG_OTHER = 0, LANG_C, LANG_PY, LANG_JS, LANG_RUST, LANG_GO, LANG_JAVA, LANG_SH, LANG_MAKE, LANG_MD, LANG_MANIFEST
};

typedef struct {
    int      sym_local;   /* local symbol index inside file, or -1 if file-level */
    int      line;        /* 1-based line number */
    bool     is_call;     /* true when followed by '(' or preceded by '::' */
    uint8_t  ref_kind;    /* CI_REF_* hint from scanner/extractor */
    char    *qual;        /* optional qualifier/receiver (e.g. obj, Cls, mod, self) */
    char    *ident;       /* referenced identifier */
} file_use;

typedef struct {
    int      file_id;
    int      line_start, line_end;
    sym_kind kind;
    char    *name;
    char    *parent;
    char    *sig;
    char    *doc;
    char    *body_terms;   /* space-separated unique split tokens from body */
    uint64_t body_hash;
    float    rank;
    /* derived graph links (rebuilt in memory) */
    int     *callers; int n_callers, cap_callers;
    int     *callees; int n_callees, cap_callees;
    struct { int file_id; int line; int caller_sym; uint8_t kind; } *refs;
    int      n_refs, cap_refs;
} idx_sym;

typedef struct {
    char     *rel;
    time_t    mtime;
    long      mtime_nsec;
    uint64_t  dev;
    uint64_t  ino;
    long long size;
    uint64_t  hash;
    int       lang;
    int       lines;
    char    **imports; int n_imports, cap_imports;
    file_use *uses;    int n_uses, cap_uses;
    int       sym_first, sym_count;   /* slice in global syms array after packing, or local during scan */
    bool      dirty;
    bool      seen;
    float     rank;
    /* derived file-level import graph (rebuilt in memory) */
    int      *deps;  int n_deps, cap_deps;
    int      *rdeps; int n_rdeps, cap_rdeps;
    /* per-file owned symbols (canonical storage; global flat view points into these) */
    idx_sym  *syms; int n_syms, cap_syms;
} idx_file;

/* Global flat reference to (file_id, local_sym_idx) */
typedef struct { int file_id; int local_idx; } sym_loc;

/* Resident CSR symbol-name lookup bucket (no 24-def cap) */
typedef struct {
    const char *name;  /* points to idx_sym.name */
    uint64_t    h;
    int         off;   /* slice offset in codeindex.bmap_ids */
    int         n;     /* total definitions with this name */
} sym_bucket;

typedef struct { int sym_id; float tf; } posting;

typedef struct {
    char    *term;
    uint64_t h;
    posting *posts;
    int      n_posts, cap_posts;
} bm25_term;

typedef struct {
    uint64_t hash;     /* portable content hash of symbol chunk */
    int      slot;     /* index into embed_vecs (0..n_embed-1), -1 = empty */
} emb_bucket;

typedef struct {
    char  *query;
    float *vec;
} qcache_entry;

struct codeindex {
    char       *root;        /* realpath of workspace root */
    char        cache_dir[1100];
    char        cache_path[1200];
    char        embed_path[1200];
    char        want_embed_model[128];
    ci_embed_fn embed_fn;
    void       *embed_ud;
    idx_file   *files; int n_files, cap_files;
    int        *file_map; int file_map_cap;  /* open-addressing rel -> file_id+1 (0 = empty) */
    /* derived structures (rebuilt whenever files change) */
    bool        derived_valid;
    sym_loc    *globs; int n_globs;          /* flat index 0..n_globs-1 -> (file_id, local_idx) */
    sym_bucket *bmap;  int bmap_cap;         /* resident name -> CSR slice in bmap_ids */
    int        *bmap_ids; int n_bmap_ids;
    float      *doc_len;
    float       avg_dl;
    bm25_term  *terms; int n_terms, cap_terms; /* open-addressing hash table (cap_terms is power of 2) */
    int         n_edges;
    double      last_build_ms;
    /* optional dense vector embeddings (Phase 2: content-hash keyed, L2-normalized) */
    char        embed_model[128];
    int         embed_dim;
    float      *embed_vecs;                  /* contiguous n_embed * embed_dim floats */
    uint64_t   *embed_hashes;                /* parallel chunk hashes for each vector slot */
    int         n_embed, cap_embed;
    emb_bucket *embed_map; int embed_map_cap; /* hash -> vector slot (power of 2) */
    int        *sym_emb_slot; int sym_emb_cap; /* resident sym_id -> embed slot (-1 = missing) */
    qcache_entry qcache[IDX_QCACHE_MAX];
    int         qcache_next;
};

/* ---------- helpers ---------- */
static uint64_t fnv64(const void *data, size_t n) {
    const unsigned char *p = (const unsigned char *)data;
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}
static uint64_t fnv64_str(const char *s) { return fnv64(s, strlen(s)); }

static double now_ms(void) {
    struct timeval tv; gettimeofday(&tv, NULL);
    return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
}

const char *sym_kind_name(sym_kind k) {
    static const char *N[SYM_KIND_COUNT] = { "func", "method", "type", "enum", "macro", "var", "section" };
    return (k >= 0 && k < SYM_KIND_COUNT) ? N[k] : "sym";
}

int sym_kind_parse(const char *s) {
    if (!s || !*s) return -1;
    if (!strcasecmp(s, "func") || !strcasecmp(s, "function") || !strcasecmp(s, "fn")) return SYM_FUNC;
    if (!strcasecmp(s, "method")) return SYM_METHOD;
    if (!strcasecmp(s, "type") || !strcasecmp(s, "class") || !strcasecmp(s, "struct") || !strcasecmp(s, "interface") || !strcasecmp(s, "trait")) return SYM_TYPE;
    if (!strcasecmp(s, "enum")) return SYM_ENUM;
    if (!strcasecmp(s, "macro") || !strcasecmp(s, "define")) return SYM_MACRO;
    if (!strcasecmp(s, "var") || !strcasecmp(s, "const")) return SYM_VAR;
    if (!strcasecmp(s, "section") || !strcasecmp(s, "heading") || !strcasecmp(s, "target")) return SYM_SECTION;
    return -1;
}

static int detect_lang(const char *rel) {
    const char *base = strrchr(rel, '/'); base = base ? base + 1 : rel;
    if (!strcmp(base, "Makefile") || !strcmp(base, "GNUmakefile") || !strcmp(base, "makefile")) return LANG_MAKE;
    if (!strcmp(base, "package.json") || !strcmp(base, "Cargo.toml") || !strcmp(base, "pyproject.toml") ||
        !strcmp(base, "libs.versions.toml") || !strcmp(base, "gradle.properties") ||
        !strcmp(base, "go.mod") || !strcmp(base, "CMakeLists.txt") || !strcmp(base, "meson.build") ||
        !strcmp(base, "pom.xml") || !strcmp(base, "build.gradle") || !strcmp(base, "build.gradle.kts") ||
        !strcmp(base, "settings.gradle") || !strcmp(base, "settings.gradle.kts") ||
        !strcmp(base, "requirements.txt") ||
        (!strncmp(base, "requirements-", 13) && strstr(base, ".txt")) ||
        (!strncmp(base, "requirements_", 13) && strstr(base, ".txt"))) return LANG_MANIFEST;
    const char *dot = strrchr(base, '.');
    if (!dot) return LANG_OTHER;
    const char *e = dot + 1;
    if (!strcasecmp(e, "c") || !strcasecmp(e, "h") || !strcasecmp(e, "cc") || !strcasecmp(e, "cpp") ||
        !strcasecmp(e, "cxx") || !strcasecmp(e, "hpp") || !strcasecmp(e, "hh") || !strcasecmp(e, "hxx")) return LANG_C;
    if (!strcasecmp(e, "py") || !strcasecmp(e, "pyi")) return LANG_PY;
    if (!strcasecmp(e, "js") || !strcasecmp(e, "jsx") || !strcasecmp(e, "ts") || !strcasecmp(e, "tsx") ||
        !strcasecmp(e, "mjs") || !strcasecmp(e, "cjs")) return LANG_JS;
    if (!strcasecmp(e, "rs")) return LANG_RUST;
    if (!strcasecmp(e, "go")) return LANG_GO;
    if (!strcasecmp(e, "java") || !strcasecmp(e, "cs") || !strcasecmp(e, "kt") || !strcasecmp(e, "kts") || !strcasecmp(e, "swift")) return LANG_JAVA;
    if (!strcasecmp(e, "sh") || !strcasecmp(e, "bash") || !strcasecmp(e, "zsh")) return LANG_SH;
    if (!strcasecmp(e, "mk")) return LANG_MAKE;
    if (!strcasecmp(e, "md") || !strcasecmp(e, "markdown")) return LANG_MD;
    return LANG_OTHER;
}

static bool ends_with_ci(const char *s, const char *suf) {
    if (!s || !suf) return false;
    size_t ls = strlen(s), lf = strlen(suf);
    return ls >= lf && !strcasecmp(s + ls - lf, suf);
}

static bool is_minified_js_path(const char *rel) {
    return ends_with_ci(rel, ".min.js") ||
           ends_with_ci(rel, ".min.mjs") ||
           ends_with_ci(rel, ".min.cjs") ||
           ends_with_ci(rel, ".bundle.js") ||
           ends_with_ci(rel, ".standalone.js");
}

static bool is_minified_js_buf(const char *buf, size_t len) {
    if (!buf || len <= 4096) return false;
    size_t sample = len < 8192 ? len : 8192;
    size_t line_len = 0, lines = 0, long_bytes = 0;
    for (size_t i = 0; i < sample; i++) {
        if (buf[i] == '\n') {
            if (line_len > 2000) long_bytes += line_len;
            lines++;
            line_len = 0;
        } else {
            line_len++;
        }
    }
    if (line_len > 2000) long_bytes += line_len;
    if (line_len > 0 || lines == 0) lines++;
    if (long_bytes * 2 > sample) return true;
    if (lines <= 3 && sample > 2000) return true;
    return (double)sample / (double)lines > 400.0;
}

static bool is_header_file(const char *rel) {
    const char *dot = strrchr(rel, '.');
    if (!dot) return false;
    const char *e = dot + 1;
    return !strcasecmp(e, "h") || !strcasecmp(e, "hpp") || !strcasecmp(e, "hh") || !strcasecmp(e, "hxx");
}

static bool lang_compat(int a, int b) {
    if (a == b) return true;
    return a == LANG_OTHER || b == LANG_OTHER;
}

static bool is_proto_decl(const idx_file *f, const idx_sym *s) {
    if (s->kind != SYM_FUNC && s->kind != SYM_METHOD) return false;
    if (s->sig && strchr(s->sig, '{')) return false;
    if (s->sig && s->sig[0] && s->sig[strlen(s->sig) - 1] == ';') return true;
    return s->line_end == s->line_start && is_header_file(f->rel);
}

/* True for C/C++ file-private `static` symbols in non-header translation units (internal linkage). */
static bool is_c_static_private(const idx_file *f, const idx_sym *s) {
    if (f->lang != LANG_C || is_header_file(f->rel) || !s->sig) return false;
    const char *p = s->sig;
    while (*p == ' ' || *p == '\t') p++;
    return !strncmp(p, "static", 6) && (p[6] == ' ' || p[6] == '\t');
}

static bool is_id_start(unsigned char c) { return isalpha(c) || c == '_'; }
static bool is_id_char(unsigned char c)  { return isalnum(c) || c == '_'; }

/* Common noise keywords skipped when tracking cross-file identifier references or function names */
static bool is_keyword(const char *s, size_t n) {
    static const char *KW[] = {
        "if", "else", "for", "while", "do", "switch", "case", "default", "break", "continue", "return",
        "goto", "sizeof", "typeof", "alignof", "struct", "union", "enum", "typedef", "static", "extern",
        "const", "volatile", "inline", "register", "auto", "signed", "unsigned", "void", "char", "short",
        "int", "long", "float", "double", "bool", "true", "false", "null", "NULL", "nullptr", "sizeof",
        "class", "public", "private", "protected", "virtual", "override", "final", "namespace", "using",
        "template", "typename", "new", "delete", "try", "catch", "throw", "finally", "import", "from",
        "export", "async", "await", "yield", "lambda", "pass", "None", "True", "False", "self", "this",
        "super", "with", "as", "in", "is", "not", "and", "or", "def", "elif", "raise", "assert", "del",
        "let", "var", "function", "typeof", "instanceof", "undefined", "interface", "implements", "extends",
        "pub", "fn", "mod", "use", "impl", "trait", "match", "loop", "move", "ref", "mut", "where", "crate",
        "func", "package", "chan", "defer", "fallthrough", "go", "map", "range", "select", "type",
        "size_t", "ssize_t", "uint8_t", "uint16_t", "uint32_t", "uint64_t", "int8_t", "int16_t", "int32_t", "int64_t",
        "uintptr_t", "intptr_t", "off_t", "pid_t", "time_t", "FILE", "DIR",
        "printf", "fprintf", "snprintf", "sprintf", "strlen", "strcmp", "strncmp", "strcpy", "strncpy",
        "memcpy", "memmove", "memset", "memchr", "strchr", "strrchr", "strstr", "malloc", "calloc", "realloc", "free",
        "defined", "__attribute__", "_Static_assert", "static_assert", "sizeof"
    };
    for (size_t i = 0; i < sizeof KW / sizeof *KW; i++) {
        if (strlen(KW[i]) == n && !memcmp(KW[i], s, n)) return true;
    }
    return false;
}

/* ---------- .gitignore matcher (pure, unit-tested) ---------- */
static bool gitignore_line_match(const char *pat, const char *rel, bool dir) {
    char p[512];
    size_t pl = strlen(pat);
    if (pl >= sizeof p) pl = sizeof p - 1;
    memcpy(p, pat, pl); p[pl] = 0;
    while (pl && (p[pl - 1] == ' ' || p[pl - 1] == '\t' || p[pl - 1] == '\r')) p[--pl] = 0;
    if (!pl) return false;
    bool dir_only = false;
    if (p[pl - 1] == '/') { dir_only = true; p[--pl] = 0; }
    if (!pl) return false;
    if (dir_only && !dir) {
        /* a file inside an ignored directory also matches dir/ */
        char dpat[520];
        if (p[0] == '/') snprintf(dpat, sizeof dpat, "%s/*", p + 1);
        else snprintf(dpat, sizeof dpat, "%s/*", p);
        if (glob_match(dpat, rel)) return true;
        if (p[0] != '/') {
            snprintf(dpat, sizeof dpat, "*/%s/*", p);
            if (glob_match(dpat, rel)) return true;
        }
        return false;
    }
    bool rooted = (p[0] == '/');
    const char *q = rooted ? p + 1 : p;
    if (rooted || strchr(q, '/') != NULL) {
        if (glob_match(q, rel)) return true;
        if (dir) {
            char sub[520]; snprintf(sub, sizeof sub, "%s/*", q);
            if (glob_match(sub, rel)) return true;
        }
        return false;
    }
    /* bare pattern without '/': matches basename or any path component */
    const char *base = strrchr(rel, '/'); base = base ? base + 1 : rel;
    if (glob_match(q, base)) return true;
    /* also match any directory component in rel */
    for (const char *s = rel; *s; ) {
        const char *sl = strchr(s, '/');
        if (!sl) break;
        char comp[256]; size_t cl = (size_t)(sl - s);
        if (cl < sizeof comp) {
            memcpy(comp, s, cl); comp[cl] = 0;
            if (glob_match(q, comp)) return true;
        }
        s = sl + 1;
    }
    return false;
}

bool idx_gitignore_match(const char *rules, const char *rel_path, bool is_dir_flag) {
    if (!rules || !*rules || !rel_path || !*rel_path) return false;
    bool ignored = false;
    for (const char *p = rules; *p; ) {
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        while (n && (*p == ' ' || *p == '\t')) { p++; n--; }
        if (n && *p != '#') {
            bool neg = (*p == '!');
            const char *pat = neg ? p + 1 : p;
            size_t pl = neg ? n - 1 : n;
            char line[512];
            if (pl >= sizeof line) pl = sizeof line - 1;
            memcpy(line, pat, pl); line[pl] = 0;
            if (gitignore_line_match(line, rel_path, is_dir_flag)) ignored = !neg;
        }
        if (!nl) break;
        p = nl + 1;
    }
    return ignored;
}

/* ---------- identifier-aware code tokenizer (pure, unit-tested) ----------
 * Splits on non-alphanumeric chars and camelCase / PascalCase boundaries:
 *   "guardThinking" -> "guard", "thinking"
 *   "HTTPClient"    -> "http", "client"
 *   "shrink_context" -> "shrink", "context" */
static bool is_stop_tok(const char *t, size_t n) {
    if (n < 2) return true;
    static const char *ST[] = {
        "the", "and", "for", "with", "that", "this", "from", "into", "not", "are", "was", "has", "have",
        "int", "char", "void", "bool", "const", "static", "return", "else", "null", "true", "false", "size"
    };
    for (size_t i = 0; i < sizeof ST / sizeof *ST; i++)
        if (strlen(ST[i]) == n && !memcmp(ST[i], t, n)) return true;
    return false;
}

int idx_tokenize_code(const char *text, size_t len, char **out, int max) {
    if (!text || !len || !out || max <= 0) return 0;
    int n = 0;
    size_t i = 0;
    while (i < len && n < max) {
        while (i < len && !isalnum((unsigned char)text[i])) i++;
        if (i >= len) break;
        size_t s = i;
        while (i < len && isalnum((unsigned char)text[i])) i++;
        /* split [s, i) on camelCase / PascalCase / digit boundaries */
        size_t p = s;
        while (p < i && n < max) {
            size_t e = p + 1;
            if (isupper((unsigned char)text[p])) {
                if (e < i && isupper((unsigned char)text[e])) {
                    /* acronym run: "HTTPClient" -> "HTTP" then "Client" */
                    while (e < i && isupper((unsigned char)text[e])) {
                        if (e + 1 < i && islower((unsigned char)text[e + 1])) break;
                        e++;
                    }
                } else {
                    while (e < i && islower((unsigned char)text[e])) e++;
                }
            } else if (islower((unsigned char)text[p])) {
                while (e < i && islower((unsigned char)text[e])) e++;
            } else {
                while (e < i && isdigit((unsigned char)text[e])) e++;
            }
            size_t tl = e - p;
            if (tl >= 2 && tl <= 48) {
                char buf[64];
                for (size_t k = 0; k < tl; k++) buf[k] = (char)tolower((unsigned char)text[p + k]);
                buf[tl] = 0;
                if (!is_stop_tok(buf, tl)) out[n++] = xstrdup(buf);
            }
            p = e;
        }
    }
    return n;
}

/* ---------- comment & string stripper ----------
 * Returns a copy of src[0..len) where comments and string interiors are replaced by spaces while
 * preserving every '\n', so byte offsets and line numbers match src 1:1. */
static bool is_dot_java(const char *rel) {
    if (!rel) return false;
    size_t l = strlen(rel);
    return l > 5 && !strcasecmp(rel + l - 5, ".java");
}

static char *strip_code(const char *src, size_t len, int lang, bool java_triple_esc) {
    char *c = xmalloc(len + 1);
    memcpy(c, src, len);
    c[len] = 0;
    if (lang == LANG_MD || lang == LANG_MAKE || lang == LANG_OTHER) return c;

    bool hash_cmt = (lang == LANG_PY || lang == LANG_SH);
    bool slash_cmt = !hash_cmt;
    bool backtick = (lang == LANG_JS || lang == LANG_GO);

    for (size_t i = 0; i < len; ) {
        char ch = c[i];
        /* line comments */
        if (hash_cmt && ch == '#') {
            while (i < len && c[i] != '\n') c[i++] = ' ';
            continue;
        }
        if (slash_cmt && ch == '/' && i + 1 < len && c[i + 1] == '/') {
            while (i < len && c[i] != '\n') c[i++] = ' ';
            continue;
        }
        /* block comments */
        if (slash_cmt && ch == '/' && i + 1 < len && c[i + 1] == '*') {
            c[i++] = ' '; c[i++] = ' ';
            while (i < len) {
                if (c[i] == '*' && i + 1 < len && c[i + 1] == '/') { c[i++] = ' '; c[i++] = ' '; break; }
                if (c[i] != '\n') c[i] = ' ';
                i++;
            }
            continue;
        }
        /* Python / Java triple-quoted strings & text blocks */
        if ((lang == LANG_PY || (lang == LANG_JAVA && java_triple_esc)) &&
            (ch == '"' || (lang == LANG_PY && ch == '\'')) &&
            i + 2 < len && c[i + 1] == ch && c[i + 2] == ch) {
            char q = ch;
            c[i] = ' '; c[i + 1] = ' '; c[i + 2] = ' ';
            i += 3;
            while (i < len) {
                if (c[i] == '\\' && i + 1 < len) {
                    c[i] = ' '; i++;
                    if (c[i] != '\n') c[i] = ' ';
                    i++;
                    continue;
                }
                if (c[i] == q && i + 2 < len && c[i + 1] == q && c[i + 2] == q) {
                    c[i] = ' '; c[i + 1] = ' '; c[i + 2] = ' ';
                    i += 3;
                    break;
                }
                if (c[i] != '\n') c[i] = ' ';
                i++;
            }
            continue;
        }
        /* backtick raw/template strings (JS/Go) */
        if (backtick && ch == '`') {
            i++;
            while (i < len) {
                if (lang == LANG_JS && c[i] == '\\' && i + 1 < len) { if (c[i] != '\n') c[i] = ' '; i++; if (c[i] != '\n') c[i] = ' '; i++; continue; }
                if (c[i] == '`') { i++; break; }
                if (c[i] != '\n') c[i] = ' ';
                i++;
            }
            continue;
        }
        /* double-quoted strings */
        if (ch == '"') {
            i++;
            while (i < len) {
                if (c[i] == '\\' && i + 1 < len) { if (c[i] != '\n') c[i] = ' '; i++; if (c[i] != '\n') c[i] = ' '; i++; continue; }
                if (c[i] == '"') { i++; break; }
                if (c[i] == '\n') break;
                c[i++] = ' ';
            }
            continue;
        }
        /* single-quoted char/string literals (careful with Rust lifetimes like 'a or 'static) */
        if (ch == '\'') {
            if (lang == LANG_RUST) {
                if (i + 2 < len && c[i + 1] != '\\' && c[i + 2] == '\'') { c[i + 1] = ' '; i += 3; continue; }
                if (i + 3 < len && c[i + 1] == '\\' && c[i + 3] == '\'') { c[i + 1] = ' '; c[i + 2] = ' '; i += 4; continue; }
                i++; continue;
            }
            i++;
            while (i < len) {
                if (lang != LANG_SH && c[i] == '\\' && i + 1 < len) { if (c[i] != '\n') c[i] = ' '; i++; if (c[i] != '\n') c[i] = ' '; i++; continue; }
                if (c[i] == '\'') { i++; break; }
                if (c[i] == '\n' && lang != LANG_SH) break;
                if (c[i] != '\n') c[i] = ' ';
                i++;
            }
            continue;
        }
        i++;
    }
    return c;
}

/* ---------- line table ---------- */
typedef struct {
    size_t *off;   /* off[k] = start byte of 1-based line k+1; off[n_lines] = len */
    int     n_lines;
} line_tab;

static void line_tab_build(line_tab *lt, const char *src, size_t len) {
    int cap = 256, n = 0;
    lt->off = xmalloc(sizeof(size_t) * (size_t)(cap + 2));
    lt->off[n++] = 0;
    for (size_t i = 0; i < len; i++) {
        if (src[i] == '\n') {
            if (n + 2 >= cap) { cap *= 2; lt->off = xrealloc(lt->off, sizeof(size_t) * (size_t)(cap + 2)); }
            lt->off[n++] = i + 1;
        }
    }
    if (len > 0 && src[len - 1] == '\n') n--;   /* trailing newline does not start a new content line */
    lt->off[n] = len;
    lt->n_lines = n;
}

static int line_of_off(const line_tab *lt, size_t pos) {
    int lo = 0, hi = lt->n_lines - 1;
    if (hi < 0) return 1;
    while (lo < hi) {
        int mid = lo + (hi - lo + 1) / 2;
        if (lt->off[mid] <= pos) lo = mid;
        else hi = mid - 1;
    }
    return lo + 1;
}

static void line_span(const line_tab *lt, int line1, size_t *s, size_t *e) {
    if (line1 < 1) line1 = 1;
    if (line1 > lt->n_lines) line1 = lt->n_lines;
    *s = lt->off[line1 - 1];
    *e = lt->off[line1];
}

/* Extract a clean single-line signature (<= 160 bytes, valid UTF-8). */
static char *clean_sig(const char *src, size_t s, size_t e) {
    while (s < e && isspace((unsigned char)src[s])) s++;
    while (e > s && (isspace((unsigned char)src[e - 1]) || src[e - 1] == '{' || src[e - 1] == ':')) e--;
    sbuf b; sb_init(&b);
    bool sp = false;
    for (size_t i = s; i < e && b.len < 156; i++) {
        unsigned char ch = (unsigned char)src[i];
        if (ch == '\n' || ch == '\r' || ch == '\t' || ch == ' ') {
            if (!sp && b.len > 0) { sb_putc(&b, ' '); sp = true; }
        } else if (ch >= 32) {
            sb_putc(&b, (char)ch); sp = false;
        }
    }
    while (b.len && b.data[b.len - 1] == ' ') b.data[--b.len] = 0;
    size_t cut = utf8_cut(b.data ? b.data : "", b.len, 156);
    if (b.data) b.data[cut] = 0;
    char *r = b.data ? sb_detach(&b) : xstrdup("");
    if (!utf8_ok(r, strlen(r))) { char *fx = utf8_fix(r); free(r); r = fx; }
    return r;
}

/* Ignore pure divider/banner comments such as "---- Read ----" or "===== ". */
static bool is_divider_comment(const char *s, size_t n) {
    size_t div = 0, alnum = 0, words = 0, max_word = 0, cur_word = 0;
    size_t div_run = 0, max_div_run = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '-' || c == '=' || c == '*' || c == '#' || c == '/' || c == '_' || c == '~') {
            div++;
            div_run++;
            if (div_run > max_div_run) max_div_run = div_run;
            if (cur_word > 0) { if (cur_word > max_word) max_word = cur_word; cur_word = 0; }
        } else if (c >= 0x80 || isalnum(c)) {
            alnum++;
            if (cur_word == 0) words++;
            cur_word++;
            div_run = 0;
        } else {
            if (cur_word > 0) { if (cur_word > max_word) max_word = cur_word; cur_word = 0; }
            div_run = 0;
        }
    }
    if (cur_word > max_word) max_word = cur_word;
    size_t non_ws = div + alnum;
    if (alnum == 0) return true;
    if (max_div_run >= 3 && words <= 2 && max_word <= 12) return true;
    if (non_ws > 0 && div * 2 >= non_ws && words <= 2) return true;
    return false;
}

/* Extract first readable line of a preceding doc comment (or Python body docstring). */
static char *extract_doc(const char *src, const line_tab *lt, int line_start, int lang) {
    /* Python docstring right after def/class line */
    if (lang == LANG_PY && line_start < lt->n_lines) {
        size_t s, e; line_span(lt, line_start + 1, &s, &e);
        while (s < e && (src[s] == ' ' || src[s] == '\t')) s++;
        if (e - s >= 3 && ((!memcmp(src + s, "\"\"\"", 3)) || (!memcmp(src + s, "'''", 3)))) {
            s += 3;
            while (s < e && isspace((unsigned char)src[s])) s++;
            size_t end = s;
            while (end < e && src[end] != '\n' && src[end] != '\r') {
                if (end + 2 < e && (!memcmp(src + end, "\"\"\"", 3) || !memcmp(src + end, "'''", 3))) break;
                end++;
            }
            if (end > s && !is_divider_comment(src + s, end - s)) return clean_sig(src, s, end);
        }
    }
    /* Look above line_start for a preceding doc comment (skipping Java @Annotations and closing block-comment lines) */
    bool in_block = false;
    int max_back = (lang == LANG_JAVA || lang == LANG_C) ? 8 : 3;
    char *best = NULL;
    for (int back = 1; back <= max_back && line_start - back >= 1; back++) {
        size_t s, e; line_span(lt, line_start - back, &s, &e);
        while (s < e && (src[s] == ' ' || src[s] == '\t')) s++;
        while (e > s && (src[e - 1] == '\n' || src[e - 1] == '\r' || src[e - 1] == ' ' || src[e - 1] == '\t')) e--;
        if (s >= e) { if (in_block) continue; if (back > 2) break; continue; }
        const char *p = src + s; size_t n = e - s;
        if (!in_block && lang == LANG_JAVA && p[0] == '@') continue;
        if (!in_block && n >= 2 && p[n - 2] == '*' && p[n - 1] == '/') {
            if (n >= 4 && p[0] == '/' && p[1] == '*') {
                p += 2; n -= 4;
                while (n && (*p == '*' || *p == '!' || *p == ' ')) { p++; n--; }
                if (n >= 4 && !is_divider_comment(p, n)) { free(best); return clean_sig(p, 0, n); }
                break;
            }
            in_block = true;
            n -= 2;
            while (n && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '*')) n--;
            while (n && (*p == '*' || *p == ' ')) { p++; n--; }
            if (n >= 4 && p[0] != '@' && !is_divider_comment(p, n)) { free(best); best = clean_sig(p, 0, n); }
            continue;
        }
        if (in_block) {
            bool start = (n >= 2 && p[0] == '/' && p[1] == '*');
            if (start) { p += 2; n -= 2; }
            while (n && (*p == '*' || *p == '!' || *p == ' ')) { p++; n--; }
            /* Prefer first non-@tag summary line near top of Javadoc/Doxygen block */
            if (n >= 4 && p[0] != '@' && !is_divider_comment(p, n)) { free(best); best = clean_sig(p, 0, n); }
            if (start) break;
            continue;
        }
        if (n >= 2 && p[0] == '/' && p[1] == '/') {
            p += 2; n -= 2; while (n && (*p == '/' || *p == '!' || *p == ' ')) { p++; n--; }
            if (n == 0) continue;
            if (is_divider_comment(p, n)) break;
            if (n >= 4) { free(best); return clean_sig(p, 0, n); }
        } else if (n >= 2 && p[0] == '/' && p[1] == '*') {
            p += 2; n -= 2;
            if (n >= 2 && p[n - 2] == '*' && p[n - 1] == '/') n -= 2;
            while (n && (*p == '*' || *p == '!' || *p == ' ')) { p++; n--; }
            if (n == 0) continue;
            if (is_divider_comment(p, n)) break;
            if (n >= 4) { free(best); return clean_sig(p, 0, n); }
        } else if (n >= 2 && p[0] == '*' && p[1] != '/') {
            p++; n--;
            if (n >= 2 && p[n - 2] == '*' && p[n - 1] == '/') n -= 2;
            while (n && (*p == '*' || *p == ' ')) { p++; n--; }
            if (n == 0) continue;
            if (is_divider_comment(p, n)) break;
            if (n >= 4) { free(best); return clean_sig(p, 0, n); }
        } else if ((lang == LANG_PY || lang == LANG_SH || lang == LANG_MAKE) && p[0] == '#') {
            p++; n--; while (n && (*p == '#' || *p == ' ')) { p++; n--; }
            if (n == 0) continue;
            if (is_divider_comment(p, n)) break;
            if (n >= 4) { free(best); return clean_sig(p, 0, n); }
        } else {
            break;   /* non-comment code line in between */
        }
    }
    return best;
}

/* Match closing brace '}' starting from open brace at pos in clean[0..len). Returns offset of '}' or pos. */
static size_t match_brace(const char *clean, size_t len, size_t pos) {
    if (pos >= len || clean[pos] != '{') return pos;
    int depth = 0;
    for (size_t i = pos; i < len; i++) {
        if (clean[i] == '{') depth++;
        else if (clean[i] == '}') { if (--depth == 0) return i; }
    }
    return len > 0 ? len - 1 : 0;
}

/* Match closing paren ')' starting from '(' at pos in clean[0..len). Returns offset of ')' or len. */
static size_t match_paren(const char *clean, size_t len, size_t pos) {
    if (pos >= len || clean[pos] != '(') return len;
    int depth = 0;
    for (size_t i = pos; i < len; i++) {
        if (clean[i] == '(') depth++;
        else if (clean[i] == ')') { if (--depth == 0) return i; }
    }
    return len;
}

/* ---------- symbol & import helpers on idx_file ---------- */
static void file_add_import(idx_file *f, const char *imp, size_t len) {
    if (!imp || !len || len > 256 || f->n_imports >= 256) return;
    for (int i = 0; i < f->n_imports; i++)
        if (strlen(f->imports[i]) == len && !memcmp(f->imports[i], imp, len)) return;
    if (f->n_imports == f->cap_imports) {
        f->cap_imports = f->cap_imports ? f->cap_imports * 2 : 8;
        f->imports = xrealloc(f->imports, sizeof(char *) * (size_t)f->cap_imports);
    }
    f->imports[f->n_imports++] = xstrndup(imp, len);
}

static void file_add_sym(idx_file *f, sym_kind kind, const char *name, size_t nlen,
                         const char *parent, int ls, int le, char *sig, char *doc) {
    if (!name || !nlen || nlen > 128 || f->n_syms >= 4096) { free(sig); free(doc); return; }
    if (le < ls) le = ls;
    if (f->n_syms == f->cap_syms) {
        f->cap_syms = f->cap_syms ? f->cap_syms * 2 : 16;
        f->syms = xrealloc(f->syms, sizeof(idx_sym) * (size_t)f->cap_syms);
    }
    idx_sym *s = &f->syms[f->n_syms++];
    memset(s, 0, sizeof *s);
    s->kind = kind;
    s->name = xstrndup(name, nlen);
    s->parent = parent && *parent ? xstrdup(parent) : NULL;
    s->line_start = ls;
    s->line_end = le;
    s->sig = sig ? sig : xstrndup(name, nlen);
    s->doc = doc;
}

static void sym_free_derived(idx_sym *s) {
    free(s->callers); s->callers = NULL; s->n_callers = s->cap_callers = 0;
    free(s->callees); s->callees = NULL; s->n_callees = s->cap_callees = 0;
    free(s->refs);    s->refs = NULL;    s->n_refs = s->cap_refs = 0;
}

static void file_add_use_ex(idx_file *f, int sym_local, int line, bool is_call, uint8_t ref_kind,
                            const char *qual, size_t qlen, const char *ident, size_t ilen) {
    if (!ident || !ilen || ilen > 96 || f->n_uses >= IDX_MAX_USES_FILE) return;
    if (f->n_uses == f->cap_uses) {
        f->cap_uses = f->cap_uses ? f->cap_uses * 2 : 32;
        f->uses = xrealloc(f->uses, sizeof(file_use) * (size_t)f->cap_uses);
    }
    file_use *u = &f->uses[f->n_uses++];
    u->sym_local = sym_local;
    u->line = line;
    u->is_call = is_call;
    u->ref_kind = ref_kind;
    u->qual = (qual && qlen > 0 && qlen <= 64) ? xstrndup(qual, qlen) : NULL;
    u->ident = xstrndup(ident, ilen);
}

static void file_free_deps(idx_file *f) {
    free(f->deps);  f->deps = NULL;  f->n_deps = f->cap_deps = 0;
    free(f->rdeps); f->rdeps = NULL; f->n_rdeps = f->cap_rdeps = 0;
}

static void file_clear_content(idx_file *f) {
    for (int i = 0; i < f->n_imports; i++) free(f->imports[i]);
    free(f->imports); f->imports = NULL; f->n_imports = f->cap_imports = 0;
    for (int i = 0; i < f->n_uses; i++) { free(f->uses[i].qual); free(f->uses[i].ident); }
    free(f->uses); f->uses = NULL; f->n_uses = f->cap_uses = 0;
    for (int i = 0; i < f->n_syms; i++) {
        free(f->syms[i].name); free(f->syms[i].parent); free(f->syms[i].sig);
        free(f->syms[i].doc); free(f->syms[i].body_terms);
        sym_free_derived(&f->syms[i]);
    }
    free(f->syms); f->syms = NULL; f->n_syms = f->cap_syms = 0;
}

static int cmp_sym_by_line(const void *a, const void *b) {
    const idx_sym *sa = (const idx_sym *)a, *sb = (const idx_sym *)b;
    if (sa->line_start != sb->line_start) return sa->line_start - sb->line_start;
    int spana = sa->line_end - sa->line_start;
    int spanb = sb->line_end - sb->line_start;
    if (spana != spanb) return spanb - spana;   /* outer encloses inner */
    return strcmp(sa->name ? sa->name : "", sb->name ? sb->name : "");
}

/* Record inheritance/trait base type identifiers from a slice [s, e) of clean[]/src[]. */
static void add_inherit_bases(idx_file *f, int sym_local, int line, const char *src, const char *clean, size_t s, size_t e, bool allow_comma_list) {
    size_t i = s;
    while (i < e) {
        while (i < e && (isspace((unsigned char)clean[i]) || clean[i] == ',' || clean[i] == '&' || clean[i] == '|')) i++;
        if (i >= e) break;
        if (clean[i] == '<') {
            int ad = 1; i++;
            while (i < e && ad > 0) { if (clean[i] == '<') ad++; else if (clean[i] == '>') ad--; i++; }
            continue;
        }
        if (clean[i] == '(') {
            int pd = 1; i++;
            while (i < e && pd > 0) { if (clean[i] == '(') pd++; else if (clean[i] == ')') pd--; i++; }
            continue;
        }
        if (!is_id_start((unsigned char)clean[i])) { i++; continue; }
        size_t ws = i;
        while (i < e && is_id_char((unsigned char)clean[i])) i++;
        size_t wl = i - ws;
        /* For dotted names like pkg.Base, take the last component after '.' */
        while (i < e && clean[i] == '.') {
            i++;
            ws = i;
            while (i < e && is_id_char((unsigned char)clean[i])) i++;
            wl = i - ws;
        }
        /* Stop at keywords that end the inheritance list */
        if (wl == 6 && !memcmp(clean + ws, "throws", 6)) break;
        if (wl == 5 && !memcmp(clean + ws, "where", 5)) break;
        if (wl == 7 && !memcmp(clean + ws, "extends", 7)) continue;
        if (wl == 10 && !memcmp(clean + ws, "implements", 10)) continue;
        if (wl == 6 && !memcmp(clean + ws, "object", 6)) continue;
        if (wl >= 2 && !is_keyword(clean + ws, wl)) {
            /* Skip Python keyword args like metaclass=ABCMeta */
            size_t q = i; while (q < e && (clean[q] == ' ' || clean[q] == '\t')) q++;
            if (q < e && clean[q] == '=') {
                while (i < e && clean[i] != ',') i++;
                continue;
            }
            file_add_use_ex(f, sym_local, line, false, CI_REF_INHERIT, NULL, 0, src + ws, wl);
            if (!allow_comma_list) break;
        }
    }
}

/* Fast binary search for the innermost enclosing symbol covering 1-based `line` in sorted f->syms. */
static const idx_sym *find_enclosing_sym(const idx_file *f, int line) {
    if (!f || f->n_syms <= 0 || line <= 0) return NULL;
    /* Upper bound: first index with line_start > line */
    int lo = 0, hi = f->n_syms;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (f->syms[mid].line_start <= line) lo = mid + 1;
        else hi = mid;
    }
    const idx_sym *best = NULL;
    int best_span = 1 << 30;
    for (int i = lo - 1; i >= 0; i--) {
        const idx_sym *s = &f->syms[i];
        if (line >= s->line_start && line <= s->line_end) {
            int span = s->line_end - s->line_start;
            if (span < best_span) { best_span = span; best = s; }
        }
        /* Exact early exit: since syms are sorted by line_start ascending, any earlier symbol covering
         * `line` has span >= (line - s->line_start); once that reaches best_span, none can be tighter. */
        if (best && (line - s->line_start) >= best_span) break;
    }
    return best;
}

/* ---------- language scanners ---------- */

/* C / C++ scanner */
static void scan_c(idx_file *f, const char *src, const char *clean, size_t len, const line_tab *lt) {
    bool hdr = is_header_file(f->rel);
    /* 1. Preprocessor: #include "..." and #define NAME */
    for (int ln = 1; ln <= lt->n_lines; ln++) {
        size_t s, e; line_span(lt, ln, &s, &e);
        size_t p = s;
        while (p < e && (src[p] == ' ' || src[p] == '\t')) p++;
        if (p >= e || src[p] != '#') continue;
        p++; while (p < e && (src[p] == ' ' || src[p] == '\t')) p++;
        if (e - p >= 7 && !memcmp(src + p, "include", 7)) {
            p += 7; while (p < e && (src[p] == ' ' || src[p] == '\t')) p++;
            if (p < e && src[p] == '"') {
                size_t is = ++p;
                while (p < e && src[p] != '"' && src[p] != '\n') p++;
                if (p > is) file_add_import(f, src + is, p - is);
            }
        } else if (e - p >= 6 && !memcmp(src + p, "define", 6) && (p + 6 < e && isspace((unsigned char)src[p + 6]))) {
            p += 6; while (p < e && (src[p] == ' ' || src[p] == '\t')) p++;
            size_t ns = p;
            while (p < e && is_id_char((unsigned char)src[p])) p++;
            if (p > ns) {
                int le = ln;
                while (le < lt->n_lines) {
                    size_t ls2, le2; line_span(lt, le, &ls2, &le2);
                    while (le2 > ls2 && (src[le2 - 1] == '\n' || src[le2 - 1] == '\r' || src[le2 - 1] == ' ')) le2--;
                    if (le2 > ls2 && src[le2 - 1] == '\\') le++;
                    else break;
                }
                file_add_sym(f, SYM_MACRO, src + ns, p - ns, NULL, ln, le,
                             clean_sig(src, s, e), extract_doc(src, lt, ln, LANG_C));
            }
        }
    }

    /* 2. Braced declarations: typedef struct/enum/fn-ptr, struct/enum/class, functions, prototypes & top-level globals */
    int depth = 0;
    char scope_name[8][128];
    int scope_depth[8];
    int n_scope = 0;

    size_t stmt_start = 0;
    for (size_t i = 0; i < len; ) {
        while (i < len && isspace((unsigned char)clean[i])) i++;
        if (i >= len) break;
        if (clean[i] == '#') {   /* skip preprocessor lines */
            while (i < len) {
                if (clean[i] == '\n') {
                    size_t b = i;
                    while (b > 0 && (clean[b - 1] == '\r' || clean[b - 1] == ' ')) b--;
                    i++;
                    if (b > 0 && clean[b - 1] == '\\') continue;
                    break;
                }
                i++;
            }
            stmt_start = i;
            continue;
        }
        if (clean[i] == '{') { depth++; i++; stmt_start = i; continue; }
        if (clean[i] == '}') {
            if (depth > 0) depth--;
            while (n_scope > 0 && scope_depth[n_scope - 1] >= depth) n_scope--;
            i++; stmt_start = i; continue;
        }
        if (clean[i] == ';') { i++; stmt_start = i; continue; }

        /* Only parse declarations at top-level or directly inside an active class/namespace/extern-"C" scope */
        if (depth > n_scope) {
            if (clean[i] == '{') i = match_brace(clean, len, i) + 1;
            else i++;
            continue;
        }

        const char *cur_par = NULL;
        for (int sc = n_scope - 1; sc >= 0; sc--) {
            if (scope_name[sc][0]) { cur_par = scope_name[sc]; break; }
        }

        /* Top-level initialized global variable / lookup table: `static const struct ... NAME[] = { ... };` */
        if (clean[i] == '=' && !cur_par) {
            size_t p = i;
            while (p > stmt_start && (isspace((unsigned char)clean[p - 1]) || clean[p - 1] == ']')) {
                if (clean[p - 1] == ']') { while (p > stmt_start && clean[p - 1] != '[') p--; if (p > stmt_start) p--; }
                else p--;
            }
            size_t ne = p;
            while (p > stmt_start && is_id_char((unsigned char)clean[p - 1])) p--;
            bool has_type = false, has_paren = false;
            for (size_t t = stmt_start; t < p; t++) {
                if (is_id_start((unsigned char)clean[t])) has_type = true;
                if (clean[t] == '(') { has_paren = true; break; }
            }
            size_t k = i + 1;
            while (k < len && clean[k] != ';') {
                if (clean[k] == '{') { k = match_brace(clean, len, k); if (k < len) k++; }
                else if (clean[k] == '(') { k = match_paren(clean, len, k); if (k < len) k++; }
                else k++;
            }
            if (ne > p && ne - p >= 2 && has_type && !has_paren && !is_keyword(clean + p, ne - p) &&
                k < len && clean[k] == ';') {
                size_t decl_s = stmt_start;
                while (decl_s < p && isspace((unsigned char)clean[decl_s])) decl_s++;
                int ls = line_of_off(lt, decl_s), le = line_of_off(lt, k);
                size_t line_e = lt->off[ls];
                size_t sig_end = (k < line_e) ? k + 1 : i;
                file_add_sym(f, SYM_VAR, src + p, ne - p, NULL, ls, le,
                             clean_sig(src, decl_s, sig_end), extract_doc(src, lt, ls, LANG_C));
            }
            i = (k < len) ? k + 1 : len;
            stmt_start = i;
            continue;
        }

        /* Peek first word */
        if (!is_id_start((unsigned char)clean[i])) { i++; continue; }
        size_t w0 = i;
        while (i < len && is_id_char((unsigned char)clean[i])) i++;
        size_t w0l = i - w0;

        /* extern "C" { ... } transparent linkage block */
        if (w0l == 6 && !memcmp(clean + w0, "extern", 6)) {
            size_t j = i;
            while (j < len && isspace((unsigned char)clean[j])) j++;
            if (j < len && clean[j] == '{') {
                if (n_scope < 8) {
                    scope_name[n_scope][0] = 0;
                    scope_depth[n_scope++] = depth;
                }
                depth++;
                i = j + 1; stmt_start = i; continue;
            }
        }

        /* typedef struct|union|enum ... { ... } Alias;  OR  typedef ret (*Alias)(...);  OR  typedef ... Alias; */
        if (!cur_par && w0l == 7 && !memcmp(clean + w0, "typedef", 7)) {
            size_t j = i;
            while (j < len && isspace((unsigned char)clean[j])) j++;
            bool is_enum = (len - j >= 4 && !memcmp(clean + j, "enum", 4) && (j + 4 == len || !is_id_char((unsigned char)clean[j + 4])));
            /* Find ';' at current brace level, skipping any { ... } body */
            size_t k = j, body_end = j;
            while (k < len && clean[k] != ';') {
                if (clean[k] == '{') { k = match_brace(clean, len, k); body_end = k; if (k < len) k++; }
                else if (clean[k] == '(') { k = match_paren(clean, len, k); if (k < len) k++; }
                else k++;
            }
            if (k < len && clean[k] == ';') {
                size_t p = k;
                while (p > w0 && (isspace((unsigned char)clean[p - 1]) || clean[p - 1] == ']')) {
                    if (clean[p - 1] == ']') { while (p > w0 && clean[p - 1] != '[') p--; if (p > w0) p--; }
                    else p--;
                }
                /* Handle function-pointer typedef: `typedef int (*cb_fn)(void *);` */
                if (p > w0 && clean[p - 1] == ')') {
                    int pd = 1; p--;
                    while (p > w0 && pd > 0) {
                        if (clean[p - 1] == ')') pd++;
                        else if (clean[p - 1] == '(') pd--;
                        p--;
                    }
                    while (p > w0 && isspace((unsigned char)clean[p - 1])) p--;
                    if (p > w0 && clean[p - 1] == ')') {
                        p--;
                        while (p > w0 && (isspace((unsigned char)clean[p - 1]) || clean[p - 1] == ']')) {
                            if (clean[p - 1] == ']') { while (p > w0 && clean[p - 1] != '[') p--; if (p > w0) p--; }
                            else p--;
                        }
                    }
                }
                size_t ne = p;
                while (p > w0 && is_id_char((unsigned char)clean[p - 1])) p--;
                if (ne > p && !is_keyword(clean + p, ne - p)) {
                    int ls = line_of_off(lt, w0), le = line_of_off(lt, k);
                    size_t sig_end = (body_end > j && line_of_off(lt, body_end) > ls) ? lt->off[ls] : k + 1;
                    file_add_sym(f, is_enum ? SYM_ENUM : SYM_TYPE, src + p, ne - p, NULL, ls, le,
                                 clean_sig(src, w0, sig_end), extract_doc(src, lt, ls, LANG_C));
                }
                i = k + 1; stmt_start = i; continue;
            }
        }

        /* struct|union|enum|class|namespace Name { ... } */
        if ((w0l == 6 && !memcmp(clean + w0, "struct", 6)) ||
            (w0l == 5 && (!memcmp(clean + w0, "union", 5) || !memcmp(clean + w0, "class", 5))) ||
            (w0l == 4 && !memcmp(clean + w0, "enum", 4)) ||
            (w0l == 9 && !memcmp(clean + w0, "namespace", 9))) {
            size_t j = i;
            while (j < len && isspace((unsigned char)clean[j])) j++;
            size_t ns = j;
            while (j < len && is_id_char((unsigned char)clean[j])) j++;
            size_t nl = j - ns;
            while (j < len && clean[j] != '{' && clean[j] != ';' && clean[j] != '(') j++;
            if (j < len && clean[j] == '{' && nl == 0) {
                /* Anonymous `static const struct { ... } TABLE[] = ...;` — skip body, keep stmt_start */
                i = match_brace(clean, len, j) + 1; continue;
            }
            if (j < len && clean[j] == '{' && nl > 0) {
                size_t bend = match_brace(clean, len, j);
                int ls = line_of_off(lt, w0), le = line_of_off(lt, bend);
                sym_kind sk = (w0l == 4 && !memcmp(clean + w0, "enum", 4)) ? SYM_ENUM : SYM_TYPE;
                file_add_sym(f, sk, src + ns, nl, cur_par, ls, le,
                             clean_sig(src, w0, j), extract_doc(src, lt, ls, LANG_C));
                if ((w0l == 5 && !memcmp(clean + w0, "class", 5)) || (w0l == 9 && !memcmp(clean + w0, "namespace", 9))) {
                    if (n_scope < 8) {
                        size_t cl = nl < 127 ? nl : 127;
                        memcpy(scope_name[n_scope], src + ns, cl); scope_name[n_scope][cl] = 0;
                        scope_depth[n_scope++] = depth;
                    }
                    depth++;
                    i = j + 1; stmt_start = i; continue;
                }
                i = bend + 1; stmt_start = i; continue;
            }
        }

        /* Function definition or header prototype: scan ahead to '(' at current statement */
        size_t p = i;
        while (p < len && isspace((unsigned char)clean[p])) p++;
        if (p < len && clean[p] == '(' && !is_keyword(clean + w0, w0l)) {
            size_t pend = match_paren(clean, len, p);
            if (pend < len) {
                /* Skip qualifiers after ')', such as const, noexcept, override, __attribute__((...)), : init_list */
                size_t q = pend + 1;
                while (q < len) {
                    while (q < len && isspace((unsigned char)clean[q])) q++;
                    if (q >= len) break;
                    if (clean[q] == '{' || clean[q] == ';') break;
                    if (clean[q] == '(') { q = match_paren(clean, len, q); if (q < len) q++; continue; }
                    if (is_id_start((unsigned char)clean[q]) || clean[q] == ':' || clean[q] == ',' || clean[q] == '&' || clean[q] == '*') {
                        q++; continue;
                    }
                    break;
                }
                if (q < len && (clean[q] == '{' || (hdr && !cur_par && clean[q] == ';'))) {
                    /* Ensure statement start does not look like a variable assignment '=' before '(' */
                    bool has_eq = false;
                    for (size_t t = stmt_start; t < w0; t++) if (clean[t] == '=') { has_eq = true; break; }
                    if (!has_eq) {
                        /* Check C++ Class::Method prefix right before w0 */
                        char par_buf[128] = "";
                        const char *par = cur_par;
                        if (w0 >= 2 && clean[w0 - 1] == ':' && clean[w0 - 2] == ':') {
                            size_t cs = w0 - 2;
                            while (cs > stmt_start && is_id_char((unsigned char)clean[cs - 1])) cs--;
                            if (w0 - 2 > cs && w0 - 2 - cs < sizeof par_buf) {
                                memcpy(par_buf, src + cs, w0 - 2 - cs); par_buf[w0 - 2 - cs] = 0;
                                par = par_buf;
                            }
                        }
                        size_t decl_s = stmt_start;
                        while (decl_s < w0 && isspace((unsigned char)clean[decl_s])) decl_s++;
                        int ls = line_of_off(lt, decl_s);
                        bool is_decl = (clean[q] == ';');
                        size_t bend = is_decl ? q : match_brace(clean, len, q);
                        int le = line_of_off(lt, bend);
                        sym_kind sk = par ? SYM_METHOD : SYM_FUNC;
                        file_add_sym(f, sk, src + w0, w0l, par, ls, le,
                                     clean_sig(src, decl_s, is_decl ? q + 1 : pend + 1),
                                     extract_doc(src, lt, ls, LANG_C));
                        i = bend + 1; stmt_start = i; continue;
                    }
                }
            }
        }
    }
}

/* Python scanner */
static int line_indent(const char *s, size_t n) {
    int ind = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == ' ') ind++;
        else if (s[i] == '\t') ind += 4;
        else break;
    }
    return ind;
}

static void scan_py(idx_file *f, const char *src, const char *clean, size_t len, const line_tab *lt) {
    (void)len;
    char cls_name[8][128];
    int cls_ind[8];
    int n_cls = 0;

    for (int ln = 1; ln <= lt->n_lines; ln++) {
        size_t s, e; line_span(lt, ln, &s, &e);
        size_t p = s;
        while (p < e && (clean[p] == ' ' || clean[p] == '\t')) p++;
        if (p >= e || clean[p] == '\n' || clean[p] == '\r') continue;
        int ind = line_indent(clean + s, e - s);
        while (n_cls > 0 && ind <= cls_ind[n_cls - 1]) n_cls--;

        /* imports */
        if (e - p >= 7 && !memcmp(clean + p, "import ", 7)) {
            size_t q = p + 7;
            while (q < e && (clean[q] == ' ' || clean[q] == '\t')) q++;
            size_t ms = q;
            while (q < e && (is_id_char((unsigned char)clean[q]) || clean[q] == '.')) q++;
            if (q > ms) file_add_import(f, src + ms, q - ms);
            continue;
        }
        if (e - p >= 5 && !memcmp(clean + p, "from ", 5)) {
            size_t q = p + 5;
            while (q < e && (clean[q] == ' ' || clean[q] == '\t')) q++;
            size_t ms = q;
            while (q < e && (is_id_char((unsigned char)clean[q]) || clean[q] == '.')) q++;
            size_t mlen = q - ms;
            bool only_dots = mlen > 0;
            for (size_t d = 0; d < mlen; d++) if (src[ms + d] != '.') { only_dots = false; break; }
            if (mlen > 0 && !only_dots) file_add_import(f, src + ms, mlen);
            /* Parse `import a, b as c` (including multi-line parenthesized imports) */
            while (q < e && (clean[q] == ' ' || clean[q] == '\t')) q++;
            if (mlen > 0 && e - q >= 7 && !memcmp(clean + q, "import ", 7)) {
                size_t k = q + 7;
                while (k < e && (clean[k] == ' ' || clean[k] == '\t')) k++;
                size_t end_lim = e;
                bool paren = false;
                if (k < e && clean[k] == '(') {
                    paren = true;
                    size_t rp = match_paren(clean, len, k);
                    if (rp < len) end_lim = rp;
                    k++;
                }
                while (k < end_lim) {
                    while (k < end_lim && (isspace((unsigned char)clean[k]) || clean[k] == ',' || clean[k] == '\\')) k++;
                    if (k >= end_lim) break;
                    if (clean[k] == '*') { k++; continue; }
                    if (!is_id_start((unsigned char)clean[k])) { k++; continue; }
                    size_t ns = k;
                    while (k < end_lim && is_id_char((unsigned char)clean[k])) k++;
                    size_t nl = k - ns;
                    if (nl > 0 && mlen + 1 + nl <= 250) {
                        char comb[256];
                        size_t cl = 0;
                        if (mlen > 0) { memcpy(comb, src + ms, mlen); cl = mlen; }
                        if (cl > 0 && comb[cl - 1] != '.') comb[cl++] = '.';
                        memcpy(comb + cl, src + ns, nl); cl += nl;
                        comb[cl] = 0;
                        file_add_import(f, comb, cl);
                    }
                    /* Skip optional `as alias` */
                    size_t a = k;
                    while (a < end_lim && (clean[a] == ' ' || clean[a] == '\t')) a++;
                    if (end_lim - a >= 3 && !memcmp(clean + a, "as ", 3)) {
                        a += 3;
                        while (a < end_lim && (clean[a] == ' ' || clean[a] == '\t')) a++;
                        while (a < end_lim && is_id_char((unsigned char)clean[a])) a++;
                        k = a;
                    }
                }
                if (paren && end_lim < len) {
                    ln = line_of_off(lt, end_lim);
                }
            }
            continue;
        }

        bool is_cls = (e - p >= 6 && !memcmp(clean + p, "class ", 6));
        bool is_def = (e - p >= 4 && !memcmp(clean + p, "def ", 4));
        size_t off_kw = 0;
        if (!is_def && e - p >= 10 && !memcmp(clean + p, "async ", 6)) {
            size_t q = p + 6;
            while (q < e && (clean[q] == ' ' || clean[q] == '\t')) q++;
            if (e - q >= 4 && !memcmp(clean + q, "def ", 4)) { is_def = true; off_kw = q - p + 4; }
        }
        if (!is_cls && !is_def) continue;
        size_t ns = p + (is_cls ? 6 : (off_kw ? off_kw : 4));
        while (ns < e && (clean[ns] == ' ' || clean[ns] == '\t')) ns++;
        size_t ne = ns;
        while (ne < e && is_id_char((unsigned char)clean[ne])) ne++;
        if (ne == ns) continue;

        /* Find end of indented block */
        int le = ln;
        for (int k = ln + 1; k <= lt->n_lines; k++) {
            size_t ks, ke; line_span(lt, k, &ks, &ke);
            size_t kp = ks;
            while (kp < ke && (clean[kp] == ' ' || clean[kp] == '\t')) kp++;
            if (kp >= ke || clean[kp] == '\n' || clean[kp] == '\r') continue;
            if (line_indent(clean + ks, ke - ks) <= ind) break;
            le = k;
        }

        const char *par = n_cls > 0 ? cls_name[n_cls - 1] : NULL;
        sym_kind sk = is_cls ? SYM_TYPE : (par ? SYM_METHOD : SYM_FUNC);
        int sym_local = f->n_syms;
        file_add_sym(f, sk, src + ns, ne - ns, par, ln, le,
                     clean_sig(src, p, e), extract_doc(src, lt, ln, LANG_PY));
        if (is_cls && f->n_syms > sym_local) {
            size_t bp = ne;
            while (bp < e && (clean[bp] == ' ' || clean[bp] == '\t')) bp++;
            if (bp < e && clean[bp] == '(') {
                size_t rp = match_paren(clean, len, bp);
                if (rp < len && rp > bp + 1)
                    add_inherit_bases(f, sym_local, ln, src, clean, bp + 1, rp, true);
            }
        }
        if (is_cls && n_cls < 8) {
            size_t cl = (ne - ns < 127) ? (ne - ns) : 127;
            memcpy(cls_name[n_cls], src + ns, cl); cls_name[n_cls][cl] = 0;
            cls_ind[n_cls++] = ind;
        }
    }
}

static bool js_import_spec_ok(const char *s, size_t n) {
    if (!s || n == 0 || n > 256) return false;
    if ((n == 4 && !memcmp(s, "null", 4)) ||
        (n == 9 && !memcmp(s, "undefined", 9)) ||
        (n == 4 && !memcmp(s, "true", 4)) ||
        (n == 5 && !memcmp(s, "false", 5))) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 32 || c == 127) return false;
    }
    return true;
}

static const char *js_find_import_kw(const char *cline, size_t ll, const char *kw, size_t kwl, bool reject_dot) {
    const char *p = cline;
    while ((size_t)(p - cline) + kwl <= ll) {
        const char *m = memmem(p, ll - (size_t)(p - cline), kw, kwl);
        if (!m) return NULL;
        bool left_ok = (m == cline) || (!is_id_char((unsigned char)m[-1]) && (!reject_dot || (m[-1] != '.' && m[-1] != '$')));
        if (left_ok) {
            const char *q = m + kwl;
            while (q < cline + ll && (*q == ' ' || *q == '\t')) q++;
            if (q < cline + ll && (*q == '"' || *q == '\'')) return q;
        }
        p = m + kwl;
    }
    return NULL;
}

/* JavaScript / TypeScript scanner */
static void scan_js(idx_file *f, const char *src, const char *clean, size_t len, const line_tab *lt) {
    /* 1. imports (parsed from comment-stripped clean[], reading string content from src[] at identical offsets) */
    for (int ln = 1; ln <= lt->n_lines; ln++) {
        size_t s, e; line_span(lt, ln, &s, &e);
        const char *cline = clean + s; size_t ll = e - s;
        const char *q = js_find_import_kw(cline, ll, "from ", 5, true);
        if (!q) q = js_find_import_kw(cline, ll, "require(", 8, true);
        if (!q) {
            size_t p = 0;
            while (p < ll && (cline[p] == ' ' || cline[p] == '\t')) p++;
            if (ll - p >= 7 && !memcmp(cline + p, "import ", 7)) {
                size_t k = p + 7;
                while (k < ll && (cline[k] == ' ' || cline[k] == '\t')) k++;
                if (k < ll && (cline[k] == '"' || cline[k] == '\'')) q = cline + k;
            }
        }
        if (q && q < cline + ll) {
            char qc = *q++;
            size_t is_off = (size_t)(q - clean);
            while (q < cline + ll && *q != qc && *q != '\n') q++;
            if (q < cline + ll && *q == qc) {
                size_t ie_off = (size_t)(q - clean);
                if (ie_off > is_off && js_import_spec_ok(src + is_off, ie_off - is_off))
                    file_add_import(f, src + is_off, ie_off - is_off);
            }
        }
    }

    /* 2. structural declarations */
    int depth = 0;
    char cls_name[8][128]; int cls_depth[8]; int n_cls = 0;

    for (size_t i = 0; i < len; ) {
        while (i < len && isspace((unsigned char)clean[i])) i++;
        if (i >= len) break;
        if (clean[i] == '{') { depth++; i++; continue; }
        if (clean[i] == '}') {
            if (depth > 0) depth--;
            while (n_cls > 0 && cls_depth[n_cls - 1] >= depth) n_cls--;
            i++; continue;
        }
        if (depth > 1 || (depth == 1 && n_cls == 0)) {
            if (clean[i] == '{') i = match_brace(clean, len, i) + 1;
            else i++;
            continue;
        }
        if (!is_id_start((unsigned char)clean[i])) { i++; continue; }
        size_t w0 = i;
        while (i < len && is_id_char((unsigned char)clean[i])) i++;
        size_t w0l = i - w0;

        /* class | interface | enum Name { ... } */
        if ((w0l == 5 && !memcmp(clean + w0, "class", 5)) ||
            (w0l == 9 && !memcmp(clean + w0, "interface", 9)) ||
            (w0l == 4 && !memcmp(clean + w0, "enum", 4))) {
            size_t j = i;
            while (j < len && isspace((unsigned char)clean[j])) j++;
            size_t ns = j; while (j < len && is_id_char((unsigned char)clean[j])) j++;
            size_t nl = j - ns;
            while (j < len && clean[j] != '{' && clean[j] != ';') j++;
            if (nl > 0 && j < len && clean[j] == '{') {
                size_t bend = match_brace(clean, len, j);
                int ls = line_of_off(lt, w0), le = line_of_off(lt, bend);
                sym_kind sk = (w0l == 4) ? SYM_ENUM : SYM_TYPE;
                int sym_local = f->n_syms;
                file_add_sym(f, sk, src + ns, nl, NULL, ls, le, clean_sig(src, w0, j), extract_doc(src, lt, ls, LANG_JS));
                if ((w0l == 5 || w0l == 9) && j > ns + nl && f->n_syms > sym_local) {
                    size_t hpos = ns + nl;
                    if (memmem(clean + hpos, j - hpos, "extends", 7) || memmem(clean + hpos, j - hpos, "implements", 10))
                        add_inherit_bases(f, sym_local, ls, src, clean, hpos, j, true);
                }
                if (w0l == 5 && n_cls < 8) {
                    size_t cl = nl < 127 ? nl : 127;
                    memcpy(cls_name[n_cls], src + ns, cl); cls_name[n_cls][cl] = 0;
                    cls_depth[n_cls++] = depth;
                    depth++; i = j + 1; continue;
                }
                i = bend + 1; continue;
            }
        }
        /* type Name = ... */
        if (depth == 0 && w0l == 4 && !memcmp(clean + w0, "type", 4)) {
            size_t j = i; while (j < len && isspace((unsigned char)clean[j])) j++;
            size_t ns = j; while (j < len && is_id_char((unsigned char)clean[j])) j++;
            size_t nl = j - ns;
            while (j < len && isspace((unsigned char)clean[j])) j++;
            if (nl > 0 && j < len && (clean[j] == '=' || clean[j] == '<')) {
                size_t k = j;
                while (k < len && clean[k] != ';' && clean[k] != '\n') {
                    if (clean[k] == '{') k = match_brace(clean, len, k);
                    if (k < len) k++;
                }
                int ls = line_of_off(lt, w0), le = line_of_off(lt, k < len ? k : len - 1);
                file_add_sym(f, SYM_TYPE, src + ns, nl, NULL, ls, le, clean_sig(src, w0, lt->off[ls]), extract_doc(src, lt, ls, LANG_JS));
                i = k < len ? k + 1 : len; continue;
            }
        }
        /* function Name(...) { ... } */
        if (depth == 0 && w0l == 8 && !memcmp(clean + w0, "function", 8)) {
            size_t j = i;
            while (j < len && (isspace((unsigned char)clean[j]) || clean[j] == '*')) j++;
            size_t ns = j; while (j < len && is_id_char((unsigned char)clean[j])) j++;
            size_t nl = j - ns;
            while (j < len && clean[j] != '{' && clean[j] != ';') j++;
            if (nl > 0 && j < len && clean[j] == '{') {
                size_t bend = match_brace(clean, len, j);
                int ls = line_of_off(lt, w0), le = line_of_off(lt, bend);
                file_add_sym(f, SYM_FUNC, src + ns, nl, NULL, ls, le, clean_sig(src, w0, j), extract_doc(src, lt, ls, LANG_JS));
                i = bend + 1; continue;
            }
        }
        /* Top-level const|let|var Name = [async] (...) => { ... } or = function(...) { ... } */
        if (depth == 0 && ((w0l == 5 && !memcmp(clean + w0, "const", 5)) || (w0l == 3 && (!memcmp(clean + w0, "let", 3) || !memcmp(clean + w0, "var", 3))))) {
            size_t j = i; while (j < len && isspace((unsigned char)clean[j])) j++;
            size_t ns = j; while (j < len && is_id_char((unsigned char)clean[j])) j++;
            size_t nl = j - ns;
            size_t k = j;
            while (k < len && clean[k] != '=' && clean[k] != ';' && clean[k] != '\n') k++;
            if (nl > 0 && k < len && clean[k] == '=') {
                k++;
                size_t line_e = lt->off[line_of_off(lt, k)];
                bool arrow = memmem(clean + k, line_e > k ? line_e - k : 0, "=>", 2) != NULL;
                bool fnkw = memmem(clean + k, line_e > k ? line_e - k : 0, "function", 8) != NULL;
                if (arrow || fnkw) {
                    size_t b = k;
                    while (b < len && clean[b] != '{' && clean[b] != ';' && clean[b] != '\n') b++;
                    if (b < len && clean[b] == '{') {
                        size_t bend = match_brace(clean, len, b);
                        int ls = line_of_off(lt, w0), le = line_of_off(lt, bend);
                        file_add_sym(f, SYM_FUNC, src + ns, nl, NULL, ls, le, clean_sig(src, w0, b), extract_doc(src, lt, ls, LANG_JS));
                        i = bend + 1; continue;
                    }
                }
            }
        }
        /* Class method: name(...) { ... } */
        if (depth == 1 && n_cls > 0 && !is_keyword(clean + w0, w0l)) {
            size_t j = i; while (j < len && isspace((unsigned char)clean[j])) j++;
            if (j < len && clean[j] == '(') {
                size_t pend = match_paren(clean, len, j);
                size_t q = pend < len ? pend + 1 : len;
                while (q < len && clean[q] != '{' && clean[q] != ';' && clean[q] != '\n') q++;
                if (q < len && clean[q] == '{') {
                    size_t bend = match_brace(clean, len, q);
                    int ls = line_of_off(lt, w0), le = line_of_off(lt, bend);
                    file_add_sym(f, SYM_METHOD, src + w0, w0l, cls_name[n_cls - 1], ls, le,
                                 clean_sig(src, w0, pend + 1), extract_doc(src, lt, ls, LANG_JS));
                    i = bend + 1; continue;
                }
            }
        }
    }
}

/* Rust scanner */
static void scan_rust(idx_file *f, const char *src, const char *clean, size_t len, const line_tab *lt) {
    int depth = 0;
    char impl_name[8][128]; int impl_depth[8]; int n_impl = 0;

    for (size_t i = 0; i < len; ) {
        while (i < len && isspace((unsigned char)clean[i])) i++;
        if (i >= len) break;
        if (clean[i] == '{') { depth++; i++; continue; }
        if (clean[i] == '}') {
            if (depth > 0) depth--;
            while (n_impl > 0 && impl_depth[n_impl - 1] >= depth) n_impl--;
            i++; continue;
        }
        if (depth > 1 || (depth == 1 && n_impl == 0)) {
            if (clean[i] == '{') i = match_brace(clean, len, i) + 1;
            else i++;
            continue;
        }
        if (!is_id_start((unsigned char)clean[i])) { i++; continue; }
        size_t w0 = i;
        while (i < len && is_id_char((unsigned char)clean[i])) i++;
        size_t w0l = i - w0;

        if (depth == 0 && ((w0l == 3 && !memcmp(clean + w0, "use", 3)) || (w0l == 3 && !memcmp(clean + w0, "mod", 3)))) {
            size_t j = i; while (j < len && isspace((unsigned char)clean[j])) j++;
            size_t is = j; while (j < len && clean[j] != ';' && clean[j] != '{' && clean[j] != '\n') j++;
            if (j > is) file_add_import(f, src + is, j - is);
            i = j < len ? j + 1 : len; continue;
        }
        if (depth == 0 && w0l == 4 && !memcmp(clean + w0, "impl", 4)) {
            /* impl<T> [Trait for] Type { */
            size_t j = i, last_s = 0, last_l = 0, trait_s = 0, trait_l = 0;
            bool saw_for = false;
            while (j < len && clean[j] != '{' && clean[j] != ';') {
                if (clean[j] == '<') { int ad = 1; j++; while (j < len && ad > 0) { if (clean[j] == '<') ad++; else if (clean[j] == '>') ad--; j++; } continue; }
                if (is_id_start((unsigned char)clean[j])) {
                    size_t ts = j; while (j < len && is_id_char((unsigned char)clean[j])) j++;
                    size_t tl = j - ts;
                    if (tl == 5 && !memcmp(clean + ts, "where", 5)) break;
                    if (tl == 3 && !memcmp(clean + ts, "for", 3) && last_l > 0) {
                        trait_s = last_s; trait_l = last_l; saw_for = true;
                    } else {
                        last_s = ts; last_l = tl;
                    }
                    continue;
                }
                j++;
            }
            while (j < len && clean[j] != '{' && clean[j] != ';') j++;
            if (j < len && clean[j] == '{' && last_l > 0) {
                if (saw_for && trait_l > 0) {
                    int tloc = -1;
                    for (int si = 0; si < f->n_syms; si++) {
                        if (strlen(f->syms[si].name) == last_l && !memcmp(f->syms[si].name, src + last_s, last_l)) {
                            tloc = si; break;
                        }
                    }
                    file_add_use_ex(f, tloc, line_of_off(lt, w0), false, CI_REF_INHERIT,
                                    src + last_s, last_l, src + trait_s, trait_l);
                }
                if (n_impl < 8) {
                    size_t cl = last_l < 127 ? last_l : 127;
                    memcpy(impl_name[n_impl], src + last_s, cl); impl_name[n_impl][cl] = 0;
                    impl_depth[n_impl++] = depth;
                }
                depth++; i = j + 1; continue;
            }
        }
        if (w0l == 2 && !memcmp(clean + w0, "fn", 2)) {
            size_t j = i; while (j < len && isspace((unsigned char)clean[j])) j++;
            size_t ns = j; while (j < len && is_id_char((unsigned char)clean[j])) j++;
            size_t nl = j - ns;
            while (j < len && clean[j] != '{' && clean[j] != ';') j++;
            if (nl > 0 && j < len) {
                size_t bend = clean[j] == '{' ? match_brace(clean, len, j) : j;
                int ls = line_of_off(lt, w0), le = line_of_off(lt, bend);
                const char *par = n_impl > 0 ? impl_name[n_impl - 1] : NULL;
                file_add_sym(f, par ? SYM_METHOD : SYM_FUNC, src + ns, nl, par, ls, le,
                             clean_sig(src, w0, j), extract_doc(src, lt, ls, LANG_RUST));
                i = bend + 1; continue;
            }
        }
        if (depth == 0 && ((w0l == 6 && !memcmp(clean + w0, "struct", 6)) ||
                           (w0l == 5 && !memcmp(clean + w0, "trait", 5)) ||
                           (w0l == 4 && (!memcmp(clean + w0, "enum", 4) || !memcmp(clean + w0, "type", 4))))) {
            size_t j = i; while (j < len && isspace((unsigned char)clean[j])) j++;
            size_t ns = j; while (j < len && is_id_char((unsigned char)clean[j])) j++;
            size_t nl = j - ns;
            while (j < len && clean[j] != '{' && clean[j] != ';') j++;
            if (nl > 0 && j < len) {
                size_t bend = clean[j] == '{' ? match_brace(clean, len, j) : j;
                int ls = line_of_off(lt, w0), le = line_of_off(lt, bend);
                sym_kind sk = (w0l == 4 && !memcmp(clean + w0, "enum", 4)) ? SYM_ENUM : SYM_TYPE;
                file_add_sym(f, sk, src + ns, nl, NULL, ls, le, clean_sig(src, w0, j), extract_doc(src, lt, ls, LANG_RUST));
                if (w0l == 5 && clean[j] == '{' && n_impl < 8) {
                    size_t cl = nl < 127 ? nl : 127;
                    memcpy(impl_name[n_impl], src + ns, cl); impl_name[n_impl][cl] = 0;
                    impl_depth[n_impl++] = depth;
                    depth++; i = j + 1; continue;
                }
                i = bend + 1; continue;
            }
        }
        if (depth == 0 && w0l == 11 && !memcmp(clean + w0, "macro_rules", 11) && i < len && clean[i] == '!') {
            size_t j = i + 1; while (j < len && isspace((unsigned char)clean[j])) j++;
            size_t ns = j; while (j < len && is_id_char((unsigned char)clean[j])) j++;
            size_t nl = j - ns;
            while (j < len && clean[j] != '{') j++;
            if (nl > 0 && j < len) {
                size_t bend = match_brace(clean, len, j);
                int ls = line_of_off(lt, w0), le = line_of_off(lt, bend);
                file_add_sym(f, SYM_MACRO, src + ns, nl, NULL, ls, le, clean_sig(src, w0, j), extract_doc(src, lt, ls, LANG_RUST));
                i = bend + 1; continue;
            }
        }
    }
}

/* Go scanner */
static void scan_go(idx_file *f, const char *src, const char *clean, size_t len, const line_tab *lt) {
    /* imports (parsed from comment-stripped clean[], supports single-line and grouped import ( ... )) */
    bool in_imp = false;
    for (int ln = 1; ln <= lt->n_lines; ln++) {
        size_t s, e; line_span(lt, ln, &s, &e);
        size_t p = s; while (p < e && (clean[p] == ' ' || clean[p] == '\t')) p++;
        if (p >= e || clean[p] == '\n' || clean[p] == '\r') continue;
        if (in_imp) {
            if (clean[p] == ')') { in_imp = false; continue; }
            const char *q = memchr(clean + p, '"', e - p);
            if (!q) q = memchr(clean + p, '`', e - p);
            if (q) {
                char qc = *q;
                const char *q2 = memchr(q + 1, qc, (size_t)((clean + e) - (q + 1)));
                if (q2 && q2 > q + 1) {
                    size_t is_off = (size_t)((q + 1) - clean);
                    size_t ie_off = (size_t)(q2 - clean);
                    file_add_import(f, src + is_off, ie_off - is_off);
                }
            }
            if (memchr(clean + p, ')', e - p)) in_imp = false;
            continue;
        }
        if (e - p >= 7 && !memcmp(clean + p, "import", 6) && (clean[p + 6] == ' ' || clean[p + 6] == '\t' || clean[p + 6] == '(')) {
            size_t r = p + 6;
            while (r < e && (clean[r] == ' ' || clean[r] == '\t')) r++;
            if (r < e && clean[r] == '(') {
                in_imp = true;
                const char *q = memchr(clean + r + 1, '"', e - (r + 1));
                if (q) {
                    const char *q2 = memchr(q + 1, '"', (size_t)((clean + e) - (q + 1)));
                    if (q2 && q2 > q + 1)
                        file_add_import(f, src + (size_t)((q + 1) - clean), (size_t)(q2 - q - 1));
                }
                if (memchr(clean + r + 1, ')', e - (r + 1))) in_imp = false;
            } else {
                const char *q = memchr(clean + r, '"', e - r);
                if (!q) q = memchr(clean + r, '`', e - r);
                if (q) {
                    char qc = *q;
                    const char *q2 = memchr(q + 1, qc, (size_t)((clean + e) - (q + 1)));
                    if (q2 && q2 > q + 1)
                        file_add_import(f, src + (size_t)((q + 1) - clean), (size_t)(q2 - q - 1));
                }
            }
        }
    }
    for (size_t i = 0; i < len; ) {
        while (i < len && isspace((unsigned char)clean[i])) i++;
        if (i >= len) break;
        if (clean[i] == '{') { i = match_brace(clean, len, i) + 1; continue; }
        if (!is_id_start((unsigned char)clean[i])) { i++; continue; }
        size_t w0 = i; while (i < len && is_id_char((unsigned char)clean[i])) i++;
        size_t w0l = i - w0;
        if (w0l == 4 && !memcmp(clean + w0, "func", 4)) {
            size_t j = i; while (j < len && isspace((unsigned char)clean[j])) j++;
            char par_buf[128] = "";
            if (j < len && clean[j] == '(') {
                size_t rp = match_paren(clean, len, j);
                /* receiver type is last identifier before ')' */
                size_t t = rp;
                while (t > j && !is_id_char((unsigned char)clean[t - 1])) t--;
                size_t te = t;
                while (t > j && is_id_char((unsigned char)clean[t - 1])) t--;
                if (te > t && te - t < sizeof par_buf) { memcpy(par_buf, src + t, te - t); par_buf[te - t] = 0; }
                j = rp < len ? rp + 1 : len;
                while (j < len && isspace((unsigned char)clean[j])) j++;
            }
            size_t ns = j; while (j < len && is_id_char((unsigned char)clean[j])) j++;
            size_t nl = j - ns;
            while (j < len && clean[j] != '{' && clean[j] != '\n') j++;
            if (nl > 0 && j < len && clean[j] == '{') {
                size_t bend = match_brace(clean, len, j);
                int ls = line_of_off(lt, w0), le = line_of_off(lt, bend);
                file_add_sym(f, par_buf[0] ? SYM_METHOD : SYM_FUNC, src + ns, nl, par_buf[0] ? par_buf : NULL,
                             ls, le, clean_sig(src, w0, j), extract_doc(src, lt, ls, LANG_GO));
                i = bend + 1; continue;
            }
        }
        if (w0l == 4 && !memcmp(clean + w0, "type", 4)) {
            size_t j = i; while (j < len && isspace((unsigned char)clean[j])) j++;
            size_t ns = j; while (j < len && is_id_char((unsigned char)clean[j])) j++;
            size_t nl = j - ns;
            while (j < len && clean[j] != '{' && clean[j] != '\n') j++;
            if (nl > 0) {
                size_t bend = (j < len && clean[j] == '{') ? match_brace(clean, len, j) : (j < len ? j : len - 1);
                int ls = line_of_off(lt, w0), le = line_of_off(lt, bend);
                file_add_sym(f, SYM_TYPE, src + ns, nl, NULL, ls, le, clean_sig(src, w0, j), extract_doc(src, lt, ls, LANG_GO));
                i = bend + 1; continue;
            }
        }
    }
}

static bool is_http_route_ann(const char *full, size_t flen, bool *is_http_method, bool *is_controller) {
    const char *base = full;
    size_t blen = flen;
    for (size_t i = 0; i < flen; i++) {
        if (full[i] == '.') { base = full + i + 1; blen = flen - i - 1; }
    }
    if (blen == 10 && !memcmp(base, "Controller", 10)) {
        *is_http_method = false;
        if (is_controller) *is_controller = true;
        return true;
    }
    if (blen == 14 && !memcmp(base, "RequestMapping", 14)) {
        *is_http_method = false;
        if (is_controller) *is_controller = false;
        return true;
    }
    if ((blen == 10 && !memcmp(base, "GetMapping", 10)) ||
        (blen == 11 && !memcmp(base, "PostMapping", 11)) ||
        (blen == 10 && !memcmp(base, "PutMapping", 10)) ||
        (blen == 13 && !memcmp(base, "DeleteMapping", 13)) ||
        (blen == 12 && !memcmp(base, "PatchMapping", 12)) ||
        (blen == 3  && !memcmp(base, "Get", 3)) ||
        (blen == 4  && !memcmp(base, "Post", 4)) ||
        (blen == 3  && !memcmp(base, "Put", 3)) ||
        (blen == 6  && !memcmp(base, "Delete", 6)) ||
        (blen == 5  && !memcmp(base, "Patch", 5))) {
        *is_http_method = true;
        if (is_controller) *is_controller = false;
        return true;
    }
    return false;
}

static void route_append(char *dst, size_t dst_n, const char *seg, size_t slen) {
    if (!dst || dst_n < 2 || !seg || slen == 0 || slen > 128) return;
    const char *p = dst;
    while (*p) {
        const char *c = strstr(p, ", ");
        size_t l = c ? (size_t)(c - p) : strlen(p);
        if (l == slen && !memcmp(p, seg, slen)) return;
        if (!c) break;
        p = c + 2;
    }
    size_t cur = strlen(dst);
    size_t need = (cur ? 2 : 0) + slen;
    if (cur + need >= dst_n) return;
    if (cur) { dst[cur++] = ','; dst[cur++] = ' '; }
    memcpy(dst + cur, seg, slen);
    dst[cur + slen] = 0;
}

static void route_join_one(const char *bp, size_t bl, const char *sp, size_t sl, char *out, size_t out_n) {
    while (bl > 1 && bp[bl - 1] == '/') bl--;
    char tmp[192];
    size_t w = 0;
    if (!(bl == 1 && bp[0] == '/' && sl > 0 && sp[0] == '/')) {
        size_t cp = bl < sizeof tmp - 1 ? bl : sizeof tmp - 1;
        memcpy(tmp, bp, cp); w = cp;
    }
    if (sl > 0) {
        if (w > 0 && tmp[w - 1] == '/' && sp[0] == '/') { sp++; sl--; }
        else if (w > 0 && tmp[w - 1] != '/' && sp[0] != '/') {
            if (w + 1 < sizeof tmp) tmp[w++] = '/';
        }
        if (sl > 0 && w + sl >= sizeof tmp) return;
        if (sl > 0) {
            memcpy(tmp + w, sp, sl);
            w += sl;
        }
    }
    tmp[w] = 0;
    route_append(out, out_n, tmp, w);
}

static void route_combine(const char *base, const char *sub, char *out, size_t out_n) {
    if (!out || out_n == 0) return;
    out[0] = 0;
    bool has_b = (base && *base);
    bool has_s = (sub && *sub);
    if (!has_b && !has_s) return;
    if (!has_b) { snprintf(out, out_n, "%s", sub); return; }
    if (!has_s) { snprintf(out, out_n, "%s", base); return; }
    const char *bp = base;
    while (*bp) {
        const char *bc = strstr(bp, ", ");
        size_t bl = bc ? (size_t)(bc - bp) : strlen(bp);
        const char *sp = sub;
        while (*sp) {
            const char *sc = strstr(sp, ", ");
            size_t sl = sc ? (size_t)(sc - sp) : strlen(sp);
            route_join_one(bp, bl, sp, sl, out, out_n);
            if (!sc) break;
            sp = sc + 2;
        }
        if (!bc) break;
        bp = bc + 2;
    }
}

static void extract_ann_routes(const char *src, const char *clean, size_t p_open, size_t p_close,
                               bool allow_rel, char *out, size_t out_n) {
    if (!out || out_n < 2 || p_close <= p_open + 1) return;
    int paren_d = 0, brace_d = 0;
    bool accept_str = true;
    for (size_t k = p_open + 1; k < p_close; k++) {
        char ch = clean[k];
        if (ch == '(') { paren_d++; continue; }
        if (ch == ')') { if (paren_d > 0) paren_d--; continue; }
        if (ch == '{') { brace_d++; continue; }
        if (ch == '}') { if (brace_d > 0) brace_d--; continue; }
        if (paren_d == 0 && brace_d == 0 && ch == ',') { accept_str = true; continue; }
        if (paren_d == 0 && brace_d == 0 && is_id_start((unsigned char)ch)) {
            size_t ks = k;
            while (k < p_close && is_id_char((unsigned char)clean[k])) k++;
            size_t ke = k;
            size_t nx = ke;
            while (nx < p_close && isspace((unsigned char)clean[nx])) nx++;
            if (nx < p_close && clean[nx] == '=') {
                size_t kl = ke - ks;
                accept_str = (kl == 5 && !memcmp(clean + ks, "value", 5)) ||
                             (kl == 4 && !memcmp(clean + ks, "path", 4)) ||
                             (kl == 3 && !memcmp(clean + ks, "uri", 3)) ||
                             (kl == 4 && !memcmp(clean + ks, "uris", 4));
                k = nx;
                continue;
            }
            k = ke - 1;
            continue;
        }
        if (ch == '"') {
            size_t qs = k + 1;
            size_t qe = qs;
            while (qe < p_close && clean[qe] != '"') qe++;
            if (accept_str && paren_d == 0 && brace_d <= 1 && qe < p_close && qe > qs) {
                size_t rlen = qe - qs;
                bool ok = (rlen >= 1 && rlen <= 128 && (allow_rel || src[qs] == '/') &&
                           utf8_ok(src + qs, rlen));
                for (size_t i = qs; ok && i < qe; i++) {
                    unsigned char uc = (unsigned char)src[i];
                    if (uc <= 32 || uc == 127 || uc == '=') ok = false;
                }
                if (ok) route_append(out, out_n, src + qs, rlen);
            }
            k = qe < p_close ? qe : p_close - 1;
        }
    }
}

static char *merge_route_doc(char *doc, const char *route) {
    if (!route || !*route) return doc;
    char buf[512];
    if (doc && *doc) snprintf(buf, sizeof buf, "route: %s | %s", route, doc);
    else snprintf(buf, sizeof buf, "route: %s", route);
    free(doc);
    char *r = xstrdup(buf);
    if (!utf8_ok(r, strlen(r))) { char *fx = utf8_fix(r); free(r); r = fx; }
    size_t cut = utf8_cut(r, strlen(r), 511);
    r[cut] = 0;
    return r;
}

static bool is_java_or_kt(const char *rel) {
    return ends_with_ci(rel, ".java") || ends_with_ci(rel, ".kt") || ends_with_ci(rel, ".kts");
}

/* Build a compact Java/Kotlin method signature with inline parameter annotations stripped.
 * For C#/Swift (where @ is used for verbatim identifiers or @escaping), keep @ tokens intact. */
static char *clean_java_sig(const char *src, const char *clean, size_t len,
                            size_t s, size_t e, size_t paren_s, size_t paren_e, bool strip_ann) {
    while (s < e && isspace((unsigned char)src[s])) s++;
    while (e > s && (isspace((unsigned char)src[e - 1]) || src[e - 1] == '{' || src[e - 1] == ':')) e--;
    if (!strip_ann || paren_s < s || paren_e >= e || paren_e < paren_s) return clean_sig(src, s, e);
    sbuf b; sb_init(&b);
    bool sp = false;
    for (size_t i = s; i < e && b.len < 156; ) {
        if (i >= paren_s && i <= paren_e && clean[i] == '@') {
            size_t k = i + 1;
            while (k <= paren_e && isspace((unsigned char)clean[k])) k++;
            while (k <= paren_e && (is_id_char((unsigned char)clean[k]) || clean[k] == '.')) k++;
            while (k <= paren_e && isspace((unsigned char)clean[k])) k++;
            if (k <= paren_e && clean[k] == '(') {
                size_t pe = match_paren(clean, len, k);
                k = (pe <= paren_e) ? pe + 1 : paren_e + 1;
            }
            while (k <= paren_e && isspace((unsigned char)clean[k])) k++;
            i = k;
            continue;
        }
        unsigned char ch = (unsigned char)src[i];
        if (ch == '\n' || ch == '\r' || ch == '\t' || ch == ' ') {
            if (!sp && b.len > 0 && b.data[b.len - 1] != '(') { sb_putc(&b, ' '); sp = true; }
        } else if (ch >= 32) {
            if ((ch == ',' || ch == ')') && b.len > 0 && b.data[b.len - 1] == ' ') {
                b.data[--b.len] = 0;
            }
            sb_putc(&b, (char)ch);
            sp = false;
        }
        i++;
    }
    while (b.len && b.data[b.len - 1] == ' ') b.data[--b.len] = 0;
    size_t cut = utf8_cut(b.data ? b.data : "", b.len, 156);
    if (b.data) b.data[cut] = 0;
    char *r = b.data ? sb_detach(&b) : xstrdup("");
    if (!utf8_ok(r, strlen(r))) { char *fx = utf8_fix(r); free(r); r = fx; }
    return r;
}

/* Java / C# / Kotlin / Swift scanner */
static void scan_java(idx_file *f, const char *src, const char *clean, size_t len, const line_tab *lt) {
    int depth = 0;
    char cls_name[8][128]; int cls_depth[8]; bool cls_is_iface[8]; char cls_route[8][192]; int n_cls = 0;
    char pending_route[192]; pending_route[0] = 0;
    bool pending_route_http = false;
    memset(cls_route, 0, sizeof cls_route);
    size_t stmt_start = 0;

    for (size_t i = 0; i < len; ) {
        while (i < len && isspace((unsigned char)clean[i])) i++;
        if (i >= len) break;
        if (clean[i] == '{') { depth++; i++; stmt_start = i; pending_route[0] = 0; pending_route_http = false; continue; }
        if (clean[i] == '}') {
            if (depth > 0) depth--;
            while (n_cls > 0 && cls_depth[n_cls - 1] >= depth) { cls_route[n_cls - 1][0] = 0; n_cls--; }
            i++; stmt_start = i; pending_route[0] = 0; pending_route_http = false; continue;
        }
        if (clean[i] == ';') { i++; stmt_start = i; pending_route[0] = 0; pending_route_http = false; continue; }

        /* Skip inside method/initializer blocks (depth > n_cls), while scanning nested classes/interfaces/enums */
        if (depth > n_cls) {
            if (clean[i] == '{') i = match_brace(clean, len, i) + 1;
            else i++;
            continue;
        }

        /* Annotations: @Override, @GetMapping("/api"), or Java annotation type `@interface Foo` */
        if (clean[i] == '@') {
            size_t j = i + 1;
            while (j < len && isspace((unsigned char)clean[j])) j++;
            if (len - j >= 9 && !memcmp(clean + j, "interface", 9) &&
                (j + 9 == len || !is_id_char((unsigned char)clean[j + 9]))) {
                size_t k = j + 9;
                while (k < len && isspace((unsigned char)clean[k])) k++;
                size_t ns = k; while (k < len && is_id_char((unsigned char)clean[k])) k++;
                size_t nl = k - ns;
                while (k < len && clean[k] != '{' && clean[k] != ';') k++;
                if (nl > 0 && k < len && clean[k] == '{') {
                    size_t bend = match_brace(clean, len, k);
                    int ls = line_of_off(lt, i), le = line_of_off(lt, bend);
                    file_add_sym(f, SYM_TYPE, src + ns, nl, n_cls > 0 ? cls_name[n_cls - 1] : NULL, ls, le,
                                 clean_sig(src, i, k), extract_doc(src, lt, ls, LANG_JAVA));
                    pending_route[0] = 0; pending_route_http = false;
                    i = bend + 1; stmt_start = i; continue;
                }
            }
            /* Skip regular @Annotation or @Annotation(...) and advance stmt_start past it */
            size_t an_s = j;
            while (j < len && (is_id_char((unsigned char)clean[j]) || clean[j] == '.')) j++;
            size_t an_e = j;
            bool is_http_m = false, is_ctrl = false;
            bool is_route_a = is_http_route_ann(clean + an_s, an_e - an_s, &is_http_m, &is_ctrl);
            size_t p = j; while (p < len && isspace((unsigned char)clean[p])) p++;
            if (p < len && clean[p] == '(') {
                size_t pe = match_paren(clean, len, p);
                if (is_route_a && pe < len) {
                    extract_ann_routes(src, clean, p, pe, !is_ctrl,
                                       pending_route, sizeof pending_route);
                    if (is_http_m) pending_route_http = true;
                }
                j = pe < len ? pe + 1 : len;
            } else if (is_route_a && is_http_m) {
                pending_route_http = true;
            }
            i = j; stmt_start = i; continue;
        }

        if (!is_id_start((unsigned char)clean[i])) { i++; continue; }
        size_t w0 = i; while (i < len && is_id_char((unsigned char)clean[i])) i++;
        size_t w0l = i - w0;

        /* Imports: `import [static] a.b.C;` / `using A.B;` */
        if (depth == 0 && ((w0l == 6 && !memcmp(clean + w0, "import", 6)) || (w0l == 5 && !memcmp(clean + w0, "using", 5)))) {
            size_t j = i; while (j < len && isspace((unsigned char)clean[j])) j++;
            if (len - j >= 7 && !memcmp(clean + j, "static", 6) && isspace((unsigned char)clean[j + 6])) {
                j += 6; while (j < len && isspace((unsigned char)clean[j])) j++;
            }
            size_t is = j; while (j < len && clean[j] != ';' && clean[j] != '\n') j++;
            size_t ie = j; while (ie > is && isspace((unsigned char)src[ie - 1])) ie--;
            if (ie > is) file_add_import(f, src + is, ie - is);
            i = j < len ? j + 1 : len; stmt_start = i; continue;
        }
        if (depth == 0 && w0l == 7 && !memcmp(clean + w0, "package", 7)) {
            size_t j = i; while (j < len && clean[j] != ';' && clean[j] != '\n') j++;
            i = j < len ? j + 1 : len; stmt_start = i; continue;
        }

        /* Type declarations: class | interface | record | enum | struct | protocol (including nested types) */
        if ((w0l == 5 && !memcmp(clean + w0, "class", 5)) || (w0l == 9 && !memcmp(clean + w0, "interface", 9)) ||
            (w0l == 6 && (!memcmp(clean + w0, "struct", 6) || !memcmp(clean + w0, "record", 6))) ||
            (w0l == 8 && !memcmp(clean + w0, "protocol", 8)) || (w0l == 4 && !memcmp(clean + w0, "enum", 4))) {
            size_t j = i; while (j < len && isspace((unsigned char)clean[j])) j++;
            size_t ns = j; while (j < len && is_id_char((unsigned char)clean[j])) j++;
            size_t nl = j - ns;
            while (j < len && clean[j] != '{' && clean[j] != ';') {
                if (clean[j] == '(') { j = match_paren(clean, len, j); if (j < len) j++; }
                else j++;
            }
            if (nl > 0 && j < len && clean[j] == '{') {
                size_t decl_s = stmt_start;
                while (decl_s < w0 && isspace((unsigned char)clean[decl_s])) decl_s++;
                size_t bend = match_brace(clean, len, j);
                int ls = line_of_off(lt, decl_s), le = line_of_off(lt, bend);
                sym_kind sk = (w0l == 4) ? SYM_ENUM : SYM_TYPE;
                int sym_local = f->n_syms;
                char *doc = extract_doc(src, lt, ls, LANG_JAVA);
                if (pending_route[0]) doc = merge_route_doc(doc, pending_route);
                file_add_sym(f, sk, src + ns, nl, n_cls > 0 ? cls_name[n_cls - 1] : NULL, ls, le,
                             clean_sig(src, decl_s, j), doc);
                if (j > ns + nl && f->n_syms > sym_local) {
                    size_t hpos = ns + nl;
                    /* Scan header outside balanced (...) and <...> and stop at C# `where` constraint */
                    size_t start_h = 0;
                    int pdepth = 0, adepth = 0;
                    for (size_t cp = hpos; cp < j; cp++) {
                        char ch = clean[cp];
                        if (ch == '(') { pdepth++; continue; }
                        if (ch == ')') { if (pdepth > 0) pdepth--; continue; }
                        if (ch == '<') { adepth++; continue; }
                        if (ch == '>') { if (adepth > 0) adepth--; continue; }
                        if (pdepth > 0 || adepth > 0) continue;
                        if (is_id_start((unsigned char)ch)) {
                            size_t ws = cp;
                            while (cp < j && is_id_char((unsigned char)clean[cp])) cp++;
                            size_t wl = cp - ws;
                            cp--;
                            if (wl == 5 && !memcmp(clean + ws, "where", 5)) break;
                            if ((wl == 7 && !memcmp(clean + ws, "extends", 7)) ||
                                (wl == 10 && !memcmp(clean + ws, "implements", 10))) {
                                start_h = ws;
                                break;
                            }
                            continue;
                        }
                        if (ch == ':' && (cp + 1 >= j || clean[cp + 1] != ':') && (cp == hpos || clean[cp - 1] != ':')) {
                            start_h = cp + 1;
                            break;
                        }
                    }
                    if (start_h > 0 && start_h < j)
                        add_inherit_bases(f, sym_local, ls, src, clean, start_h, j, true);
                }
                if (n_cls < 8) {
                    size_t cl = nl < 127 ? nl : 127;
                    memcpy(cls_name[n_cls], src + ns, cl); cls_name[n_cls][cl] = 0;
                    cls_is_iface[n_cls] = (w0l == 9 || w0l == 8);
                    cls_depth[n_cls] = depth;
                    snprintf(cls_route[n_cls], sizeof cls_route[n_cls], "%s", pending_route);
                    n_cls++;
                    pending_route[0] = 0; pending_route_http = false;
                    depth++; i = j + 1; stmt_start = i; continue;
                }
                pending_route[0] = 0; pending_route_http = false;
                i = bend + 1; stmt_start = i; continue;
            }
        }

        /* Kotlin `fun` / Swift `func` */
        if ((w0l == 3 && !memcmp(clean + w0, "fun", 3)) || (w0l == 4 && !memcmp(clean + w0, "func", 4))) {
            size_t j = i; while (j < len && isspace((unsigned char)clean[j])) j++;
            if (j < len && clean[j] == '<') {
                int ad = 1; j++;
                while (j < len && ad > 0) { if (clean[j] == '<') ad++; else if (clean[j] == '>') ad--; j++; }
                while (j < len && isspace((unsigned char)clean[j])) j++;
            }
            size_t ns = j; while (j < len && is_id_char((unsigned char)clean[j])) j++;
            size_t nl = j - ns;
            while (j < len && clean[j] != '{' && clean[j] != ';' && clean[j] != '\n') j++;
            if (nl > 0 && j < len && (clean[j] == '{' || (n_cls > 0 && cls_is_iface[n_cls - 1]))) {
                bool has_body = (clean[j] == '{');
                size_t bend = has_body ? match_brace(clean, len, j) : j;
                size_t decl_s = stmt_start;
                while (decl_s < w0 && isspace((unsigned char)clean[decl_s])) decl_s++;
                int ls = line_of_off(lt, decl_s), le = line_of_off(lt, bend);
                const char *par = n_cls > 0 ? cls_name[n_cls - 1] : NULL;
                char *doc = extract_doc(src, lt, ls, LANG_JAVA);
                if (pending_route[0] || (pending_route_http && n_cls > 0 && cls_route[n_cls - 1][0])) {
                    char full_r[256];
                    route_combine(n_cls > 0 ? cls_route[n_cls - 1] : "", pending_route, full_r, sizeof full_r);
                    doc = merge_route_doc(doc, full_r);
                }
                file_add_sym(f, par ? SYM_METHOD : SYM_FUNC, src + ns, nl, par, ls, le,
                             clean_sig(src, decl_s, j), doc);
                pending_route[0] = 0; pending_route_http = false;
                i = bend + 1; stmt_start = i; continue;
            }
            /* Expression-bodied Kotlin fun / unmatched func: drop pending route so it never leaks */
            pending_route[0] = 0; pending_route_http = false;
        }

        /* Java / C# method or constructor (supports nested classes, multi-line throws, interface & abstract decls) */
        if (n_cls > 0 && depth == n_cls && !is_keyword(clean + w0, w0l)) {
            size_t j = i; while (j < len && isspace((unsigned char)clean[j])) j++;
            if (j < len && clean[j] == '(') {
                size_t pend = match_paren(clean, len, j);
                if (pend < len) {
                    /* Ensure statement before method name does not contain '=' (field init) or end with '.' (call) */
                    bool bad_prefix = false;
                    for (size_t t = stmt_start; t < w0; t++) {
                        if (clean[t] == '=') { bad_prefix = true; break; }
                    }
                    if (!bad_prefix) {
                        size_t bp = w0;
                        while (bp > stmt_start && isspace((unsigned char)clean[bp - 1])) bp--;
                        if (bp > stmt_start && clean[bp - 1] == '.') bad_prefix = true;
                    }
                    if (!bad_prefix) {
                        /* Scan past throws / where / qualifiers across newlines to '{' or ';' */
                        size_t q = pend + 1;
                        while (q < len) {
                            while (q < len && isspace((unsigned char)clean[q])) q++;
                            if (q >= len || clean[q] == '{' || clean[q] == ';') break;
                            if (is_id_start((unsigned char)clean[q]) || clean[q] == ',' || clean[q] == '.' ||
                                clean[q] == '<' || clean[q] == '>' || clean[q] == '[' || clean[q] == ']' ||
                                clean[q] == '?' || clean[q] == '&' || clean[q] == ':') {
                                q++; continue;
                            }
                            break;
                        }
                        if (q < len && (clean[q] == '{' || clean[q] == ';')) {
                            bool is_decl = (clean[q] == ';');
                            bool has_abstract = false;
                            if (is_decl && !cls_is_iface[n_cls - 1]) {
                                /* Only accept ';'-terminated methods in non-interfaces if marked abstract/native/extern */
                                size_t sl = w0 > stmt_start ? w0 - stmt_start : 0;
                                if (memmem(clean + stmt_start, sl, "abstract", 8) ||
                                    memmem(clean + stmt_start, sl, "native", 6) ||
                                    memmem(clean + stmt_start, sl, "extern", 6)) has_abstract = true;
                            }
                            if (!is_decl || cls_is_iface[n_cls - 1] || has_abstract) {
                                size_t decl_s = stmt_start;
                                while (decl_s < w0 && isspace((unsigned char)clean[decl_s])) decl_s++;
                                bool is_ctor = (strlen(cls_name[n_cls - 1]) == w0l &&
                                                !memcmp(src + w0, cls_name[n_cls - 1], w0l));
                                if (decl_s < w0 || is_ctor) {
                                    size_t bend = is_decl ? q : match_brace(clean, len, q);
                                    int ls = line_of_off(lt, decl_s), le = line_of_off(lt, bend);
                                    char *doc = extract_doc(src, lt, ls, LANG_JAVA);
                                    if (pending_route[0] || (pending_route_http && cls_route[n_cls - 1][0])) {
                                        char full_r[256];
                                        route_combine(cls_route[n_cls - 1], pending_route, full_r, sizeof full_r);
                                        doc = merge_route_doc(doc, full_r);
                                    }
                                    file_add_sym(f, SYM_METHOD, src + w0, w0l, cls_name[n_cls - 1], ls, le,
                                                 clean_java_sig(src, clean, len, decl_s, is_decl ? q + 1 : q, j, pend, is_java_or_kt(f->rel)),
                                                 doc);
                                    pending_route[0] = 0; pending_route_http = false;
                                    i = bend + 1; stmt_start = i; continue;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

/* Shell scanner */
static void scan_sh(idx_file *f, const char *src, const char *clean, size_t len, const line_tab *lt) {
    for (int ln = 1; ln <= lt->n_lines; ln++) {
        size_t s, e; line_span(lt, ln, &s, &e);
        size_t p = s; while (p < e && (clean[p] == ' ' || clean[p] == '\t')) p++;
        bool kw = (e - p >= 9 && !memcmp(clean + p, "function ", 9));
        size_t ns = kw ? p + 9 : p;
        while (ns < e && (clean[ns] == ' ' || clean[ns] == '\t')) ns++;
        size_t ne = ns; while (ne < e && (is_id_char((unsigned char)clean[ne]) || clean[ne] == '-')) ne++;
        if (ne == ns) continue;
        size_t q = ne; while (q < e && (clean[q] == ' ' || clean[q] == '\t')) q++;
        bool parens = (q + 1 < e && clean[q] == '(' && clean[q + 1] == ')');
        if (!kw && !parens) continue;
        if (parens) q += 2;
        while (q < len && (clean[q] == ' ' || clean[q] == '\t' || clean[q] == '\n')) q++;
        int le = ln;
        if (q < len && clean[q] == '{') le = line_of_off(lt, match_brace(clean, len, q));
        file_add_sym(f, SYM_FUNC, src + ns, ne - ns, NULL, ln, le,
                     clean_sig(src, p, e), extract_doc(src, lt, ln, LANG_SH));
    }
}

/* Makefile scanner (targets + key build variables) */
static void scan_make(idx_file *f, const char *src, const line_tab *lt) {
    static const char *const KEY_VARS[] = {
        "CC", "CXX", "CFLAGS", "CXXFLAGS", "CPPFLAGS", "LDFLAGS", "LDLIBS", "LIBS",
        "SRCS", "OBJS", "TARGET", "PREFIX", "NOTCURSES", "RELEASE_CFLAGS", NULL
    };
    for (int ln = 1; ln <= lt->n_lines; ln++) {
        size_t s, e; line_span(lt, ln, &s, &e);
        if (s >= e || src[s] == '\t' || src[s] == ' ' || src[s] == '#' || src[s] == '.') continue;
        size_t p = s;
        while (p < e && (isalnum((unsigned char)src[p]) || strchr("_-.%/", src[p]))) p++;
        if (p == s || p >= e) continue;
        size_t q = p;
        while (q < e && (src[q] == ' ' || src[q] == '\t')) q++;
        if (q < e && (src[q] == '=' || ((src[q] == ':' || src[q] == '?' || src[q] == '+') && q + 1 < e && src[q + 1] == '='))) {
            size_t nl = p - s;
            for (int k = 0; KEY_VARS[k]; k++) {
                if (strlen(KEY_VARS[k]) == nl && !memcmp(src + s, KEY_VARS[k], nl)) {
                    file_add_sym(f, SYM_VAR, src + s, nl, NULL, ln, ln,
                                 clean_sig(src, s, e), extract_doc(src, lt, ln, LANG_MAKE));
                    break;
                }
            }
            continue;
        }
        if (src[p] != ':') continue;
        int le = ln;
        for (int k = ln + 1; k <= lt->n_lines; k++) {
            size_t ks, ke; line_span(lt, k, &ks, &ke);
            if (ks < ke && src[ks] == '\t') le = k;
            else if (ks < ke && src[ks] != '\n' && src[ks] != '\r') break;
        }
        file_add_sym(f, SYM_SECTION, src + s, p - s, NULL, ln, le,
                     clean_sig(src, s, e), extract_doc(src, lt, ln, LANG_MAKE));
    }
}

/* Markdown scanner (headings #, ##, ### outside fenced code blocks) */
static void scan_md(idx_file *f, const char *src, const line_tab *lt) {
    bool in_fence = false;
    int levels[256];
    int sym_idx[256];
    int n_head = 0;

    for (int ln = 1; ln <= lt->n_lines; ln++) {
        size_t s, e; line_span(lt, ln, &s, &e);
        size_t p = s; while (p < e && (src[p] == ' ' || src[p] == '\t')) p++;
        if (e - p >= 3 && ((!memcmp(src + p, "```", 3)) || (!memcmp(src + p, "~~~", 3)))) {
            in_fence = !in_fence;
            continue;
        }
        if (in_fence || p >= e || src[p] != '#') continue;
        int lvl = 0;
        while (p < e && src[p] == '#' && lvl < 6) { p++; lvl++; }
        if (lvl > 3 || p >= e || src[p] != ' ') continue;
        while (p < e && src[p] == ' ') p++;
        size_t te = e;
        while (te > p && (src[te - 1] == '\n' || src[te - 1] == '\r' || src[te - 1] == ' ' || src[te - 1] == '#')) te--;
        if (te <= p) continue;
        /* close earlier headings of >= level */
        for (int k = n_head - 1; k >= 0; k--) {
            if (levels[k] >= lvl) {
                f->syms[sym_idx[k]].line_end = ln - 1;
                levels[k] = 0;    /* closed */
            }
        }
        size_t nlen = te - p; if (nlen > 96) nlen = utf8_cut(src + p, nlen, 96);
        int idx = f->n_syms;
        file_add_sym(f, SYM_SECTION, src + p, nlen, NULL, ln, lt->n_lines, clean_sig(src, s, e), NULL);
        if (n_head < 256 && idx < f->n_syms) { levels[n_head] = lvl; sym_idx[n_head++] = idx; }
    }
}

/* Build & dependency manifest scanner (package.json, Cargo.toml, pyproject.toml, go.mod, CMakeLists.txt, requirements*.txt) */
static void scan_manifest(idx_file *f, const char *src, const line_tab *lt) {
    const char *base = strrchr(f->rel, '/'); base = base ? base + 1 : f->rel;

    if (!strcmp(base, "package.json")) {
        int depth = 0;
        char sec[64] = "";
        int sec_sym = -1;
        for (int ln = 1; ln <= lt->n_lines; ln++) {
            size_t s, e; line_span(lt, ln, &s, &e);
            size_t p = s; while (p < e && (src[p] == ' ' || src[p] == '\t')) p++;
            if (p < e && src[p] == '"' && (depth == 1 || (depth == 2 && sec[0]))) {
                size_t ks = p + 1, ke = ks;
                while (ke < e && src[ke] != '"' && src[ke] != '\n') ke++;
                size_t q = ke + 1;
                while (q < e && (src[q] == ' ' || src[q] == '\t')) q++;
                if (ke > ks && q < e && src[q] == ':') {
                    size_t klen = ke - ks;
                    if (klen > 96) klen = 96;
                    if (depth == 1) {
                        size_t v = q + 1; while (v < e && (src[v] == ' ' || src[v] == '\t')) v++;
                        if (v < e && (src[v] == '{' || src[v] == '[')) {
                            if (sec_sym >= 0 && sec_sym < f->n_syms) f->syms[sec_sym].line_end = ln - 1;
                            sec_sym = f->n_syms;
                            file_add_sym(f, SYM_SECTION, src + ks, klen, NULL, ln, ln, clean_sig(src, p, e), NULL);
                            if (klen < sizeof sec &&
                                (!strncmp(src + ks, "scripts", klen) || !strncmp(src + ks, "dependencies", klen) ||
                                 !strncmp(src + ks, "devDependencies", klen) || !strncmp(src + ks, "peerDependencies", klen) ||
                                 !strncmp(src + ks, "optionalDependencies", klen))) {
                                memcpy(sec, src + ks, klen); sec[klen] = 0;
                            } else {
                                sec[0] = 0;
                            }
                        } else if (!strncmp(src + ks, "name", klen) || !strncmp(src + ks, "version", klen) ||
                                   !strncmp(src + ks, "main", klen) || !strncmp(src + ks, "type", klen)) {
                            file_add_sym(f, SYM_VAR, src + ks, klen, NULL, ln, ln, clean_sig(src, p, e), NULL);
                        }
                    } else if (depth == 2 && sec[0]) {
                        file_add_sym(f, SYM_VAR, src + ks, klen, sec, ln, ln, clean_sig(src, p, e), NULL);
                    }
                }
            }
            bool in_str = false;
            for (size_t k = s; k < e; k++) {
                if (src[k] == '"' && (k == s || src[k - 1] != '\\')) in_str = !in_str;
                else if (!in_str) {
                    if (src[k] == '{') depth++;
                    else if (src[k] == '}') {
                        depth--;
                        if (depth == 1 && sec_sym >= 0 && sec_sym < f->n_syms) {
                            f->syms[sec_sym].line_end = ln;
                            sec_sym = -1;
                            sec[0] = 0;
                        }
                    }
                }
            }
        }
        return;
    }

    if (!strcmp(base, "Cargo.toml") || !strcmp(base, "pyproject.toml") || !strcmp(base, "libs.versions.toml") ||
        !strcmp(base, "gradle.properties")) {
        char sec[96] = "";
        int sec_sym = -1;
        for (int ln = 1; ln <= lt->n_lines; ln++) {
            size_t s, e; line_span(lt, ln, &s, &e);
            size_t p = s; while (p < e && (src[p] == ' ' || src[p] == '\t')) p++;
            if (p >= e || src[p] == '#' || src[p] == '\n' || src[p] == '\r') continue;
            if (src[p] == '[') {
                size_t hs = p + 1;
                if (hs < e && src[hs] == '[') hs++;
                size_t he = hs;
                while (he < e && src[he] != ']' && src[he] != '\n') he++;
                while (he > hs && (src[he - 1] == ' ' || src[he - 1] == '\t')) he--;
                if (he > hs) {
                    if (sec_sym >= 0 && sec_sym < f->n_syms) f->syms[sec_sym].line_end = ln - 1;
                    size_t nlen = he - hs; if (nlen >= sizeof sec) nlen = sizeof sec - 1;
                    memcpy(sec, src + hs, nlen); sec[nlen] = 0;
                    sec_sym = f->n_syms;
                    file_add_sym(f, SYM_SECTION, sec, nlen, NULL, ln, lt->n_lines, clean_sig(src, p, e), NULL);
                }
                continue;
            }
            size_t ke = p;
            while (ke < e && (isalnum((unsigned char)src[ke]) || strchr("_-.@", src[ke]))) ke++;
            size_t q = ke; while (q < e && (src[q] == ' ' || src[q] == '\t')) q++;
            if (ke > p && q < e && src[q] == '=') {
                file_add_sym(f, SYM_VAR, src + p, ke - p, sec[0] ? sec : NULL, ln, ln, clean_sig(src, p, e), NULL);
            }
        }
        return;
    }

    if (!strcmp(base, "go.mod")) {
        char blk[32] = "";
        int blk_sym = -1;
        for (int ln = 1; ln <= lt->n_lines; ln++) {
            size_t s, e; line_span(lt, ln, &s, &e);
            size_t p = s; while (p < e && (src[p] == ' ' || src[p] == '\t')) p++;
            if (p >= e || (e - p >= 2 && src[p] == '/' && src[p + 1] == '/') || src[p] == '\n' || src[p] == '\r') continue;
            if (src[p] == ')') {
                if (blk_sym >= 0 && blk_sym < f->n_syms) f->syms[blk_sym].line_end = ln;
                blk_sym = -1; blk[0] = 0;
                continue;
            }
            if (!blk[0]) {
                size_t kw = p; while (kw < e && isalpha((unsigned char)src[kw])) kw++;
                size_t kwl = kw - p;
                size_t a = kw; while (a < e && (src[a] == ' ' || src[a] == '\t')) a++;
                if (kwl == 7 && !memcmp(src + p, "require", 7)) {
                    if (a < e && src[a] == '(') {
                        snprintf(blk, sizeof blk, "require");
                        blk_sym = f->n_syms;
                        file_add_sym(f, SYM_SECTION, "require", 7, NULL, ln, ln, clean_sig(src, p, e), NULL);
                    } else if (a < e) {
                        size_t ae = a; while (ae < e && src[ae] > ' ') ae++;
                        if (ae > a) file_add_sym(f, SYM_VAR, src + a, ae - a, "require", ln, ln, clean_sig(src, p, e), NULL);
                    }
                } else if (kwl == 7 && !memcmp(src + p, "replace", 7)) {
                    if (a < e && src[a] == '(') {
                        snprintf(blk, sizeof blk, "replace");
                        blk_sym = f->n_syms;
                        file_add_sym(f, SYM_SECTION, "replace", 7, NULL, ln, ln, clean_sig(src, p, e), NULL);
                    } else if (a < e) {
                        size_t ae = a; while (ae < e && src[ae] > ' ') ae++;
                        if (ae > a) file_add_sym(f, SYM_VAR, src + a, ae - a, "replace", ln, ln, clean_sig(src, p, e), NULL);
                    }
                } else if ((kwl == 6 && !memcmp(src + p, "module", 6)) || (kwl == 2 && !memcmp(src + p, "go", 2))) {
                    file_add_sym(f, SYM_VAR, src + p, kwl, NULL, ln, ln, clean_sig(src, p, e), NULL);
                }
            } else {
                size_t ae = p; while (ae < e && src[ae] > ' ') ae++;
                if (ae > p) file_add_sym(f, SYM_VAR, src + p, ae - p, blk, ln, ln, clean_sig(src, p, e), NULL);
            }
        }
        return;
    }

    if (!strcmp(base, "CMakeLists.txt")) {
        for (int ln = 1; ln <= lt->n_lines; ln++) {
            size_t s, e; line_span(lt, ln, &s, &e);
            size_t p = s; while (p < e && (src[p] == ' ' || src[p] == '\t')) p++;
            if (p >= e || src[p] == '#') continue;
            size_t kw = p; while (kw < e && (isalnum((unsigned char)src[kw]) || src[kw] == '_')) kw++;
            size_t q = kw; while (q < e && (src[q] == ' ' || src[q] == '\t')) q++;
            if (kw == p || q >= e || src[q] != '(') continue;
            size_t kwl = kw - p;
            bool interesting =
                (kwl == 7 && !strncasecmp(src + p, "project", 7)) ||
                (kwl == 14 && !strncasecmp(src + p, "add_executable", 14)) ||
                (kwl == 11 && !strncasecmp(src + p, "add_library", 11)) ||
                (kwl == 12 && !strncasecmp(src + p, "find_package", 12)) ||
                (kwl == 6 && !strncasecmp(src + p, "option", 6)) ||
                (kwl == 21 && !strncasecmp(src + p, "target_link_libraries", 21));
            if (!interesting) continue;
            size_t a = q + 1; while (a < e && (src[a] == ' ' || src[a] == '\t' || src[a] == '"')) a++;
            size_t ae = a; while (ae < e && (isalnum((unsigned char)src[ae]) || strchr("_-.:/${}", src[ae]))) ae++;
            if (ae > a) {
                char par[32]; snprintf(par, sizeof par, "%.*s", (int)(kwl < 31 ? kwl : 31), src + p);
                file_add_sym(f, SYM_SECTION, src + a, ae - a, par, ln, ln, clean_sig(src, p, e), NULL);
            }
        }
        return;
    }

    if (!strcmp(base, "meson.build")) {
        for (int ln = 1; ln <= lt->n_lines; ln++) {
            size_t s, e; line_span(lt, ln, &s, &e);
            size_t p = s; while (p < e && (src[p] == ' ' || src[p] == '\t')) p++;
            if (p >= e || src[p] == '#') continue;
            const char *kw_p = src + p;
            /* Handle `dep = dependency('zlib')` or `project('foo', 'c')` */
            const char *eq = memchr(kw_p, '=', e - p);
            if (eq && eq + 1 < src + e && eq[1] != '=') {
                p = (size_t)(eq - src) + 1;
                while (p < e && (src[p] == ' ' || src[p] == '\t')) p++;
            }
            size_t kw = p; while (kw < e && (isalnum((unsigned char)src[kw]) || src[kw] == '_')) kw++;
            size_t q = kw; while (q < e && (src[q] == ' ' || src[q] == '\t')) q++;
            if (kw == p || q >= e || src[q] != '(') continue;
            size_t kwl = kw - p;
            bool interesting =
                (kwl == 7 && !memcmp(src + p, "project", 7)) ||
                (kwl == 10 && !memcmp(src + p, "executable", 10)) ||
                (kwl == 7 && !memcmp(src + p, "library", 7)) ||
                (kwl == 14 && !memcmp(src + p, "shared_library", 14)) ||
                (kwl == 14 && !memcmp(src + p, "static_library", 14)) ||
                (kwl == 10 && !memcmp(src + p, "dependency", 10)) ||
                (kwl == 6 && !memcmp(src + p, "option", 6));
            if (!interesting) continue;
            size_t a = q + 1; while (a < e && (src[a] == ' ' || src[a] == '\t' || src[a] == '\'' || src[a] == '"')) a++;
            size_t ae = a; while (ae < e && (isalnum((unsigned char)src[ae]) || strchr("_-.:/+", src[ae]))) ae++;
            if (ae > a) {
                char par[32]; snprintf(par, sizeof par, "%.*s", (int)(kwl < 31 ? kwl : 31), src + p);
                file_add_sym(f, SYM_SECTION, src + a, ae - a, par, ln, ln, clean_sig(src, s, e), NULL);
            }
        }
        return;
    }

    if (!strcmp(base, "pom.xml")) {
        char sec[32] = "";
        char cur_g[96] = "", cur_a[96] = "", cur_v[64] = "";
        int item_ln = 0;
        bool in_item = false, in_props = false;
        for (int ln = 1; ln <= lt->n_lines; ln++) {
            size_t s, e; line_span(lt, ln, &s, &e);
            size_t p = s; while (p < e && (src[p] == ' ' || src[p] == '\t')) p++;
            if (p >= e || src[p] != '<') continue;
            size_t ll = e - p;
            if (memmem(src + p, ll, "<dependencies>", 14)) { snprintf(sec, sizeof sec, "dependencies"); continue; }
            if (memmem(src + p, ll, "</dependencies>", 15)) { sec[0] = 0; continue; }
            if (memmem(src + p, ll, "<plugins>", 9)) { snprintf(sec, sizeof sec, "plugins"); continue; }
            if (memmem(src + p, ll, "</plugins>", 10)) { sec[0] = 0; continue; }
            if (memmem(src + p, ll, "<modules>", 9)) { snprintf(sec, sizeof sec, "modules"); continue; }
            if (memmem(src + p, ll, "</modules>", 10)) { sec[0] = 0; continue; }
            if (memmem(src + p, ll, "<properties>", 12)) { in_props = true; continue; }
            if (memmem(src + p, ll, "</properties>", 13)) { in_props = false; continue; }
            if (memmem(src + p, ll, "<dependency>", 12) || memmem(src + p, ll, "<plugin>", 8) || memmem(src + p, ll, "<parent>", 8)) {
                in_item = true; item_ln = ln; cur_g[0] = cur_a[0] = cur_v[0] = 0;
                if (memmem(src + p, ll, "<parent>", 8)) snprintf(sec, sizeof sec, "parent");
                continue;
            }
            if (memmem(src + p, ll, "</dependency>", 13) || memmem(src + p, ll, "</plugin>", 9) || memmem(src + p, ll, "</parent>", 9)) {
                if (in_item && cur_a[0]) {
                    char coord[256];
                    if (cur_g[0] && cur_v[0]) snprintf(coord, sizeof coord, "%s:%s:%s", cur_g, cur_a, cur_v);
                    else if (cur_g[0]) snprintf(coord, sizeof coord, "%s:%s", cur_g, cur_a);
                    else snprintf(coord, sizeof coord, "%s", cur_a);
                    file_add_sym(f, SYM_VAR, cur_a, strlen(cur_a), sec[0] ? sec : "dependency",
                                 item_ln, ln, xstrdup(coord), NULL);
                }
                if (memmem(src + p, ll, "</parent>", 9)) sec[0] = 0;
                in_item = false;
                continue;
            }
            /* Extract <tag>value</tag> on a single line */
            const char *gt = memchr(src + p, '>', ll);
            const char *cl = gt ? memmem(gt + 1, (size_t)((src + e) - (gt + 1)), "</", 2) : NULL;
            if (!gt || !cl || gt <= src + p + 1) continue;
            const char *tag = src + p + 1;
            size_t tlen = (size_t)(gt - tag);
            const char *val = gt + 1;
            size_t vlen = (size_t)(cl - val);
            while (vlen > 0 && isspace((unsigned char)*val)) { val++; vlen--; }
            while (vlen > 0 && isspace((unsigned char)val[vlen - 1])) vlen--;
            if (vlen == 0) continue;
            if (in_item) {
                if (tlen == 7 && !memcmp(tag, "groupId", 7)) snprintf(cur_g, sizeof cur_g, "%.*s", (int)(vlen < 95 ? vlen : 95), val);
                else if (tlen == 10 && !memcmp(tag, "artifactId", 10)) snprintf(cur_a, sizeof cur_a, "%.*s", (int)(vlen < 95 ? vlen : 95), val);
                else if (tlen == 7 && !memcmp(tag, "version", 7)) snprintf(cur_v, sizeof cur_v, "%.*s", (int)(vlen < 63 ? vlen : 63), val);
            } else if (tlen == 6 && !memcmp(tag, "module", 6)) {
                file_add_sym(f, SYM_SECTION, val, vlen < 96 ? vlen : 96, "modules", ln, ln, clean_sig(src, p, e), NULL);
            } else if (in_props && tlen < 64 && tag[0] != '!' && tag[0] != '/') {
                file_add_sym(f, SYM_VAR, tag, tlen, "properties", ln, ln, clean_sig(src, p, e), NULL);
            } else if (!sec[0] && ((tlen == 10 && !memcmp(tag, "artifactId", 10)) ||
                                   (tlen == 7 && !memcmp(tag, "groupId", 7)) ||
                                   (tlen == 7 && !memcmp(tag, "version", 7)))) {
                file_add_sym(f, SYM_VAR, tag, tlen, "project", ln, ln, clean_sig(src, p, e), NULL);
            }
        }
        return;
    }

    if (!strcmp(base, "build.gradle") || !strcmp(base, "build.gradle.kts") ||
        !strcmp(base, "settings.gradle") || !strcmp(base, "settings.gradle.kts")) {
        int depth = 0;
        char blk[32] = "";
        int blk_sym = -1;
        for (int ln = 1; ln <= lt->n_lines; ln++) {
            size_t s, e; line_span(lt, ln, &s, &e);
            size_t p = s; while (p < e && (src[p] == ' ' || src[p] == '\t')) p++;
            if (p >= e || (e - p >= 2 && src[p] == '/' && src[p + 1] == '/') || src[p] == '\n' || src[p] == '\r') continue;
            size_t kw = p; while (kw < e && (isalnum((unsigned char)src[kw]) || src[kw] == '_' || src[kw] == '.')) kw++;
            size_t kwl = kw - p;
            if (depth == 0 && kwl > 0) {
                if ((kwl == 7 && !memcmp(src + p, "plugins", 7)) ||
                    (kwl == 12 && !memcmp(src + p, "dependencies", 12)) ||
                    (kwl == 12 && !memcmp(src + p, "repositories", 12)) ||
                    (kwl == 7 && !memcmp(src + p, "android", 7)) ||
                    (kwl == 10 && !memcmp(src + p, "publishing", 10))) {
                    snprintf(blk, sizeof blk, "%.*s", (int)(kwl < 31 ? kwl : 31), src + p);
                    blk_sym = f->n_syms;
                    file_add_sym(f, SYM_SECTION, blk, strlen(blk), NULL, ln, ln, clean_sig(src, p, e), NULL);
                } else if ((kwl == 7 && !memcmp(src + p, "include", 7)) ||
                           (kwl == 16 && !memcmp(src + p, "rootProject.name", 16)) ||
                           (kwl == 14 && !memcmp(src + p, "tasks.register", 14))) {
                    const char *q1 = memchr(src + kw, '"', e - kw);
                    if (!q1) q1 = memchr(src + kw, '\'', e - kw);
                    if (q1 && q1 + 1 < src + e) {
                        const char *q2 = memchr(q1 + 1, *q1, (size_t)((src + e) - (q1 + 1)));
                        if (q2 && q2 > q1 + 1) {
                            const char *par = (kwl == 14 && !memcmp(src + p, "tasks.register", 14)) ? "tasks" : NULL;
                            char par_buf[32];
                            if (!par) {
                                snprintf(par_buf, sizeof par_buf, "%.*s", (int)(kwl < 31 ? kwl : 31), src + p);
                                par = par_buf;
                            }
                            file_add_sym(f, SYM_VAR, q1 + 1, (size_t)(q2 - q1 - 1) < 96 ? (size_t)(q2 - q1 - 1) : 96,
                                         par, ln, ln, clean_sig(src, p, e), NULL);
                        }
                    }
                }
            } else if (depth == 1 && blk[0] && kwl > 0) {
                bool want_entry =
                    (!strcmp(blk, "plugins") && ((kwl == 2 && !memcmp(src + p, "id", 2)) || (kwl == 5 && !memcmp(src + p, "alias", 5)))) ||
                    (!strcmp(blk, "dependencies") &&
                     ((kwl == 14 && !memcmp(src + p, "implementation", 14)) ||
                      (kwl == 3 && !memcmp(src + p, "api", 3)) ||
                      (kwl == 11 && !memcmp(src + p, "compileOnly", 11)) ||
                      (kwl == 11 && !memcmp(src + p, "runtimeOnly", 11)) ||
                      (kwl == 18 && !memcmp(src + p, "testImplementation", 18)) ||
                      (kwl == 19 && !memcmp(src + p, "annotationProcessor", 19)) ||
                      (kwl == 3 && !memcmp(src + p, "ksp", 3))));
                if (want_entry) {
                    const char *q1 = memchr(src + kw, '"', e - kw);
                    if (!q1) q1 = memchr(src + kw, '\'', e - kw);
                    if (q1 && q1 + 1 < src + e) {
                        const char *q2 = memchr(q1 + 1, *q1, (size_t)((src + e) - (q1 + 1)));
                        if (q2 && q2 > q1 + 1) {
                            /* For group:artifact:version, use artifact name (or full string for plugin id) */
                            const char *nm = q1 + 1; size_t nlen = (size_t)(q2 - q1 - 1);
                            const char *c1 = memchr(nm, ':', nlen);
                            if (c1 && c1 + 1 < q2) {
                                const char *c2 = memchr(c1 + 1, ':', (size_t)(q2 - (c1 + 1)));
                                nm = c1 + 1;
                                nlen = c2 ? (size_t)(c2 - nm) : (size_t)(q2 - nm);
                            }
                            if (nlen > 0 && nlen < 96)
                                file_add_sym(f, SYM_VAR, nm, nlen, blk, ln, ln, clean_sig(src, p, e), NULL);
                        }
                    }
                }
            }
            for (size_t k = s; k < e; k++) {
                if (src[k] == '{') depth++;
                else if (src[k] == '}') {
                    if (depth > 0) depth--;
                    if (depth == 0 && blk_sym >= 0 && blk_sym < f->n_syms) {
                        f->syms[blk_sym].line_end = ln;
                        blk_sym = -1; blk[0] = 0;
                    }
                }
            }
        }
        return;
    }

    /* requirements*.txt */
    for (int ln = 1; ln <= lt->n_lines; ln++) {
        size_t s, e; line_span(lt, ln, &s, &e);
        size_t p = s; while (p < e && (src[p] == ' ' || src[p] == '\t')) p++;
        if (p >= e || src[p] == '#' || src[p] == '-' || src[p] == '\n' || src[p] == '\r') continue;
        size_t ne = p;
        while (ne < e && (isalnum((unsigned char)src[ne]) || strchr("_-.", src[ne]))) ne++;
        if (ne > p) file_add_sym(f, SYM_VAR, src + p, ne - p, "requirements", ln, ln, clean_sig(src, p, e), NULL);
    }
}

/* ---------- Java field / record-component / parameter type tracking ----------
 * Note: method-local variable declarations are not tracked; a local variable
 * shadowing a class field with the same name falls back to the field's type. */
typedef struct {
    int     ls, le;
    uint8_t var_len;
    char    var[64];
    char    type[64];
} java_bind;

typedef struct {
    java_bind *items;
    int        n, cap;
} java_bind_list;

static void jb_add(java_bind_list *bl, int ls, int le, const char *var, size_t vl, const char *type, size_t tl) {
    if (!bl || bl->n >= 2048 || vl == 0 || tl == 0 || vl >= 64 || tl >= 64) return;
    if (type[0] < 'A' || type[0] > 'Z') return;
    if (is_keyword(var, vl) || is_keyword(type, tl)) return;
    if (bl->n == bl->cap) {
        bl->cap = bl->cap ? bl->cap * 2 : 32;
        bl->items = xrealloc(bl->items, sizeof(java_bind) * (size_t)bl->cap);
    }
    java_bind *b = &bl->items[bl->n++];
    b->ls = ls;
    b->le = le;
    b->var_len = (uint8_t)vl;
    memcpy(b->var, var, vl); b->var[vl] = 0;
    memcpy(b->type, type, tl); b->type[tl] = 0;
}

static const char *jb_lookup(const java_bind_list *bl, int ln, const char *var, size_t vl) {
    if (!bl || !bl->n || !var || vl == 0 || vl >= 64) return NULL;
    const char *best = NULL;
    int best_span = 0x7fffffff;
    for (int i = 0; i < bl->n; i++) {
        const java_bind *b = &bl->items[i];
        if (ln < b->ls || ln > b->le) continue;
        if (b->var_len != vl || memcmp(b->var, var, vl) != 0) continue;
        int span = b->le - b->ls;
        if (span <= best_span) {
            best_span = span;
            best = b->type;
        }
    }
    return best;
}

static void skip_java_ws(const char *c, size_t len, size_t *pos) {
    while (*pos < len && isspace((unsigned char)c[*pos])) (*pos)++;
}

static bool skip_java_annotation(const char *c, size_t len, size_t *pos) {
    if (*pos >= len || c[*pos] != '@') return false;
    size_t j = *pos + 1;
    skip_java_ws(c, len, &j);
    while (j < len && (is_id_char((unsigned char)c[j]) || c[j] == '.')) j++;
    size_t p = j;
    skip_java_ws(c, len, &p);
    if (p < len && c[p] == '(') {
        size_t pe = match_paren(c, len, p);
        j = (pe < len) ? pe + 1 : len;
    }
    *pos = j;
    return true;
}

static bool is_java_modifier(const char *s, size_t n) {
    static const char *const MODS[] = {
        "public", "private", "protected", "static", "final", "transient",
        "volatile", "synchronized", "abstract", "native", "default", "strictfp",
        "sealed", "non", NULL
    };
    for (int i = 0; MODS[i]; i++) {
        size_t ml = strlen(MODS[i]);
        if (n == ml && !memcmp(s, MODS[i], ml)) return true;
    }
    return false;
}

static bool skip_java_angles(const char *c, size_t len, size_t *pos) {
    if (*pos >= len || c[*pos] != '<') return false;
    size_t j = *pos + 1;
    int ad = 1;
    while (j < len && ad > 0) {
        char ch = c[j++];
        if (ch == '<') { ad++; if (ad > 16) return false; }
        else if (ch == '>') ad--;
        else if (ch == ';' || ch == '{' || ch == '}') return false;
    }
    if (ad != 0) return false;
    *pos = j;
    return true;
}

/* Read a Java type (keeping last segment of dotted a.b.Type) and skip <...>, [], and ... */
static bool read_java_type(const char *c, size_t len, size_t end, size_t *pos,
                           const char **type_p, size_t *type_l) {
    size_t j = *pos;
    skip_java_ws(c, end, &j);
    if (j >= end || !is_id_start((unsigned char)c[j])) return false;
    const char *seg_p = NULL;
    size_t seg_l = 0;
    for (;;) {
        size_t s = j;
        while (j < end && is_id_char((unsigned char)c[j])) j++;
        if (j == s) return false;
        seg_p = c + s;
        seg_l = j - s;
        size_t q = j;
        skip_java_ws(c, end, &q);
        if (q < end && c[q] == '.' && q + 2 < end && c[q + 1] != '.') {
            j = q + 1;
            skip_java_ws(c, end, &j);
            continue;
        }
        break;
    }
    if (is_keyword(seg_p, seg_l)) return false;
    if (seg_p[0] < 'A' || seg_p[0] > 'Z') return false;
    size_t q = j;
    skip_java_ws(c, end, &q);
    if (q < end && c[q] == '<') {
        size_t aq = q;
        if (skip_java_angles(c, end, &aq)) j = aq;
        else return false;
    }
    for (;;) {
        q = j;
        skip_java_ws(c, end, &q);
        if (q < end && c[q] == '[') {
            q++;
            skip_java_ws(c, end, &q);
            if (q < end && c[q] == ']') { j = q + 1; continue; }
            break;
        }
        if (q + 2 < end && c[q] == '.' && c[q + 1] == '.' && c[q + 2] == '.') {
            j = q + 3;
            break;
        }
        break;
    }
    (void)len;
    *pos = j;
    *type_p = seg_p;
    *type_l = seg_l;
    return true;
}

static void parse_java_param_list(const char *c, size_t len, size_t lp, size_t rp,
                                  int ls, int le, java_bind_list *bl) {
    size_t p = lp + 1;
    while (p < rp) {
        size_t ps = p;
        int pd = 0, ad = 0, bd = 0;
        while (p < rp) {
            char ch = c[p];
            if (ch == '(') pd++;
            else if (ch == ')') { if (pd > 0) pd--; }
            else if (ch == '<') ad++;
            else if (ch == '>') { if (ad > 0) ad--; }
            else if (ch == '[') bd++;
            else if (ch == ']') { if (bd > 0) bd--; }
            else if (ch == ',' && pd == 0 && ad == 0 && bd == 0) break;
            p++;
        }
        size_t pe = p;
        if (p < rp && c[p] == ',') p++;

        size_t j = ps;
        for (;;) {
            skip_java_ws(c, pe, &j);
            if (j >= pe) break;
            if (c[j] == '@') {
                size_t aj = j;
                skip_java_annotation(c, pe, &aj);
                if (aj > j) { j = aj; continue; }
                break;
            }
            if (is_id_start((unsigned char)c[j])) {
                size_t ws = j, we = j;
                while (we < pe && is_id_char((unsigned char)c[we])) we++;
                if (is_java_modifier(c + ws, we - ws)) { j = we; continue; }
            }
            break;
        }
        const char *tp = NULL; size_t tl = 0;
        if (!read_java_type(c, len, pe, &j, &tp, &tl)) continue;
        skip_java_ws(c, pe, &j);
        if (j >= pe || !is_id_start((unsigned char)c[j])) continue;
        size_t vs = j;
        while (j < pe && is_id_char((unsigned char)c[j])) j++;
        size_t vl = j - vs;
        skip_java_ws(c, pe, &j);
        if (j == pe || c[j] == '=') {
            jb_add(bl, ls, le, c + vs, vl, tp, tl);
        }
    }
}

static void collect_java_type_bindings(const char *clean, size_t len, const line_tab *lt, java_bind_list *bl) {
    struct { int depth; int ls, le; char name[128]; } cls[8];
    int depth = 0, n_cls = 0;
    size_t stmt_start = 0;

    for (size_t i = 0; i < len; ) {
        skip_java_ws(clean, len, &i);
        if (i >= len) break;
        if (clean[i] == ';') { i++; stmt_start = i; continue; }
        if (clean[i] == '}') {
            if (depth > 0) depth--;
            while (n_cls > 0 && cls[n_cls - 1].depth >= depth) n_cls--;
            i++; stmt_start = i; continue;
        }
        if (clean[i] == '{') {
            if (depth == n_cls && n_cls > 0) {
                /* static / instance initializer block */
                size_t bend = match_brace(clean, len, i);
                i = (bend < len) ? bend + 1 : len;
                stmt_start = i;
                continue;
            }
            depth++; i++; stmt_start = i; continue;
        }
        if (depth > n_cls) {
            i++;
            continue;
        }
        if (clean[i] == '@') {
            size_t j = i + 1;
            skip_java_ws(clean, len, &j);
            if (len - j >= 9 && !memcmp(clean + j, "interface", 9) &&
                (j + 9 == len || !is_id_char((unsigned char)clean[j + 9]))) {
                size_t k = j + 9;
                while (k < len && clean[k] != '{' && clean[k] != ';') k++;
                if (k < len && clean[k] == '{') {
                    size_t be = match_brace(clean, len, k);
                    i = be < len ? be + 1 : len;
                    stmt_start = i;
                    continue;
                }
            }
            skip_java_annotation(clean, len, &i);
            stmt_start = i;
            continue;
        }
        if (!is_id_start((unsigned char)clean[i])) { i++; continue; }

        size_t w0 = i;
        while (i < len && is_id_char((unsigned char)clean[i])) i++;
        size_t w0l = i - w0;

        if (depth == 0 && ((w0l == 6 && !memcmp(clean + w0, "import", 6)) ||
                           (w0l == 7 && !memcmp(clean + w0, "package", 7)))) {
            while (i < len && clean[i] != ';' && clean[i] != '\n') i++;
            if (i < len) i++;
            stmt_start = i;
            continue;
        }

        /* Type declarations: class | interface | record | enum */
        if ((w0l == 5 && !memcmp(clean + w0, "class", 5)) ||
            (w0l == 9 && !memcmp(clean + w0, "interface", 9)) ||
            (w0l == 6 && !memcmp(clean + w0, "record", 6)) ||
            (w0l == 4 && !memcmp(clean + w0, "enum", 4))) {
            bool is_record = (w0l == 6);
            size_t j = i;
            skip_java_ws(clean, len, &j);
            size_t ns = j;
            while (j < len && is_id_char((unsigned char)clean[j])) j++;
            size_t nl = j - ns;
            size_t rec_lp = len, rec_rp = len;
            size_t scan = j;
            while (scan < len && clean[scan] != '{' && clean[scan] != ';') {
                if (clean[scan] == '<') {
                    size_t aq = scan;
                    if (skip_java_angles(clean, len, &aq)) { scan = aq; continue; }
                }
                if (clean[scan] == '(') {
                    size_t pe = match_paren(clean, len, scan);
                    if (is_record && rec_lp == len && pe < len) { rec_lp = scan; rec_rp = pe; }
                    scan = (pe < len) ? pe + 1 : len;
                    continue;
                }
                scan++;
            }
            if (nl > 0 && scan < len && clean[scan] == '{') {
                size_t bend = match_brace(clean, len, scan);
                int ls = line_of_off(lt, stmt_start < w0 ? stmt_start : w0);
                int le = line_of_off(lt, bend < len ? bend : len);
                if (is_record && rec_lp < rec_rp)
                    parse_java_param_list(clean, len, rec_lp, rec_rp, ls, le, bl);
                if (n_cls < 8) {
                    size_t cl = nl < 127 ? nl : 127;
                    memcpy(cls[n_cls].name, clean + ns, cl); cls[n_cls].name[cl] = 0;
                    cls[n_cls].ls = ls;
                    cls[n_cls].le = le;
                    cls[n_cls].depth = depth;
                    n_cls++;
                    depth++;
                    i = scan + 1;
                    stmt_start = i;
                    continue;
                }
                i = (bend < len) ? bend + 1 : len;
                stmt_start = i;
                continue;
            }
        }

        /* Inside a class body (depth == n_cls): method/ctor params or field decls */
        if (n_cls > 0 && depth == n_cls) {
            /* Method or constructor */
            size_t j = i;
            skip_java_ws(clean, len, &j);
            if (!is_keyword(clean + w0, w0l) && j < len && clean[j] == '(') {
                size_t pend = match_paren(clean, len, j);
                if (pend < len) {
                    bool bad_prefix = false;
                    for (size_t t = stmt_start; t < w0; t++) {
                        if (clean[t] == '=') { bad_prefix = true; break; }
                    }
                    if (!bad_prefix) {
                        size_t bp = w0;
                        while (bp > stmt_start && isspace((unsigned char)clean[bp - 1])) bp--;
                        if (bp > stmt_start && clean[bp - 1] == '.') bad_prefix = true;
                    }
                    if (!bad_prefix) {
                        size_t q = pend + 1;
                        while (q < len) {
                            skip_java_ws(clean, len, &q);
                            if (q >= len || clean[q] == '{' || clean[q] == ';') break;
                            if (is_id_start((unsigned char)clean[q]) || clean[q] == ',' || clean[q] == '.' ||
                                clean[q] == '<' || clean[q] == '>' || clean[q] == '[' || clean[q] == ']' ||
                                clean[q] == '?' || clean[q] == '&' || clean[q] == ':') {
                                q++; continue;
                            }
                            break;
                        }
                        if (q < len && clean[q] == '{') {
                            size_t bend = match_brace(clean, len, q);
                            size_t decl_s = stmt_start;
                            skip_java_ws(clean, w0, &decl_s);
                            bool is_ctor = (strlen(cls[n_cls - 1].name) == w0l &&
                                            !memcmp(clean + w0, cls[n_cls - 1].name, w0l));
                            if (decl_s < w0 || is_ctor) {
                                int ls = line_of_off(lt, decl_s);
                                int le = line_of_off(lt, bend < len ? bend : len);
                                parse_java_param_list(clean, len, j, pend, ls, le, bl);
                                i = (bend < len) ? bend + 1 : len;
                                stmt_start = i;
                                continue;
                            }
                        }
                    }
                }
            }

            /* Field declaration statement: skip to ';' and parse [mods] Type[<...>] name [= ...][, name2 ...] */
            if (is_java_modifier(clean + w0, w0l) || (clean[w0] >= 'A' && clean[w0] <= 'Z')) {
                size_t se = i;
                int pd = 0, bd = 0;
                while (se < len && se - w0 < 4096) {
                    char ch = clean[se];
                    if (ch == '(') pd++;
                    else if (ch == ')') { if (pd > 0) pd--; }
                    else if (ch == '{') {
                        if (pd == 0 && bd == 0) break;
                        size_t be = match_brace(clean, len, se);
                        se = (be < len) ? be : len - 1;
                    } else if (ch == '}' && pd == 0 && bd == 0) {
                        break;
                    } else if (ch == '[') bd++;
                    else if (ch == ']') { if (bd > 0) bd--; }
                    else if (ch == ';' && pd == 0 && bd == 0) break;
                    se++;
                }
                if (se < len && clean[se] == ';') {
                    size_t fpos = w0;
                    for (;;) {
                        skip_java_ws(clean, se, &fpos);
                        if (fpos >= se) break;
                        if (clean[fpos] == '@') {
                            size_t aj = fpos;
                            skip_java_annotation(clean, se, &aj);
                            if (aj > fpos) { fpos = aj; continue; }
                            break;
                        }
                        if (is_id_start((unsigned char)clean[fpos])) {
                            size_t ws = fpos, we = fpos;
                            while (we < se && is_id_char((unsigned char)clean[we])) we++;
                            if (is_java_modifier(clean + ws, we - ws)) { fpos = we; continue; }
                        }
                        break;
                    }
                    const char *tp = NULL; size_t tl = 0;
                    if (read_java_type(clean, len, se, &fpos, &tp, &tl)) {
                        while (fpos < se) {
                            skip_java_ws(clean, se, &fpos);
                            if (fpos >= se || !is_id_start((unsigned char)clean[fpos])) break;
                            size_t vs = fpos;
                            while (fpos < se && is_id_char((unsigned char)clean[fpos])) fpos++;
                            size_t vl = fpos - vs;
                            skip_java_ws(clean, se, &fpos);
                            /* skip C-style array brackets after field name: Foo a[] */
                            while (fpos < se && clean[fpos] == '[') {
                                size_t q = fpos + 1;
                                skip_java_ws(clean, se, &q);
                                if (q < se && clean[q] == ']') { fpos = q + 1; skip_java_ws(clean, se, &fpos); }
                                else break;
                            }
                            if (fpos == se || clean[fpos] == '=' || clean[fpos] == ',') {
                                jb_add(bl, cls[n_cls - 1].ls, cls[n_cls - 1].le, clean + vs, vl, tp, tl);
                            } else {
                                break;
                            }
                            int ep = 0, eb = 0, ea = 0, eg = 0;
                            while (fpos < se) {
                                char ch = clean[fpos];
                                if (ch == '(') ep++;
                                else if (ch == ')') { if (ep > 0) ep--; }
                                else if (ch == '[') eb++;
                                else if (ch == ']') { if (eb > 0) eb--; }
                                else if (ch == '{') ea++;
                                else if (ch == '}') { if (ea > 0) ea--; }
                                else if (ch == '<') eg++;
                                else if (ch == '>') { if (eg > 0) eg--; }
                                else if (ch == ',' && ep == 0 && eb == 0 && ea == 0 && eg == 0) { fpos++; break; }
                                fpos++;
                            }
                        }
                    }
                    i = se + 1;
                    stmt_start = i;
                    continue;
                }
            }
        }
    }
}

/* ---------- per-file body terms & identifier uses ---------- */
static void extract_file_terms_and_uses(idx_file *f, const char *src, const char *clean, size_t len, const line_tab *lt) {
    /* 1. Compute body_hash and unique split body_terms for each symbol */
    for (int i = 0; i < f->n_syms; i++) {
        idx_sym *sym = &f->syms[i];
        size_t bs = lt->off[sym->line_start > 0 ? sym->line_start - 1 : 0];
        int le = sym->line_end <= lt->n_lines ? sym->line_end : lt->n_lines;
        size_t be = lt->off[le];
        if (be > len) be = len;
        if (bs > be) bs = be;
        sym->body_hash = fnv64(src + bs, be - bs);

        /* tokenize body from src (preserving inline comments for semantic BM25) and deduplicate */
        char *toks[320];
        size_t scan_len = be - bs; if (scan_len > 8192) scan_len = 8192;
        int nt = idx_tokenize_code(src + bs, scan_len, toks, 320);
        sbuf tb; sb_init(&tb);
        int kept = 0;
        /* Put route tokens first so large controller methods never drop them past IDX_MAX_BODY_TOKS */
        if (sym->doc && !strncmp(sym->doc, "route: ", 7)) {
            const char *rs = sym->doc + 7;
            const char *sep = strstr(rs, " | ");
            size_t rlen = sep ? (size_t)(sep - rs) : strlen(rs);
            char *rtoks[64];
            int nrt = idx_tokenize_code(rs, rlen, rtoks, 64);
            for (int t = 0; t < nrt; t++) {
                if (kept < IDX_MAX_BODY_TOKS && tb.len + strlen(rtoks[t]) + 2 < 8000) {
                    bool dup = false;
                    for (int u = 0; u < t; u++) if (rtoks[u] && !strcmp(rtoks[u], rtoks[t])) { dup = true; break; }
                    if (!dup) { if (tb.len) sb_putc(&tb, ' '); sb_puts(&tb, rtoks[t]); kept++; }
                    if (dup) { free(rtoks[t]); rtoks[t] = NULL; }
                }
            }
            for (int t = 0; t < nrt; t++) free(rtoks[t]);
        }
        for (int t = 0; t < nt; t++) {
            bool dup = false;
            if (kept < IDX_MAX_BODY_TOKS) {
                for (int u = 0; u < t; u++) if (toks[u] && !strcmp(toks[u], toks[t])) { dup = true; break; }
                if (!dup && tb.data) {
                    const char *p = tb.data;
                    size_t tl = strlen(toks[t]);
                    while (*p) {
                        while (*p == ' ') p++;
                        const char *e = p; while (*e && *e != ' ') e++;
                        if ((size_t)(e - p) == tl && !memcmp(p, toks[t], tl)) { dup = true; break; }
                        p = e;
                    }
                }
                if (!dup && tb.len + strlen(toks[t]) + 2 < 8000) {
                    if (tb.len) sb_putc(&tb, ' ');
                    sb_puts(&tb, toks[t]);
                    kept++;
                }
            }
            if (dup) { free(toks[t]); toks[t] = NULL; }
        }
        for (int t = 0; t < nt; t++) free(toks[t]);
        sym->body_terms = tb.data ? sb_detach(&tb) : xstrdup("");
    }

    if (f->lang == LANG_MD || f->lang == LANG_MAKE || f->lang == LANG_OTHER) return;

    /* 2. Scan code identifiers in clean[] to record cross-reference uses (dedup per (sym_local, ident)) */
    /* Map each line to innermost enclosing symbol (prefer smallest span) */
    int *line_sym = xmalloc(sizeof(int) * (size_t)(lt->n_lines + 2));
    for (int ln = 0; ln <= lt->n_lines; ln++) line_sym[ln] = -1;
    for (int i = 0; i < f->n_syms; i++) {
        int ls = f->syms[i].line_start, le = f->syms[i].line_end;
        if (ls < 1) ls = 1;
        if (le > lt->n_lines) le = lt->n_lines;
        int span = le - ls;
        for (int ln = ls; ln <= le; ln++) {
            int cur = line_sym[ln];
            if (cur < 0 || span < (f->syms[cur].line_end - f->syms[cur].line_start)) line_sym[ln] = i;
        }
    }

    /* Open-addressing dedup set for (sym_local, ident_hash, qual_hash, is_call).
     * Non-calls dedup strictly (1 per symbol); calls keep up to 6 distinct lines per (sym, ident, qual)
     * so callers report compact multi-site ranges like (file:L12,L45). */
    enum { MAX_CALL_LINES_USE = 6 };
    typedef struct { uint64_t key; uint32_t lines[MAX_CALL_LINES_USE]; uint8_t count; } use_seen;
    size_t dedup_cap = 1024;
    while (dedup_cap < 65536 && dedup_cap < len / 4) dedup_cap *= 2;
    size_t dedup_mask = dedup_cap - 1;
    use_seen *seen = calloc(dedup_cap, sizeof(use_seen));
    if (!seen) { fprintf(stderr, "codeindex: out of memory\n"); abort(); }
    int *sym_call_cnt = f->n_syms ? calloc((size_t)f->n_syms, sizeof(int)) : NULL;
    int *sym_ref_cnt  = f->n_syms ? calloc((size_t)f->n_syms, sizeof(int)) : NULL;
    if (f->n_syms && (!sym_call_cnt || !sym_ref_cnt)) { fprintf(stderr, "codeindex: out of memory\n"); abort(); }

    java_bind_list jbinds = {0};
    bool is_java_file = is_dot_java(f->rel);
    if (is_java_file) collect_java_type_bindings(clean, len, lt, &jbinds);

    int cur_ln = 1;
    for (size_t i = 0; i < len && f->n_uses < IDX_MAX_USES_FILE; ) {
        if (clean[i] == '\n') { cur_ln++; i++; continue; }
        if (!is_id_start((unsigned char)clean[i])) { i++; continue; }
        size_t s = i;
        while (i < len && is_id_char((unsigned char)clean[i])) i++;
        size_t n = i - s;
        if (n < 3 || n > 96 || is_keyword(clean + s, n)) continue;
        int sloc = (cur_ln <= lt->n_lines) ? line_sym[cur_ln] : -1;
        /* Skip if this is the symbol's own name on its own declaration line */
        if (sloc >= 0 && cur_ln == f->syms[sloc].line_start &&
            strlen(f->syms[sloc].name) == n && !memcmp(f->syms[sloc].name, clean + s, n)) continue;

        size_t q = i;
        while (q < len && (clean[q] == ' ' || clean[q] == '\t')) q++;
        bool is_call = (q < len && clean[q] == '(') || (s >= 2 && clean[s - 1] == ':' && clean[s - 2] == ':');

        /* Separate call vs non-call budgets so long functions never silently drop calls near the bottom */
        if (sloc >= 0) {
            if (is_call) {
                if (sym_call_cnt[sloc] >= IDX_MAX_CALLS_SYM) continue;
            } else {
                if (sym_ref_cnt[sloc] >= IDX_MAX_NONCALLS_SYM) continue;
            }
        }

        /* Extract optional qualifier/receiver: obj.foo(), new Cls().foo(), Cls::bar(), mod::fn(), ptr->baz() */
        const char *qual_p = NULL;
        size_t qual_l = 0;
        bool qual_from_new = false;
        {
            size_t b = s;
            while (b > 0 && (clean[b - 1] == ' ' || clean[b - 1] == '\t')) b--;
            size_t qend = 0;
            if (b >= 2 && clean[b - 1] == ':' && clean[b - 2] == ':') qend = b - 2;
            else if (b >= 1 && clean[b - 1] == '.') qend = b - 1;
            else if (b >= 2 && clean[b - 1] == '>' && clean[b - 2] == '-') qend = b - 2;
            if (qend > 0) {
                while (qend > 0 && (clean[qend - 1] == ' ' || clean[qend - 1] == '\t')) qend--;
                if (qend > 0 && clean[qend - 1] == ')') {
                    /* Match `new TypeName[<...>](...).method()` */
                    size_t rp = qend - 1, lim = rp > 512 ? rp - 512 : 0;
                    int pd = 1;
                    size_t lp = rp;
                    while (lp > lim && pd > 0) {
                        lp--;
                        if (clean[lp] == ')') pd++;
                        else if (clean[lp] == '(') pd--;
                    }
                    if (pd == 0 && lp > 0) {
                        size_t te = lp;
                        while (te > 0 && (clean[te - 1] == ' ' || clean[te - 1] == '\t')) te--;
                        if (te > 0 && clean[te - 1] == '>') {
                            size_t glim = te > 256 ? te - 256 : 0;
                            size_t gp = te - 1;
                            int ad = 1;
                            while (gp > glim && ad > 0) {
                                gp--;
                                if (clean[gp] == '>') ad++;
                                else if (clean[gp] == '<') ad--;
                            }
                            if (ad == 0) {
                                te = gp;
                                while (te > 0 && (clean[te - 1] == ' ' || clean[te - 1] == '\t')) te--;
                            }
                        }
                        size_t ts_pos = te;
                        while (ts_pos > 0 && is_id_char((unsigned char)clean[ts_pos - 1])) ts_pos--;
                        if (te > ts_pos && te - ts_pos <= 64) {
                            size_t np = ts_pos;
                            /* Walk past optional dotted package prefix (e.g. new a.b.Type()) */
                            for (;;) {
                                while (np > 0 && (clean[np - 1] == ' ' || clean[np - 1] == '\t')) np--;
                                if (np > 0 && clean[np - 1] == '.') {
                                    np--;
                                    while (np > 0 && (clean[np - 1] == ' ' || clean[np - 1] == '\t')) np--;
                                    while (np > 0 && is_id_char((unsigned char)clean[np - 1])) np--;
                                    continue;
                                }
                                break;
                            }
                            if (np >= 3 && !memcmp(clean + np - 3, "new", 3) &&
                                (np == 3 || !is_id_char((unsigned char)clean[np - 4]))) {
                                qual_p = clean + ts_pos;
                                qual_l = te - ts_pos;
                                qual_from_new = true;
                            }
                        }
                    }
                } else {
                    size_t qs = qend;
                    while (qs > 0 && is_id_char((unsigned char)clean[qs - 1])) qs--;
                    if (qend > qs && qend - qs <= 64) {
                        qual_p = clean + qs;
                        qual_l = qend - qs;
                    }
                }
            }
        }
        if (is_java_file && !qual_from_new && qual_p && qual_l > 0) {
            const char *rt = jb_lookup(&jbinds, cur_ln, qual_p, qual_l);
            if (rt) { qual_p = rt; qual_l = strlen(rt); }
        }

        uint64_t qh = qual_p ? fnv64(qual_p, qual_l) : 0ULL;
        uint64_t key = fnv64(clean + s, n) ^ (qh * 0xbf58476d1ce4e5b9ULL) ^
                       ((uint64_t)(sloc + 2) * 0x9e3779b97f4a7c15ULL) ^
                       (is_call ? 0x517cc1b727220a95ULL : 0ULL);
        if (key == 0) key = 1;
        size_t slot = (size_t)(key & dedup_mask);
        bool dup = false;
        bool first_seen = false;
        for (size_t probe = 0; probe < 16; probe++) {
            size_t k = (slot + probe) & dedup_mask;
            if (seen[k].key == key) {
                if (!is_call || seen[k].count >= MAX_CALL_LINES_USE) {
                    dup = true;
                } else {
                    bool seen_ln = false;
                    for (uint8_t li = 0; li < seen[k].count; li++) {
                        if (seen[k].lines[li] == (uint32_t)cur_ln) { seen_ln = true; break; }
                    }
                    if (seen_ln) dup = true;
                    else seen[k].lines[seen[k].count++] = (uint32_t)cur_ln;
                }
                break;
            }
            if (seen[k].key == 0) {
                seen[k].key = key;
                seen[k].lines[0] = (uint32_t)cur_ln;
                seen[k].count = 1;
                first_seen = true;
                break;
            }
        }
        if (dup) continue;

        uint8_t rkind = is_call ? CI_REF_CALL : CI_REF_OTHER;
        file_add_use_ex(f, sloc, cur_ln, is_call, rkind, qual_p, qual_l, clean + s, n);
        if (sloc >= 0 && first_seen) {
            if (is_call) sym_call_cnt[sloc]++;
            else sym_ref_cnt[sloc]++;
        }
    }
    free(jbinds.items);
    free(seen);
    free(sym_call_cnt);
    free(sym_ref_cnt);
    free(line_sym);
}

static const idx_sym *g_sort_syms_base = NULL;
static int cmp_sym_idx_by_line(const void *a, const void *b) {
    int ia = *(const int *)a, ib = *(const int *)b;
    return cmp_sym_by_line(&g_sort_syms_base[ia], &g_sort_syms_base[ib]);
}

static void sort_file_syms_remap(idx_file *f) {
    if (!f || f->n_syms <= 1) return;
    bool sorted = true;
    for (int i = 1; i < f->n_syms; i++) {
        if (cmp_sym_by_line(&f->syms[i - 1], &f->syms[i]) > 0) { sorted = false; break; }
    }
    if (sorted) return;
    int n = f->n_syms;
    int *order = xmalloc(sizeof(int) * (size_t)n);
    for (int i = 0; i < n; i++) order[i] = i;
    g_sort_syms_base = f->syms;
    qsort(order, (size_t)n, sizeof(int), cmp_sym_idx_by_line);
    g_sort_syms_base = NULL;
    idx_sym *ns = xmalloc(sizeof(idx_sym) * (size_t)n);
    int *inv = xmalloc(sizeof(int) * (size_t)n);
    for (int i = 0; i < n; i++) {
        ns[i] = f->syms[order[i]];
        inv[order[i]] = i;
    }
    free(f->syms);
    f->syms = ns;
    f->cap_syms = n;
    for (int i = 0; i < f->n_uses; i++) {
        int sl = f->uses[i].sym_local;
        if (sl >= 0 && sl < n) f->uses[i].sym_local = inv[sl];
    }
    free(order);
    free(inv);
}

static void scan_file_syms_only(idx_file *f, const char *src, size_t len) {
    file_clear_content(f);
    f->lang = detect_lang(f->rel);
    line_tab lt;
    line_tab_build(&lt, src, len);
    f->lines = lt.n_lines;
    if (f->lang == LANG_OTHER) { free(lt.off); return; }

    char *clean = strip_code(src, len, f->lang, is_dot_java(f->rel));
    switch (f->lang) {
        case LANG_C:        scan_c(f, src, clean, len, &lt); break;
        case LANG_PY:       scan_py(f, src, clean, len, &lt); break;
        case LANG_JS:       scan_js(f, src, clean, len, &lt); break;
        case LANG_RUST:     scan_rust(f, src, clean, len, &lt); break;
        case LANG_GO:       scan_go(f, src, clean, len, &lt); break;
        case LANG_JAVA:     scan_java(f, src, clean, len, &lt); break;
        case LANG_SH:       scan_sh(f, src, clean, len, &lt); break;
        case LANG_MAKE:     scan_make(f, src, &lt); break;
        case LANG_MD:       scan_md(f, src, &lt); break;
        case LANG_MANIFEST: scan_manifest(f, src, &lt); break;
        default: break;
    }
    sort_file_syms_remap(f);
    free(clean);
    free(lt.off);
}

static void scan_file_buffer(idx_file *f, const char *src, size_t len) {
    file_clear_content(f);
    f->lang = detect_lang(f->rel);
    f->hash = fnv64(src, len);
    line_tab lt;
    line_tab_build(&lt, src, len);
    f->lines = lt.n_lines;

    char *clean = strip_code(src, len, f->lang, is_dot_java(f->rel));
    switch (f->lang) {
        case LANG_C:    scan_c(f, src, clean, len, &lt); break;
        case LANG_PY:   scan_py(f, src, clean, len, &lt); break;
        case LANG_JS:   scan_js(f, src, clean, len, &lt); break;
        case LANG_RUST: scan_rust(f, src, clean, len, &lt); break;
        case LANG_GO:   scan_go(f, src, clean, len, &lt); break;
        case LANG_JAVA: scan_java(f, src, clean, len, &lt); break;
        case LANG_SH:   scan_sh(f, src, clean, len, &lt); break;
        case LANG_MAKE:     scan_make(f, src, &lt); break;
        case LANG_MD:       scan_md(f, src, &lt); break;
        case LANG_MANIFEST: scan_manifest(f, src, &lt); break;
        default: break;
    }
    sort_file_syms_remap(f);
    extract_file_terms_and_uses(f, src, clean, len, &lt);
    free(clean);
    free(lt.off);
}

/* ---------- Single-file scan LRU cache (32 slots) ---------- */
typedef struct {
    bool      used;
    bool      is_disk;
    char      path[PATH_MAX];
    time_t    mtime;
    long      mtime_nsec;
    uint64_t  dev;
    uint64_t  ino;
    long long size;
    uint64_t  hash;
    uint64_t  use_seq;
    idx_file  f;
    bool      ok;
} scan_cache_slot;

static scan_cache_slot g_scan_cache[SCAN_CACHE_SLOTS];
static uint64_t g_scan_cache_seq = 0;

static int scan_cache_pick_victim(void) {
    int victim = 0;
    uint64_t best = UINT64_MAX;
    for (int i = 0; i < SCAN_CACHE_SLOTS; i++) {
        if (!g_scan_cache[i].used) return i;
        if (g_scan_cache[i].use_seq < best) { best = g_scan_cache[i].use_seq; victim = i; }
    }
    return victim;
}

static const idx_file *scan_cache_get_buf(const char *rel_path, const char *src, size_t len) {
    if (!rel_path || !src || !len || strlen(rel_path) >= PATH_MAX) return NULL;
    uint64_t h = fnv64(src, len);
    for (int i = 0; i < SCAN_CACHE_SLOTS; i++) {
        scan_cache_slot *sc = &g_scan_cache[i];
        if (sc->used && !sc->is_disk && sc->hash == h && sc->size == (long long)len &&
            !strcmp(sc->path, rel_path)) {
            sc->use_seq = ++g_scan_cache_seq;
            return sc->ok ? &sc->f : NULL;
        }
    }
    int slot = scan_cache_pick_victim();
    scan_cache_slot *sc = &g_scan_cache[slot];
    file_clear_content(&sc->f);
    free(sc->f.rel);
    memset(&sc->f, 0, sizeof sc->f);
    sc->used = true;
    sc->is_disk = false;
    snprintf(sc->path, sizeof sc->path, "%s", rel_path);
    sc->mtime = 0; sc->mtime_nsec = 0; sc->dev = 0; sc->ino = 0;
    sc->size = (long long)len;
    sc->hash = h;
    sc->use_seq = ++g_scan_cache_seq;
    sc->f.rel = xstrdup(rel_path);
    scan_file_syms_only(&sc->f, src, len);
    sc->ok = sc->f.n_syms > 0;
    return sc->ok ? &sc->f : NULL;
}

static const idx_file *scan_cache_get_disk(const char *fp) {
    if (!fp || !*fp || strlen(fp) >= PATH_MAX) return NULL;
    int flang = detect_lang(fp);
    if (flang == LANG_OTHER || flang == LANG_MANIFEST || flang == LANG_MD) return NULL;
    int fd = open(fp, O_RDONLY | O_NONBLOCK);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || (size_t)st.st_size > IDX_MAX_FILE_BYTES) {
        close(fd);
        return NULL;
    }
    long nsec = stat_mtime_nsec(&st);
    uint64_t dev = (uint64_t)st.st_dev;
    uint64_t ino = (uint64_t)st.st_ino;
    for (int i = 0; i < SCAN_CACHE_SLOTS; i++) {
        scan_cache_slot *sc = &g_scan_cache[i];
        if (sc->used && sc->is_disk && sc->mtime == st.st_mtime && sc->mtime_nsec == nsec &&
            sc->dev == dev && sc->ino == ino && sc->size == (long long)st.st_size && !strcmp(sc->path, fp)) {
            close(fd);
            sc->use_seq = ++g_scan_cache_seq;
            return sc->ok ? &sc->f : NULL;
        }
    }
    size_t flen = 0;
    char *buf = read_fd_all(fd, &flen, IDX_MAX_FILE_BYTES);
    close(fd);
    if (!buf) return NULL;
    bool bin = false;
    for (size_t k = 0; k < flen && k < 4096; k++) if (buf[k] == 0) { bin = true; break; }
    int slot = scan_cache_pick_victim();
    scan_cache_slot *sc = &g_scan_cache[slot];
    file_clear_content(&sc->f);
    free(sc->f.rel);
    memset(&sc->f, 0, sizeof sc->f);
    sc->used = true;
    sc->is_disk = true;
    snprintf(sc->path, sizeof sc->path, "%s", fp);
    sc->mtime = st.st_mtime;
    sc->mtime_nsec = nsec;
    sc->dev = dev;
    sc->ino = ino;
    sc->size = (long long)st.st_size;
    sc->hash = 0;
    sc->use_seq = ++g_scan_cache_seq;
    sc->ok = false;
    if (!bin) {
        sc->f.rel = xstrdup(fp);
        scan_file_syms_only(&sc->f, buf, flen);
        sc->ok = sc->f.n_syms > 0;
    }
    free(buf);
    return sc->ok ? &sc->f : NULL;
}

/* Fast single-file structural outline (no cross-file graph, <1 ms). Returns NULL if unsupported or <3 symbols. */
char *ci_file_outline(const char *rel_path, const char *src, size_t len, int max_syms, int *sym_count_out) {
    if (sym_count_out) *sym_count_out = 0;
    if (!rel_path || !src || !len) return NULL;
    if (detect_lang(rel_path) == LANG_OTHER) return NULL;
    const idx_file *f = scan_cache_get_buf(rel_path, src, len);
    if (!f) return NULL;
    if (sym_count_out) *sym_count_out = f->n_syms;
    if (f->n_syms < 3) return NULL;
    if (max_syms <= 0) max_syms = 400;
    sbuf out; sb_init(&out);
    int shown = 0;
    const size_t max_bytes = 14 * 1024;
    for (int i = 0; i < f->n_syms && shown < max_syms && out.len < max_bytes; i++) {
        const idx_sym *s = &f->syms[i];
        const char *sig = s->sig ? s->sig : s->name;
        size_t slen = strlen(sig);
        if (slen > 88) {
            sb_printf(&out, "%s L%d-%d %s%s%.85s...\n",
                      sym_kind_name(s->kind), s->line_start, s->line_end,
                      s->parent ? s->parent : "", s->parent ? "." : "", sig);
        } else {
            sb_printf(&out, "%s L%d-%d %s%s%s\n",
                      sym_kind_name(s->kind), s->line_start, s->line_end,
                      s->parent ? s->parent : "", s->parent ? "." : "", sig);
        }
        shown++;
    }
    if (f->n_syms > shown)
        sb_printf(&out, "  ... +%d more symbols in this file\n", f->n_syms - shown);
    return sb_detach(&out);
}

static void split_sym_qname(const char *raw, char *par, size_t par_n, char *name, size_t name_n) {
    par[0] = 0; name[0] = 0;
    const char *sep = strstr(raw, "::");
    if (sep) {
        size_t pl = (size_t)(sep - raw); if (pl >= par_n) pl = par_n - 1;
        memcpy(par, raw, pl); par[pl] = 0;
        snprintf(name, name_n, "%s", sep + 2);
    } else if ((sep = strrchr(raw, '.'))) {
        size_t pl = (size_t)(sep - raw); if (pl >= par_n) pl = par_n - 1;
        memcpy(par, raw, pl); par[pl] = 0;
        snprintf(name, name_n, "%s", sep + 1);
    } else {
        snprintf(name, name_n, "%s", raw);
    }
}

/* Fast stateless single-file symbol body slicer (comma-separated names, supports Parent.name). */
char *ci_read_symbols(const char *rel_path, const char *src, size_t len, const char *symbols_csv, int ctx_lines, size_t max_bytes) {
    if (!rel_path || !src || !len || !symbols_csv || !*symbols_csv) return NULL;
    if (detect_lang(rel_path) == LANG_OTHER) return NULL;
    if (ctx_lines < 0) ctx_lines = 0;
    if (ctx_lines > 5) ctx_lines = 5;
    if (max_bytes < 512) max_bytes = 16 * 1024;

    const idx_file *f = scan_cache_get_buf(rel_path, src, len);
    if (!f || f->n_syms == 0) return NULL;

    line_tab lt;
    line_tab_build(&lt, src, len);

    sbuf out; sb_init(&out);
    char items[16][128];
    int n_items = 0;
    const char *p = symbols_csv;
    while (*p && n_items < 16) {
        while (*p == ' ' || *p == ',' || *p == '\t') p++;
        if (!*p) break;
        const char *e = strchr(p, ',');
        size_t il = e ? (size_t)(e - p) : strlen(p);
        while (il && (p[il - 1] == ' ' || p[il - 1] == '\t')) il--;
        if (il > 0 && il < sizeof items[0]) {
            memcpy(items[n_items], p, il); items[n_items][il] = 0;
            n_items++;
        }
        if (!e) break;
        p = e + 1;
    }

    int emitted_syms = 0;
    for (int qi = 0; qi < n_items; qi++) {
        if (out.len >= max_bytes) {
            sb_printf(&out, "\n... (output capped at %zu bytes)\n", max_bytes);
            break;
        }
        char want_par[128], want_name[128];
        split_sym_qname(items[qi], want_par, sizeof want_par, want_name, sizeof want_name);

        int matches[8], nm = 0;
        for (int si = 0; si < f->n_syms && nm < 8; si++) {
            const idx_sym *s = &f->syms[si];
            if (strcmp(s->name, want_name) != 0) continue;
            if (want_par[0] && (!s->parent || strcmp(s->parent, want_par) != 0)) continue;
            matches[nm++] = si;
        }
        if (nm == 0) {
            for (int si = 0; si < f->n_syms && nm < 8; si++) {
                const idx_sym *s = &f->syms[si];
                if (strcasecmp(s->name, want_name) != 0) continue;
                if (want_par[0] && (!s->parent || strcasecmp(s->parent, want_par) != 0)) continue;
                matches[nm++] = si;
            }
        }
        if (nm == 0) {
            if (emitted_syms++ > 0) sb_putc(&out, '\n');
            sb_printf(&out, "Symbol '%s' not found in %s.", items[qi], rel_path);
            /* Suggest closest symbol names in this file */
            int sug[8], nsug = 0;
            for (int si = 0; si < f->n_syms && nsug < 8; si++) {
                const idx_sym *s = &f->syms[si];
                if (strcasestr(s->name, want_name) || (s->parent && strcasestr(s->parent, want_name)))
                    sug[nsug++] = si;
            }
            if (nsug == 0) {
                size_t wl = strlen(want_name);
                if (wl >= 3) {
                    for (int si = 0; si < f->n_syms && nsug < 8; si++) {
                        if (!strncasecmp(f->syms[si].name, want_name, 3)) sug[nsug++] = si;
                    }
                }
            }
            if (nsug == 0) {
                for (int si = 0; si < f->n_syms && nsug < 6; si++) sug[nsug++] = si;
            }
            if (nsug > 0) {
                sb_puts(&out, " Closest: ");
                for (int k = 0; k < nsug; k++) {
                    const idx_sym *s = &f->syms[sug[k]];
                    sb_printf(&out, "%s%s%s%s", k ? ", " : "",
                              s->parent ? s->parent : "", s->parent ? "." : "", s->name);
                }
            }
            sb_putc(&out, '\n');
            continue;
        }
        bool batch_cap = (n_items >= 3);
        enum { BATCH_LINE_CAP = 55, BATCH_BYTE_CAP = 2560 };
        for (int mi = 0; mi < nm && out.len < max_bytes; mi++) {
            const idx_sym *s = &f->syms[matches[mi]];
            if (emitted_syms++ > 0) sb_putc(&out, '\n');
            int ls = s->line_start - ctx_lines; if (ls < 1) ls = 1;
            int le = s->line_end + ctx_lines;   if (le > lt.n_lines) le = lt.n_lines;
            sb_printf(&out, "[%s %s%s%s L%d-%d]\n",
                      sym_kind_name(s->kind), s->parent ? s->parent : "", s->parent ? "." : "",
                      s->name, s->line_start, s->line_end);
            size_t sym_start = out.len;
            int sym_lines = 0;
            for (int ln = ls; ln <= le; ln++) {
                size_t bs, be; line_span(&lt, ln, &bs, &be);
                size_t ll = be - bs;
                while (ll > 0 && (src[bs + ll - 1] == '\n' || src[bs + ll - 1] == '\r')) ll--;
                if (ln > ls && (out.len + ll + 16 > max_bytes ||
                    (batch_cap && (sym_lines >= BATCH_LINE_CAP || out.len - sym_start + ll + 16 > BATCH_BYTE_CAP)))) {
                    sb_printf(&out, "[showing L%d-%d of L%d-%d; read_file offset=%d to continue]\n",
                              ls, ln - 1, ls, le, ln);
                    break;
                }
                sb_printf(&out, "%6d| ", ln);
                sb_append(&out, src + bs, ll);
                sb_putc(&out, '\n');
                sym_lines++;
            }
        }
    }
    free(lt.off);
    return sb_detach(&out);
}

/* Append a grep match line body, trimming leading indentation and trailing CR and capping huge single
 * lines (e.g. minified JS/JSON) at max_chars so indentation or minified lines never waste tokens. */
static void grep_append_capped(sbuf *out, const char *s, size_t len, size_t max_chars, bool trim_lead) {
    if (trim_lead) {
        while (len > 0 && (*s == ' ' || *s == '\t')) { s++; len--; }
    }
    while (len > 0 && s[len - 1] == '\r') len--;
    if (len <= max_chars) {
        sb_append(out, s, len);
        return;
    }
    size_t cut = max_chars;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) cut--;
    sb_append(out, s, cut);
    sb_printf(out, " ...[+%zu chars]", len - cut);
}

/* Format raw `grep -rnIE` lines (`path:line:text` or single-file `line:text`) into compact, high-signal output:
 * - Strips redundant cwd/ and ./ prefixes from displayed paths
 * - Groups consecutive matches from the same file under one header when a file has >=2 matches (big token savings
 *   on deeply nested repos like Java/TS monorepos)
 * - Caps individual match line bodies at 220 chars so minified JS/SVG/JSON lines never blow up context
 * - For focused greps (<=150 lines), emits deduplicated `[Parent.name Lstart-Lend]` headers once per symbol group
 *   (skipping manifests and Markdown) using the 32-slot single-file scan LRU cache. */
char *ci_annotate_grep(const char *grep_out, size_t len, const char *single_file_path, size_t max_bytes) {
    if (!grep_out || !len) return NULL;
    if (max_bytes < 1024) max_bytes = 32 * 1024;

    typedef struct {
        const char *raw;
        size_t      raw_len;
        const char *fpath_s;
        size_t      fpath_l;
        int         lineno;
        const char *text_s;
        size_t      text_l;
        bool        parsed;
    } grep_line;

    enum { GL_MAX = 512, LINE_TEXT_CAP = 220 };
    grep_line *lines = calloc(GL_MAX, sizeof(grep_line));
    if (!lines) return NULL;
    int n_lines = 0;

    const char *p = grep_out, *end = grep_out + len;
    while (p < end && n_lines < GL_MAX) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (ll == 0 && !nl) break;

        grep_line *gl = &lines[n_lines++];
        gl->raw = p;
        gl->raw_len = ll;

        const char *c1 = memchr(p, ':', ll);
        if (c1 && c1 > p) {
            bool all_dig = true;
            for (const char *q = p; q < c1; q++) if (!isdigit((unsigned char)*q)) { all_dig = false; break; }
            if (all_dig && single_file_path && *single_file_path) {
                gl->fpath_s = single_file_path;
                gl->fpath_l = strlen(single_file_path);
                gl->lineno = atoi(p);
                gl->text_s = c1 + 1;
                gl->text_l = (size_t)((p + ll) - (c1 + 1));
                gl->parsed = (gl->lineno > 0);
            } else {
                const char *c2 = memchr(c1 + 1, ':', (size_t)((p + ll) - (c1 + 1)));
                if (c2 && c2 > c1 + 1) {
                    all_dig = true;
                    for (const char *q = c1 + 1; q < c2; q++) if (!isdigit((unsigned char)*q)) { all_dig = false; break; }
                    if (all_dig) {
                        gl->fpath_s = p;
                        gl->fpath_l = (size_t)(c1 - p);
                        gl->lineno = atoi(c1 + 1);
                        gl->text_s = c2 + 1;
                        gl->text_l = (size_t)((p + ll) - (c2 + 1));
                        gl->parsed = (gl->lineno > 0);
                    }
                }
            }
        }
        p = nl ? nl + 1 : end;
    }

    char cwd[PATH_MAX] = "";
    size_t cwd_len = 0;
    if (getcwd(cwd, sizeof cwd)) cwd_len = strlen(cwd);

    bool do_syms = (n_lines <= 150);

    sbuf out; sb_init(&out);
    bool truncated = false;
    for (int i = 0; i < n_lines; ) {
        if (out.len >= max_bytes) { truncated = true; break; }
        if (!lines[i].parsed) {
            grep_append_capped(&out, lines[i].raw, lines[i].raw_len, LINE_TEXT_CAP, false);
            sb_putc(&out, '\n');
            i++;
            continue;
        }

        /* Find contiguous run of matches in the same file */
        int j = i + 1;
        while (j < n_lines && lines[j].parsed &&
               lines[j].fpath_l == lines[i].fpath_l &&
               memcmp(lines[j].fpath_s, lines[i].fpath_s, lines[i].fpath_l) == 0) {
            j++;
        }
        int run_len = j - i;

        /* Lookup/parse symbols via 32-slot LRU scan cache when symbol annotations are enabled */
        const idx_file *cf = NULL;
        if (do_syms && lines[i].fpath_l > 0 && lines[i].fpath_l < PATH_MAX) {
            char fp[PATH_MAX];
            memcpy(fp, lines[i].fpath_s, lines[i].fpath_l); fp[lines[i].fpath_l] = 0;
            cf = scan_cache_get_disk(fp);
        }

        /* Clean display path: strip cwd/ or leading ./ */
        const char *dp = lines[i].fpath_s;
        size_t dl = lines[i].fpath_l;
        if (cwd_len > 0 && dl > cwd_len + 1 && memcmp(dp, cwd, cwd_len) == 0 && dp[cwd_len] == '/') {
            dp += cwd_len + 1;
            dl -= cwd_len + 1;
        } else if (dl > 2 && dp[0] == '.' && dp[1] == '/') {
            dp += 2;
            dl -= 2;
        }
        /* Short basename for unambiguous file attribution on >=4-match multi-file groups */
        const char *bname = dp;
        size_t blen = dl;
        for (size_t k = dl; k > 0; k--) {
            if (dp[k - 1] == '/') { bname = dp + k; blen = dl - k; break; }
        }

        bool is_single_file = (single_file_path != NULL && *single_file_path != '\0');
        if (!is_single_file && run_len <= 3) {
            /* 1-3 matches in this file: keep explicit `path:line:` format on every line so models
             * always see copyable `path:line` citations directly in grep output. */
            for (int k = i; k < j; k++) {
                if (out.len >= max_bytes) { truncated = true; break; }
                const idx_sym *encl = cf ? find_enclosing_sym(cf, lines[k].lineno) : NULL;
                sb_append(&out, dp, dl);
                sb_printf(&out, ":%d:", lines[k].lineno);
                if (encl) {
                    sb_printf(&out, " [%s%s%s L%d-%d]: ",
                              encl->parent ? encl->parent : "", encl->parent ? "." : "", encl->name,
                              encl->line_start, encl->line_end);
                }
                grep_append_capped(&out, lines[k].text_s, lines[k].text_l, LINE_TEXT_CAP, true);
                sb_putc(&out, '\n');
            }
        } else {
            /* Multiple matches in this file (or single-file grep): emit header once + deduplicated symbol headers.
             * Multi-file >=4-match groups keep short `basename:line:` prefix so citations stay unambiguous.
             * On broad multi-file greps (>100 lines total), cap any single runaway file (>20 matches) to its
             * first 12 matches + summary so one noisy file doesn't flood context. */
            if (!is_single_file) {
                sb_append(&out, dp, dl);
                sb_puts(&out, ":\n");
            }
            int limit_k = j;
            if (!is_single_file && n_lines > 100 && run_len > 20) limit_k = i + 12;
            const idx_sym *last_encl = NULL;
            for (int k = i; k < limit_k; k++) {
                if (out.len >= max_bytes) { truncated = true; break; }
                const idx_sym *encl = cf ? find_enclosing_sym(cf, lines[k].lineno) : NULL;
                if (encl != last_encl) {
                    if (encl) {
                        sb_printf(&out, "  [%s%s%s L%d-%d]\n",
                                  encl->parent ? encl->parent : "", encl->parent ? "." : "", encl->name,
                                  encl->line_start, encl->line_end);
                    }
                    last_encl = encl;
                }
                if (is_single_file) {
                    sb_printf(&out, encl ? "    %d: " : "  %d: ", lines[k].lineno);
                } else {
                    sb_puts(&out, encl ? "    " : "  ");
                    sb_append(&out, bname, blen);
                    sb_printf(&out, ":%d: ", lines[k].lineno);
                }
                grep_append_capped(&out, lines[k].text_s, lines[k].text_l, LINE_TEXT_CAP, true);
                sb_putc(&out, '\n');
            }
            if (limit_k < j && !truncated) {
                sb_printf(&out, "  ... (+%d more matches in this file, L%d-L%d)\n",
                          j - limit_k, lines[limit_k].lineno, lines[j - 1].lineno);
            }
        }
        i = j;
    }

    if (truncated)
        sb_printf(&out, "... (grep output capped at %zu KB; narrow pattern or path)\n", max_bytes / 1024);
    else if (n_lines >= 300)
        sb_puts(&out, "... (hit 300-line grep limit; narrow pattern or path for remaining matches)\n");

    free(lines);
    return sb_detach(&out);
}

/* Pure test entry point: scans one buffer and emits "kind:name:parent:start-end\n" lines */
char *ci_scan_summary(const char *rel_path, const char *src, size_t len, int *count_out) {
    idx_file f; memset(&f, 0, sizeof f);
    f.rel = xstrdup(rel_path ? rel_path : "test.c");
    scan_file_buffer(&f, src ? src : "", len);
    int n = f.n_syms;
    sbuf out; sb_init(&out);
    for (int i = 0; i < n; i++) {
        idx_sym *s = &f.syms[i];
        sb_printf(&out, "%s:%s:%s:%d-%d\n", sym_kind_name(s->kind), s->name, s->parent ? s->parent : "", s->line_start, s->line_end);
    }
    file_clear_content(&f);
    free(f.rel);
    if (count_out) *count_out = n;
    return sb_detach(&out);
}

/* ---------- BM25 & Cross-Reference Graph Rebuild ---------- */
static void bmap_free(repo_index *idx) {
    free(idx->bmap); idx->bmap = NULL; idx->bmap_cap = 0;
    free(idx->bmap_ids); idx->bmap_ids = NULL; idx->n_bmap_ids = 0;
}

static void emb_slots_free(repo_index *idx) {
    free(idx->sym_emb_slot); idx->sym_emb_slot = NULL; idx->sym_emb_cap = 0;
}

static void emb_slots_sync(repo_index *idx);

static const sym_bucket *bmap_lookup(const repo_index *idx, const char *name) {
    if (!idx->bmap || idx->bmap_cap <= 0 || !name) return NULL;
    uint64_t h = fnv64_str(name);
    size_t mask = (size_t)(idx->bmap_cap - 1);
    size_t slot = (size_t)(h & mask);
    while (idx->bmap[slot].name) {
        if (idx->bmap[slot].h == h && !strcmp(idx->bmap[slot].name, name)) return &idx->bmap[slot];
        slot = (slot + 1) & mask;
    }
    return NULL;
}

static void bm25_free(repo_index *idx) {
    if (idx->terms) {
        for (int i = 0; i < idx->cap_terms; i++) {
            if (idx->terms[i].term) { free(idx->terms[i].term); free(idx->terms[i].posts); }
        }
        free(idx->terms); idx->terms = NULL;
    }
    idx->n_terms = idx->cap_terms = 0;
    free(idx->doc_len); idx->doc_len = NULL;
    idx->avg_dl = 0;
    bmap_free(idx);
    emb_slots_free(idx);
}

static bm25_term *bm25_find_or_add(repo_index *idx, const char *term) {
    if (idx->n_terms * 10 >= idx->cap_terms * 7) {
        int ncap = idx->cap_terms ? idx->cap_terms * 2 : 1024;
        bm25_term *nt = xmalloc(sizeof(bm25_term) * (size_t)ncap);
        memset(nt, 0, sizeof(bm25_term) * (size_t)ncap);
        for (int i = 0; i < idx->cap_terms; i++) {
            if (!idx->terms[i].term) continue;
            size_t slot = (size_t)(idx->terms[i].h & (uint64_t)(ncap - 1));
            while (nt[slot].term) slot = (slot + 1) & (size_t)(ncap - 1);
            nt[slot] = idx->terms[i];
        }
        free(idx->terms); idx->terms = nt; idx->cap_terms = ncap;
    }
    uint64_t h = fnv64_str(term);
    size_t mask = (size_t)(idx->cap_terms - 1);
    size_t slot = (size_t)(h & mask);
    while (idx->terms[slot].term) {
        if (idx->terms[slot].h == h && !strcmp(idx->terms[slot].term, term)) return &idx->terms[slot];
        slot = (slot + 1) & mask;
    }
    idx->terms[slot].term = xstrdup(term);
    idx->terms[slot].h = h;
    idx->n_terms++;
    return &idx->terms[slot];
}

static const bm25_term *bm25_lookup(const repo_index *idx, const char *term) {
    if (!idx->cap_terms) return NULL;
    uint64_t h = fnv64_str(term);
    size_t mask = (size_t)(idx->cap_terms - 1);
    size_t slot = (size_t)(h & mask);
    while (idx->terms[slot].term) {
        if (idx->terms[slot].h == h && !strcmp(idx->terms[slot].term, term)) return &idx->terms[slot];
        slot = (slot + 1) & mask;
    }
    return NULL;
}

static void bm25_add_post(repo_index *idx, const char *term, int sym_id, float w) {
    bm25_term *t = bm25_find_or_add(idx, term);
    if (t->n_posts > 0 && t->posts[t->n_posts - 1].sym_id == sym_id) {
        t->posts[t->n_posts - 1].tf += w;
        return;
    }
    if (t->n_posts == t->cap_posts) {
        t->cap_posts = t->cap_posts ? t->cap_posts * 2 : 4;
        t->posts = xrealloc(t->posts, sizeof(posting) * (size_t)t->cap_posts);
    }
    t->posts[t->n_posts++] = (posting){ sym_id, w };
}

static void add_weighted_text(repo_index *idx, int sym_id, const char *text, float weight, float *dlen) {
    if (!text || !*text) return;
    char *toks[128];
    int nt = idx_tokenize_code(text, strlen(text), toks, 128);
    for (int i = 0; i < nt; i++) {
        bm25_add_post(idx, toks[i], sym_id, weight);
        *dlen += weight;
        free(toks[i]);
    }
}

static inline idx_sym *sym_at(repo_index *idx, int gid) {
    return &idx->files[idx->globs[gid].file_id].syms[idx->globs[gid].local_idx];
}

static void add_int_uniq(int **arr, int *n, int *cap, int max, int val) {
    for (int i = 0; i < *n; i++) if ((*arr)[i] == val) return;
    if (*n >= max) return;
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 4; *arr = xrealloc(*arr, sizeof(int) * (size_t)*cap); }
    (*arr)[(*n)++] = val;
}

typedef struct {
    char    *key;
    uint64_t h;
    int     *ids;
    int      n, cap;
} file_key_bucket;

static void fkb_add(file_key_bucket *tab, size_t mask, const char *key, int fid) {
    if (!key || !*key) return;
    uint64_t h = fnv64_str(key);
    size_t slot = (size_t)(h & mask);
    while (tab[slot].key && (tab[slot].h != h || strcmp(tab[slot].key, key))) slot = (slot + 1) & mask;
    if (!tab[slot].key) { tab[slot].key = xstrdup(key); tab[slot].h = h; }
    if (tab[slot].n == tab[slot].cap) {
        tab[slot].cap = tab[slot].cap ? tab[slot].cap * 2 : 4;
        tab[slot].ids = xrealloc(tab[slot].ids, sizeof(int) * (size_t)tab[slot].cap);
    }
    tab[slot].ids[tab[slot].n++] = fid;
}

static const file_key_bucket *fkb_find(const file_key_bucket *tab, size_t mask, const char *key) {
    if (!key || !*key) return NULL;
    uint64_t h = fnv64_str(key);
    size_t slot = (size_t)(h & mask);
    while (tab[slot].key) {
        if (tab[slot].h == h && !strcmp(tab[slot].key, key)) return &tab[slot];
        slot = (slot + 1) & mask;
    }
    return NULL;
}

static void fkb_free(file_key_bucket *tab, int cap) {
    if (!tab) return;
    for (int i = 0; i < cap; i++) { free(tab[i].key); free(tab[i].ids); }
    free(tab);
}

static void strip_code_ext(char *buf);

static void str_to_lower(char *s) {
    for (; *s; s++) *s = (char)tolower((unsigned char)*s);
}

/* Normalize an import string and resolve relative ./ and ../ (or Python leading dots) against from->rel. */
static size_t norm_import_str(const idx_file *from, const char *imp, char *norm, size_t n) {
    int from_lang = from->lang;
    const char *p = imp;
    while (*p == ' ' || *p == '"' || *p == '\'' || *p == '<') p++;

    /* Check for relative path prefix: ./, ../, or Python leading dots (.mod, ..pkg.mod) */
    bool is_rel = (!strncmp(p, "./", 2) || !strncmp(p, "../", 3));
    int py_dots = 0;
    if (!is_rel && from_lang == LANG_PY && *p == '.') {
        while (p[py_dots] == '.') py_dots++;
        is_rel = true;
    }

    char raw_tail[512];
    size_t rw = 0;
    if (!is_rel) {
        if (!strncmp(p, "crate::", 7)) p += 7;
        else if (!strncmp(p, "super::", 7)) {
            p += 7;
            is_rel = true;
            /* In Rust, super:: pops a dir only from mod.rs/lib.rs/main.rs; for a regular file
             * like src/a/b.rs, the parent module is src/a. */
            const char *base = from->rel ? strrchr(from->rel, '/') : NULL;
            base = base ? base + 1 : (from->rel ? from->rel : "");
            if (!strcmp(base, "mod.rs") || !strcmp(base, "lib.rs") || !strcmp(base, "main.rs"))
                py_dots = 2;
            else
                py_dots = 1;
        }
        else if (!strncmp(p, "self::", 6)) p += 6;
    } else if (py_dots > 0) {
        p += py_dots;
    }

    for (; *p && rw + 1 < sizeof raw_tail; p++) {
        if (*p == '"' || *p == '\'' || *p == '>' || *p == ';' || *p == ' ' || *p == '{') break;
        if (*p == ':' && p[1] == ':') { raw_tail[rw++] = '/'; p++; continue; }
        if (*p == '.' && (from_lang == LANG_PY || from_lang == LANG_JAVA)) {
            /* Keep ./ and ../ intact if they appear in a non-PY/JAVA path (handled below) */
            raw_tail[rw++] = '/'; continue;
        }
        raw_tail[rw++] = *p;
    }
    raw_tail[rw] = 0;

    if (is_rel && from->rel && *from->rel && strlen(from->rel) < 1024) {
        /* Split directory of from->rel into stack of components */
        char dirbuf[1024];
        snprintf(dirbuf, sizeof dirbuf, "%s", from->rel);
        const char *segs[64];
        int nseg = 0;
        char *sl = strrchr(dirbuf, '/');
        if (sl) {
            *sl = 0;
            char *tok = dirbuf;
            while (*tok && nseg < 64) {
                while (*tok == '/') tok++;
                if (!*tok) break;
                segs[nseg++] = tok;
                while (*tok && *tok != '/') tok++;
                if (*tok) *tok++ = 0;
            }
        }
        /* For Python `from ..foo` (2 dots) or Rust `super::`, pop (py_dots - 1) dirs */
        if (py_dots > 1) {
            int pop = py_dots - 1;
            while (pop-- > 0 && nseg > 0) nseg--;
        }
        /* Walk raw_tail segments, resolving '.' and '..' */
        char *t = raw_tail;
        while (*t) {
            while (*t == '/') t++;
            if (!*t) break;
            char *s = t;
            while (*t && *t != '/') t++;
            char saved = *t;
            *t = 0;
            if (!strcmp(s, ".")) {
                /* keep current dir */
            } else if (!strcmp(s, "..")) {
                if (nseg > 0) nseg--;
            } else if (nseg < 64) {
                segs[nseg++] = s;
            }
            if (!saved) break;
            t++;
        }
        size_t w = 0;
        for (int i = 0; i < nseg; i++) {
            if (w > 0 && w + 1 < n) norm[w++] = '/';
            size_t slen = strlen(segs[i]);
            if (w + slen >= n) slen = n > w + 1 ? n - w - 1 : 0;
            if (slen) { memcpy(norm + w, segs[i], slen); w += slen; }
        }
        norm[w] = 0;
    } else {
        size_t w = rw < n - 1 ? rw : n - 1;
        memcpy(norm, raw_tail, w);
        norm[w] = 0;
    }

    size_t w = strlen(norm);
    while (w > 0 && norm[w - 1] == '/') norm[--w] = 0;
    if (w < 2) return 0;
    strip_code_ext(norm);
    w = strlen(norm);
    if (w < 2) return 0;
    str_to_lower(norm);
    return w;
}

static bool same_dir(const char *a, const char *b) {
    const char *sa = strrchr(a, '/'), *sb = strrchr(b, '/');
    if (!sa && !sb) return true;
    if (!sa || !sb) return false;
    size_t la = (size_t)(sa - a), lb = (size_t)(sb - b);
    return la == lb && memcmp(a, b, la) == 0;
}

static void strip_code_ext(char *buf) {
    static const char *const EXTS[] = {
        ".tsx", ".jsx", ".mjs", ".cjs", ".hpp", ".hxx", ".cpp", ".cxx", ".pyi",
        ".ts", ".js", ".py", ".rs", ".go", ".cc", ".hh", ".c", ".h", ".java", ".kt", ".cs", ".swift", NULL
    };
    size_t l = strlen(buf);
    for (int i = 0; EXTS[i]; i++) {
        size_t el = strlen(EXTS[i]);
        if (l > el && !strcasecmp(buf + l - el, EXTS[i])) { buf[l - el] = 0; l -= el; break; }
    }
    /* Strip module index suffixes (/index, /__init__, /mod) so import "./foo" matches foo/index.ts */
    static const char *const IDX_TAIL[] = { "/index", "/__init__", "/mod", NULL };
    for (int i = 0; IDX_TAIL[i]; i++) {
        size_t tl = strlen(IDX_TAIL[i]);
        if (l > tl && !strcmp(buf + l - tl, IDX_TAIL[i])) { buf[l - tl] = 0; break; }
    }
}

static bool is_test_path(const char *rel);

/* Returns true if already-normalized lowercased import `norm` (len `w`) in `from` matches precomputed lowercased `tstem` of `to`.
 * Callers enforce the prod -> test filter via `is_test_arr`. */
static bool import_norm_matches(const idx_file *from, const char *norm, size_t w, const idx_file *to, const char *tstem, size_t tl) {
    if (!lang_compat(from->lang, to->lang)) return false;

    /* Exact or path-component suffix match: "auth/jwt" matches "src/auth/jwt.ts" or "auth/jwt/index.ts" */
    if (tl == w && !memcmp(tstem, norm, w)) return true;
    if (tl > w && tstem[tl - w - 1] == '/' && !memcmp(tstem + tl - w, norm, w)) return true;

    /* Java / Kotlin wildcard & static-member imports:
     *   `import com.foo.bar.*`        -> matches any file under `.../com/foo/bar/`
     *   `import static com.foo.Bar.m` -> matches `.../com/foo/Bar.java` */
    if (from->lang == LANG_JAVA) {
        if (w >= 2 && norm[w - 1] == '*' && norm[w - 2] == '/') {
            size_t pw = w - 2;
            const char *slash = strrchr(tstem, '/');
            if (slash && pw >= 2) {
                size_t dl = (size_t)(slash - tstem);
                if ((dl == pw && !memcmp(tstem, norm, pw)) ||
                    (dl > pw && tstem[dl - pw - 1] == '/' && !memcmp(tstem + dl - pw, norm, pw)))
                    return true;
            }
        } else {
            const char *last = strrchr(norm, '/');
            if (last && last > norm + 1) {
                size_t pw = (size_t)(last - norm);
                if ((tl == pw && !memcmp(tstem, norm, pw)) ||
                    (tl > pw && tstem[tl - pw - 1] == '/' && !memcmp(tstem + tl - pw, norm, pw)))
                    return true;
            }
        }
    }

    /* Go package import: "github.com/org/repo/pkg/wal" -> directory "pkg/wal" contains to->rel */
    if (from->lang == LANG_GO) {
        const char *slash = strrchr(tstem, '/');
        if (slash) {
            size_t dl = (size_t)(slash - tstem);
            if (dl >= 2 && w >= dl && !memcmp(norm + w - dl, tstem, dl) && (w == dl || norm[w - dl - 1] == '/'))
                return true;
        }
    }
    return false;
}

static bool is_callable_kind(sym_kind k) {
    return k == SYM_FUNC || k == SYM_METHOD || k == SYM_MACRO;
}

static bool qual_matches_sym(const repo_index *idx, const char *qual, const char *caller_parent, const idx_sym *ts, const char *tstem) {
    if (!qual || !*qual) return false;
    if (!strcmp(qual, "self") || !strcmp(qual, "this") || !strcmp(qual, "super")) {
        return caller_parent && ts->parent && !strcmp(caller_parent, ts->parent);
    }
    if (ts->parent && !strcmp(ts->parent, qual)) return true;
    /* Check defining file stem (e.g. mod::fn() -> mod.rs or MathUtil.clampVal() -> MathUtil.java) */
    if (tstem) {
        const char *sl = strrchr(tstem, '/');
        const char *base = sl ? sl + 1 : tstem;
        if (!strcasecmp(base, qual)) return true;
    }
    (void)idx;
    return false;
}

/* Binary-search range of cids[0..n-1] whose defining file_id == target_fi.
 * Precondition: cids is ordered by non-decreasing file_id (guaranteed by globs[] order). */
static int bmap_find_file_lo(const repo_index *idx, const int *cids, int n, int target_fi) {
    int lo = 0, hi = n;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (sym_at((repo_index *)idx, cids[mid])->file_id < target_fi) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static bool java_base_match(const char *const *bases, int n_bases, const char *parent) {
    if (!parent || !n_bases) return false;
    for (int i = 0; i < n_bases; i++) {
        if (!strcmp(bases[i], parent)) return true;
    }
    return false;
}

static bool has_path_dotdot(const char *rel) {
    const char *p = rel;
    while (*p) {
        if (p[0] == '.' && p[1] == '.' && (p[2] == '/' || p[2] == 0)) return true;
        while (*p && *p != '/') p++;
        if (*p == '/') p++;
    }
    return false;
}

static void idx_rebuild_derived(repo_index *idx) {
    bm25_free(idx);
    free(idx->globs); idx->globs = NULL; idx->n_globs = 0;
    idx->n_edges = 0;

    int total = 0;
    for (int fi = 0; fi < idx->n_files; fi++) {
        file_free_deps(&idx->files[fi]);
        idx->files[fi].sym_first = total;
        idx->files[fi].sym_count = idx->files[fi].n_syms;
        for (int si = 0; si < idx->files[fi].n_syms; si++) {
            idx->files[fi].syms[si].file_id = fi;
            sym_free_derived(&idx->files[fi].syms[si]);
            idx->files[fi].syms[si].rank = 0.0f;
        }
        total += idx->files[fi].n_syms;
    }
    if (total <= 0) {
        emb_slots_sync(idx);
        idx->derived_valid = true;
        return;
    }

    idx->globs = xmalloc(sizeof(sym_loc) * (size_t)total);
    idx->n_globs = total;
    int g = 0;
    for (int fi = 0; fi < idx->n_files; fi++)
        for (int si = 0; si < idx->files[fi].n_syms; si++)
            idx->globs[g++] = (sym_loc){ fi, si };

    /* 1. Build resident CSR name -> [global sym_ids] lookup map (NO 24-definition cap!) */
    int bcap = 1024;
    while (bcap < total * 2) bcap *= 2;
    sym_bucket *bmap = calloc((size_t)bcap, sizeof(sym_bucket));
    if (!bmap) { fprintf(stderr, "codeindex: out of memory\n"); abort(); }
    size_t bmask = (size_t)(bcap - 1);

    /* Pass 1a: count definitions per unique symbol name */
    int n_bmap_ids = 0;
    for (int gid = 0; gid < total; gid++) {
        idx_sym *s = sym_at(idx, gid);
        if (s->kind == SYM_SECTION || idx->files[s->file_id].lang == LANG_MANIFEST) continue;
        uint64_t h = fnv64_str(s->name);
        size_t slot = (size_t)(h & bmask);
        while (bmap[slot].name && (bmap[slot].h != h || strcmp(bmap[slot].name, s->name))) slot = (slot + 1) & bmask;
        if (!bmap[slot].name) { bmap[slot].name = s->name; bmap[slot].h = h; }
        bmap[slot].n++;
        n_bmap_ids++;
    }
    /* Pass 1b: prefix-sum offsets into flat CSR array bmap_ids */
    int cur_off = 0;
    for (int i = 0; i < bcap; i++) {
        if (bmap[i].name) {
            bmap[i].off = cur_off;
            cur_off += bmap[i].n;
        }
    }
    int *bmap_ids = xmalloc(sizeof(int) * (size_t)(n_bmap_ids > 0 ? n_bmap_ids : 1));
    int *bmap_fill = calloc((size_t)bcap, sizeof(int));
    if (!bmap_fill) { fprintf(stderr, "codeindex: out of memory\n"); abort(); }
    for (int gid = 0; gid < total; gid++) {
        idx_sym *s = sym_at(idx, gid);
        if (s->kind == SYM_SECTION || idx->files[s->file_id].lang == LANG_MANIFEST) continue;
        uint64_t h = fnv64_str(s->name);
        size_t slot = (size_t)(h & bmask);
        while (bmap[slot].name && (bmap[slot].h != h || strcmp(bmap[slot].name, s->name))) slot = (slot + 1) & bmask;
        bmap_ids[bmap[slot].off + bmap_fill[slot]++] = gid;
    }
    free(bmap_fill);
    idx->bmap = bmap;
    idx->bmap_cap = bcap;
    idx->bmap_ids = bmap_ids;
    idx->n_bmap_ids = n_bmap_ids;

    /* 1b. Pre-index file stems & parent dir names for O(N * M) import resolution */
    int nf = idx->n_files;
    int fkcap = 64;
    while (fkcap < nf * 4) fkcap *= 2;
    size_t fkmask = (size_t)(fkcap - 1);
    file_key_bucket *stem_map = calloc((size_t)fkcap, sizeof(file_key_bucket));
    file_key_bucket *dir_map  = calloc((size_t)fkcap, sizeof(file_key_bucket));
    file_key_bucket *full_dir_map = calloc((size_t)fkcap, sizeof(file_key_bucket));
    char **tstems = xmalloc(sizeof(char *) * (size_t)(nf > 0 ? nf : 1));
    size_t *tstem_lens = xmalloc(sizeof(size_t) * (size_t)(nf > 0 ? nf : 1));
    for (int fi = 0; fi < nf; fi++) {
        char buf[512];
        snprintf(buf, sizeof buf, "%s", idx->files[fi].rel);
        strip_code_ext(buf);
        str_to_lower(buf);
        tstems[fi] = xstrdup(buf);
        tstem_lens[fi] = strlen(buf);
        const char *sl = strrchr(buf, '/');
        const char *base = sl ? sl + 1 : buf;
        fkb_add(stem_map, fkmask, base, fi);
        if (sl && sl > buf) {
            size_t dl = (size_t)(sl - buf);
            char dbuf[256];
            const char *ds = sl - 1;
            while (ds > buf && ds[-1] != '/') ds--;
            size_t dseg = (size_t)(sl - ds);
            if (dseg > 0 && dseg < sizeof dbuf && dl > 0) {
                memcpy(dbuf, ds, dseg); dbuf[dseg] = 0;
                fkb_add(dir_map, fkmask, dbuf, fi);
            }
        }
        const char *rsl = strrchr(idx->files[fi].rel, '/');
        if (rsl && rsl > idx->files[fi].rel) {
            size_t fdl = (size_t)(rsl - idx->files[fi].rel);
            char fdbuf[1024];
            if (fdl < sizeof fdbuf) {
                memcpy(fdbuf, idx->files[fi].rel, fdl); fdbuf[fdl] = 0;
                fkb_add(full_dir_map, fkmask, fdbuf, fi);
            }
        } else {
            fkb_add(full_dir_map, fkmask, ".", fi);
        }
    }

    /* 2. Resolve imports (persisted as deps/rdeps) and file_uses into callers / callees / refs */
    unsigned char *is_test_arr = xmalloc((size_t)(nf > 0 ? nf : 1));
    for (int fi = 0; fi < nf; fi++) is_test_arr[fi] = is_test_path(idx->files[fi].rel) ? 1 : 0;
    unsigned char *imp_mask = xmalloc((size_t)(nf > 0 ? nf : 1));
    int *imp_files = xmalloc(sizeof(int) * (size_t)(nf > 0 ? nf : 1));
    unsigned char *pkg_mask = xmalloc((size_t)(nf > 0 ? nf : 1));
    int *pkg_files = xmalloc(sizeof(int) * (size_t)(nf > 0 ? nf : 1));
    for (int fi = 0; fi < nf; fi++) {
        idx_file *f = &idx->files[fi];
        if (f->lang == LANG_MANIFEST || f->lang == LANG_MD) continue;
        bool from_is_test = is_test_arr[fi] != 0;
        bool has_imp_match = false;
        int n_imp_files = 0;
        bool has_pkg_match = false;
        int n_pkg_files = 0;
        memset(imp_mask, 0, (size_t)nf);
        memset(pkg_mask, 0, (size_t)nf);
        if (f->n_imports > 0) {
            for (int im = 0; im < f->n_imports; im++) {
                char norm[512];
                size_t w = norm_import_str(f, f->imports[im], norm, sizeof norm);
                if (!w) continue;
                const char *sl = strrchr(norm, '/');
                const char *tail = sl ? sl + 1 : norm;
                const file_key_bucket *cand = NULL;
                if (f->lang == LANG_JAVA && !strcmp(tail, "*") && sl && sl > norm) {
                    const char *ds = sl - 1;
                    while (ds > norm && ds[-1] != '/') ds--;
                    char dseg[128]; size_t dl = (size_t)(sl - ds);
                    if (dl > 0 && dl < sizeof dseg) {
                        memcpy(dseg, ds, dl); dseg[dl] = 0;
                        cand = fkb_find(dir_map, fkmask, dseg);
                    }
                } else if (f->lang == LANG_GO) {
                    cand = fkb_find(dir_map, fkmask, tail);
                } else {
                    cand = fkb_find(stem_map, fkmask, tail);
                }
                if (cand) {
                    for (int c = 0; c < cand->n; c++) {
                        int tfi = cand->ids[c];
                        if (tfi == fi || imp_mask[tfi] || (!from_is_test && is_test_arr[tfi])) continue;
                        if (import_norm_matches(f, norm, w, &idx->files[tfi], tstems[tfi], tstem_lens[tfi])) {
                            imp_mask[tfi] = 1;
                            imp_files[n_imp_files++] = tfi;
                            has_imp_match = true;
                            add_int_uniq(&f->deps, &f->n_deps, &f->cap_deps, IDX_MAX_DEPS, tfi);
                            add_int_uniq(&idx->files[tfi].rdeps, &idx->files[tfi].n_rdeps, &idx->files[tfi].cap_rdeps, IDX_MAX_DEPS, fi);
                        }
                    }
                }
                /* Java `import static com.foo.Bar.method`: also check parent class segment `bar` in stem_map */
                if (f->lang == LANG_JAVA && sl && sl > norm && strcmp(tail, "*") != 0) {
                    const char *ps = sl - 1;
                    while (ps > norm && ps[-1] != '/') ps--;
                    char pseg[128]; size_t pl = (size_t)(sl - ps);
                    if (pl > 0 && pl < sizeof pseg) {
                        memcpy(pseg, ps, pl); pseg[pl] = 0;
                        const file_key_bucket *pcand = fkb_find(stem_map, fkmask, pseg);
                        if (pcand) {
                            for (int c = 0; c < pcand->n; c++) {
                                int tfi = pcand->ids[c];
                                if (tfi == fi || imp_mask[tfi] || (!from_is_test && is_test_arr[tfi])) continue;
                                if (import_norm_matches(f, norm, w, &idx->files[tfi], tstems[tfi], tstem_lens[tfi])) {
                                    imp_mask[tfi] = 1;
                                    imp_files[n_imp_files++] = tfi;
                                    has_imp_match = true;
                                    add_int_uniq(&f->deps, &f->n_deps, &f->cap_deps, IDX_MAX_DEPS, tfi);
                                    add_int_uniq(&idx->files[tfi].rdeps, &idx->files[tfi].n_rdeps, &idx->files[tfi].cap_rdeps, IDX_MAX_DEPS, fi);
                                }
                            }
                        }
                    }
                }
                /* Python `from pkg import func` / Rust `use mod::func`: also check parent module stem */
                if ((f->lang == LANG_PY || f->lang == LANG_RUST) && sl && sl > norm) {
                    const char *ps = sl - 1;
                    while (ps > norm && ps[-1] != '/') ps--;
                    char pseg[128]; size_t pl = (size_t)(sl - ps);
                    if (pl > 0 && pl < sizeof pseg) {
                        size_t pw = (size_t)(sl - norm);
                        memcpy(pseg, ps, pl); pseg[pl] = 0;
                        const file_key_bucket *pcand = fkb_find(stem_map, fkmask, pseg);
                        if (pcand) {
                            for (int c = 0; c < pcand->n; c++) {
                                int tfi = pcand->ids[c];
                                if (tfi == fi || imp_mask[tfi] || (!from_is_test && is_test_arr[tfi])) continue;
                                if (import_norm_matches(f, norm, pw, &idx->files[tfi], tstems[tfi], tstem_lens[tfi])) {
                                    imp_mask[tfi] = 1;
                                    imp_files[n_imp_files++] = tfi;
                                    has_imp_match = true;
                                    add_int_uniq(&f->deps, &f->n_deps, &f->cap_deps, IDX_MAX_DEPS, tfi);
                                    add_int_uniq(&idx->files[tfi].rdeps, &idx->files[tfi].n_rdeps, &idx->files[tfi].cap_rdeps, IDX_MAX_DEPS, fi);
                                }
                            }
                        }
                    }
                }
            }
        }
        bool f_is_java = is_dot_java(f->rel);
        const char *j_bases[16];
        int n_j_bases = 0;
        if (f_is_java) {
            for (int ui = 0; ui < f->n_uses && n_j_bases < 16; ui++) {
                if ((f->uses[ui].ref_kind & CI_REF_INHERIT) && f->uses[ui].ident && f->uses[ui].ident[0]) {
                    bool dup = false;
                    for (int b = 0; b < n_j_bases; b++)
                        if (!strcmp(j_bases[b], f->uses[ui].ident)) { dup = true; break; }
                    if (!dup) j_bases[n_j_bases++] = f->uses[ui].ident;
                }
            }
        }
        /* Java same-package siblings are implicitly accessible for types, enums, inheritance,
         * and qualified/inherited calls (via Priority 0 same_dir / base-class check).
         * Keep them out of imp_mask so unqualified calls like close()/build() never attach to
         * unrelated sibling classes' methods. File-level deps/rdeps are added only on real refs. */
        if (f_is_java) {
            const char *rsl = strrchr(f->rel, '/');
            const file_key_bucket *pkg = NULL;
            if (rsl && rsl > f->rel) {
                size_t fdl = (size_t)(rsl - f->rel);
                char fdbuf[1024];
                if (fdl < sizeof fdbuf) {
                    memcpy(fdbuf, f->rel, fdl); fdbuf[fdl] = 0;
                    pkg = fkb_find(full_dir_map, fkmask, fdbuf);
                }
            } else {
                pkg = fkb_find(full_dir_map, fkmask, ".");
            }
            if (pkg) {
                for (int c = 0; c < pkg->n; c++) {
                    int tfi = pkg->ids[c];
                    if (tfi == fi || imp_mask[tfi] || pkg_mask[tfi] || !is_dot_java(idx->files[tfi].rel)) continue;
                    if (!from_is_test && is_test_arr[tfi]) continue;
                    pkg_mask[tfi] = 1;
                    pkg_files[n_pkg_files++] = tfi;
                    has_pkg_match = true;
                }
            }
        }
        if (f->n_uses == 0) continue;

        for (int ui = 0; ui < f->n_uses; ui++) {
            const file_use *u = &f->uses[ui];
            const sym_bucket *bk = bmap_lookup(idx, u->ident);
            if (!bk) continue;

            const int *cids = idx->bmap_ids + bk->off;
            int n_defs = bk->n;
            bool is_inherit = (u->ref_kind & CI_REF_INHERIT) != 0;

            /* Ubiquitous boilerplate names (e.g. get, add, build, equals) resolve within same file,
             * imported file, or exact qualifier match — never guessed globally. */
            bool generic_name = (n_defs > 12);
            bool generic_method = (n_defs > 5);
            bool allow_global_qual = (n_defs <= 128);

            int caller_gid = (u->sym_local >= 0 && u->sym_local < f->n_syms) ? (f->sym_first + u->sym_local) : -1;
            const char *caller_parent = (caller_gid >= 0) ? sym_at(idx, caller_gid)->parent : NULL;
            bool has_qual = (u->qual && u->qual[0]);
            bool qual_super_this = has_qual && (!strcmp(u->qual, "super") || !strcmp(u->qual, "this"));

            int targets[4], nt = 0;
            #define TRY_ADD_ONE(tid, COND, MAX_T, REQUIRE_QUAL) do { \
                idx_sym *ts = sym_at(idx, (tid)); \
                const idx_file *tf = &idx->files[ts->file_id]; \
                bool _qok = !(REQUIRE_QUAL) || \
                    qual_matches_sym(idx, u->qual, caller_parent, ts, tstems[ts->file_id]) || \
                    (f_is_java && qual_super_this && u->is_call && ts->kind == SYM_METHOD && \
                     java_base_match(j_bases, n_j_bases, ts->parent)); \
                if (!(is_inherit && ts->kind != SYM_TYPE && ts->kind != SYM_ENUM) && \
                    (from_is_test || !is_test_arr[ts->file_id]) && \
                    _qok && (COND)) { \
                    bool _dup = false; \
                    for (int _p = 0; _p < nt; _p++) if (targets[_p] == (tid)) { _dup = true; break; } \
                    if (!_dup && nt < (MAX_T)) targets[nt++] = (tid); \
                } \
            } while (0)
            /* O(log n_defs) same-file tier */
            #define TRY_FILE_TIER(TARGET_FI, COND, MAX_T, REQUIRE_QUAL) do { \
                int _lo = bmap_find_file_lo(idx, cids, n_defs, (TARGET_FI)); \
                for (int _k = _lo; _k < n_defs && nt < (MAX_T); _k++) { \
                    int _tid = cids[_k]; \
                    if (sym_at(idx, _tid)->file_id != (TARGET_FI)) break; \
                    TRY_ADD_ONE(_tid, COND, MAX_T, REQUIRE_QUAL); \
                } \
            } while (0)
            /* Helper pass macro: pick qualifier-matching targets first, then unconstrained targets in the same tier */
            #define TRY_TIER(COND, MAX_T, REQUIRE_QUAL) do { \
                for (int _k = 0; _k < n_defs && nt < (MAX_T); _k++) { \
                    TRY_ADD_ONE(cids[_k], COND, MAX_T, REQUIRE_QUAL); \
                } \
            } while (0)
            /* O(min(n_defs, n_imp_files * log n_defs)) imported-file tier */
            #define TRY_IMP_TIER(COND, MAX_T, REQUIRE_QUAL) do { \
                if (n_defs > 64 && n_imp_files * 8 < n_defs) { \
                    for (int _im = 0; _im < n_imp_files && nt < (MAX_T); _im++) { \
                        TRY_FILE_TIER(imp_files[_im], COND, MAX_T, REQUIRE_QUAL); \
                    } \
                } else { \
                    TRY_TIER(imp_mask[ts->file_id] && (COND), MAX_T, REQUIRE_QUAL); \
                } \
            } while (0)
            #define TRY_PKG_TIER(COND, MAX_T, REQUIRE_QUAL) do { \
                if (n_defs > 64 && n_pkg_files * 8 < n_defs) { \
                    for (int _im = 0; _im < n_pkg_files && nt < (MAX_T); _im++) { \
                        TRY_FILE_TIER(pkg_files[_im], COND, MAX_T, REQUIRE_QUAL); \
                    } \
                } else { \
                    TRY_TIER(pkg_mask[ts->file_id] && (COND), MAX_T, REQUIRE_QUAL); \
                } \
            } while (0)

            /* Priority 0: explicit qualifier match in same file or imported files (even for generic names!) */
            if (has_qual) {
                TRY_FILE_TIER(fi, !is_proto_decl(tf, ts) && (ts->kind != SYM_METHOD || u->is_call), 4, true);
                if (nt == 0 && has_imp_match)
                    TRY_IMP_TIER(!is_proto_decl(tf, ts) && !is_c_static_private(tf, ts) &&
                                 (ts->kind != SYM_METHOD || u->is_call), 4, true);
                if (nt == 0 && allow_global_qual)
                    TRY_TIER(lang_compat(f->lang, tf->lang) && same_dir(f->rel, tf->rel) &&
                             !is_proto_decl(tf, ts) && !is_c_static_private(tf, ts) &&
                             (ts->kind != SYM_METHOD || u->is_call), 4, true);
                if (nt == 0 && allow_global_qual)
                    TRY_TIER(lang_compat(f->lang, tf->lang) && !is_proto_decl(tf, ts) && !is_c_static_private(tf, ts) &&
                             (ts->kind != SYM_METHOD || u->is_call), 4, true);
            }
            /* Priority 1: same file def */
            if (nt == 0)
                TRY_FILE_TIER(fi, !is_proto_decl(tf, ts) &&
                              (ts->kind != SYM_METHOD || (u->is_call && (!has_qual || !f_is_java))), 4, false);
            /* Priority 2: imported file def (and Java same-package siblings for non-methods or inherited base methods) */
            if (nt == 0 && has_imp_match)
                TRY_IMP_TIER(!is_proto_decl(tf, ts) && !is_c_static_private(tf, ts) &&
                             (ts->kind != SYM_METHOD || (u->is_call && (!has_qual || !f_is_java ||
                              (qual_super_this && java_base_match(j_bases, n_j_bases, ts->parent))))), 4, false);
            if (nt == 0 && has_pkg_match)
                TRY_PKG_TIER(!is_proto_decl(tf, ts) && !is_c_static_private(tf, ts) &&
                             (ts->kind != SYM_METHOD || (u->is_call && (!has_qual || qual_super_this) &&
                              java_base_match(j_bases, n_j_bases, ts->parent))), 4, false);
            /* Priority 3: same dir/pkg def (Java restricts cross-class methods to declared bases) */
            if (nt == 0 && !generic_name)
                TRY_TIER(lang_compat(f->lang, tf->lang) && same_dir(f->rel, tf->rel) &&
                         !is_proto_decl(tf, ts) && !is_c_static_private(tf, ts) &&
                         (ts->kind != SYM_METHOD || (!f_is_java && u->is_call && !generic_method)), 4, false);
            /* Priority 4: same lang def (never guess SYM_METHOD calls globally across .java modules) */
            if (nt == 0 && !generic_name)
                TRY_TIER(lang_compat(f->lang, tf->lang) && !is_proto_decl(tf, ts) && !is_c_static_private(tf, ts) &&
                         (ts->kind != SYM_METHOD || (!f_is_java && u->is_call && !generic_method)), 4, false);
            /* Priority 5: fallback (including proto decls; never guess SYM_METHOD calls globally in .java) */
            if (nt == 0 && !generic_name)
                TRY_TIER(lang_compat(f->lang, tf->lang) && !is_c_static_private(tf, ts) &&
                         (ts->kind != SYM_METHOD || (!f_is_java && u->is_call && !generic_method)), 2, false);
            #undef TRY_PKG_TIER
            #undef TRY_IMP_TIER
            #undef TRY_TIER
            #undef TRY_FILE_TIER
            #undef TRY_ADD_ONE

            for (int k = 0; k < nt; k++) {
                int tid = targets[k];
                if (tid == caller_gid) continue;
                idx_sym *ts = sym_at(idx, tid);
                if (ts->file_id == fi && !is_inherit && u->line >= ts->line_start && u->line <= ts->line_end) continue;

                /* Classify reference kind bitmask */
                uint8_t rkind = CI_REF_OTHER;
                if (is_inherit) rkind = CI_REF_INHERIT;
                else if (u->is_call && is_callable_kind(ts->kind)) rkind = CI_REF_CALL;
                else if (ts->kind == SYM_TYPE || ts->kind == SYM_ENUM) rkind = CI_REF_TYPE;

                /* Java same-package references (types/enums/inheritance/calls) add file-level deps/rdeps */
                if (f_is_java && ts->file_id != fi &&
                    (from_is_test || !is_test_arr[ts->file_id]) &&
                    is_dot_java(idx->files[ts->file_id].rel) &&
                    same_dir(f->rel, idx->files[ts->file_id].rel) &&
                    (rkind & (CI_REF_TYPE | CI_REF_INHERIT | CI_REF_CALL))) {
                    int tfi = ts->file_id;
                    add_int_uniq(&f->deps, &f->n_deps, &f->cap_deps, IDX_MAX_DEPS, tfi);
                    add_int_uniq(&idx->files[tfi].rdeps, &idx->files[tfi].n_rdeps, &idx->files[tfi].cap_rdeps, IDX_MAX_DEPS, fi);
                }

                /* Record/merge ref into ts->refs */
                bool merged = false;
                for (int r = 0; r < ts->n_refs; r++) {
                    if (ts->refs[r].file_id == fi && ts->refs[r].line == u->line && ts->refs[r].caller_sym == caller_gid) {
                        ts->refs[r].kind |= rkind;
                        merged = true;
                        break;
                    }
                }
                if (!merged && ts->n_refs < IDX_MAX_REFS_SYM) {
                    if (ts->n_refs == ts->cap_refs) {
                        ts->cap_refs = ts->cap_refs ? ts->cap_refs * 2 : 8;
                        ts->refs = xrealloc(ts->refs, sizeof(*ts->refs) * (size_t)ts->cap_refs);
                    }
                    ts->refs[ts->n_refs].file_id = fi;
                    ts->refs[ts->n_refs].line = u->line;
                    ts->refs[ts->n_refs].caller_sym = caller_gid;
                    ts->refs[ts->n_refs].kind = rkind;
                    ts->n_refs++;
                }

                /* Restrict callers[] to callable kinds; callees[] to callable functions/methods */
                if (caller_gid >= 0 && (rkind & CI_REF_CALL)) {
                    idx_sym *cs = sym_at(idx, caller_gid);
                    if (is_callable_kind(cs->kind) && is_callable_kind(ts->kind)) {
                        add_int_uniq(&ts->callers, &ts->n_callers, &ts->cap_callers, IDX_MAX_CALLERS, caller_gid);
                    }
                    if (is_callable_kind(cs->kind) && (ts->kind == SYM_FUNC || ts->kind == SYM_METHOD)) {
                        add_int_uniq(&cs->callees, &cs->n_callees, &cs->cap_callees, IDX_MAX_CALLEES, tid);
                    }
                }
                idx->n_edges++;
            }
        }
    }
    free(pkg_files);
    free(pkg_mask);
    free(imp_files);
    free(imp_mask);
    free(is_test_arr);
    fkb_free(stem_map, fkcap);
    fkb_free(dir_map, fkcap);
    fkb_free(full_dir_map, fkcap);
    for (int i = 0; i < nf; i++) free(tstems[i]);
    free(tstems);
    free(tstem_lens);

    /* 3. PageRank centrality (10 iterations, damping = 0.85) */
    float *pr = xmalloc(sizeof(float) * (size_t)total);
    float *pr_next = xmalloc(sizeof(float) * (size_t)total);
    float base = 1.0f / (float)total;
    for (int i = 0; i < total; i++) pr[i] = base;
    for (int iter = 0; iter < 10; iter++) {
        float teleport = 0.15f / (float)total;
        for (int i = 0; i < total; i++) pr_next[i] = teleport;
        for (int i = 0; i < total; i++) {
            idx_sym *s = sym_at(idx, i);
            if (s->n_callees > 0) {
                float share = 0.85f * pr[i] / (float)s->n_callees;
                for (int k = 0; k < s->n_callees; k++) pr_next[s->callees[k]] += share;
            }
        }
        memcpy(pr, pr_next, sizeof(float) * (size_t)total);
    }
    for (int i = 0; i < total; i++) {
        idx_sym *s = sym_at(idx, i);
        const idx_file *sf = &idx->files[s->file_id];
        /* Blend PageRank with file-level reference count (definitions rank above forward decls) */
        float def_boost = !is_proto_decl(sf, s) ? 1.5f : 0.6f;
        s->rank = (pr[i] * (float)total + 0.15f * log1pf((float)s->n_refs)) * def_boost;
    }
    free(pr); free(pr_next);

    /* Aggregate file centrality */
    for (int fi = 0; fi < idx->n_files; fi++) {
        idx_file *f = &idx->files[fi];
        float sum = 0.0f;
        for (int si = 0; si < f->n_syms; si++) sum += f->syms[si].rank;
        f->rank = sum + 0.05f * log1pf((float)f->lines);
    }

    /* 4. Build BM25 inverted index */
    idx->doc_len = xmalloc(sizeof(float) * (size_t)total);
    double sum_dl = 0.0;
    for (int gid = 0; gid < total; gid++) {
        idx_sym *s = sym_at(idx, gid);
        const idx_file *f = &idx->files[s->file_id];
        float dl = 0.0f;
        /* exact lowercased symbol name (high weight) */
        size_t nl = strlen(s->name);
        if (nl >= 2 && nl < 64) {
            char low[64];
            for (size_t k = 0; k < nl; k++) low[k] = (char)tolower((unsigned char)s->name[k]);
            low[nl] = 0;
            bm25_add_post(idx, low, gid, 4.0f);
            dl += 4.0f;
        }
        add_weighted_text(idx, gid, s->name, 3.5f, &dl);
        if (s->parent) add_weighted_text(idx, gid, s->parent, 2.0f, &dl);
        add_weighted_text(idx, gid, f->rel, 2.0f, &dl);
        add_weighted_text(idx, gid, s->sig, 1.5f, &dl);
        if (s->doc) add_weighted_text(idx, gid, s->doc, 1.5f, &dl);
        if (s->body_terms && *s->body_terms) {
            const char *p = s->body_terms;
            while (*p) {
                while (*p == ' ') p++;
                const char *e = p; while (*e && *e != ' ') e++;
                if (e > p && (size_t)(e - p) < 64) {
                    char tb[64]; memcpy(tb, p, (size_t)(e - p)); tb[e - p] = 0;
                    bm25_add_post(idx, tb, gid, 1.0f);
                    dl += 1.0f;
                }
                p = e;
            }
        }
        idx->doc_len[gid] = dl > 1.0f ? dl : 1.0f;
        sum_dl += idx->doc_len[gid];
    }
    idx->avg_dl = total > 0 ? (float)(sum_dl / (double)total) : 1.0f;
    emb_slots_sync(idx);
    idx->derived_valid = true;
}

/* ---------- Binary Cache Save & Load (<cache_dir>/<hash>.idx) ---------- */
static void cache_path_for(const char *cache_dir, const char *root, char *out, size_t n) {
    uint64_t h = fnv64_str(root);
    snprintf(out, n, "%s/%016llx.idx", cache_dir, (unsigned long long)h);
}
static void embed_path_for(const char *cache_dir, const char *root, char *out, size_t n) {
    uint64_t h = fnv64_str(root);
    snprintf(out, n, "%s/%016llx.emb", cache_dir, (unsigned long long)h);
}

static void w_u32(sbuf *b, uint32_t v) { sb_append(b, (const char *)&v, sizeof v); }
static void w_i32(sbuf *b, int32_t v)  { sb_append(b, (const char *)&v, sizeof v); }
static void w_i64(sbuf *b, int64_t v)  { sb_append(b, (const char *)&v, sizeof v); }
static void w_u64(sbuf *b, uint64_t v) { sb_append(b, (const char *)&v, sizeof v); }
static void w_str(sbuf *b, const char *s) {
    uint32_t n = s ? (uint32_t)strlen(s) : 0;
    w_u32(b, n);
    if (n) sb_append(b, s, n);
}

static bool r_bytes(const char *d, size_t len, size_t *pos, void *out, size_t n) {
    if (*pos + n > len) return false;
    memcpy(out, d + *pos, n);
    *pos += n;
    return true;
}
static bool r_u32(const char *d, size_t len, size_t *pos, uint32_t *v) { return r_bytes(d, len, pos, v, sizeof *v); }
static bool r_i32(const char *d, size_t len, size_t *pos, int32_t *v)  { return r_bytes(d, len, pos, v, sizeof *v); }
static bool r_i64(const char *d, size_t len, size_t *pos, int64_t *v)  { return r_bytes(d, len, pos, v, sizeof *v); }
static bool r_u64(const char *d, size_t len, size_t *pos, uint64_t *v) { return r_bytes(d, len, pos, v, sizeof *v); }
static bool r_str(const char *d, size_t len, size_t *pos, char **out, uint32_t max_n, bool null_if_empty) {
    uint32_t n = 0;
    if (!r_u32(d, len, pos, &n) || n > max_n || *pos + n > len) return false;
    if (n == 0 && null_if_empty) { *out = NULL; return true; }
    *out = xstrndup(d + *pos, n);
    *pos += n;
    return true;
}

static void cache_save(const repo_index *idx) {
    mkdir_p(idx->cache_dir);
    sbuf b; sb_init(&b);
    sb_append(&b, IDX_MAGIC, 4);
    w_u32(&b, IDX_VERSION);
    w_u32(&b, (uint32_t)idx->n_files);
    for (int fi = 0; fi < idx->n_files; fi++) {
        const idx_file *f = &idx->files[fi];
        w_str(&b, f->rel);
        w_i64(&b, (int64_t)f->mtime);
        w_i64(&b, (int64_t)f->mtime_nsec);
        w_u64(&b, f->ino);
        w_i64(&b, (int64_t)f->size);
        w_u64(&b, f->hash);
        w_i32(&b, (int32_t)f->lang);
        w_i32(&b, (int32_t)f->lines);
        w_u32(&b, (uint32_t)f->n_imports);
        for (int i = 0; i < f->n_imports; i++) w_str(&b, f->imports[i]);
        w_u32(&b, (uint32_t)f->n_syms);
        for (int i = 0; i < f->n_syms; i++) {
            const idx_sym *s = &f->syms[i];
            w_i32(&b, (int32_t)s->line_start);
            w_i32(&b, (int32_t)s->line_end);
            w_i32(&b, (int32_t)s->kind);
            w_str(&b, s->name);
            w_str(&b, s->parent);
            w_str(&b, s->sig);
            w_str(&b, s->doc);
            w_str(&b, s->body_terms);
            w_u64(&b, s->body_hash);
        }
        w_u32(&b, (uint32_t)f->n_uses);
        for (int i = 0; i < f->n_uses; i++) {
            w_i32(&b, (int32_t)f->uses[i].sym_local);
            w_i32(&b, (int32_t)(f->uses[i].is_call ? -f->uses[i].line : f->uses[i].line));
            w_u32(&b, (uint32_t)f->uses[i].ref_kind);
            w_str(&b, f->uses[i].qual);
            w_str(&b, f->uses[i].ident);
        }
    }
    write_whole_file_atomic(idx->cache_path, b.data, b.len);
    sb_free(&b);
}

static void file_map_rebuild(repo_index *idx);

static void files_free_all(repo_index *idx) {
    bmap_free(idx);
    emb_slots_free(idx);
    for (int i = 0; i < idx->n_files; i++) {
        file_free_deps(&idx->files[i]);
        file_clear_content(&idx->files[i]);
        free(idx->files[i].rel);
    }
    free(idx->files); idx->files = NULL; idx->n_files = idx->cap_files = 0;
    free(idx->file_map); idx->file_map = NULL; idx->file_map_cap = 0;
}

static bool cache_load(repo_index *idx) {
    size_t len = 0;
    char *d = read_whole_file(idx->cache_path, &len, 64u * 1024u * 1024u);
    if (!d) return false;
    size_t pos = 0;
    uint32_t ver = 0, nf = 0;
    if (len < 12 || memcmp(d, IDX_MAGIC, 4) != 0) { free(d); return false; }
    pos = 4;
    if (!r_u32(d, len, &pos, &ver) || ver != IDX_VERSION || !r_u32(d, len, &pos, &nf) || nf > IDX_MAX_FILES) {
        free(d); return false;
    }
    files_free_all(idx);
    if (nf > 0) {
        idx->cap_files = (int)nf;
        idx->files = xmalloc(sizeof(idx_file) * (size_t)nf);
        memset(idx->files, 0, sizeof(idx_file) * (size_t)nf);
    }
    bool ok = true;
    for (uint32_t fi = 0; fi < nf && ok; fi++) {
        idx_file *f = &idx->files[idx->n_files++];
        int64_t mt = 0, mt_ns = 0, sz = 0; uint64_t ino = 0; int32_t lg = 0, ln = 0; uint32_t ni = 0, ns = 0, nu = 0;
        if (!r_str(d, len, &pos, &f->rel, 2048, false) || !r_i64(d, len, &pos, &mt) ||
            !r_i64(d, len, &pos, &mt_ns) || !r_u64(d, len, &pos, &ino) || !r_i64(d, len, &pos, &sz) ||
            !r_u64(d, len, &pos, &f->hash) || !r_i32(d, len, &pos, &lg) || !r_i32(d, len, &pos, &ln) ||
            !r_u32(d, len, &pos, &ni) || ni > 256) { ok = false; break; }
        f->mtime = (time_t)mt; f->mtime_nsec = (long)mt_ns; f->ino = ino; f->size = (long long)sz; f->lang = lg; f->lines = ln;
        if (ni) {
            f->imports = xmalloc(sizeof(char *) * ni); f->cap_imports = (int)ni;
            for (uint32_t i = 0; i < ni; i++) {
                if (!r_str(d, len, &pos, &f->imports[f->n_imports], 512, false)) { ok = false; break; }
                f->n_imports++;
            }
        }
        if (!ok || !r_u32(d, len, &pos, &ns) || ns > 4096) { ok = false; break; }
        if (ns) {
            f->syms = xmalloc(sizeof(idx_sym) * ns); memset(f->syms, 0, sizeof(idx_sym) * ns);
            f->cap_syms = (int)ns;
            for (uint32_t i = 0; i < ns; i++) {
                idx_sym *s = &f->syms[f->n_syms++];
                int32_t ls = 0, le = 0, kd = 0;
                if (!r_i32(d, len, &pos, &ls) || !r_i32(d, len, &pos, &le) || !r_i32(d, len, &pos, &kd) ||
                    kd < 0 || kd >= SYM_KIND_COUNT ||
                    !r_str(d, len, &pos, &s->name, 256, false) || !r_str(d, len, &pos, &s->parent, 256, true) ||
                    !r_str(d, len, &pos, &s->sig, 512, false) || !r_str(d, len, &pos, &s->doc, 512, true) ||
                    !r_str(d, len, &pos, &s->body_terms, 8192, false) || !r_u64(d, len, &pos, &s->body_hash)) {
                    ok = false; break;
                }
                s->line_start = ls; s->line_end = le; s->kind = (sym_kind)kd;
            }
        }
        if (!ok || !r_u32(d, len, &pos, &nu) || nu > IDX_MAX_USES_FILE) { ok = false; break; }
        if (nu) {
            f->uses = xmalloc(sizeof(file_use) * nu); memset(f->uses, 0, sizeof(file_use) * nu);
            f->cap_uses = (int)nu;
            for (uint32_t i = 0; i < nu; i++) {
                file_use *u = &f->uses[f->n_uses++];
                int32_t sl = 0, uln = 0; uint32_t rk = 0;
                if (!r_i32(d, len, &pos, &sl) || !r_i32(d, len, &pos, &uln) ||
                    !r_u32(d, len, &pos, &rk) ||
                    !r_str(d, len, &pos, &u->qual, 128, true) ||
                    !r_str(d, len, &pos, &u->ident, 256, false)) { ok = false; break; }
                u->sym_local = sl;
                u->is_call = (uln < 0);
                u->line = uln < 0 ? -uln : uln;
                u->ref_kind = (uint8_t)rk;
            }
        }
        if (ok) sort_file_syms_remap(f);
    }
    free(d);
    if (!ok) { files_free_all(idx); return false; }
    file_map_rebuild(idx);
    return true;
}

/* ---------- Workspace Walk & Incremental Refresh ---------- */
static bool skip_dir_name(const char *name) {
    static const char *SKIP[] = {
        ".", "..", ".git", ".hg", ".svn", ".gradle", ".idea", "node_modules", ".venv", "venv", "__pycache__",
        "build", "dist", "target", "vendor", ".next", ".cache", "out", ".tox", ".mypy_cache", ".pytest_cache",
        ".claude", ".corbienest", ".worktrees"
    };
    for (size_t i = 0; i < sizeof SKIP / sizeof *SKIP; i++) if (!strcmp(name, SKIP[i])) return true;
    return false;
}

static void file_map_rebuild(repo_index *idx) {
    free(idx->file_map);
    idx->file_map = NULL;
    idx->file_map_cap = 0;
    if (idx->n_files <= 0) return;
    int cap = 64;
    while (cap < idx->n_files * 2) cap *= 2;
    idx->file_map = calloc((size_t)cap, sizeof(int));
    if (!idx->file_map) { fprintf(stderr, "codeindex: out of memory\n"); abort(); }
    idx->file_map_cap = cap;
    size_t mask = (size_t)(cap - 1);
    for (int i = 0; i < idx->n_files; i++) {
        size_t slot = (size_t)(fnv64_str(idx->files[i].rel) & mask);
        while (idx->file_map[slot]) slot = (slot + 1) & mask;
        idx->file_map[slot] = i + 1;
    }
}

static void file_map_insert(repo_index *idx, int fi) {
    if (idx->n_files * 10 >= idx->file_map_cap * 6) {
        file_map_rebuild(idx);
        return;
    }
    size_t mask = (size_t)(idx->file_map_cap - 1);
    size_t slot = (size_t)(fnv64_str(idx->files[fi].rel) & mask);
    while (idx->file_map[slot]) slot = (slot + 1) & mask;
    idx->file_map[slot] = fi + 1;
}

static int file_find(const repo_index *idx, const char *rel) {
    if (!idx || !rel) return -1;
    if (idx->file_map && idx->file_map_cap > 0) {
        size_t mask = (size_t)(idx->file_map_cap - 1);
        size_t slot = (size_t)(fnv64_str(rel) & mask);
        while (idx->file_map[slot]) {
            int fi = idx->file_map[slot] - 1;
            if (!strcmp(idx->files[fi].rel, rel)) return fi;
            slot = (slot + 1) & mask;
        }
        return -1;
    }
    for (int i = 0; i < idx->n_files; i++) if (!strcmp(idx->files[i].rel, rel)) return i;
    return -1;
}

static int cmp_file_rel(const void *a, const void *b) {
    return strcmp(((const idx_file *)a)->rel, ((const idx_file *)b)->rel);
}

typedef struct { char *rel; int depth; } dir_q;

int repo_index_refresh(repo_index *idx, bool force) {
    if (!idx || !idx->root) return -1;
    double t0 = now_ms();

    /* Load root .gitignore if present */
    char gi_path[PATH_MAX];
    snprintf(gi_path, sizeof gi_path, "%s/.gitignore", idx->root);
    size_t gi_len = 0;
    char *gitignore = read_whole_file(gi_path, &gi_len, 64 * 1024);

    for (int i = 0; i < idx->n_files; i++) {
        idx->files[i].seen = false;
        if (force) idx->files[i].dirty = true;
    }

    /* Breadth-first directory walk */
    int qcap = 64, qn = 0;
    dir_q *q = xmalloc(sizeof(dir_q) * (size_t)qcap);
    q[qn++] = (dir_q){ xstrdup(""), 0 };

    int rescanned = 0, total_syms = 0;
    for (int i = 0; i < idx->n_files; i++) total_syms += idx->files[i].n_syms;

    for (int qi = 0; qi < qn && idx->n_files < IDX_MAX_FILES; qi++) {
        const char *drel = q[qi].rel;
        int depth = q[qi].depth;
        sbuf dp; sb_init(&dp);
        sb_printf(&dp, "%s%s%s", idx->root, *drel ? "/" : "", drel);
        DIR *d = opendir(dp.data);
        if (!d) { sb_free(&dp); continue; }
        struct dirent *de;
        while ((de = readdir(d))) {
            const char *name = de->d_name;
            if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
            sbuf rel; sb_init(&rel);
            sb_printf(&rel, "%s%s%s", drel, *drel ? "/" : "", name);
            sbuf fp; sb_init(&fp);
            sb_printf(&fp, "%s/%s", dp.data, name);
            struct stat st;
            if (lstat(fp.data, &st) != 0 || S_ISLNK(st.st_mode)) { sb_free(&rel); sb_free(&fp); continue; }

            if (S_ISDIR(st.st_mode)) {
                if (!skip_dir_name(name) && depth < IDX_MAX_DEPTH &&
                    !(gitignore && idx_gitignore_match(gitignore, rel.data, true))) {
                    if (qn == qcap) { qcap *= 2; q = xrealloc(q, sizeof(dir_q) * (size_t)qcap); }
                    q[qn++] = (dir_q){ sb_detach(&rel), depth + 1 };
                } else {
                    sb_free(&rel);
                }
                sb_free(&fp);
                continue;
            }
            if (!S_ISREG(st.st_mode) || st.st_size <= 0 || (size_t)st.st_size > IDX_MAX_FILE_BYTES) {
                sb_free(&rel); sb_free(&fp); continue;
            }
            if (detect_lang(rel.data) == LANG_OTHER) { sb_free(&rel); sb_free(&fp); continue; }
            if (is_minified_js_path(rel.data)) { sb_free(&rel); sb_free(&fp); continue; }
            if (gitignore && idx_gitignore_match(gitignore, rel.data, false)) { sb_free(&rel); sb_free(&fp); continue; }

            int fi = file_find(idx, rel.data);
            if (fi >= 0) {
                idx_file *f = &idx->files[fi];
                f->seen = true;
                if (!f->dirty && f->mtime == st.st_mtime && f->mtime_nsec == stat_mtime_nsec(&st) &&
                    f->ino == (uint64_t)st.st_ino && f->size == (long long)st.st_size) {
                    sb_free(&rel); sb_free(&fp); continue;
                }
            } else {
                if (idx->n_files >= IDX_MAX_FILES) { sb_free(&rel); sb_free(&fp); continue; }
                if (idx->n_files == idx->cap_files) {
                    idx->cap_files = idx->cap_files ? idx->cap_files * 2 : 64;
                    idx->files = xrealloc(idx->files, sizeof(idx_file) * (size_t)idx->cap_files);
                }
                fi = idx->n_files++;
                memset(&idx->files[fi], 0, sizeof(idx_file));
                idx->files[fi].rel = sb_detach(&rel);
                idx->files[fi].seen = true;
                file_map_insert(idx, fi);
            }

            idx_file *f = &idx->files[fi];
            size_t flen = 0;
            char *buf = read_whole_file(fp.data, &flen, IDX_MAX_FILE_BYTES);
            sb_free(&rel); sb_free(&fp);
            if (!buf) continue;
            /* skip binary and un-suffixed minified JS bundles */
            bool bin = false;
            for (size_t k = 0; k < flen && k < 4096; k++) if (buf[k] == 0) { bin = true; break; }
            if (bin || (detect_lang(f->rel) == LANG_JS && is_minified_js_buf(buf, flen))) {
                free(buf); f->seen = false; continue;
            }

            total_syms -= f->n_syms;
            if (total_syms < IDX_MAX_SYMS) scan_file_buffer(f, buf, flen);
            else file_clear_content(f);
            total_syms += f->n_syms;
            f->mtime = st.st_mtime;
            f->mtime_nsec = stat_mtime_nsec(&st);
            f->ino = (uint64_t)st.st_ino;
            f->size = (long long)st.st_size;
            f->dirty = false;
            rescanned++;
            free(buf);
        }
        closedir(d);
        sb_free(&dp);
    }
    for (int i = 0; i < qn; i++) free(q[i].rel);
    free(q);
    free(gitignore);

    /* Prune deleted files */
    int removed = 0;
    int w = 0;
    for (int i = 0; i < idx->n_files; i++) {
        if (!idx->files[i].seen) {
            file_free_deps(&idx->files[i]);
            file_clear_content(&idx->files[i]);
            free(idx->files[i].rel);
            removed++;
        } else {
            if (w != i) idx->files[w] = idx->files[i];
            w++;
        }
    }
    idx->n_files = w;

    if (rescanned > 0 || removed > 0 || !idx->derived_valid) {
        bmap_free(idx);
        if (idx->n_files > 1) qsort(idx->files, (size_t)idx->n_files, sizeof(idx_file), cmp_file_rel);
        file_map_rebuild(idx);
        idx_rebuild_derived(idx);
        if (rescanned > 0 || removed > 0) cache_save(idx);
    }
    idx->last_build_ms = now_ms() - t0;
    return rescanned + removed;
}

/* Normalize `path` relative to `idx->root` (resolving symlinked prefixes like /tmp -> /private/tmp).
 * Returns false if empty or outside `idx->root`. */
static bool norm_idx_rel(const codeindex *idx, const char *path, char *out, size_t out_n) {
    if (!idx || !idx->root || !path || !*path || !out || out_n < 2) return false;
    const char *rel = path;
    while (rel[0] == '.' && rel[1] == '/') rel += 2;
    size_t rl = strlen(idx->root);
    char rp[PATH_MAX];
    if (rel[0] == '/') {
        if (!strncmp(rel, idx->root, rl) && rel[rl] == '/') {
            rel += rl + 1;
        } else if (realpath(rel, rp) && !strncmp(rp, idx->root, rl) && rp[rl] == '/') {
            rel = rp + rl + 1;
        } else {
            return false;
        }
    }
    if (has_path_dotdot(rel)) {
        char joined[PATH_MAX];
        int jn = snprintf(joined, sizeof joined, "%s/%s", idx->root, rel);
        if (jn < 0 || (size_t)jn >= sizeof joined) return false;
        if (!realpath(joined, rp) || strncmp(rp, idx->root, rl) != 0 || rp[rl] != '/') return false;
        rel = rp + rl + 1;
    }
    if (!*rel || rel[0] == '/' || has_path_dotdot(rel)) return false;
    if (strlen(rel) >= out_n) return false;
    memcpy(out, rel, strlen(rel) + 1);
    return true;
}

/* Incremental single-file refresh: re-scans just `rel` if changed (mtime+nsec+size+ino).
 * Returns 1 if rescanned, 0 if unchanged, -1 on error (or falls back to full refresh when deleted/new). */
int codeindex_refresh_file(codeindex *idx, const char *path) {
    char rel[PATH_MAX];
    if (!norm_idx_rel(idx, path, rel, sizeof rel)) return -1;

    sbuf fp; sb_init(&fp);
    sb_printf(&fp, "%s/%s", idx->root, rel);

    int fi = file_find(idx, rel);
    if (is_minified_js_path(rel)) {
        sb_free(&fp);
        if (fi >= 0) {
            idx->derived_valid = false;
            int r = codeindex_refresh(idx, false);
            return r > 0 ? 1 : r;
        }
        return 0;
    }
    if (fi < 0) {
        /* Only invalidate and walk if the untracked file actually exists on disk */
        struct stat tst;
        bool exists = (lstat(fp.data, &tst) == 0 && !S_ISLNK(tst.st_mode) && S_ISREG(tst.st_mode));
        sb_free(&fp);
        if (!exists) return -1;
        idx->derived_valid = false;
        int r = codeindex_refresh(idx, false);
        return r > 0 ? 1 : r;
    }

    int fd = open(fp.data, O_RDONLY | O_NOFOLLOW);
    sb_free(&fp);
    if (fd < 0) {
        idx->derived_valid = false;
        int r = codeindex_refresh(idx, false);
        return r > 0 ? 1 : r;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || (size_t)st.st_size > IDX_MAX_FILE_BYTES) {
        close(fd);
        idx->derived_valid = false;
        int r = codeindex_refresh(idx, false);
        return r > 0 ? 1 : r;
    }
    idx_file *f = &idx->files[fi];
    long nsec = stat_mtime_nsec(&st);
    uint64_t ino = (uint64_t)st.st_ino;
    if (!f->dirty && f->mtime == st.st_mtime && f->mtime_nsec == nsec &&
        f->ino == ino && f->size == (long long)st.st_size) {
        close(fd);
        return 0;
    }
    size_t flen = 0;
    char *buf = read_fd_all(fd, &flen, IDX_MAX_FILE_BYTES);
    close(fd);
    if (!buf) return -1;
    bool bin = false;
    for (size_t k = 0; k < flen && k < 4096; k++) if (buf[k] == 0) { bin = true; break; }
    if (bin || (detect_lang(f->rel) == LANG_JS && is_minified_js_buf(buf, flen))) {
        free(buf);
        idx->derived_valid = false;
        int r = codeindex_refresh(idx, false);
        return r > 0 ? 1 : r;
    }
    double t0 = now_ms();
    bmap_free(idx);
    if (idx->n_globs - f->n_syms < IDX_MAX_SYMS) scan_file_buffer(f, buf, flen);
    else file_clear_content(f);
    free(buf);
    f->mtime = st.st_mtime;
    f->mtime_nsec = nsec;
    f->ino = ino;
    f->size = (long long)st.st_size;
    f->dirty = false;
    idx_rebuild_derived(idx);
    cache_save(idx);
    idx->last_build_ms = now_ms() - t0;
    return 1;
}

/* Fast path: when exactly one file is marked dirty (e.g. from write_file), re-scan only that file;
 * external edits (bash, git) are picked up on the next full codeindex_refresh(). */
static void ensure_fresh(repo_index *idx) {
    if (!idx) return;
    if (!idx->derived_valid) { repo_index_refresh(idx, false); return; }
    int n_dirty = 0;
    int dirty_fi = -1;
    for (int i = 0; i < idx->n_files; i++) {
        if (idx->files[i].dirty) { n_dirty++; dirty_fi = i; if (n_dirty > 1) break; }
    }
    if (n_dirty == 1) {
        codeindex_refresh_file(idx, idx->files[dirty_fi].rel);
    } else if (n_dirty > 1) {
        repo_index_refresh(idx, false);
    }
}

/* ---------- Phase 2: Optional Dense Vector Embeddings & Hybrid RRF ---------- */
typedef struct { int id; float score; } ranked_item;
static int cmp_ranked_desc(const void *a, const void *b) {
    float sa = ((const ranked_item *)a)->score, sb = ((const ranked_item *)b)->score;
    return sa > sb ? -1 : sa < sb ? 1 : (((const ranked_item *)a)->id - ((const ranked_item *)b)->id);
}

/* Pure Reciprocal Rank Fusion: merges two ranked id lists with 1 / (k_rrf + rank + 1). */
int idx_rrf_merge(const int *bm25_ids, int n_bm25, const int *vec_ids, int n_vec, int k_rrf, int *out_ids, float *out_scores, int max_out) {
    if (k_rrf <= 0) k_rrf = 60;
    if (max_out <= 0) return 0;
    int cap = n_bm25 + n_vec;
    if (cap <= 0) return 0;
    ranked_item *acc = xmalloc(sizeof(ranked_item) * (size_t)cap);
    int na = 0;
    for (int i = 0; i < n_bm25; i++) {
        int id = bm25_ids[i];
        float add = 1.0f / (float)(k_rrf + i + 1);
        int found = -1;
        for (int j = 0; j < na; j++) if (acc[j].id == id) { found = j; break; }
        if (found >= 0) acc[found].score += add;
        else acc[na++] = (ranked_item){ id, add };
    }
    for (int i = 0; i < n_vec; i++) {
        int id = vec_ids[i];
        float add = 1.0f / (float)(k_rrf + i + 1);
        int found = -1;
        for (int j = 0; j < na; j++) if (acc[j].id == id) { found = j; break; }
        if (found >= 0) acc[found].score += add;
        else acc[na++] = (ranked_item){ id, add };
    }
    qsort(acc, (size_t)na, sizeof(ranked_item), cmp_ranked_desc);
    int n = na < max_out ? na : max_out;
    for (int i = 0; i < n; i++) {
        out_ids[i] = acc[i].id;
        if (out_scores) out_scores[i] = acc[i].score;
    }
    free(acc);
    return n;
}

static uint64_t sym_chunk_key(const idx_file *f, const idx_sym *s) {
    uint64_t h = 14695981039346656037ULL;
    const char *parts[5] = { f->rel, sym_kind_name(s->kind), s->parent ? s->parent : "", s->sig ? s->sig : "", s->doc ? s->doc : "" };
    for (int i = 0; i < 5; i++) {
        for (const unsigned char *p = (const unsigned char *)parts[i]; *p; p++) { h ^= *p; h *= 1099511628211ULL; }
        h ^= 0xffu; h *= 1099511628211ULL;
    }
    h ^= s->body_hash; h *= 1099511628211ULL;
    return h ? h : 1;
}

static void qcache_clear(repo_index *idx) {
    for (int i = 0; i < IDX_QCACHE_MAX; i++) {
        free(idx->qcache[i].query); idx->qcache[i].query = NULL;
        free(idx->qcache[i].vec);   idx->qcache[i].vec = NULL;
    }
    idx->qcache_next = 0;
}

void repo_index_embed_clear(repo_index *idx) {
    if (!idx) return;
    free(idx->embed_vecs);   idx->embed_vecs = NULL;
    free(idx->embed_hashes); idx->embed_hashes = NULL;
    free(idx->embed_map);    idx->embed_map = NULL;
    emb_slots_free(idx);
    idx->n_embed = idx->cap_embed = idx->embed_map_cap = idx->embed_dim = 0;
    idx->embed_model[0] = 0;
    qcache_clear(idx);
}

static int emb_map_lookup(const repo_index *idx, uint64_t hash);

static void emb_slots_sync(repo_index *idx) {
    emb_slots_free(idx);
    if (!idx || idx->n_globs <= 0 || idx->n_embed <= 0 || idx->embed_dim <= 0 || !idx->embed_map) return;
    idx->sym_emb_slot = xmalloc(sizeof(int) * (size_t)idx->n_globs);
    idx->sym_emb_cap = idx->n_globs;
    for (int gid = 0; gid < idx->n_globs; gid++) {
        const idx_sym *s = sym_at(idx, gid);
        uint64_t key = sym_chunk_key(&idx->files[s->file_id], s);
        idx->sym_emb_slot[gid] = emb_map_lookup(idx, key);
    }
}

static void emb_map_rebuild(repo_index *idx) {
    free(idx->embed_map); idx->embed_map = NULL; idx->embed_map_cap = 0;
    if (idx->n_embed <= 0) return;
    int cap = 64;
    while (cap < idx->n_embed * 2) cap *= 2;
    idx->embed_map = xmalloc(sizeof(emb_bucket) * (size_t)cap);
    for (int i = 0; i < cap; i++) { idx->embed_map[i].hash = 0; idx->embed_map[i].slot = -1; }
    idx->embed_map_cap = cap;
    size_t mask = (size_t)(cap - 1);
    for (int i = 0; i < idx->n_embed; i++) {
        uint64_t h = idx->embed_hashes[i];
        size_t s = (size_t)(h & mask);
        while (idx->embed_map[s].slot >= 0) s = (s + 1) & mask;
        idx->embed_map[s] = (emb_bucket){ h, i };
    }
}

static int emb_map_lookup(const repo_index *idx, uint64_t hash) {
    if (!idx->embed_map || idx->embed_map_cap <= 0 || !hash) return -1;
    size_t mask = (size_t)(idx->embed_map_cap - 1);
    size_t s = (size_t)(hash & mask);
    while (idx->embed_map[s].slot >= 0) {
        if (idx->embed_map[s].hash == hash) return idx->embed_map[s].slot;
        s = (s + 1) & mask;
    }
    return -1;
}

static void emb_add_vec(repo_index *idx, uint64_t hash, const float *vec) {
    if (idx->n_embed == idx->cap_embed) {
        idx->cap_embed = idx->cap_embed ? idx->cap_embed * 2 : 128;
        idx->embed_hashes = xrealloc(idx->embed_hashes, sizeof(uint64_t) * (size_t)idx->cap_embed);
        idx->embed_vecs = xrealloc(idx->embed_vecs, sizeof(float) * (size_t)idx->cap_embed * (size_t)idx->embed_dim);
    }
    int slot = idx->n_embed++;
    idx->embed_hashes[slot] = hash;
    memcpy(idx->embed_vecs + (size_t)slot * (size_t)idx->embed_dim, vec, sizeof(float) * (size_t)idx->embed_dim);
}

static bool emb_cache_load(repo_index *idx, const char *want_model) {
    repo_index_embed_clear(idx);
    if (!want_model || !*want_model) return false;
    size_t len = 0;
    char *d = read_whole_file(idx->embed_path, &len, 128u * 1024u * 1024u);
    if (!d) return false;
    size_t pos = 0;
    uint32_t ver = 0, dim = 0, ne = 0;
    char *mod = NULL;
    if (len < 16 || memcmp(d, IDX_EMB_MAGIC, 4) != 0) { free(d); return false; }
    pos = 4;
    if (!r_u32(d, len, &pos, &ver) || ver != IDX_EMB_VERSION || !r_str(d, len, &pos, &mod, 256, false) ||
        !r_u32(d, len, &pos, &dim) || dim == 0 || dim > 8192 || !r_u32(d, len, &pos, &ne) || ne > IDX_MAX_SYMS) {
        free(mod); free(d); return false;
    }
    if (strcmp(mod, want_model) != 0) { free(mod); free(d); return false; }
    size_t entry_bytes = sizeof(uint64_t) + sizeof(float) * (size_t)dim;
    if (pos + (size_t)ne * entry_bytes > len) { free(mod); free(d); return false; }
    snprintf(idx->embed_model, sizeof idx->embed_model, "%s", mod);
    free(mod);
    idx->embed_dim = (int)dim;
    if (ne > 0) {
        idx->cap_embed = (int)ne;
        idx->embed_hashes = xmalloc(sizeof(uint64_t) * (size_t)ne);
        idx->embed_vecs = xmalloc(sizeof(float) * (size_t)ne * (size_t)dim);
        for (uint32_t i = 0; i < ne; i++) {
            uint64_t h = 0;
            if (!r_u64(d, len, &pos, &h) || !r_bytes(d, len, &pos, idx->embed_vecs + (size_t)i * (size_t)dim, sizeof(float) * (size_t)dim)) {
                repo_index_embed_clear(idx); free(d); return false;
            }
            idx->embed_hashes[idx->n_embed++] = h;
        }
        emb_map_rebuild(idx);
        emb_slots_sync(idx);
    }
    free(d);
    return true;
}

static void emb_cache_save(const repo_index *idx) {
    if (!idx->embed_model[0] || idx->embed_dim <= 0) return;
    mkdir_p(idx->cache_dir);
    sbuf b; sb_init(&b);
    sb_append(&b, IDX_EMB_MAGIC, 4);
    w_u32(&b, IDX_EMB_VERSION);
    w_str(&b, idx->embed_model);
    w_u32(&b, (uint32_t)idx->embed_dim);
    w_u32(&b, (uint32_t)idx->n_embed);
    for (int i = 0; i < idx->n_embed; i++) {
        w_u64(&b, idx->embed_hashes[i]);
        sb_append(&b, (const char *)(idx->embed_vecs + (size_t)i * (size_t)idx->embed_dim), sizeof(float) * (size_t)idx->embed_dim);
    }
    write_whole_file_atomic(idx->embed_path, b.data, b.len);
    sb_free(&b);
}

static int embed_call(const repo_index *idx, const char *model, const char *const *inputs, int n, float **vecs_out, int *dim_out, char *err, size_t err_n) {
    if (!idx || !idx->embed_fn) {
        snprintf(err, err_n, "no embedding callback configured");
        return -1;
    }
    return idx->embed_fn(model, inputs, n, vecs_out, dim_out, err, err_n, idx->embed_ud);
}

/* Build compact semantic text for a symbol (<= 700 bytes) for embedding. malloc'd. */
static char *build_chunk_text(const char *root, const idx_file *f, const idx_sym *s) {
    sbuf b; sb_init(&b);
    sb_printf(&b, "%s | %s %s%s%s", f->rel, sym_kind_name(s->kind), s->parent ? s->parent : "", s->parent ? "." : "", s->sig ? s->sig : s->name);
    if (s->doc) sb_printf(&b, "\n%s", s->doc);
    char full[PATH_MAX]; snprintf(full, sizeof full, "%s/%s", root, f->rel);
    size_t flen = 0;
    char *d = read_whole_file(full, &flen, IDX_MAX_FILE_BYTES);
    if (d) {
        sb_putc(&b, '\n');
        int ln = 0; size_t added = 0;
        const char *p = d, *end = d + flen;
        while (p < end && added < 420) {
            const char *e = memchr(p, '\n', (size_t)(end - p));
            size_t n = e ? (size_t)(e - p) : (size_t)(end - p);
            ln++;
            if (ln >= s->line_start && ln <= s->line_end) {
                size_t take = n;
                if (added + take > 420) take = utf8_cut(p, take, 420 - added);
                sb_append(&b, p, take); sb_putc(&b, '\n');
                added += take + 1;
            }
            if (ln > s->line_end || !e) break;
            p = e + 1;
        }
        free(d);
    }
    char *r = sb_detach(&b);
    if (!utf8_ok(r, strlen(r))) { char *fx = utf8_fix(r); free(r); r = fx; }
    return r;
}

int codeindex_embed_sync(codeindex *idx, const char *model, int *embedded_new, int *reused, char *err, size_t err_n) {
    if (embedded_new) *embedded_new = 0;
    if (reused) *reused = 0;
    if (err_n) err[0] = 0;
    if (!idx || !model || !*model) { snprintf(err, err_n, "missing index or embedding model"); return -1; }
    ensure_fresh(idx);

    if (strcmp(idx->embed_model, model) != 0) emb_cache_load(idx, model);

    /* Collect unique chunk keys across all live symbols, separating hits from misses */
    int total = idx->n_globs;
    if (total <= 0) {
        repo_index_embed_clear(idx);
        snprintf(idx->embed_model, sizeof idx->embed_model, "%s", model);
        return 0;
    }

    int *miss_gids = xmalloc(sizeof(int) * (size_t)total);
    uint64_t *miss_keys = xmalloc(sizeof(uint64_t) * (size_t)total);
    uint64_t *live_keys = xmalloc(sizeof(uint64_t) * (size_t)total);
    int n_miss = 0, n_hit = 0;

    for (int gid = 0; gid < total; gid++) {
        const idx_sym *s = sym_at(idx, gid);
        const idx_file *f = &idx->files[s->file_id];
        uint64_t k = sym_chunk_key(f, s);
        live_keys[gid] = k;
        if (emb_map_lookup(idx, k) >= 0) {
            n_hit++;
        } else {
            /* avoid duplicate work if two identical chunks share a hash */
            bool queued = false;
            for (int m = 0; m < n_miss; m++) if (miss_keys[m] == k) { queued = true; break; }
            if (!queued) { miss_gids[n_miss] = gid; miss_keys[n_miss] = k; n_miss++; }
        }
    }

    int newly = 0;
    for (int off = 0; off < n_miss; off += IDX_EMBED_BATCH) {
        int batch = n_miss - off;
        if (batch > IDX_EMBED_BATCH) batch = IDX_EMBED_BATCH;
        char **texts = xmalloc(sizeof(char *) * (size_t)batch);
        for (int i = 0; i < batch; i++) {
            const idx_sym *s = sym_at(idx, miss_gids[off + i]);
            texts[i] = build_chunk_text(idx->root, &idx->files[s->file_id], s);
        }
        float *vecs = NULL; int dim = 0;
        int rc = embed_call(idx, model, (const char *const *)texts, batch, &vecs, &dim, err, err_n);
        for (int i = 0; i < batch; i++) free(texts[i]);
        free(texts);
        if (rc != 0) {
            free(miss_gids); free(miss_keys); free(live_keys);
            return -1;
        }
        if (idx->embed_dim == 0) {
            idx->embed_dim = dim;
            snprintf(idx->embed_model, sizeof idx->embed_model, "%s", model);
        } else if (idx->embed_dim != dim) {
            free(vecs); free(miss_gids); free(miss_keys); free(live_keys);
            snprintf(err, err_n, "embedding dimension changed (%d -> %d)", idx->embed_dim, dim);
            return -1;
        }
        for (int i = 0; i < batch; i++) {
            emb_add_vec(idx, miss_keys[off + i], vecs + (size_t)i * (size_t)dim);
            newly++;
        }
        free(vecs);
    }

    /* Prune stale vectors not present in live_keys so .emb stays tight */
    if (idx->n_embed > 0 && idx->embed_dim > 0) {
        int dim = idx->embed_dim;
        int w = 0;
        for (int i = 0; i < idx->n_embed; i++) {
            uint64_t h = idx->embed_hashes[i];
            bool keep = false;
            for (int g = 0; g < total; g++) if (live_keys[g] == h) { keep = true; break; }
            if (keep) {
                if (w != i) {
                    idx->embed_hashes[w] = h;
                    memcpy(idx->embed_vecs + (size_t)w * (size_t)dim, idx->embed_vecs + (size_t)i * (size_t)dim, sizeof(float) * (size_t)dim);
                }
                w++;
            }
        }
        idx->n_embed = w;
        emb_map_rebuild(idx);
        emb_slots_sync(idx);
        qcache_clear(idx);
        emb_cache_save(idx);
    }
    free(miss_gids); free(miss_keys); free(live_keys);
    if (embedded_new) *embedded_new = newly;
    if (reused) *reused = n_hit;
    return 0;
}

static const float *qcache_embed(repo_index *idx, const char *model, const char *query) {
    for (int i = 0; i < IDX_QCACHE_MAX; i++) {
        if (idx->qcache[i].query && !strcmp(idx->qcache[i].query, query)) return idx->qcache[i].vec;
    }
    float *qvec = NULL; int dim = 0; char err[256];
    if (embed_call(idx, model, &query, 1, &qvec, &dim, err, sizeof err) != 0 || dim != idx->embed_dim) {
        free(qvec);
        return NULL;
    }
    int slot = idx->qcache_next;
    idx->qcache_next = (idx->qcache_next + 1) % IDX_QCACHE_MAX;
    free(idx->qcache[slot].query); free(idx->qcache[slot].vec);
    idx->qcache[slot].query = xstrdup(query);
    idx->qcache[slot].vec = qvec;
    return qvec;
}

codeindex *codeindex_open(const char *root, const ci_options *opts) {
    char *abs = realpath(root && *root ? root : ".", NULL);
    if (!abs) return NULL;
    codeindex *idx = xmalloc(sizeof *idx);
    memset(idx, 0, sizeof *idx);
    idx->root = abs;
    resolve_cache_dir(opts ? opts->cache_dir : NULL, idx->cache_dir, sizeof idx->cache_dir);
    cache_path_for(idx->cache_dir, abs, idx->cache_path, sizeof idx->cache_path);
    embed_path_for(idx->cache_dir, abs, idx->embed_path, sizeof idx->embed_path);
    if (opts) {
        if (opts->embed_model && *opts->embed_model)
            snprintf(idx->want_embed_model, sizeof idx->want_embed_model, "%s", opts->embed_model);
        idx->embed_fn = opts->embed_fn;
        idx->embed_ud = opts->embed_ud;
    }
    cache_load(idx);
    codeindex_refresh(idx, false);
    if (idx->want_embed_model[0]) emb_cache_load(idx, idx->want_embed_model);
    return idx;
}

void codeindex_set_embed(codeindex *idx, const char *model, ci_embed_fn fn, void *ud) {
    if (!idx) return;
    idx->embed_fn = fn;
    idx->embed_ud = ud;
    if (model && *model) {
        bool changed = strcmp(idx->want_embed_model, model) != 0;
        snprintf(idx->want_embed_model, sizeof idx->want_embed_model, "%s", model);
        if (changed && strcmp(idx->embed_model, model) != 0) emb_cache_load(idx, model);
    } else {
        idx->want_embed_model[0] = 0;
    }
}

void codeindex_free(codeindex *idx) {
    if (!idx) return;
    codeindex_embed_clear(idx);
    bm25_free(idx);
    free(idx->globs);
    files_free_all(idx);
    free(idx->root);
    free(idx);
}

void codeindex_mark_dirty(codeindex *idx, const char *path) {
    char rel[PATH_MAX];
    if (!norm_idx_rel(idx, path, rel, sizeof rel)) return;
    int fi = file_find(idx, rel);
    if (fi >= 0) idx->files[fi].dirty = true;
    else idx->derived_valid = false;   /* newly created file: trigger refresh on next query */
}

void codeindex_clear_cache(const char *root, const char *cache_dir) {
    char *abs = realpath(root && *root ? root : ".", NULL);
    if (!abs) return;
    char cdir[1100], p[1200];
    resolve_cache_dir(cache_dir, cdir, sizeof cdir);
    cache_path_for(cdir, abs, p, sizeof p); unlink(p);
    embed_path_for(cdir, abs, p, sizeof p); unlink(p);
    free(abs);
}

void codeindex_stats(const codeindex *idx, ci_stats *st) {
    memset(st, 0, sizeof *st);
    if (!idx) return;
    st->files = idx->n_files;
    st->symbols = idx->n_globs;
    st->edges = idx->n_edges;
    st->terms = idx->n_terms;
    st->build_ms = idx->last_build_ms;
    snprintf(st->cache_path, sizeof st->cache_path, "%s", idx->cache_path);
    struct stat sb;
    if (stat(idx->cache_path, &sb) == 0) st->cache_bytes = (long long)sb.st_size;
    st->embed_count = idx->n_embed;
    st->embed_dim = idx->embed_dim;
    snprintf(st->embed_model, sizeof st->embed_model, "%s", idx->embed_model);
    if (stat(idx->embed_path, &sb) == 0) st->embed_bytes = (long long)sb.st_size;
}

/* ---------- Query Formatters: Repo Map, Outline, Search, Symbol ---------- */
static const char *norm_rel_arg(const char *path, char *buf, size_t n) {
    if (!path || !*path || !strcmp(path, ".")) { buf[0] = 0; return buf; }
    while (path[0] == '.' && path[1] == '/') path += 2;
    snprintf(buf, n, "%s", path);
    size_t l = strlen(buf);
    while (l > 0 && buf[l - 1] == '/') buf[--l] = 0;
    return buf;
}

static bool path_under_prefix(const char *rel, const char *pref) {
    if (!pref || !*pref) return true;
    size_t pl = strlen(pref);
    if (strncmp(rel, pref, pl) != 0) return false;
    return rel[pl] == 0 || rel[pl] == '/';
}

static bool ends_with(const char *s, const char *suf) {
    size_t ls = strlen(s), lf = strlen(suf);
    return ls >= lf && !strcmp(s + ls - lf, suf);
}

static bool is_test_path(const char *rel) {
    if (!rel) return false;
    if (!strncmp(rel, "tests/", 6) || !strncmp(rel, "test/", 5) ||
        strstr(rel, "/tests/") || strstr(rel, "/test/")) return true;
    const char *base = strrchr(rel, '/'); base = base ? base + 1 : rel;
    return !strncmp(base, "test_", 5) || !strncmp(base, "fake_", 5) ||
           strstr(base, "_test.") != NULL || strstr(base, ".test.") != NULL || strstr(base, ".spec.") != NULL ||
           ends_with(base, "Test.java") || ends_with(base, "Tests.java") ||
           ends_with(base, "IT.java") || ends_with(base, "Spec.java") ||
           ends_with(base, "Test.kt") || ends_with(base, "Tests.kt");
}

char *repo_index_map(repo_index *idx, const char *subpath, size_t byte_budget) {
    if (!idx) return NULL;
    ensure_fresh(idx);
    if (byte_budget < 256) byte_budget = 256;
    char pref[512]; norm_rel_arg(subpath, pref, sizeof pref);

    ranked_item *rf = xmalloc(sizeof(ranked_item) * (size_t)(idx->n_files > 0 ? idx->n_files : 1));
    int nf = 0, total_syms = 0;
    for (int fi = 0; fi < idx->n_files; fi++) {
        if (!path_under_prefix(idx->files[fi].rel, pref)) continue;
        float r = idx->files[fi].rank;
        if (!*pref) {   /* root repo map: prioritize production source over tests, markdown docs, and manifests */
            if (is_test_path(idx->files[fi].rel)) r *= 0.15f;
            else if (idx->files[fi].lang == LANG_MD) r *= 0.10f;
            else if (idx->files[fi].lang == LANG_MANIFEST) r *= 0.20f;
        }
        rf[nf++] = (ranked_item){ fi, r };
        total_syms += idx->files[fi].n_syms;
    }
    if (nf == 0) { free(rf); return NULL; }
    qsort(rf, (size_t)nf, sizeof(ranked_item), cmp_ranked_desc);

    sbuf b; sb_init(&b);
    if (*pref) sb_printf(&b, "%s/ (%d files, %d symbols; ranked by centrality):\n", pref, nf, total_syms);
    else {
        sb_printf(&b, "Indexed %d files, %d symbols (ranked by centrality; use code_outline/code_search/code_symbol for details):\n", nf, total_syms);
        /* Emit compact top-level directory & test-file inventory (sorted by file count, up to 24 dirs) */
        struct { char name[64]; int count; } dirs[64];
        int nd = 0, n_tests = 0;
        for (int fi = 0; fi < idx->n_files; fi++) {
            const char *rel = idx->files[fi].rel;
            if (is_test_path(rel)) n_tests++;
            const char *sl = strchr(rel, '/');
            char dname[64];
            if (sl) {
                size_t dl = (size_t)(sl - rel);
                if (dl >= sizeof dname - 1) dl = sizeof dname - 2;
                memcpy(dname, rel, dl); dname[dl] = '/'; dname[dl + 1] = 0;
            } else {
                snprintf(dname, sizeof dname, "(root)");
            }
            int found = -1;
            for (int d = 0; d < nd; d++) if (!strcmp(dirs[d].name, dname)) { found = d; break; }
            if (found >= 0) dirs[found].count++;
            else if (nd < 64) { snprintf(dirs[nd].name, sizeof dirs[nd].name, "%s", dname); dirs[nd].count = 1; nd++; }
        }
        for (int a = 1; a < nd; a++) {
            for (int c = a; c > 0 && dirs[c].count > dirs[c - 1].count; c--) {
                char tn[64]; int tc = dirs[c].count;
                memcpy(tn, dirs[c].name, sizeof tn);
                memcpy(dirs[c].name, dirs[c - 1].name, sizeof tn); dirs[c].count = dirs[c - 1].count;
                memcpy(dirs[c - 1].name, tn, sizeof tn); dirs[c - 1].count = tc;
            }
        }
        if (nd > 0) {
            sb_puts(&b, "Dirs: ");
            for (int d = 0; d < nd && d < 24; d++)
                sb_printf(&b, "%s%s(%d)", d ? ", " : "", dirs[d].name, dirs[d].count);
            if (nd > 24) sb_printf(&b, " (+%d)", nd - 24);
            if (n_tests > 0) sb_printf(&b, " | Test files: %d (code_outline(\"tests\") for coverage)", n_tests);
            sb_putc(&b, '\n');
        }
    }

    int shown_files = 0;
    for (int i = 0; i < nf; i++) {
        const idx_file *f = &idx->files[rf[i].id];
        sbuf line; sb_init(&line);
        sb_printf(&line, "- %s (%dL)", f->rel, f->lines);
        if (f->n_syms > 0) {
            ranked_item *rs = xmalloc(sizeof(ranked_item) * (size_t)f->n_syms);
            for (int si = 0; si < f->n_syms; si++) rs[si] = (ranked_item){ si, f->syms[si].rank };
            qsort(rs, (size_t)f->n_syms, sizeof(ranked_item), cmp_ranked_desc);
            sb_puts(&line, ": ");
            int added = 0;
            for (int k = 0; k < f->n_syms && added < 8 && line.len < 220; k++) {
                const idx_sym *s = &f->syms[rs[k].id];
                if (added > 0) sb_puts(&line, ", ");
                if (s->parent) sb_printf(&line, "%s.%s:%d", s->parent, s->name, s->line_start);
                else sb_printf(&line, "%s:%d", s->name, s->line_start);
                added++;
            }
            if (f->n_syms > added) sb_printf(&line, " (+%d)", f->n_syms - added);
            free(rs);
        }
        sb_putc(&line, '\n');
        if (b.len + line.len + 48 > byte_budget && shown_files > 0) {
            sb_free(&line);
            sb_printf(&b, "... +%d more files (call code_outline on a subdirectory)\n", nf - shown_files);
            break;
        }
        sb_append(&b, line.data, line.len);
        sb_free(&line);
        shown_files++;
    }
    free(rf);
    return sb_detach(&b);
}

/* Extract base stem of a file path with common test prefixes/suffixes stripped, for test-to-source matching. */
static void file_base_stem(const char *rel, char *out, size_t n) {
    const char *base = strrchr(rel, '/'); base = base ? base + 1 : rel;
    char tmp[128];
    snprintf(tmp, sizeof tmp, "%s", base);
    strip_code_ext(tmp);
    const char *s = tmp;
    if (!strncmp(s, "test_", 5)) s += 5;
    size_t l = strlen(s);
    if (l > 5 && !strcmp(s + l - 5, "_test")) l -= 5;
    else if (l > 5 && !strcmp(s + l - 5, ".test")) l -= 5;
    else if (l > 5 && !strcmp(s + l - 5, ".spec")) l -= 5;
    else if (l > 5 && !strcmp(s + l - 5, "Tests")) l -= 5;
    else if (l > 4 && !strcmp(s + l - 4, "Test")) l -= 4;
    else if (l > 4 && !strcmp(s + l - 4, "Spec")) l -= 4;
    else if (l > 2 && !strcmp(s + l - 2, "IT")) l -= 2;
    if (l >= n) l = n - 1;
    memcpy(out, s, l); out[l] = 0;
}

static void outline_tests_summary(repo_index *idx, int max_lines, sbuf *out) {
    int n_test = 0, total_test_lines = 0;
    for (int fi = 0; fi < idx->n_files; fi++) {
        if (is_test_path(idx->files[fi].rel)) { n_test++; total_test_lines += idx->files[fi].lines; }
    }
    sb_printf(out, "Test suite overview (%d test files, %d total test lines):\n", n_test, total_test_lines);
    if (n_test == 0) {
        sb_puts(out, "(no test files detected)\n");
    } else if (n_test > 40) {
        /* Large repo / monorepo: group test files by top-level directory so every module is visible */
        struct { char name[64]; int files; int lines; } mods[64];
        int nm = 0;
        for (int fi = 0; fi < idx->n_files; fi++) {
            const idx_file *f = &idx->files[fi];
            if (!is_test_path(f->rel)) continue;
            const char *sl = strchr(f->rel, '/');
            char mname[64];
            if (sl) {
                size_t dl = (size_t)(sl - f->rel);
                if (dl >= sizeof mname - 1) dl = sizeof mname - 2;
                memcpy(mname, f->rel, dl); mname[dl] = '/'; mname[dl + 1] = 0;
            } else {
                snprintf(mname, sizeof mname, "(root)");
            }
            int found = -1;
            for (int m = 0; m < nm; m++) if (!strcmp(mods[m].name, mname)) { found = m; break; }
            if (found >= 0) { mods[found].files++; mods[found].lines += f->lines; }
            else if (nm < 64) { snprintf(mods[nm].name, sizeof mods[nm].name, "%s", mname); mods[nm].files = 1; mods[nm].lines = f->lines; nm++; }
        }
        for (int a = 1; a < nm; a++) {
            for (int c = a; c > 0 && mods[c].files > mods[c - 1].files; c--) {
                char tn[64]; int tf = mods[c].files, tl = mods[c].lines;
                memcpy(tn, mods[c].name, sizeof tn);
                memcpy(mods[c].name, mods[c - 1].name, sizeof tn); mods[c].files = mods[c - 1].files; mods[c].lines = mods[c - 1].lines;
                memcpy(mods[c - 1].name, tn, sizeof tn); mods[c - 1].files = tf; mods[c - 1].lines = tl;
            }
        }
        sb_puts(out, "Tests by module:\n");
        for (int m = 0; m < nm && m < 30; m++)
            sb_printf(out, "  - %s %d test files (%dL)\n", mods[m].name, mods[m].files, mods[m].lines);
        if (nm > 30) sb_printf(out, "  ... +%d more modules\n", nm - 30);
    } else {
        int shown = 0, limit = max_lines > 40 ? 40 : max_lines;
        for (int fi = 0; fi < idx->n_files; fi++) {
            const idx_file *f = &idx->files[fi];
            if (!is_test_path(f->rel)) continue;
            if (shown < limit) sb_printf(out, "  - %s (%dL, %d syms)\n", f->rel, f->lines, f->n_syms);
            shown++;
        }
        if (shown > limit) sb_printf(out, "  ... +%d more test files\n", shown - limit);
    }

    /* Classify production source files into tested vs untested using call/ref graph + test filename stems */
    ranked_item *tested = xmalloc(sizeof(ranked_item) * (size_t)(idx->n_files > 0 ? idx->n_files : 1));
    ranked_item *untested = xmalloc(sizeof(ranked_item) * (size_t)(idx->n_files > 0 ? idx->n_files : 1));
    int nt = 0, nu = 0;
    for (int fi = 0; fi < idx->n_files; fi++) {
        const idx_file *f = &idx->files[fi];
        if (is_test_path(f->rel) || f->lang == LANG_MD || f->lang == LANG_MANIFEST || f->lang == LANG_MAKE) continue;
        int test_refs = 0;
        for (int si = 0; si < f->n_syms; si++) {
            const idx_sym *s = &f->syms[si];
            for (int r = 0; r < s->n_refs; r++) {
                if (is_test_path(idx->files[s->refs[r].file_id].rel)) test_refs++;
            }
        }
        bool stem_match = false;
        if (test_refs == 0 && n_test > 0) {
            char pstem[128]; file_base_stem(f->rel, pstem, sizeof pstem);
            if (strlen(pstem) >= 2) {
                for (int tfi = 0; tfi < idx->n_files; tfi++) {
                    if (!is_test_path(idx->files[tfi].rel)) continue;
                    char tstem[128]; file_base_stem(idx->files[tfi].rel, tstem, sizeof tstem);
                    if (!strcasecmp(pstem, tstem)) { stem_match = true; break; }
                }
            }
        }
        if (test_refs > 0 || stem_match) tested[nt++] = (ranked_item){ fi, (float)(test_refs > 0 ? test_refs : 1) + f->rank * 0.01f };
        else untested[nu++] = (ranked_item){ fi, f->rank };
    }
    if (nt > 1) qsort(tested, (size_t)nt, sizeof(ranked_item), cmp_ranked_desc);
    if (nu > 1) qsort(untested, (size_t)nu, sizeof(ranked_item), cmp_ranked_desc);

    int total_prod = nt + nu;
    sb_printf(out, "Production files with test references (%d/%d): ", nt, total_prod);
    for (int i = 0; i < nt && i < 20; i++) {
        const idx_file *f = &idx->files[tested[i].id];
        sb_printf(out, "%s%s (%dL)", i ? ", " : "", f->rel, f->lines);
    }
    if (nt > 20) sb_printf(out, " (+%d more)", nt - 20);
    sb_putc(out, '\n');

    sb_printf(out, "Production files without detected test references (%d/%d, ranked by centrality): ", nu, total_prod);
    for (int i = 0; i < nu && i < 20; i++) {
        const idx_file *f = &idx->files[untested[i].id];
        sb_printf(out, "%s%s (%dL)", i ? ", " : "", f->rel, f->lines);
    }
    if (nu > 20) sb_printf(out, " (+%d more)", nu - 20);
    sb_putc(out, '\n');

    free(tested); free(untested);
}

static void outline_one(repo_index *idx, const char *path, int max_lines, sbuf *out) {
    char rel[512]; norm_rel_arg(path, rel, sizeof rel);
    /* Exact file match? */
    int fi = *rel ? file_find(idx, rel) : -1;
    if (fi >= 0) {
        const idx_file *f = &idx->files[fi];
        sb_printf(out, "%s (%d lines, %d symbols)\n", f->rel, f->lines, f->n_syms);
        if (f->n_imports > 0) {
            sb_puts(out, "imports: ");
            for (int i = 0; i < f->n_imports && i < 20; i++)
                sb_printf(out, "%s%s", i ? ", " : "", f->imports[i]);
            if (f->n_imports > 20) sb_printf(out, " (+%d more)", f->n_imports - 20);
            sb_putc(out, '\n');
        }
        if (f->n_syms == 0) { sb_puts(out, "(no top-level symbols detected)\n"); return; }
        int shown = 0;
        for (int i = 0; i < f->n_syms && shown < max_lines; i++) {
            const idx_sym *s = &f->syms[i];
            bool dup_pref = (f->lang == LANG_MANIFEST && s->parent && s->sig &&
                             !strncmp(s->sig, s->parent, strlen(s->parent)) &&
                             !is_id_char((unsigned char)s->sig[strlen(s->parent)]));
            sb_printf(out, "  %-7s L%-5d-%-5d %s%s%s\n",
                      sym_kind_name(s->kind), s->line_start, s->line_end,
                      dup_pref ? "" : (s->parent ? s->parent : ""),
                      dup_pref ? "" : (s->parent ? "." : ""),
                      s->sig);
            shown++;
        }
        if (f->n_syms > shown) sb_printf(out, "  ... +%d more symbols (raise max_lines or use code_search)\n", f->n_syms - shown);
        return;
    }

    /* Special virtual path "tests" / "test": repo-wide test files + tested vs untested production summary */
    if (!strcasecmp(rel, "tests") || !strcasecmp(rel, "test")) {
        outline_tests_summary(idx, max_lines, out);
        return;
    }

    /* Otherwise treat as directory / subtree */
    char *map = repo_index_map(idx, rel, (size_t)max_lines * 80);
    if (map) { sb_puts(out, map); free(map); }
    else sb_printf(out, "No indexed source files under '%s'.\n", *rel ? rel : ".");
}

static void outline_to_sb(repo_index *idx, const char *path, int max_lines, sbuf *out) {
    if (!idx) { sb_puts(out, "error: repository index is not initialized"); return; }
    ensure_fresh(idx);
    if (max_lines <= 0) max_lines = 120;
    if (max_lines > 400) max_lines = 400;

    if (!path || !*path || !strchr(path, ',')) {
        outline_one(idx, path, max_lines, out);
        return;
    }

    /* Accept comma-separated list of up to 6 file/directory paths in a single call */
    char items[6][512];
    int n_items = 0;
    const char *p = path;
    while (*p && n_items < 6) {
        while (*p == ' ' || *p == ',' || *p == '\t') p++;
        if (!*p) break;
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        while (len && (p[len - 1] == ' ' || p[len - 1] == '\t')) len--;
        if (len > 0 && len < sizeof items[0]) {
            memcpy(items[n_items], p, len);
            items[n_items][len] = 0;
            n_items++;
        }
        if (!e) break;
        p = e + 1;
    }
    if (n_items == 0) { outline_one(idx, ".", max_lines, out); return; }
    int per = max_lines / n_items;
    if (per < 20) per = 20;
    for (int i = 0; i < n_items; i++) {
        if (i > 0) sb_putc(out, '\n');
        outline_one(idx, items[i], per, out);
    }
}

static void emit_file_slice_cap(const char *root, const char *rel, int ls, int le, int max_lines, size_t max_bytes, sbuf *out);

static void search_to_sb(repo_index *idx, const char *query, const char *kind_str, const char *path_prefix, int limit, sbuf *out) {
    if (!idx) { sb_puts(out, "error: repository index is not initialized"); return; }
    ensure_fresh(idx);
    if (!query || !*query) { sb_puts(out, "error: missing 'query'"); return; }
    if (limit <= 0) limit = 10;
    if (limit > 30) limit = 30;
    int want_kind = kind_str && *kind_str ? sym_kind_parse(kind_str) : -1;
    char pref[512]; norm_rel_arg(path_prefix, pref, sizeof pref);

    if (idx->n_globs == 0) { sb_puts(out, "No symbols indexed in this workspace."); return; }

    /* Tokenize query + keep exact lowercased query if it is a single identifier */
    char *qtoks[48];
    int nq = idx_tokenize_code(query, strlen(query), qtoks, 47);
    char exact_low[64] = "";
    {
        const char *p = query; while (*p == ' ') p++;
        size_t ql = strlen(p); while (ql && p[ql - 1] == ' ') ql--;
        if (ql >= 2 && ql < sizeof exact_low) {
            bool single = true;
            for (size_t k = 0; k < ql; k++) if (!is_id_char((unsigned char)p[k])) { single = false; break; }
            if (single) {
                for (size_t k = 0; k < ql; k++) exact_low[k] = (char)tolower((unsigned char)p[k]);
                exact_low[ql] = 0;
                qtoks[nq++] = xstrdup(exact_low);
            }
        }
    }
    bool have_emb = idx->want_embed_model[0] && idx->embed_dim > 0 && idx->n_embed > 0 && !strcmp(idx->embed_model, idx->want_embed_model);
    if (nq == 0 && !have_emb) { sb_printf(out, "No searchable terms in query \"%s\".", query); return; }

    /* Deduplicate query tokens */
    for (int i = 0; i < nq; i++) {
        if (!qtoks[i]) continue;
        for (int j = i + 1; j < nq; j++)
            if (qtoks[j] && !strcmp(qtoks[i], qtoks[j])) { free(qtoks[j]); qtoks[j] = NULL; }
    }

    float *scores = xmalloc(sizeof(float) * (size_t)idx->n_globs);
    memset(scores, 0, sizeof(float) * (size_t)idx->n_globs);
    const float k1 = 1.2f, b = 0.75f;
    float N = (float)idx->n_globs;

    for (int qi = 0; qi < nq; qi++) {
        if (!qtoks[qi]) continue;
        const bm25_term *t = bm25_lookup(idx, qtoks[qi]);
        if (!t || t->n_posts == 0) continue;
        float df = (float)t->n_posts;
        float idf = logf((N - df + 0.5f) / (df + 0.5f) + 1.0f);
        for (int pi = 0; pi < t->n_posts; pi++) {
            int gid = t->posts[pi].sym_id;
            float tf = t->posts[pi].tf;
            float dl = idx->doc_len[gid];
            float denom = tf + k1 * (1.0f - b + b * (dl / idx->avg_dl));
            scores[gid] += idf * (tf * (k1 + 1.0f)) / denom;
        }
    }

    bool want_tests = (*pref && is_test_path(pref)) || strcasestr(query, "test") || strcasestr(query, "fake") || strcasestr(query, "mock");
    bool want_docs  = (want_kind == SYM_SECTION) || strcasestr(query, "doc") || strcasestr(query, "readme") || strcasestr(query, "guide");
    bool want_manifest = strcasestr(query, "build") || strcasestr(query, "dep") || strcasestr(query, "package") ||
                         strcasestr(query, "version") || strcasestr(query, "script") || strcasestr(query, "cargo") ||
                         strcasestr(query, "cmake") || strcasestr(query, "require") || strcasestr(query, "crate") ||
                         strcasestr(query, "manifest") || strcasestr(query, "target") || strcasestr(query, "install") ||
                         strcasestr(query, "maven") || strcasestr(query, "gradle") || strcasestr(query, "pom") ||
                         strcasestr(query, "plugin") || strcasestr(query, "module") || strcasestr(query, "meson") ||
                         strcasestr(query, "artifact");

    ranked_item *hits = xmalloc(sizeof(ranked_item) * (size_t)idx->n_globs);
    int nh = 0;
    for (int gid = 0; gid < idx->n_globs; gid++) {
        if (scores[gid] <= 0.0f) continue;
        const idx_sym *s = sym_at(idx, gid);
        const idx_file *sf = &idx->files[s->file_id];
        const char *rel = sf->rel;
        if (want_kind >= 0 && (int)s->kind != want_kind) continue;
        if (*pref && !path_under_prefix(rel, pref)) continue;
        float sc = scores[gid];
        if (exact_low[0] && !strcasecmp(s->name, exact_low)) sc *= 2.0f;
        if (!is_proto_decl(sf, s)) sc *= 1.20f;
        else sc *= 0.45f;                                  /* demote forward declarations below definitions */
        if (!want_tests && is_test_path(rel)) sc *= 0.30f;
        if (!want_docs && s->kind == SYM_SECTION && sf->lang == LANG_MD) sc *= 0.30f;
        if (sf->lang == LANG_MANIFEST) sc *= want_manifest ? 1.25f : 0.35f;
        sc += 0.05f * log1pf(s->rank);
        hits[nh++] = (ranked_item){ gid, sc };
    }
    free(scores);
    for (int i = 0; i < nq; i++) free(qtoks[i]);

    if (nh > 1) qsort(hits, (size_t)nh, sizeof(ranked_item), cmp_ranked_desc);

    /* Hybrid dense vector search + Reciprocal Rank Fusion when embeddings are loaded */
    bool hybrid = false;
    if (idx->want_embed_model[0] && idx->embed_dim > 0 && idx->n_embed > 0 &&
        !strcmp(idx->embed_model, idx->want_embed_model)) {
        const float *qvec = qcache_embed(idx, idx->want_embed_model, query);
        if (qvec) {
            ranked_item *vhits = xmalloc(sizeof(ranked_item) * (size_t)idx->n_globs);
            int nv = 0;
            int dim = idx->embed_dim;
            for (int gid = 0; gid < idx->n_globs; gid++) {
                const idx_sym *s = sym_at(idx, gid);
                if (want_kind >= 0 && (int)s->kind != want_kind) continue;
                if (*pref && !path_under_prefix(idx->files[s->file_id].rel, pref)) continue;
                int slot = (idx->sym_emb_slot && gid < idx->sym_emb_cap)
                           ? idx->sym_emb_slot[gid]
                           : emb_map_lookup(idx, sym_chunk_key(&idx->files[s->file_id], s));
                if (slot < 0) continue;
                const float *v = idx->embed_vecs + (size_t)slot * (size_t)dim;
                float dot = 0.0f;
                for (int k = 0; k < dim; k++) dot += qvec[k] * v[k];
                if (dot > 0.15f) vhits[nv++] = (ranked_item){ gid, dot };
            }
            if (nv > 0) {
                if (nv > 1) qsort(vhits, (size_t)nv, sizeof(ranked_item), cmp_ranked_desc);
                int top_b = nh < 60 ? nh : 60;
                int top_v = nv < 60 ? nv : 60;
                int b_ids[60], v_ids[60], f_ids[120];
                float f_sc[120];
                for (int i = 0; i < top_b; i++) b_ids[i] = hits[i].id;
                for (int i = 0; i < top_v; i++) v_ids[i] = vhits[i].id;
                int nf = idx_rrf_merge(b_ids, top_b, v_ids, top_v, 60, f_ids, f_sc, 120);
                if (nf > 0) {
                    nh = nf;
                    for (int i = 0; i < nf; i++) hits[i] = (ranked_item){ f_ids[i], f_sc[i] };
                    hybrid = true;
                }
            }
            free(vhits);
        }
    }

    if (nh == 0) {
        free(hits);
        sb_printf(out, "No indexed symbols matched \"%s\" (%d symbols indexed).", query, idx->n_globs);
        return;
    }

    /* Filter out redundant forward declarations when a real definition with the same name is also in hits */
    int filtered[64], nf_out = 0;
    for (int i = 0; i < nh && nf_out < limit && nf_out < 64; i++) {
        const idx_sym *s = sym_at(idx, hits[i].id);
        const idx_file *f = &idx->files[s->file_id];
        if (is_proto_decl(f, s)) {
            bool has_def = false;
            for (int j = 0; j < nh && j < 40; j++) {
                const idx_sym *o = sym_at(idx, hits[j].id);
                if (!is_proto_decl(&idx->files[o->file_id], o) && !strcmp(o->name, s->name)) { has_def = true; break; }
            }
            if (has_def) continue;
        }
        filtered[nf_out++] = hits[i].id;
    }

    sb_printf(out, "Top %d of %d matches for \"%s\" (%s%d symbols indexed):\n",
              nf_out, nh, query, hybrid ? "hybrid BM25 + embeddings, " : "", idx->n_globs);
    for (int i = 0; i < nf_out && out->len < IDX_SEARCH_CAP; i++) {
        const idx_sym *s = sym_at(idx, filtered[i]);
        const idx_file *f = &idx->files[s->file_id];
        bool s_is_test = is_test_path(f->rel);
        int span = s->line_end - s->line_start + 1;
        bool inline_body = (i < 3 && span >= 1 && span <= 16 && !is_proto_decl(f, s) &&
                            s->kind != SYM_SECTION && out->len + IDX_INLINE_BODY_BYTES + 128 < IDX_SEARCH_CAP);
        sb_printf(out, "%d. %s%s%s  [%s]  %s:%d-%d\n",
                  i + 1, s->parent ? s->parent : "", s->parent ? "." : "", s->name,
                  sym_kind_name(s->kind), f->rel, s->line_start, s->line_end);
        if (!inline_body) sb_printf(out, "   %s\n", s->sig);
        if (s->doc) sb_printf(out, "   // %s\n", s->doc);
        if (s->n_callers > 0 || s->n_callees > 0) {
            int c_em = 0, c_tot = 0, k_em = 0, k_tot = 0;
            sbuf rline; sb_init(&rline);
            for (int k = 0; k < s->n_callers; k++) {
                const idx_sym *cs = sym_at(idx, s->callers[k]);
                if (!s_is_test && is_test_path(idx->files[cs->file_id].rel)) continue;
                bool dup = false;
                for (int p = 0; p < k; p++) {
                    const idx_sym *ps = sym_at(idx, s->callers[p]);
                    if (!s_is_test && is_test_path(idx->files[ps->file_id].rel)) continue;
                    if (!strcmp(ps->name, cs->name)) { dup = true; break; }
                }
                if (dup) continue;
                c_tot++;
                if (c_em < 4) {
                    if (c_em == 0) sb_puts(&rline, "   callers: ");
                    else sb_puts(&rline, ", ");
                    sb_puts(&rline, cs->name);
                    c_em++;
                }
            }
            if (c_tot > c_em) sb_printf(&rline, " (+%d)", c_tot - c_em);
            for (int k = 0; k < s->n_callees; k++) {
                const idx_sym *cs = sym_at(idx, s->callees[k]);
                if (!s_is_test && is_test_path(idx->files[cs->file_id].rel)) continue;
                bool dup = false;
                for (int p = 0; p < k; p++) {
                    const idx_sym *ps = sym_at(idx, s->callees[p]);
                    if (!s_is_test && is_test_path(idx->files[ps->file_id].rel)) continue;
                    if (!strcmp(ps->name, cs->name)) { dup = true; break; }
                }
                if (dup) continue;
                k_tot++;
                if (k_em < 4) {
                    if (k_em == 0) sb_puts(&rline, c_em ? " | callees: " : "   callees: ");
                    else sb_puts(&rline, ", ");
                    sb_puts(&rline, cs->name);
                    k_em++;
                }
            }
            if (k_tot > k_em) sb_printf(&rline, " (+%d)", k_tot - k_em);
            if (rline.len > 0) { sb_append(out, rline.data, rline.len); sb_putc(out, '\n'); }
            sb_free(&rline);
        }
        /* Auto-inline compact bodies (<= 16 lines, <= 1200 bytes) for top 3 hits to eliminate extra code_symbol round-trips */
        if (inline_body) emit_file_slice_cap(idx->root, f->rel, s->line_start, s->line_end, 16, IDX_INLINE_BODY_BYTES, out);
    }
    free(hits);
}

typedef struct {
    char     rel[512];
    char    *data;
    size_t   len;
    uint64_t use_seq;
} file_buf_slot;

typedef struct {
    file_buf_slot slots[FBUF_CACHE_SLOTS];
    uint64_t      seq;
} file_buf_cache;

static void fcache_free(file_buf_cache *fc) {
    if (!fc) return;
    for (int i = 0; i < FBUF_CACHE_SLOTS; i++) {
        free(fc->slots[i].data);
        fc->slots[i].data = NULL;
        fc->slots[i].len = 0;
        fc->slots[i].rel[0] = 0;
        fc->slots[i].use_seq = 0;
    }
    fc->seq = 0;
}

static void emit_file_slice_lim(const char *root, const char *rel, int ls, int le,
                                int max_lines, size_t max_bytes, file_buf_cache *fc, sbuf *out) {
    const char *d = NULL;
    size_t len = 0;
    char *owned = NULL;
    if (fc) {
        for (int i = 0; i < FBUF_CACHE_SLOTS; i++) {
            if (fc->slots[i].data && !strcmp(fc->slots[i].rel, rel)) {
                fc->slots[i].use_seq = ++fc->seq;
                d = fc->slots[i].data;
                len = fc->slots[i].len;
                break;
            }
        }
    }
    if (!d) {
        char full[PATH_MAX];
        if (snprintf(full, sizeof full, "%s/%s", root, rel) >= (int)sizeof full) {
            sb_printf(out, "(path too long: %s)\n", rel);
            return;
        }
        owned = read_whole_file(full, &len, IDX_MAX_FILE_BYTES);
        if (!owned) { sb_printf(out, "(cannot read %s: %s)\n", rel, strerror(errno)); return; }
        if (fc && strlen(rel) < sizeof fc->slots[0].rel) {
            int victim = 0;
            uint64_t best = UINT64_MAX;
            for (int i = 0; i < FBUF_CACHE_SLOTS; i++) {
                if (!fc->slots[i].data) { victim = i; break; }
                if (fc->slots[i].use_seq < best) { best = fc->slots[i].use_seq; victim = i; }
            }
            free(fc->slots[victim].data);
            fc->slots[victim].data = owned;
            fc->slots[victim].len = len;
            snprintf(fc->slots[victim].rel, sizeof fc->slots[victim].rel, "%s", rel);
            fc->slots[victim].use_seq = ++fc->seq;
            d = fc->slots[victim].data;
            owned = NULL;
        } else {
            d = owned;
        }
    }
    int lineno = 0, emitted = 0;
    bool capped = false, line_trunc = false;
    size_t start = out->len;
    const char *s = d, *end = d + len;
    while (s < end) {
        const char *e = memchr(s, '\n', (size_t)(end - s));
        size_t n = e ? (size_t)(e - s) : (size_t)(end - s);
        lineno++;
        if (lineno >= ls && lineno <= le) {
            size_t used = out->len - start;
            if (emitted >= max_lines || (emitted > 0 && used + n + 9 > max_bytes)) {
                capped = true; break;
            }
            if (used + n + 9 > max_bytes) {
                size_t room = max_bytes > used + 28 ? max_bytes - used - 28 : 0;
                if (room > 0) {
                    size_t cut = utf8_cut(s, n, room);
                    sb_printf(out, "%6d| ", lineno);
                    sb_append(out, s, cut);
                    sb_puts(out, "... [truncated]\n");
                    emitted++;
                }
                capped = true;
                line_trunc = true;
                break;
            }
            sb_printf(out, "%6d| ", lineno);
            sb_append(out, s, n);
            sb_putc(out, '\n');
            emitted++;
        }
        if (lineno > le || !e) break;
        s = e + 1;
    }
    if (capped && !(line_trunc && ls + emitted > le)) {
        int next_ln = ls + emitted - (line_trunc ? 1 : 0);
        sb_printf(out, "[showing lines %d-%d of %d-%d; call read_file(%s, offset=%d) for the rest]\n",
                  ls, ls + emitted - 1, ls, le, rel, next_ln);
    }
    free(owned);
}

static void emit_file_slice_cached(const char *root, const char *rel, int ls, int le, file_buf_cache *fc, sbuf *out) {
    emit_file_slice_lim(root, rel, ls, le, IDX_MAX_BODY_LINES, IDX_MAX_BODY_BYTES, fc, out);
}

static void emit_file_slice_cap(const char *root, const char *rel, int ls, int le, int max_lines, size_t max_bytes, sbuf *out) {
    emit_file_slice_lim(root, rel, ls, le, max_lines, max_bytes, NULL, out);
}

static bool same_sym_qname(const idx_sym *a, const idx_sym *b) {
    if (strcmp(a->name, b->name) != 0) return false;
    if (!a->parent && !b->parent) return true;
    return a->parent && b->parent && !strcmp(a->parent, b->parent);
}

static int cmp_int_asc(const void *a, const void *b) {
    int ia = *(const int *)a, ib = *(const int *)b;
    return (ia > ib) - (ia < ib);
}

static void emit_callers_uniq(repo_index *idx, const idx_sym *s, bool include_tests, int max_show,
                              int call_context, size_t budget_end, file_buf_cache *fc, sbuf *out) {
    if (s->n_callers <= 0) return;
    /* Map each unique caller (Parent.name) to ALL its deduped call-site lines from s->refs.
     * Keep non-test callers first; fold test callers into (N in tests) when !include_tests. */
    enum { MAX_CLINES = 6 };
    struct { int cid; int clines[MAX_CLINES]; int n_clines; int total_clines; bool is_fallback; } pick[64];
    int np = 0, n_tests = 0;
    for (int i = 0; i < s->n_callers; i++) {
        int cid = s->callers[i];
        const idx_sym *cs = sym_at(idx, cid);
        const idx_file *cf = &idx->files[cs->file_id];
        if (!include_tests && is_test_path(cf->rel)) { n_tests++; continue; }
        int prev = -1;
        for (int p = 0; p < np; p++) if (same_sym_qname(sym_at(idx, pick[p].cid), cs)) { prev = p; break; }
        if (prev >= 0) {
            /* Merge additional call lines from duplicate symbol defs with same qname */
            for (int r = 0; r < s->n_refs; r++) {
                if (s->refs[r].caller_sym != cid || !(s->refs[r].kind & CI_REF_CALL)) continue;
                int ln = s->refs[r].line;
                bool dup_ln = false;
                for (int c = 0; c < pick[prev].n_clines; c++) if (pick[prev].clines[c] == ln) { dup_ln = true; break; }
                if (!dup_ln) {
                    pick[prev].total_clines++;
                    if (pick[prev].n_clines < MAX_CLINES) pick[prev].clines[pick[prev].n_clines++] = ln;
                }
            }
            continue;
        }
        if (np >= 64) continue;
        pick[np].cid = cid;
        pick[np].n_clines = 0;
        pick[np].total_clines = 0;
        pick[np].is_fallback = false;
        for (int r = 0; r < s->n_refs; r++) {
            if (s->refs[r].caller_sym != cid || !(s->refs[r].kind & CI_REF_CALL)) continue;
            int ln = s->refs[r].line;
            bool dup_ln = false;
            for (int c = 0; c < pick[np].n_clines; c++) if (pick[np].clines[c] == ln) { dup_ln = true; break; }
            if (!dup_ln) {
                pick[np].total_clines++;
                if (pick[np].n_clines < MAX_CLINES) pick[np].clines[pick[np].n_clines++] = ln;
            }
        }
        if (pick[np].n_clines == 0) {
            pick[np].clines[0] = cs->line_start;
            pick[np].n_clines = 1;
            pick[np].total_clines = 1;
            pick[np].is_fallback = true;
        } else if (pick[np].n_clines > 1) {
            qsort(pick[np].clines, (size_t)pick[np].n_clines, sizeof(int), cmp_int_asc);
        }
        np++;
    }
    if (np == 0 && n_tests == 0) return;
    sb_puts(out, "callers: ");
    int show = np < max_show ? np : max_show;
    for (int k = 0; k < show; k++) {
        const idx_sym *cs = sym_at(idx, pick[k].cid);
        sb_printf(out, "%s%s%s%s (%s:", k ? ", " : "",
                  cs->parent ? cs->parent : "", cs->parent ? "." : "", cs->name,
                  idx->files[cs->file_id].rel);
        if (pick[k].n_clines == 1) {
            sb_printf(out, pick[k].is_fallback ? "def L%d" : "%d", pick[k].clines[0]);
        } else {
            for (int c = 0; c < pick[k].n_clines; c++)
                sb_printf(out, "%sL%d", c ? "," : "", pick[k].clines[c]);
            if (pick[k].total_clines > pick[k].n_clines)
                sb_printf(out, ",+%d", pick[k].total_clines - pick[k].n_clines);
        }
        sb_putc(out, ')');
    }
    if (np > show) sb_printf(out, " (+%d more)", np - show);
    if (n_tests > 0) sb_printf(out, "%s(%d in tests)", show ? " " : "", n_tests);
    sb_putc(out, '\n');

    /* Optional compact call-site context snippets (±call_context lines around top callers) */
    if (call_context > 0 && show > 0) {
        if (call_context > 5) call_context = 5;
        int ctx_n = show < 5 ? show : 5;
        for (int k = 0; k < ctx_n && out->len < budget_end; k++) {
            const idx_sym *cs = sym_at(idx, pick[k].cid);
            const idx_file *cf = &idx->files[cs->file_id];
            int cline = pick[k].clines[0];
            int ls = cline - call_context;
            int le = cline + call_context;
            if (ls < cs->line_start) ls = cs->line_start;
            if (ls < 1) ls = 1;
            if (le > cs->line_end) le = cs->line_end;
            sb_printf(out, "call site %s%s%s (%s:%d):\n",
                      cs->parent ? cs->parent : "", cs->parent ? "." : "", cs->name,
                      cf->rel, cline);
            emit_file_slice_cached(idx->root, cf->rel, ls, le, fc, out);
        }
    }
}

static void emit_sym_list_uniq(repo_index *idx, const char *label, const int *ids, int n, bool include_tests, int max_show, sbuf *out) {
    if (n <= 0) return;
    /* Deduplicate by qualified symbol name, preferring real definitions over prototypes and excluding test noise */
    int pick[64], np = 0;
    for (int i = 0; i < n && np < 64; i++) {
        const idx_sym *cs = sym_at(idx, ids[i]);
        const idx_file *cf = &idx->files[cs->file_id];
        if (!include_tests && is_test_path(cf->rel)) continue;
        int prev = -1;
        for (int p = 0; p < np; p++) if (same_sym_qname(sym_at(idx, pick[p]), cs)) { prev = p; break; }
        if (prev >= 0) {
            const idx_sym *ps = sym_at(idx, pick[prev]);
            if (!is_proto_decl(cf, cs) && is_proto_decl(&idx->files[ps->file_id], ps)) pick[prev] = ids[i];
        } else {
            pick[np++] = ids[i];
        }
    }
    if (np == 0) return;
    sb_printf(out, "%s: ", label);
    int show = np < max_show ? np : max_show;
    for (int k = 0; k < show; k++) {
        const idx_sym *cs = sym_at(idx, pick[k]);
        sb_printf(out, "%s%s%s%s (%s:%d)", k ? ", " : "",
                  cs->parent ? cs->parent : "", cs->parent ? "." : "", cs->name,
                  idx->files[cs->file_id].rel, cs->line_start);
    }
    if (np > show) sb_printf(out, " (+%d more)", np - show);
    sb_putc(out, '\n');
}

/* O(1) exact symbol resolver using resident bmap (with case-insensitive fallback). */
static int resolve_sym_matches(const repo_index *idx, const char *name, const char *file_hint,
                               int *out_ids, int max_out) {
    if (!idx || !name || !*name || max_out <= 0) return 0;
    char want_par[128] = "", want_name[128] = "";
    split_sym_qname(name, want_par, sizeof want_par, want_name, sizeof want_name);
    char fhint[512]; norm_rel_arg(file_hint, fhint, sizeof fhint);

    ranked_item matches[32]; int nm = 0;
    const sym_bucket *bk = bmap_lookup(idx, want_name);
    if (bk) {
        const int *cids = idx->bmap_ids + bk->off;
        for (int k = 0; k < bk->n && nm < 32; k++) {
            int gid = cids[k];
            const idx_sym *s = sym_at((repo_index *)idx, gid);
            if (want_par[0] && (!s->parent || strcmp(s->parent, want_par) != 0)) continue;
            const idx_file *sf = &idx->files[s->file_id];
            const char *rel = sf->rel;
            if (*fhint && !strstr(rel, fhint)) continue;
            float sc = (!is_proto_decl(sf, s) ? 100.0f : 10.0f) + s->rank;
            if (is_test_path(rel)) sc -= 30.0f;
            if (*fhint && !strcmp(rel, fhint)) sc += 50.0f;
            matches[nm++] = (ranked_item){ gid, sc };
        }
    }
    /* Fallback: scan globs if section/manifest (excluded from bmap) or case-insensitive match */
    if (nm == 0) {
        for (int gid = 0; gid < idx->n_globs && nm < 32; gid++) {
            const idx_sym *s = sym_at((repo_index *)idx, gid);
            if (strcasecmp(s->name, want_name) != 0) continue;
            if (want_par[0] && (!s->parent || strcasecmp(s->parent, want_par) != 0)) continue;
            const idx_file *sf = &idx->files[s->file_id];
            if (*fhint && !strstr(sf->rel, fhint)) continue;
            float sc = (!is_proto_decl(sf, s) ? 100.0f : 10.0f) + s->rank;
            if (is_test_path(sf->rel)) sc -= 30.0f;
            matches[nm++] = (ranked_item){ gid, sc };
        }
    }
    if (nm == 0) return 0;
    if (nm > 1) qsort(matches, (size_t)nm, sizeof(ranked_item), cmp_ranked_desc);

    const idx_sym *top = sym_at((repo_index *)idx, matches[0].id);
    bool has_real = !is_proto_decl(&idx->files[top->file_id], top);
    int nk = 0;
    for (int i = 0; i < nm && nk < max_out; i++) {
        const idx_sym *s = sym_at((repo_index *)idx, matches[i].id);
        if (has_real && is_proto_decl(&idx->files[s->file_id], s)) continue;
        out_ids[nk++] = matches[i].id;
    }
    if (nk == 0) { out_ids[0] = matches[0].id; nk = 1; }
    return nk;
}

static void emit_sym_refs_block(repo_index *idx, const idx_sym *s, bool s_is_test, int call_context,
                                size_t budget_end, file_buf_cache *fc, sbuf *out) {
    emit_callers_uniq(idx, s, s_is_test, 8, call_context, budget_end, fc, out);
    emit_sym_list_uniq(idx, "callees", s->callees, s->n_callees, s_is_test, 8, out);

    /* Inheritance / trait implementations */
    int inh = 0;
    for (int k = 0; k < s->n_refs; k++) {
        if (!(s->refs[k].kind & CI_REF_INHERIT)) continue;
        if (!s_is_test && is_test_path(idx->files[s->refs[k].file_id].rel)) continue;
        inh++;
    }
    if (inh > 0) {
        sb_printf(out, "subtypes/impls (%d): ", inh);
        int em = 0;
        for (int k = 0; k < s->n_refs && em < 8; k++) {
            if (!(s->refs[k].kind & CI_REF_INHERIT)) continue;
            const char *rrel = idx->files[s->refs[k].file_id].rel;
            if (!s_is_test && is_test_path(rrel)) continue;
            int cs_gid = s->refs[k].caller_sym;
            if (cs_gid >= 0) {
                const idx_sym *cs = sym_at(idx, cs_gid);
                sb_printf(out, "%s%s (%s:%d)", em ? ", " : "", cs->name, rrel, s->refs[k].line);
            } else {
                sb_printf(out, "%s%s:%d", em ? ", " : "", rrel, s->refs[k].line);
            }
            em++;
        }
        if (inh > em) sb_printf(out, " (+%d)", inh - em);
        sb_putc(out, '\n');
    }

    /* Non-callable refs (types, enums, vars, macros), callback/non-call refs inside functions,
     * and file-level refs not already shown in callers: */
    bool show_all_noncall = !is_callable_kind(s->kind);
    int extra = 0;
    for (int k = 0; k < s->n_refs; k++) {
        if (s->refs[k].kind & CI_REF_INHERIT) continue;
        int cs_gid = s->refs[k].caller_sym;
        if (!show_all_noncall && (s->refs[k].kind & CI_REF_CALL) &&
            cs_gid >= 0 && is_callable_kind(sym_at(idx, cs_gid)->kind)) continue;
        if (!s_is_test && is_test_path(idx->files[s->refs[k].file_id].rel)) continue;
        extra++;
    }
    if (extra > 0) {
        sb_printf(out, "%s (%d): ", show_all_noncall ? "refs" : "other refs", extra);
        int em = 0;
        for (int k = 0; k < s->n_refs && em < 8; k++) {
            if (s->refs[k].kind & CI_REF_INHERIT) continue;
            int cs_gid = s->refs[k].caller_sym;
            if (!show_all_noncall && (s->refs[k].kind & CI_REF_CALL) &&
                cs_gid >= 0 && is_callable_kind(sym_at(idx, cs_gid)->kind)) continue;
            const char *rrel = idx->files[s->refs[k].file_id].rel;
            if (!s_is_test && is_test_path(rrel)) continue;
            if (!show_all_noncall && cs_gid >= 0) {
                const idx_sym *cs = sym_at(idx, cs_gid);
                sb_printf(out, "%s%s%s%s (%s:%d)", em ? ", " : "",
                          cs->parent ? cs->parent : "", cs->parent ? "." : "", cs->name,
                          rrel, s->refs[k].line);
            } else {
                sb_printf(out, "%s%s:%d", em ? ", " : "", rrel, s->refs[k].line);
            }
            em++;
        }
        if (extra > em) sb_printf(out, " (+%d)", extra - em);
        sb_putc(out, '\n');
    }
}

static void symbol_one(repo_index *idx, const char *name, const char *file_hint, bool include_body, bool include_refs,
                       int call_context, bool batched, size_t budget_end, size_t body_bytes_cap, int body_lines_cap,
                       file_buf_cache *fc, sbuf *out) {
    int keep[32];
    int nk = resolve_sym_matches(idx, name, file_hint, keep, 32);
    if (nk == 0) {
        char want_par[128], want_name[128];
        split_sym_qname(name, want_par, sizeof want_par, want_name, sizeof want_name);
        char fhint[512]; norm_rel_arg(file_hint, fhint, sizeof fhint);
        sb_printf(out, "Symbol '%s' not found%s%s. Closest matches:\n", name, *fhint ? " in " : "", fhint);
        search_to_sb(idx, want_name, NULL, *fhint ? fhint : NULL, 5, out);
        return;
    }

    int max_show = batched ? 1 : 2;
    int show = nk > max_show ? max_show : nk;
    for (int i = 0; i < show; i++) {
        const idx_sym *s = sym_at(idx, keep[i]);
        const idx_file *f = &idx->files[s->file_id];
        bool s_is_test = is_test_path(f->rel);
        if (i > 0) sb_putc(out, '\n');
        sb_printf(out, "%s%s%s [%s] %s:%d-%d\n",
                  s->parent ? s->parent : "", s->parent ? "." : "", s->name,
                  sym_kind_name(s->kind), f->rel, s->line_start, s->line_end);
        sb_printf(out, "signature: %s\n", s->sig);
        if (s->doc) sb_printf(out, "doc: %s\n", s->doc);

        if (include_refs) {
            emit_sym_refs_block(idx, s, s_is_test, call_context, budget_end, fc, out);
        }
        if (include_body) {
            if (out->len < budget_end) {
                size_t rem_cap = budget_end - out->len;
                size_t use_bytes = body_bytes_cap < rem_cap ? body_bytes_cap : rem_cap;
                if (use_bytes < 512) use_bytes = 512;
                sb_puts(out, "---\n");
                emit_file_slice_lim(idx->root, f->rel, s->line_start, s->line_end,
                                    body_lines_cap, use_bytes, fc, out);
            } else {
                sb_printf(out, "[body omitted: %d KB batch cap reached; call code_symbol(name=\"%s\") alone if needed]\n",
                          (int)(IDX_SYM_TOTAL_CAP / 1024), s->name);
            }
        }
    }
    if (nk > show) {
        sb_printf(out, "(+%d other definitions with this name; pass file=... to select one:", nk - show);
        for (int i = show; i < nk && i < 8; i++) {
            const idx_sym *s = sym_at(idx, keep[i]);
            sb_printf(out, " %s:%d", idx->files[s->file_id].rel, s->line_start);
        }
        sb_puts(out, ")\n");
    }
}

static void symbol_to_sb(repo_index *idx, const char *name, const char *file_hint, bool include_body, bool include_refs, int call_context, sbuf *out) {
    if (!idx) { sb_puts(out, "error: repository index is not initialized"); return; }
    ensure_fresh(idx);
    if (!name || !*name) { sb_puts(out, "error: missing 'name'"); return; }

    /* Accept comma-separated list of up to 10 symbols in a single call, bounded by IDX_SYM_TOTAL_CAP
     * with fair per-symbol sharing so one large function never starves remaining symbols in the batch. */
    char names[10][128];
    int n_names = 0;
    const char *p = name;
    while (*p && n_names < 10) {
        while (*p == ' ' || *p == ',' || *p == '\t') p++;
        if (!*p) break;
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        while (len && (p[len - 1] == ' ' || p[len - 1] == '\t')) len--;
        if (len > 0 && len < sizeof names[0]) {
            memcpy(names[n_names], p, len);
            names[n_names][len] = 0;
            n_names++;
        }
        if (!e) break;
        p = e + 1;
    }
    bool batched = n_names > 1;
    size_t budget_end = out->len + IDX_SYM_TOTAL_CAP;
    file_buf_cache fc; memset(&fc, 0, sizeof fc);
    for (int i = 0; i < n_names; i++) {
        if (i > 0) sb_puts(out, "\n");
        int rem_syms = n_names - i;
        size_t avail = out->len < budget_end ? (budget_end - out->len) : 0;
        size_t body_bytes = IDX_MAX_BODY_BYTES;
        int body_lines = IDX_MAX_BODY_LINES;
        if (batched) {
            body_bytes = avail / (size_t)rem_syms;
            if (body_bytes < 1600) body_bytes = 1600;
            if (body_bytes > IDX_MAX_BODY_BYTES) body_bytes = IDX_MAX_BODY_BYTES;
            if (n_names >= 4) body_lines = 55;
        }
        symbol_one(idx, names[i], file_hint, include_body, include_refs, call_context, batched,
                   budget_end, body_bytes, body_lines, &fc, out);
    }
    fcache_free(&fc);
}

/* ---------- Multi-hop code-path & dependency APIs ---------- */
static int find_call_site_line_ex(const repo_index *idx, int caller_gid, int callee_gid, bool allow_noncall, bool *is_fallback) {
    const idx_sym *ts = sym_at((repo_index *)idx, callee_gid);
    for (int r = 0; r < ts->n_refs; r++) {
        if (ts->refs[r].caller_sym == caller_gid && (ts->refs[r].kind & CI_REF_CALL)) {
            if (is_fallback) *is_fallback = false;
            return ts->refs[r].line;
        }
    }
    if (allow_noncall) {
        for (int r = 0; r < ts->n_refs; r++) {
            if (ts->refs[r].caller_sym == caller_gid && !(ts->refs[r].kind & CI_REF_INHERIT)) {
                if (is_fallback) *is_fallback = false;
                return ts->refs[r].line;
            }
        }
    }
    if (is_fallback) *is_fallback = true;
    return sym_at((repo_index *)idx, caller_gid)->line_start;
}

static int find_call_site_line(const repo_index *idx, int caller_gid, int callee_gid) {
    return find_call_site_line_ex(idx, caller_gid, callee_gid, false, NULL);
}

static void fmt_sym_label(const repo_index *idx, int gid, sbuf *b) {
    const idx_sym *s = sym_at((repo_index *)idx, gid);
    if (s->parent) sb_printf(b, "%s.%s", s->parent, s->name);
    else sb_puts(b, s->name);
}

char *codeindex_deps(codeindex *idx, const char *path, const char *dir) {
    sbuf out; sb_init(&out);
    if (!idx) { sb_puts(&out, "error: repository index is not initialized\n"); return sb_detach(&out); }
    ensure_fresh(idx);
    char rel[512]; norm_rel_arg(path, rel, sizeof rel);
    if (!*rel) { sb_puts(&out, "error: missing 'path'\n"); return sb_detach(&out); }
    int fi = file_find(idx, rel);
    if (fi < 0) {
        sb_printf(&out, "File '%s' is not in the index.\n", rel);
        return sb_detach(&out);
    }
    bool show_deps = (!dir || !*dir || !strcasecmp(dir, "both") || !strcasecmp(dir, "deps") || !strcasecmp(dir, "in") || !strcasecmp(dir, "imports"));
    bool show_rdeps = (!dir || !*dir || !strcasecmp(dir, "both") || !strcasecmp(dir, "rdeps") || !strcasecmp(dir, "out") || !strcasecmp(dir, "dependents"));
    if (!show_deps && !show_rdeps) {
        sb_printf(&out, "error: unknown dir '%s' (expected deps, rdeps, or both)\n", dir);
        return sb_detach(&out);
    }
    const idx_file *f = &idx->files[fi];
    sb_printf(&out, "%s (%d lines, %d symbols):\n", f->rel, f->lines, f->n_syms);
    if (show_deps) {
        sb_printf(&out, "deps (%d):", f->n_deps);
        if (f->n_deps == 0) {
            sb_puts(&out, " (none resolved)\n");
        } else {
            sb_putc(&out, '\n');
            for (int i = 0; i < f->n_deps; i++) {
                const idx_file *df = &idx->files[f->deps[i]];
                sb_printf(&out, "  -> %s (%dL)\n", df->rel, df->lines);
            }
        }
        if (f->n_imports > 0 && f->n_deps == 0) {
            sb_puts(&out, "raw imports: ");
            for (int i = 0; i < f->n_imports && i < 12; i++)
                sb_printf(&out, "%s%s", i ? ", " : "", f->imports[i]);
            if (f->n_imports > 12) sb_printf(&out, " (+%d more)", f->n_imports - 12);
            sb_putc(&out, '\n');
        }
    }
    if (show_rdeps) {
        int prod_r = 0, test_r = 0;
        for (int i = 0; i < f->n_rdeps; i++) {
            if (is_test_path(idx->files[f->rdeps[i]].rel)) test_r++;
            else prod_r++;
        }
        sb_printf(&out, "rdeps (%d: %d prod, %d test):", f->n_rdeps, prod_r, test_r);
        if (f->n_rdeps == 0) {
            sb_puts(&out, " (none)\n");
        } else {
            sb_putc(&out, '\n');
            for (int i = 0; i < f->n_rdeps; i++) {
                const idx_file *rf = &idx->files[f->rdeps[i]];
                if (is_test_path(rf->rel)) continue;
                sb_printf(&out, "  <- %s (%dL)\n", rf->rel, rf->lines);
            }
            for (int i = 0; i < f->n_rdeps; i++) {
                const idx_file *rf = &idx->files[f->rdeps[i]];
                if (!is_test_path(rf->rel)) continue;
                sb_printf(&out, "  <- [test] %s (%dL)\n", rf->rel, rf->lines);
            }
        }
    }
    return sb_detach(&out);
}

char *codeindex_trace(codeindex *idx, const char *from, const char *to, int max_depth, int max_nodes, bool include_tests) {
    sbuf out; sb_init(&out);
    if (!idx) { sb_puts(&out, "error: repository index is not initialized\n"); return sb_detach(&out); }
    ensure_fresh(idx);
    if (!from || !*from) { sb_puts(&out, "error: missing 'from' symbol\n"); return sb_detach(&out); }
    if (max_depth <= 0) max_depth = 5;
    if (max_depth > 10) max_depth = 10;
    if (max_nodes <= 0) max_nodes = 60;
    if (max_nodes > 200) max_nodes = 200;

    int starts[8], ns = resolve_sym_matches(idx, from, NULL, starts, 8);
    if (ns == 0) {
        sb_printf(&out, "Symbol '%s' not found.\n", from);
        return sb_detach(&out);
    }
    int total = idx->n_globs;
    if (total <= 0) { sb_puts(&out, "(empty index)\n"); return sb_detach(&out); }

    bool has_to = (to && *to);
    unsigned char *is_target = NULL;
    if (has_to) {
        int tgts[16], nt = resolve_sym_matches(idx, to, NULL, tgts, 16);
        if (nt == 0) {
            sb_printf(&out, "Target symbol '%s' not found.\n", to);
            return sb_detach(&out);
        }
        is_target = calloc((size_t)total, 1);
        if (!is_target) { fprintf(stderr, "codeindex: out of memory\n"); abort(); }
        for (int i = 0; i < nt; i++) is_target[tgts[i]] = 1;
    }

    int start_gid = starts[0];
    bool allow_tests = include_tests || is_test_path(idx->files[sym_at(idx, start_gid)->file_id].rel);

    /* BFS over callees[] */
    int *queue = xmalloc(sizeof(int) * (size_t)(max_nodes + 4));
    int *depth = xmalloc(sizeof(int) * (size_t)(total));
    int *parent = xmalloc(sizeof(int) * (size_t)(total));
    for (int i = 0; i < total; i++) { depth[i] = -1; parent[i] = -1; }

    int qh = 0, qt = 0;
    depth[start_gid] = 0;
    queue[qt++] = start_gid;

    int found_paths[4];
    int n_found = 0;

    while (qh < qt && qt < max_nodes) {
        int cur = queue[qh++];
        int d = depth[cur];
        if (d >= max_depth) continue;
        const idx_sym *cs = sym_at(idx, cur);
        for (int k = 0; k < cs->n_callees; k++) {
            int nxt = cs->callees[k];
            const idx_sym *nsym = sym_at(idx, nxt);
            if (!allow_tests && is_test_path(idx->files[nsym->file_id].rel)) continue;
            if (has_to && is_target[nxt] && depth[nxt] < 0) {
                depth[nxt] = d + 1;
                parent[nxt] = cur;
                if (n_found < 4) found_paths[n_found++] = nxt;
                if (qt < max_nodes) queue[qt++] = nxt;
                continue;
            }
            if (depth[nxt] >= 0) continue;
            depth[nxt] = d + 1;
            parent[nxt] = cur;
            if (qt < max_nodes) queue[qt++] = nxt;
            else break;
        }
    }

    if (has_to) {
        if (n_found == 0) {
            sb_printf(&out, "No call path found from '%s' to '%s' within depth %d (%d nodes explored).\n",
                      from, to, max_depth, qt);
        } else {
            sb_printf(&out, "Found %d path(s) from '%s' to '%s' (max depth %d):\n", n_found, from, to, max_depth);
            for (int p = 0; p < n_found; p++) {
                int chain[16], clen = 0;
                int x = found_paths[p];
                while (x >= 0 && clen < 16) {
                    chain[clen++] = x;
                    x = parent[x];
                }
                if (p > 0) sb_putc(&out, '\n');
                sb_printf(&out, "Path %d (%d hop%s):\n", p + 1, clen > 0 ? clen - 1 : 0, (clen - 1 == 1) ? "" : "s");
                for (int i = clen - 1; i >= 0; i--) {
                    int gid = chain[i];
                    const idx_sym *s = sym_at(idx, gid);
                    const idx_file *f = &idx->files[s->file_id];
                    int indent = (clen - 1 - i) * 2;
                    for (int sp = 0; sp < indent; sp++) sb_putc(&out, ' ');
                    if (i < clen - 1) {
                        int prev_gid = chain[i + 1];
                        int cline = find_call_site_line(idx, prev_gid, gid);
                        const idx_file *pf = &idx->files[sym_at(idx, prev_gid)->file_id];
                        sb_printf(&out, "-> ");
                        fmt_sym_label(idx, gid, &out);
                        sb_printf(&out, " (%s:%d, called at %s:%d)\n", f->rel, s->line_start, pf->rel, cline);
                    } else {
                        fmt_sym_label(idx, gid, &out);
                        sb_printf(&out, " (%s:%d)\n", f->rel, s->line_start);
                    }
                }
            }
        }
    } else {
        sb_printf(&out, "Call trace from ");
        fmt_sym_label(idx, start_gid, &out);
        sb_printf(&out, " (%d nodes, max depth %d):\n", qt, max_depth);
        /* Print DFS-ordered indented tree over BFS parent pointers for readable paths */
        int stack_gid[256], stack_par[256], sp = 0;
        stack_gid[sp] = start_gid; stack_par[sp] = -1; sp++;
        while (sp > 0) {
            sp--;
            int gid = stack_gid[sp];
            int pgid = stack_par[sp];
            int d = depth[gid];
            for (int k = 0; k < d * 2; k++) sb_putc(&out, ' ');
            const idx_sym *s = sym_at(idx, gid);
            const idx_file *f = &idx->files[s->file_id];
            if (pgid >= 0) {
                int cline = find_call_site_line(idx, pgid, gid);
                sb_puts(&out, "-> ");
                fmt_sym_label(idx, gid, &out);
                sb_printf(&out, " (%s:%d, @L%d)\n", f->rel, s->line_start, cline);
            } else {
                fmt_sym_label(idx, gid, &out);
                sb_printf(&out, " (%s:%d)\n", f->rel, s->line_start);
            }
            /* Push BFS children in reverse order so first callee prints first */
            int kids[64], nk = 0;
            for (int i = qt - 1; i >= 0; i--) {
                if (parent[queue[i]] == gid && nk < 64) kids[nk++] = queue[i];
            }
            for (int i = 0; i < nk && sp < 256; i++) {
                stack_gid[sp] = kids[i]; stack_par[sp] = gid; sp++;
            }
        }
        if (qt >= max_nodes) sb_printf(&out, "... (capped at %d nodes)\n", max_nodes);
    }

    free(is_target);
    free(queue);
    free(depth);
    free(parent);
    return sb_detach(&out);
}

char *codeindex_impact(codeindex *idx, const char *name, int max_depth, int max_nodes, bool include_tests) {
    sbuf out; sb_init(&out);
    if (!idx) { sb_puts(&out, "error: repository index is not initialized\n"); return sb_detach(&out); }
    ensure_fresh(idx);
    if (!name || !*name) { sb_puts(&out, "error: missing 'name'\n"); return sb_detach(&out); }
    if (max_depth <= 0) max_depth = 4;
    if (max_depth > 10) max_depth = 10;
    if (max_nodes <= 0) max_nodes = 60;
    if (max_nodes > 200) max_nodes = 200;

    int starts[8], ns = resolve_sym_matches(idx, name, NULL, starts, 8);
    if (ns == 0) {
        sb_printf(&out, "Symbol '%s' not found.\n", name);
        return sb_detach(&out);
    }
    int total = idx->n_globs;
    int start_gid = starts[0];
    const idx_sym *root_s = sym_at(idx, start_gid);
    const idx_file *root_f = &idx->files[root_s->file_id];
    bool allow_tests = include_tests || is_test_path(root_f->rel);

    sb_puts(&out, "Impact of ");
    fmt_sym_label(idx, start_gid, &out);
    sb_printf(&out, " [%s] (%s:%d-%d):\n", sym_kind_name(root_s->kind), root_f->rel, root_s->line_start, root_s->line_end);

    /* 1. Transitive caller BFS */
    int *queue = xmalloc(sizeof(int) * (size_t)(max_nodes + 4));
    int *depth = xmalloc(sizeof(int) * (size_t)(total));
    int *via = xmalloc(sizeof(int) * (size_t)(total));
    for (int i = 0; i < total; i++) { depth[i] = -1; via[i] = -1; }

    int qh = 0, qt = 0, hidden_test_callers = 0;
    depth[start_gid] = 0;
    queue[qt++] = start_gid;

    while (qh < qt && qt < max_nodes) {
        int cur = queue[qh++];
        int d = depth[cur];
        if (d >= max_depth) continue;
        const idx_sym *cs = sym_at(idx, cur);
        for (int k = 0; k < cs->n_callers; k++) {
            int caller = cs->callers[k];
            const idx_sym *cls = sym_at(idx, caller);
            if (!allow_tests && is_test_path(idx->files[cls->file_id].rel)) {
                if (d == 0 && depth[caller] == -1) { depth[caller] = -2; hidden_test_callers++; }
                continue;
            }
            if (depth[caller] >= 0) continue;
            depth[caller] = d + 1;
            via[caller] = cur;
            if (qt < max_nodes) queue[qt++] = caller;
            else break;
        }
        /* Also walk non-call callback / function-pointer refs from callable symbols */
        for (int r = 0; r < cs->n_refs && qt < max_nodes; r++) {
            if (cs->refs[r].kind & (CI_REF_INHERIT | CI_REF_CALL)) continue;
            int caller = cs->refs[r].caller_sym;
            if (caller < 0) continue;
            const idx_sym *cls = sym_at(idx, caller);
            if (!is_callable_kind(cls->kind)) continue;
            if (!allow_tests && is_test_path(idx->files[cls->file_id].rel)) {
                if (d == 0 && depth[caller] == -1) { depth[caller] = -2; hidden_test_callers++; }
                continue;
            }
            if (depth[caller] >= 0) continue;
            depth[caller] = d + 1;
            via[caller] = cur;
            queue[qt++] = caller;
        }
    }

    int n_callers_total = qt - 1;
    if (n_callers_total == 0) {
        sb_printf(&out, "callers: (none%s)\n", hidden_test_callers > 0 ? " in production" : "");
    } else {
        for (int d = 1; d <= max_depth; d++) {
            int count_d = 0;
            for (int i = 1; i < qt; i++) if (depth[queue[i]] == d) count_d++;
            if (count_d == 0) break;
            sb_printf(&out, "depth %d (%d):\n", d, count_d);
            for (int i = 1; i < qt; i++) {
                int gid = queue[i];
                if (depth[gid] != d) continue;
                const idx_sym *s = sym_at(idx, gid);
                const idx_file *f = &idx->files[s->file_id];
                bool is_fb = false;
                int cline = find_call_site_line_ex(idx, gid, via[gid], true, &is_fb);
                sb_puts(&out, "  ");
                fmt_sym_label(idx, gid, &out);
                sb_printf(&out, is_fb ? " (%s:def L%d)" : " (%s:%d)", f->rel, cline);
                if (d > 1) {
                    sb_puts(&out, " -> ");
                    fmt_sym_label(idx, via[gid], &out);
                }
                sb_putc(&out, '\n');
            }
        }
        if (qt >= max_nodes) sb_printf(&out, "  ... (capped at %d nodes)\n", max_nodes);
    }
    if (hidden_test_callers > 0)
        sb_printf(&out, "(%d direct test caller%s omitted; pass include_tests=true to expand)\n",
                  hidden_test_callers, hidden_test_callers == 1 ? "" : "s");

    /* Inheritance / trait implementors */
    int inh_em = 0;
    for (int r = 0; r < root_s->n_refs; r++) {
        if (!(root_s->refs[r].kind & CI_REF_INHERIT)) continue;
        const char *rrel = idx->files[root_s->refs[r].file_id].rel;
        if (!allow_tests && is_test_path(rrel)) continue;
        if (inh_em == 0) sb_puts(&out, "subtypes/impls:\n");
        if (inh_em < 12) {
            int cgid = root_s->refs[r].caller_sym;
            if (cgid >= 0) {
                sb_puts(&out, "  ");
                fmt_sym_label(idx, cgid, &out);
                sb_printf(&out, " (%s:%d)\n", rrel, root_s->refs[r].line);
            } else {
                sb_printf(&out, "  %s:%d\n", rrel, root_s->refs[r].line);
            }
        }
        inh_em++;
    }
    if (inh_em > 12) sb_printf(&out, "  ... (+%d more)\n", inh_em - 12);

    /* 2. Transitive file-level reverse dependencies (rdeps) + caller files + sibling C/C++ header rdeps */
    int nf = idx->n_files;
    int *fdist = xmalloc(sizeof(int) * (size_t)(nf > 0 ? nf : 1));
    int *fqueue = xmalloc(sizeof(int) * (size_t)(nf > 0 ? nf : 1));
    for (int i = 0; i < nf; i++) fdist[i] = -1;
    int fqh = 0, fqt = 0;
    fdist[root_s->file_id] = 0;
    fqueue[fqt++] = root_s->file_id;
    if (root_f->lang == LANG_C && !is_header_file(root_f->rel)) {
        char rstem[512];
        snprintf(rstem, sizeof rstem, "%s", root_f->rel);
        strip_code_ext(rstem);
        for (int fi = 0; fi < nf; fi++) {
            if (fdist[fi] >= 0 || !is_header_file(idx->files[fi].rel)) continue;
            char cstem[512];
            snprintf(cstem, sizeof cstem, "%s", idx->files[fi].rel);
            strip_code_ext(cstem);
            if (!strcmp(rstem, cstem)) {
                fdist[fi] = 0;
                fqueue[fqt++] = fi;
            }
        }
    }
    while (fqh < fqt) {
        int cur = fqueue[fqh++];
        if (fdist[cur] >= max_depth) continue;
        const idx_file *cf = &idx->files[cur];
        for (int k = 0; k < cf->n_rdeps; k++) {
            int rf = cf->rdeps[k];
            if (fdist[rf] >= 0) continue;
            fdist[rf] = fdist[cur] + 1;
            fqueue[fqt++] = rf;
        }
    }
    unsigned char *prod_seen = calloc((size_t)(nf > 0 ? nf : 1), 1);
    unsigned char *test_seen = calloc((size_t)(nf > 0 ? nf : 1), 1);
    if (!prod_seen || !test_seen) { fprintf(stderr, "codeindex: out of memory\n"); abort(); }
    int n_prod_f = 0, n_test_f = 0;
    for (int i = 0; i < fqt; i++) {
        int rf = fqueue[i];
        if (rf == root_s->file_id) continue;
        if (is_test_path(idx->files[rf].rel)) {
            if (!test_seen[rf]) { test_seen[rf] = 1; n_test_f++; }
        } else if (fdist[rf] > 0) {
            if (!prod_seen[rf]) { prod_seen[rf] = 1; n_prod_f++; }
        }
    }
    /* Also include files of callers and test files referencing any symbol in the impact BFS */
    for (int qi = 0; qi < qt; qi++) {
        const idx_sym *qs = sym_at(idx, queue[qi]);
        int qf = qs->file_id;
        if (qf != root_s->file_id) {
            if (is_test_path(idx->files[qf].rel)) {
                if (!test_seen[qf]) { test_seen[qf] = 1; n_test_f++; }
            } else if (!prod_seen[qf]) {
                prod_seen[qf] = 1; n_prod_f++;
            }
        }
        for (int r = 0; r < qs->n_refs; r++) {
            int rf = qs->refs[r].file_id;
            if (is_test_path(idx->files[rf].rel) && !test_seen[rf]) { test_seen[rf] = 1; n_test_f++; }
        }
    }

    sb_printf(&out, "affected files (%d prod):", n_prod_f);
    if (n_prod_f == 0) {
        sb_puts(&out, " (none via imports)\n");
    } else {
        int em = 0;
        for (int fi = 0; fi < nf && em < 16; fi++) {
            if (!prod_seen[fi]) continue;
            sb_printf(&out, "%s%s", em ? ", " : " ", idx->files[fi].rel);
            em++;
        }
        if (n_prod_f > em) sb_printf(&out, " (+%d more)", n_prod_f - em);
        sb_putc(&out, '\n');
    }
    sb_printf(&out, "affected tests (%d):", n_test_f);
    if (n_test_f == 0) {
        sb_puts(&out, " (none detected)\n");
    } else {
        int em = 0;
        for (int fi = 0; fi < nf && em < 16; fi++) {
            if (!test_seen[fi]) continue;
            sb_printf(&out, "%s%s", em ? ", " : " ", idx->files[fi].rel);
            em++;
        }
        if (n_test_f > em) sb_printf(&out, " (+%d more)", n_test_f - em);
        sb_putc(&out, '\n');
    }

    free(prod_seen);
    free(test_seen);
    free(fdist);
    free(fqueue);
    free(queue);
    free(depth);
    free(via);
    return sb_detach(&out);
}

char *codeindex_enclosing(codeindex *idx, const char *path, int line) {
    if (!idx || !path || !*path || line <= 0) return NULL;
    ensure_fresh(idx);
    char rel[512]; norm_rel_arg(path, rel, sizeof rel);
    int fi = file_find(idx, rel);
    if (fi < 0) return NULL;
    const idx_sym *s = find_enclosing_sym(&idx->files[fi], line);
    if (!s) return NULL;
    sbuf out; sb_init(&out);
    sb_printf(&out, "[%s %s%s%s L%d-%d]\n%s\n",
              sym_kind_name(s->kind), s->parent ? s->parent : "", s->parent ? "." : "",
              s->name, s->line_start, s->line_end, s->sig ? s->sig : s->name);
    return sb_detach(&out);
}

char *codeindex_symbol_at(codeindex *idx, const char *path, int line) {
    if (!idx || !path || !*path || line <= 0) return NULL;
    ensure_fresh(idx);
    char rel[512]; norm_rel_arg(path, rel, sizeof rel);
    int fi = file_find(idx, rel);
    if (fi < 0) return NULL;
    const idx_file *f = &idx->files[fi];
    const idx_sym *s = find_enclosing_sym(f, line);
    if (!s) return NULL;
    sbuf out; sb_init(&out);
    bool s_is_test = is_test_path(f->rel);
    sb_printf(&out, "%s%s%s [%s] %s:%d-%d\n",
              s->parent ? s->parent : "", s->parent ? "." : "", s->name,
              sym_kind_name(s->kind), f->rel, s->line_start, s->line_end);
    sb_printf(&out, "signature: %s\n", s->sig ? s->sig : s->name);
    if (s->doc) sb_printf(&out, "doc: %s\n", s->doc);
    file_buf_cache fc; memset(&fc, 0, sizeof fc);
    emit_sym_refs_block(idx, s, s_is_test, 0, out.len + 4096, &fc, &out);
    fcache_free(&fc);
    return sb_detach(&out);
}

char *codeindex_outline(codeindex *idx, const char *path, int max_lines) {
    sbuf out; sb_init(&out);
    outline_to_sb(idx, path, max_lines, &out);
    return sb_detach(&out);
}

char *codeindex_search(codeindex *idx, const char *query, const char *kind, const char *path_prefix, int limit) {
    sbuf out; sb_init(&out);
    search_to_sb(idx, query, kind, path_prefix, limit, &out);
    return sb_detach(&out);
}

char *codeindex_symbol_ex(codeindex *idx, const char *name, const char *file_hint, bool include_body, bool include_refs, int call_context) {
    sbuf out; sb_init(&out);
    symbol_to_sb(idx, name, file_hint, include_body, include_refs, call_context, &out);
    return sb_detach(&out);
}

char *codeindex_symbol(codeindex *idx, const char *name, const char *file_hint, bool include_body, bool include_refs) {
    return codeindex_symbol_ex(idx, name, file_hint, include_body, include_refs, 0);
}

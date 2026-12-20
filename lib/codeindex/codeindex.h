/* codeindex — standalone pure-C11 semantic repository indexing library.
 * Note: not thread-safe (internal single-file scan cache and sort state use globals).
 *
 * Pure C11 with zero external dependencies beyond libc, POSIX, and -lm.
 * Provides .gitignore-aware workspace walking, comment/string-stripped structural
 * symbol extraction (C/C++, Python, JS/TS, Rust, Go, Java/C#/Kotlin/Swift, Shell,
 * Makefile, Markdown), cross-file call/reference graph with PageRank centrality,
 * identifier-split BM25 search, compact centrality-ranked Repo Maps, atomic local
 * binary caching, and optional pluggable dense vector embeddings fused via RRF.
 *
 * Copyright 2026 The Corbie Nest authors, Olav Gjerde.
 * Licensed under the Apache License, Version 2.0.
 */
#ifndef CODEINDEX_H
#define CODEINDEX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct codeindex codeindex;

typedef enum {
    CI_SYM_FUNC = 0,
    CI_SYM_METHOD,
    CI_SYM_TYPE,
    CI_SYM_ENUM,
    CI_SYM_MACRO,
    CI_SYM_VAR,
    CI_SYM_SECTION,
    CI_SYM_KIND_COUNT
} ci_sym_kind;

/* Cross-reference edge kind bitmask */
#define CI_REF_CALL    (1u << 0)
#define CI_REF_TYPE    (1u << 1)
#define CI_REF_INHERIT (1u << 2)
#define CI_REF_OTHER   (1u << 3)

/* Optional dense-embedding callback for hybrid BM25 + vector search (Reciprocal Rank Fusion).
 * Embed `n` UTF-8 strings in `inputs` with `model`.
 * On success: allocate `*vecs_out` with malloc() containing `n * (*dim_out)` L2-normalized floats,
 * set `*dim_out` (> 0), and return 0.
 * On failure: write a human-readable message into `err` (`err_n` bytes) and return non-zero. */
typedef int (*ci_embed_fn)(const char *model,
                           const char *const *inputs, int n,
                           float **vecs_out, int *dim_out,
                           char *err, size_t err_n,
                           void *userdata);

typedef struct {
    const char *cache_dir;    /* directory for <hash>.idx / <hash>.emb; NULL = $XDG_CACHE_HOME/codeindex or ~/.cache/codeindex */
    const char *embed_model;  /* active embedding model name (optional; NULL = BM25 + graph only) */
    ci_embed_fn embed_fn;     /* optional embedding callback for hybrid search */
    void       *embed_ud;     /* opaque pointer passed to embed_fn */
} ci_options;

typedef struct {
    int       files;
    int       symbols;
    int       edges;
    int       terms;
    double    build_ms;
    long long cache_bytes;
    char      cache_path[1200];
    int       embed_count;    /* symbols with loaded embeddings */
    int       embed_dim;      /* vector dimension (0 = none) */
    long long embed_bytes;    /* .emb cache size on disk */
    char      embed_model[128];
} ci_stats;

/* Lifecycle */
codeindex *codeindex_open(const char *root, const ci_options *opts);   /* opts may be NULL */
void       codeindex_free(codeindex *idx);
void       codeindex_set_embed(codeindex *idx, const char *model, ci_embed_fn fn, void *ud);
int        codeindex_refresh(codeindex *idx, bool force);              /* scans changed/dirty files; returns files re-scanned, or -1 */
int        codeindex_refresh_file(codeindex *idx, const char *rel);    /* incremental single-file refresh; 1=rescanned, 0=unchanged, -1=err */
void       codeindex_mark_dirty(codeindex *idx, const char *path);
void       codeindex_clear_cache(const char *root, const char *cache_dir);

/* Queries (all returned strings are malloc'd; caller frees with free()) */
char      *codeindex_map(codeindex *idx, const char *subpath, size_t byte_budget);
char      *codeindex_outline(codeindex *idx, const char *path, int max_lines);
char      *codeindex_search(codeindex *idx, const char *query, const char *kind, const char *path_prefix, int limit);
char      *codeindex_symbol(codeindex *idx, const char *name, const char *file_hint, bool include_body, bool include_refs);
char      *codeindex_symbol_ex(codeindex *idx, const char *name, const char *file_hint, bool include_body, bool include_refs, int call_context);
char      *codeindex_deps(codeindex *idx, const char *path, const char *dir); /* dir: "deps" | "rdeps" | "both" (NULL="both") */
char      *codeindex_trace(codeindex *idx, const char *from, const char *to, int max_depth, int max_nodes, bool include_tests);
char      *codeindex_impact(codeindex *idx, const char *name, int max_depth, int max_nodes, bool include_tests);
char      *codeindex_enclosing(codeindex *idx, const char *path, int line);
char      *codeindex_symbol_at(codeindex *idx, const char *path, int line);
void       codeindex_stats(const codeindex *idx, ci_stats *st);

/* Optional Phase 2 dense embeddings */
int        codeindex_embed_sync(codeindex *idx, const char *model, int *embedded_new, int *reused, char *err, size_t err_n);
void       codeindex_embed_clear(codeindex *idx);

/* Pure helpers */
const char *ci_sym_kind_name(ci_sym_kind k);
int         ci_sym_kind_parse(const char *s);                          /* -1 if unknown */
int         ci_tokenize_code(const char *text, size_t len, char **out, int max); /* caller frees each */
bool        ci_gitignore_match(const char *rules, const char *rel_path, bool is_dir);
char       *ci_scan_summary(const char *rel_path, const char *src, size_t len, int *count_out);
/* Fast single-file structural helpers (zero upfront repo walk, <1 ms per file):
 * - ci_file_outline: compact symbol outline of one file buffer (returns NULL if <3 symbols or unsupported lang)
 * - ci_read_symbols: slice requested comma-separated symbols (supports Parent.name) from one file buffer
 *   (when 3+ symbols are requested, each body is capped at 55 lines / 2560 bytes)
 * - ci_annotate_grep: annotate `path:line:text` (or single-file `line:text`) grep lines with `[enclosing_sym Lstart-Lend]` */
char       *ci_file_outline(const char *rel_path, const char *src, size_t len, int max_syms, int *sym_count_out);
char       *ci_read_symbols(const char *rel_path, const char *src, size_t len, const char *symbols_csv, int ctx_lines, size_t max_bytes);
char       *ci_annotate_grep(const char *grep_out, size_t len, const char *single_file_path, size_t max_bytes);
int         ci_rrf_merge(const int *bm25_ids, int n_bm25, const int *vec_ids, int n_vec,
                         int k_rrf, int *out_ids, float *out_scores, int max_out);

#ifdef __cplusplus
}
#endif

#endif /* CODEINDEX_H */

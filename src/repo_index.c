/* Thin CorbieNest adapter over the standalone lib/codeindex C11 library.
 * Wires CorbieNest's config_dir() cache location, g_cfg.index_embed setting,
 * and Ollama/provider embedding callbacks into codeindex.h. */
#define _GNU_SOURCE
#include "common.h"
#include "../lib/codeindex/codeindex.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct repo_index {
    codeindex *ci;
};

static bool corbie_cache_dir(char *out, size_t n) {
    int k = snprintf(out, n, "%s/index", config_dir());
    return k > 0 && (size_t)k < n;
}

static int corbie_embed_cb(const char *model, const char *const *inputs, int n,
                           float **vecs_out, int *dim_out, char *err, size_t err_n, void *ud) {
    (void)ud;
    if (provider_find(model, NULL))
        return provider_embed(model, inputs, n, vecs_out, dim_out, err, err_n);
    return ollama_embed(model, inputs, n, vecs_out, dim_out, err, err_n);
}

static void sync_embed_cfg(repo_index *idx) {
    if (!idx || !idx->ci) return;
    codeindex_set_embed(idx->ci, g_cfg.index_embed, corbie_embed_cb, NULL);
}

repo_index *repo_index_open(const char *root) {
    char cdir[1100];
    if (!corbie_cache_dir(cdir, sizeof cdir)) return NULL;
    ci_options opts = {
        .cache_dir = cdir,
        .embed_model = g_cfg.index_embed,
        .embed_fn = corbie_embed_cb,
        .embed_ud = NULL,
    };
    codeindex *ci = codeindex_open(root, &opts);
    if (!ci) return NULL;
    repo_index *r = xmalloc(sizeof *r);
    r->ci = ci;
    return r;
}

void repo_index_free(repo_index *idx) {
    if (!idx) return;
    codeindex_free(idx->ci);
    free(idx);
}

int repo_index_refresh(repo_index *idx, bool force) {
    return idx ? codeindex_refresh(idx->ci, force) : -1;
}

int repo_index_refresh_file(repo_index *idx, const char *rel) {
    return idx ? codeindex_refresh_file(idx->ci, rel) : -1;
}

void repo_index_mark_dirty(repo_index *idx, const char *path) {
    if (idx) codeindex_mark_dirty(idx->ci, path);
}

void repo_index_clear_cache(const char *root) {
    char cdir[1100];
    if (!corbie_cache_dir(cdir, sizeof cdir)) return;
    codeindex_clear_cache(root, cdir);
}

char *repo_index_map(repo_index *idx, const char *subpath, size_t byte_budget) {
    return idx ? codeindex_map(idx->ci, subpath, byte_budget) : NULL;
}

void repo_index_outline(repo_index *idx, const char *path, int max_lines, sbuf *out) {
    if (!idx) { sb_puts(out, "error: repository index is not initialized"); return; }
    char *s = codeindex_outline(idx->ci, path, max_lines);
    if (s) { sb_puts(out, s); free(s); }
}

void repo_index_search(repo_index *idx, const char *query, const char *kind, const char *path_prefix, int limit, sbuf *out) {
    if (!idx) { sb_puts(out, "error: repository index is not initialized"); return; }
    sync_embed_cfg(idx);
    char *s = codeindex_search(idx->ci, query, kind, path_prefix, limit);
    if (s) { sb_puts(out, s); free(s); }
}

void repo_index_symbol_ex(repo_index *idx, const char *name, const char *file_hint, bool include_body, bool include_refs, int call_context, sbuf *out) {
    if (!idx) { sb_puts(out, "error: repository index is not initialized"); return; }
    char *s = codeindex_symbol_ex(idx->ci, name, file_hint, include_body, include_refs, call_context);
    if (s) { sb_puts(out, s); free(s); }
}

void repo_index_symbol(repo_index *idx, const char *name, const char *file_hint, bool include_body, bool include_refs, sbuf *out) {
    repo_index_symbol_ex(idx, name, file_hint, include_body, include_refs, 0, out);
}

void repo_index_deps(repo_index *idx, const char *path, const char *dir, sbuf *out) {
    if (!idx) { sb_puts(out, "error: repository index is not initialized"); return; }
    char *s = codeindex_deps(idx->ci, path, dir);
    if (s) { sb_puts(out, s); free(s); }
}

void repo_index_trace(repo_index *idx, const char *from, const char *to, int max_depth, int max_nodes, bool include_tests, sbuf *out) {
    if (!idx) { sb_puts(out, "error: repository index is not initialized"); return; }
    char *s = codeindex_trace(idx->ci, from, to, max_depth, max_nodes, include_tests);
    if (s) { sb_puts(out, s); free(s); }
}

void repo_index_impact(repo_index *idx, const char *name, int max_depth, int max_nodes, bool include_tests, sbuf *out) {
    if (!idx) { sb_puts(out, "error: repository index is not initialized"); return; }
    char *s = codeindex_impact(idx->ci, name, max_depth, max_nodes, include_tests);
    if (s) { sb_puts(out, s); free(s); }
}

void repo_index_enclosing(repo_index *idx, const char *path, int line, sbuf *out) {
    if (!idx) return;
    char *s = codeindex_enclosing(idx->ci, path, line);
    if (s) { sb_puts(out, s); free(s); }
}

void repo_index_symbol_at(repo_index *idx, const char *path, int line, sbuf *out) {
    if (!idx) return;
    char *s = codeindex_symbol_at(idx->ci, path, line);
    if (s) { sb_puts(out, s); free(s); }
}

void repo_index_stats(const repo_index *idx, idx_stats *st) {
    if (!st) return;
    memset(st, 0, sizeof *st);
    if (!idx) return;
    ci_stats cs;
    codeindex_stats(idx->ci, &cs);
    st->files = cs.files;
    st->symbols = cs.symbols;
    st->edges = cs.edges;
    st->terms = cs.terms;
    st->build_ms = cs.build_ms;
    st->cache_bytes = cs.cache_bytes;
    snprintf(st->cache_path, sizeof st->cache_path, "%s", cs.cache_path);
    st->embed_count = cs.embed_count;
    st->embed_dim = cs.embed_dim;
    st->embed_bytes = cs.embed_bytes;
    snprintf(st->embed_model, sizeof st->embed_model, "%s", cs.embed_model);
}

int repo_index_embed_sync(repo_index *idx, const char *model, int *embedded_new, int *reused, char *err, size_t err_n) {
    if (!idx) { if (err_n) snprintf(err, err_n, "missing index"); return -1; }
    codeindex_set_embed(idx->ci, model, corbie_embed_cb, NULL);
    return codeindex_embed_sync(idx->ci, model, embedded_new, reused, err, err_n);
}

void repo_index_embed_clear(repo_index *idx) {
    if (idx) codeindex_embed_clear(idx->ci);
}

/* Pure test helpers forwarded to lib/codeindex */
int         idx_tokenize_code(const char *text, size_t len, char **out, int max) { return ci_tokenize_code(text, len, out, max); }
bool        idx_gitignore_match(const char *rules, const char *rel_path, bool is_dir) { return ci_gitignore_match(rules, rel_path, is_dir); }

int idx_scan_summary(const char *rel_path, const char *src, size_t len, sbuf *out) {
    int count = 0;
    char *s = ci_scan_summary(rel_path, src, len, &count);
    if (s) { sb_puts(out, s); free(s); }
    return count;
}

char *idx_file_outline(const char *rel_path, const char *src, size_t len, int max_syms, int *sym_count_out) {
    return ci_file_outline(rel_path, src, len, max_syms, sym_count_out);
}

char *idx_read_symbols(const char *rel_path, const char *src, size_t len, const char *symbols_csv, int ctx_lines, size_t max_bytes) {
    return ci_read_symbols(rel_path, src, len, symbols_csv, ctx_lines, max_bytes);
}

char *idx_annotate_grep(const char *grep_out, size_t len, const char *single_file_path, size_t max_bytes) {
    return ci_annotate_grep(grep_out, len, single_file_path, max_bytes);
}

int idx_rrf_merge(const int *bm25_ids, int n_bm25, const int *vec_ids, int n_vec, int k_rrf, int *out_ids, float *out_scores, int max_out) {
    return ci_rrf_merge(bm25_ids, n_bm25, vec_ids, n_vec, k_rrf, out_ids, out_scores, max_out);
}

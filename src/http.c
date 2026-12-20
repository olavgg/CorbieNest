/* HTTP client over libcurl: plain http:// for Ollama, https:// for the hosted model APIs the
 * advisor may consult (and an Ollama behind TLS). Streamed line delivery, an interrupt fd
 * (Esc/Ctrl-C) watched while waiting, an idle callback that keeps the spinner alive, and a
 * timeout on *silence* rather than on the whole request: a model may think for many minutes, but
 * a server that has sent nothing at all for ten is gone. */
#define _GNU_SOURCE
#include "common.h"
#include <curl/curl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define HTTP_DEFAULT_IDLE_MS (600 * 1000)
#define HTTP_MAX_BODY (64u * 1024u * 1024u)

int http_interrupt_fd = -1;
int http_idle_timeout_ms = HTTP_DEFAULT_IDLE_MS;
int (*http_interrupt_check)(void) = NULL;
http_idle_cb http_idle = NULL;
void *http_idle_ud = NULL;
const char *const *http_headers = NULL;

typedef struct {
    http_line_cb cb;
    void *ud;
    sbuf *out;
    sbuf linebuf;
    int abort;
    int too_big;
} body_sink;

static void sink_deliver(body_sink *s, const char *p, size_t n) {
    if (s->abort) return;
    if (!s->cb) {
        if (s->out) {
            if (n > HTTP_MAX_BODY || s->out->len > HTTP_MAX_BODY - n) { s->too_big = 1; s->abort = 1; return; }
            sb_append(s->out, p, n);
        }
        return;
    }
    for (size_t i = 0; i < n; i++) {
        if (p[i] == '\n') {
            if (s->cb(s->linebuf.data ? s->linebuf.data : "", s->linebuf.len, s->ud)) { s->abort = 1; return; }
            sb_clear(&s->linebuf);
        } else {
            if (s->linebuf.len >= HTTP_MAX_BODY) { s->too_big = 1; s->abort = 1; return; }
            sb_putc(&s->linebuf, p[i]);
        }
    }
}
static void sink_finish(body_sink *s) {
    if (!s->abort && s->cb && s->linebuf.len) {
        if (s->cb(s->linebuf.data, s->linebuf.len, s->ud)) s->abort = 1;
        sb_clear(&s->linebuf);
    }
}

/* base + path as one URL. The base is what the user gave as the host, so it may lack the scheme
 * ("localhost:11434", "0.0.0.0") and, the way OLLAMA_HOST is written, the port: plain http
 * without one means Ollama's 11434, not 80. An https base keeps its own default (443). A base
 * path ("https://api.x.ai/v1") stays in front of `path`.
 *
 * No scheme is ever written in. A host without one goes to libcurl as it is, and libcurl's
 * default is http — Ollama's API is plain HTTP, it has no TLS of its own, and that is what
 * OLLAMA_HOST=gpu-box means to every other Ollama client. (libcurl takes a first label of
 * ftp., dict., ldap., imap., pop3. or smtp. for that protocol instead, which is refused here:
 * only http and https are allowed.) https is used whenever the host says so; the banner says
 * when the conversation goes to another machine unencrypted, and a hosted API's key is not sent
 * that way at all (provider.c). */
char *http_url(const char *base, const char *path) {
    if (!base) base = "";
    while (*base == ' ') base++;
    const char *sep = strstr(base, "://");
    const char *auth = sep ? sep + 3 : base;
    size_t auth_len = strcspn(auth, "/?#");
    const char *rest = auth + auth_len;
    size_t rest_len = strlen(rest);
    while (rest_len && rest[rest_len - 1] == '/') rest_len--;
    bool has_port = auth[0] == '['
        ? (memchr(auth, ']', auth_len) && ((const char *)memchr(auth, ']', auth_len))[1] == ':')
        : memchr(auth, ':', auth_len) != NULL;
    bool ollama = !sep || (sep - base == 4 && !strncasecmp(base, "http", 4));   /* plain http, said or not */
    sbuf u; sb_init(&u);
    if (sep) sb_append(&u, base, (size_t)(auth - base));   /* the scheme as the user wrote it */
    if (auth_len == 0 || auth[0] == ':') sb_puts(&u, "127.0.0.1");   /* ":11434" = this machine */
    sb_append(&u, auth, auth_len);
    if (ollama && !has_port) sb_puts(&u, ":11434");
    sb_append(&u, rest, rest_len);
    if (path && *path && *path != '/') sb_putc(&u, '/');
    if (path) sb_puts(&u, path);
    return sb_detach(&u);
}

static long long now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

typedef struct {
    body_sink sink;
    long long last_rx;   /* when the server last sent anything: headers count */
    ratelimit_info rl;   /* the response's rate-limit headers */
} xfer;

static size_t on_body(char *p, size_t size, size_t n, void *ud) {
    xfer *x = ud;
    if (size && n > SIZE_MAX / size) return 0;
    size_t len = size * n;
    x->last_rx = now_ms();
    sink_deliver(&x->sink, p, len);
    return x->sink.abort ? 0 : len;   /* anything but len: libcurl stops the transfer */
}
static size_t on_header(char *p, size_t size, size_t n, void *ud) {
    xfer *x = ud; x->last_rx = now_ms();
    ratelimit_header(&x->rl, p, size * n);
    return size * n;
}

static bool curl_ready(void) {
    static int state = 0;   /* 0 not yet, 1 ok, -1 failed */
    if (!state) state = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK ? 1 : -1;
    return state > 0;
}

static bool header_has_crlf(const char *s) {
    return s && (strchr(s, '\r') || strchr(s, '\n'));
}

static bool slist_push(struct curl_slist **list, const char *hdr) {
    struct curl_slist *n = curl_slist_append(*list, hdr);
    if (!n) return false;
    *list = n;
    return true;
}

static void curl_err_fmt(CURLcode cc, long code, const char *errbuf, char *out, size_t n) {
    const char *why = (errbuf && errbuf[0]) ? errbuf : curl_easy_strerror(cc);
    if (cc == CURLE_GOT_NOTHING) snprintf(out, n, "empty response from server");
    else if (cc == CURLE_COULDNT_CONNECT || cc == CURLE_COULDNT_RESOLVE_HOST || cc == CURLE_COULDNT_RESOLVE_PROXY || (cc == CURLE_OPERATION_TIMEDOUT && !code))
        snprintf(out, n, "%s%s", strcasestr(why, "connect") ? "" : "cannot connect: ", why);
    else if (cc == CURLE_PEER_FAILED_VERIFICATION || cc == CURLE_SSL_CONNECT_ERROR || cc == CURLE_SSL_CACERT_BADFILE || cc == CURLE_SSL_CERTPROBLEM)
        snprintf(out, n, "TLS: %s", why);
    else snprintf(out, n, "%s", why);
}

/* What every request sets on its handle, whoever runs it: the URL, the headers (returned, to be
 * freed when the transfer is over), the protocols, the proxy and CA rules, the body. It reads the
 * environment, so it is called on the main thread — also for a request a thread then performs.
 * Returns false on invalid headers (CRLF) or OOM, with errbuf filled. */
static bool easy_setup(CURL *h, const char *url, const char *method, const char *body, size_t body_len, bool gzipped,
                       const char *const *extra, char *errbuf, struct curl_slist **hdrs_out) {
    *hdrs_out = NULL;
    struct curl_slist *hdrs = NULL;
    if (!slist_push(&hdrs, "Accept: application/json") ||
        (body && !slist_push(&hdrs, "Content-Type: application/json")) ||
        (body && gzipped && !slist_push(&hdrs, "Content-Encoding: gzip")) ||
        !slist_push(&hdrs, "Expect:") ||
        /* a server that serves one connection at a time (a test's) is not held up; over TLS the
         * connection may be HTTP/2, where the header is not allowed (FORBID_REUSE closes it anyway) */
        (strncasecmp(url, "https://", 8) && !slist_push(&hdrs, "Connection: close"))) {
        curl_slist_free_all(hdrs);
        snprintf(errbuf, CURL_ERROR_SIZE, "out of memory building HTTP headers");
        return false;
    }
    for (const char *const *e = extra; e && *e; e++) {
        if (header_has_crlf(*e)) {
            curl_slist_free_all(hdrs);
            snprintf(errbuf, CURL_ERROR_SIZE, "refused HTTP header containing CR/LF");
            return false;
        }
        if (!slist_push(&hdrs, *e)) {
            curl_slist_free_all(hdrs);
            snprintf(errbuf, CURL_ERROR_SIZE, "out of memory building HTTP headers");
            return false;
        }
    }

    char ua[64]; snprintf(ua, sizeof ua, "corbienest/%s", CORBIE_VERSION);
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_USERAGENT, ua);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(h, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_FORBID_REUSE, 1L);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
    curl_easy_setopt(h, CURLOPT_TCP_KEEPALIVE, 1L);          /* a long silent wait (an answer that is not streamed) through a NAT */
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(h, CURLOPT_PROTOCOLS_STR, "http,https");
#else
    curl_easy_setopt(h, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
    /* the proxy variables are honoured, but never for this machine: a local Ollama is not
     * something to send through a corporate proxy (built dynamically so long NO_PROXY cannot drop localhost) */
    const char *np = getenv("no_proxy"); if (!np || !*np) np = getenv("NO_PROXY");
    sbuf noproxy; sb_init(&noproxy);
    if (np && *np) { sb_puts(&noproxy, np); sb_putc(&noproxy, ','); }
    sb_puts(&noproxy, "localhost,127.0.0.1,::1");
    curl_easy_setopt(h, CURLOPT_NOPROXY, noproxy.data);
    sb_free(&noproxy);
    /* where the trusted certificates are, the way the curl program is told (a private CA, a test's own) */
    const char *ca = getenv("CURL_CA_BUNDLE"); if (!ca || !*ca) ca = getenv("SSL_CERT_FILE");
    if (ca && *ca) curl_easy_setopt(h, CURLOPT_CAINFO, ca);
    if (body || !strcmp(method, "POST")) {
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, body ? body : "");
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)(body ? body_len : 0));
    }
    if (strcmp(method, "GET") && strcmp(method, "POST")) curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, method);
    else if (!strcmp(method, "GET") && !body) curl_easy_setopt(h, CURLOPT_HTTPGET, 1L);

    *hdrs_out = hdrs;
    return true;
}

/* The settings of a request are globals (http_headers, http_idle, …), so one must not be started
 * from inside another — which code that runs in the poll of a live request can only know by asking. */
static int g_http_depth = 0;
bool http_busy(void) { return g_http_depth > 0; }
void http_busy_hold(bool on) { g_http_depth += on ? 1 : -1; }

int http_request_opts(const char *base_url, const char *method, const char *path,
                      const char *body, sbuf *out, http_line_cb line_cb, void *ud,
                      const http_opts *opts, http_result *res) {
    return http_request_bytes_opts(base_url, method, path, body, body ? strlen(body) : 0, false, out, line_cb, ud, opts, res);
}

int http_request_bytes_opts(const char *base_url, const char *method, const char *path,
                            const char *body, size_t body_len, bool gzipped, sbuf *out,
                            http_line_cb line_cb, void *ud, const http_opts *opts,
                            http_result *res) {
    memset(res, 0, sizeof *res);
    if (!curl_ready()) { snprintf(res->err, sizeof res->err, "libcurl could not be initialised"); return -1; }
    http_opts def = { .interrupt_fd = -1, .idle_timeout_ms = HTTP_DEFAULT_IDLE_MS };
    const http_opts *o = opts ? opts : &def;
    int int_fd = o->interrupt_fd;
    int idle_ms = o->idle_timeout_ms > 0 ? o->idle_timeout_ms : HTTP_DEFAULT_IDLE_MS;
    int (*int_check)(void) = o->interrupt_check;
    http_idle_cb idle_fn = o->idle;
    void *idle_ud = o->idle_ud;

    CURL *h = curl_easy_init();
    CURLM *m = curl_multi_init();
    if (!h || !m) { if (h) curl_easy_cleanup(h); if (m) curl_multi_cleanup(m); snprintf(res->err, sizeof res->err, "libcurl could not be initialised"); return -1; }
    char *url = http_url(base_url, path);
    char errbuf[CURL_ERROR_SIZE] = "";
    g_http_depth++;
    xfer x; memset(&x, 0, sizeof x);
    x.sink.cb = line_cb; x.sink.ud = ud; x.sink.out = out; sb_init(&x.sink.linebuf);

    struct curl_slist *hdrs = NULL;
    if (!easy_setup(h, url, method, body, body_len, gzipped, o->headers, errbuf, &hdrs)) {
        snprintf(res->err, sizeof res->err, "%s", errbuf);
        curl_easy_cleanup(h); curl_multi_cleanup(m);
        free(url); sb_free(&x.sink.linebuf);
        g_http_depth--;
        return -1;
    }
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &x);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, on_header);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, &x);

    curl_multi_add_handle(m, h);
    long long t0 = now_ms(), last_tick = t0;
    x.last_rx = t0;
    bool interrupted = false, silent = false;
    int running = 1, rv = 0;
    CURLcode cc = CURLE_OK;
    while (running) {
        CURLMcode mc = curl_multi_perform(m, &running);
        if (mc != CURLM_OK) { snprintf(res->err, sizeof res->err, "libcurl: %s", curl_multi_strerror(mc)); rv = -1; break; }
        if (!running || x.sink.abort) break;
        struct curl_waitfd w = { int_fd, CURL_WAIT_POLLIN, 0 };
        bool watch = int_fd >= 0;
        mc = curl_multi_poll(m, watch ? &w : NULL, watch ? 1u : 0u, 100, NULL);
        if (mc != CURLM_OK) { snprintf(res->err, sizeof res->err, "libcurl: %s", curl_multi_strerror(mc)); rv = -1; break; }
        if (watch && (w.revents & CURL_WAIT_POLLIN)) {
            int hit = int_check ? int_check() : 0;
            if (!int_check) {
                unsigned char kb[64]; ssize_t k = read(int_fd, kb, sizeof kb);
                for (ssize_t i = 0; i < k; i++) if (kb[i] == 3) { hit = 1; break; }
            }
            if (hit) { interrupted = true; break; }
        }
        long long t = now_ms();
        /* the idle callback runs when the server has been quiet for 100 ms, as it always has:
         * while text streams in, the spinner is not drawn over it */
        if (t - (x.last_rx > last_tick ? x.last_rx : last_tick) >= 100) { if (idle_fn) idle_fn(idle_ud); last_tick = t; }
        if (t - x.last_rx >= idle_ms) { silent = true; break; }
    }
    if (!running && rv == 0) {
        int left; CURLMsg *msg;
        while ((msg = curl_multi_info_read(m, &left))) if (msg->msg == CURLMSG_DONE && msg->easy_handle == h) cc = msg->data.result;
    }
    long code = 0; curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &code);
    res->status = (int)code;
    res->rl = x.rl;
    if (rv == 0 && !interrupted && !x.sink.abort && !silent && cc == CURLE_OK) sink_finish(&x.sink);
    if (rv != 0) {}
    else if (x.sink.too_big) { snprintf(res->err, sizeof res->err, "response exceeded %u bytes", (unsigned)HTTP_MAX_BODY); rv = -1; }
    else if (interrupted || x.sink.abort) res->aborted = true;
    else if (silent) { snprintf(res->err, sizeof res->err, "recv: timed out — the server sent nothing for %d s", idle_ms / 1000); rv = -1; }
    else if (cc != CURLE_OK) { curl_err_fmt(cc, code, errbuf, res->err, sizeof res->err); rv = -1; }
    curl_multi_remove_handle(m, h);
    curl_easy_cleanup(h); curl_multi_cleanup(m);
    curl_slist_free_all(hdrs);
    free(url); sb_free(&x.sink.linebuf);
    g_http_depth--;
    return rv;
}

int http_request(const char *base_url, const char *method, const char *path,
                 const char *body, sbuf *out, http_line_cb line_cb, void *ud,
                 http_result *res) {
    return http_request_bytes(base_url, method, path, body, body ? strlen(body) : 0, false, out, line_cb, ud, res);
}

int http_request_bytes(const char *base_url, const char *method, const char *path,
                       const char *body, size_t body_len, bool gzipped, sbuf *out, http_line_cb line_cb, void *ud,
                       http_result *res) {
    http_opts o = {
        .interrupt_fd = http_interrupt_fd,
        .idle_timeout_ms = http_idle_timeout_ms,
        .interrupt_check = http_interrupt_check,
        .idle = http_idle,
        .idle_ud = http_idle_ud,
        .headers = http_headers,
    };
    return http_request_bytes_opts(base_url, method, path, body, body_len, gzipped, out, line_cb, ud, &o, res);
}

/* ---------- requests on a thread of their own ----------
 * The one place corbienest has threads. /orchestrate runs several workers at once, and what a
 * worker waits for is its model call: a POST that is answered in one piece minutes later. Such
 * a call is a job — prepared here on the main thread, performed by a thread that touches nothing
 * but its own handle and its own buffer, and collected on the main thread again. Everything else
 * a worker does (its tools, the screen, the accounting) stays on the main thread, which is why
 * none of the globals in this program needs a lock.
 *
 * The thread has every signal blocked (the handlers are the main thread's business) and is told
 * to stop through a flag libcurl asks about as it waits. There is no deadline on silence here —
 * an answer that is not streamed is silent until it is whole — only a generous one on the whole
 * call, so a server that died does not hold a worker for ever. */
#define HTTP_JOB_MAX_S (45 * 60)
struct http_job {
    pthread_t thread;
    CURL *h; struct curl_slist *hdrs;
    char *url, *body; size_t body_len; char errbuf[CURL_ERROR_SIZE];
    char *data; size_t len, cap;      /* the answer */
    atomic_bool cancel, done;
    CURLcode cc;
    ratelimit_info rl;                /* the answer's rate-limit headers (written by its thread, read after the join) */
    bool retry;                       /* the thread calls again after a 503/429 (a Flex call: capacity is shed) */
};
static size_t job_header(char *p, size_t size, size_t n, void *ud) {
    ratelimit_header(&((http_job *)ud)->rl, p, size * n);
    return size * n;
}
static size_t job_body(char *p, size_t size, size_t n, void *ud) {
    http_job *j = ud;
    if (size && n > SIZE_MAX / size) return 0;
    size_t len = size * n;
    if (len > HTTP_MAX_BODY || j->len > HTTP_MAX_BODY - len) return 0;
    size_t need = j->len + len + 1;
    if (need > j->cap) {
        size_t cap = j->cap ? j->cap : 16384;
        while (cap < need) {
            if (cap > SIZE_MAX / 2) { cap = need; break; }
            cap *= 2;
        }
        char *d = realloc(j->data, cap);
        if (!d) return 0;
        j->data = d; j->cap = cap;
    }
    memcpy(j->data + j->len, p, len); j->len += len; j->data[j->len] = 0;
    return len;
}
static int job_progress(void *ud, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un) {
    (void)dt; (void)dn; (void)ut; (void)un;
    return atomic_load(&((http_job *)ud)->cancel) ? 1 : 0;   /* nonzero: libcurl gives the transfer up */
}
/* One call, and with `retry` set more of them while the answer is a 503 or 429, after retry_delay_s(): the thread sleeps in
 * steps of 100 ms so a cancel is seen at once. The handle, its body and its headers are as they were; the answer and the
 * rate-limit headers of the failed call are dropped before the next. It prints nothing (the thread touches no screen). */
static void *job_run(void *ud) {
    http_job *j = ud;
    for (int n = 1;; n++) {
        j->cc = curl_easy_perform(j->h);
        long code = 0;
        if (j->cc == CURLE_OK) curl_easy_getinfo(j->h, CURLINFO_RESPONSE_CODE, &code);
        int wait = j->retry && j->cc == CURLE_OK && !atomic_load(&j->cancel) && flex_retry_status((int)code) ? retry_delay_s(n) : 0;
        if (wait <= 0) break;
        for (int i = 0; i < wait * 10 && !atomic_load(&j->cancel); i++) { struct timespec ts = { 0, 100 * 1000 * 1000 }; nanosleep(&ts, NULL); }
        if (atomic_load(&j->cancel)) break;
        free(j->data); j->data = NULL; j->len = j->cap = 0;
        memset(&j->rl, 0, sizeof j->rl);
        j->errbuf[0] = 0;
    }
    atomic_store(&j->done, true);
    return NULL;
}

http_job *http_job_start(const char *base_url, const char *path, const char *body, const char *const *headers) {
    return http_job_start_retry(base_url, path, body, body ? strlen(body) : 0, false, headers, false);
}

http_job *http_job_start_retry(const char *base_url, const char *path, const char *body, size_t body_len, bool gzipped, const char *const *headers, bool retry) {
    if (!curl_ready()) return NULL;
    http_job *j = calloc(1, sizeof *j);
    if (!j) return NULL;
    j->h = curl_easy_init();
    if (!j->h) { free(j); return NULL; }
    j->url = http_url(base_url, path);
    j->retry = retry;
    j->body_len = body ? body_len : 0;
    j->body = malloc(j->body_len + 1);   /* a copy: a gzipped body has NULs, so it is not a string */
    if (!j->body) { curl_easy_cleanup(j->h); free(j->url); free(j); return NULL; }
    if (j->body_len) memcpy(j->body, body, j->body_len);
    j->body[j->body_len] = 0;
    if (!easy_setup(j->h, j->url, "POST", j->body, j->body_len, gzipped, headers, j->errbuf, &j->hdrs)) {
        curl_easy_cleanup(j->h); free(j->url); free(j->body); free(j);
        return NULL;
    }
    curl_easy_setopt(j->h, CURLOPT_WRITEFUNCTION, job_body);
    curl_easy_setopt(j->h, CURLOPT_WRITEDATA, j);
    curl_easy_setopt(j->h, CURLOPT_HEADERFUNCTION, job_header);
    curl_easy_setopt(j->h, CURLOPT_HEADERDATA, j);
    curl_easy_setopt(j->h, CURLOPT_XFERINFOFUNCTION, job_progress);
    curl_easy_setopt(j->h, CURLOPT_XFERINFODATA, j);
    curl_easy_setopt(j->h, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(j->h, CURLOPT_TIMEOUT, (long)HTTP_JOB_MAX_S);
    sigset_t all, was; sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, &was);   /* the thread inherits the mask: no signal is ever delivered to it */
    int rc = pthread_create(&j->thread, NULL, job_run, j);
    pthread_sigmask(SIG_SETMASK, &was, NULL);
    if (rc != 0) { curl_slist_free_all(j->hdrs); curl_easy_cleanup(j->h); free(j->url); free(j->body); free(j); return NULL; }
    return j;
}
bool http_job_done(http_job *j) { return atomic_load(&j->done); }
void http_job_cancel(http_job *j) { atomic_store(&j->cancel, true); }

/* Wait for the job (cancel it first where that should not take long), hand over its answer and
 * free it. Returns as http_request() does: 0 with the status and the body, <0 with res->err, and
 * 0 with res->aborted for one that was cancelled. */
int http_job_finish(http_job *j, sbuf *out, http_result *res) {
    memset(res, 0, sizeof *res);
    pthread_join(j->thread, NULL);
    int rv = 0;
    long code = 0; curl_easy_getinfo(j->h, CURLINFO_RESPONSE_CODE, &code);
    res->status = (int)code;
    res->rl = j->rl;
    if (atomic_load(&j->cancel)) res->aborted = true;
    else if (j->cc != CURLE_OK) { curl_err_fmt(j->cc, code, j->errbuf, res->err, sizeof res->err); rv = -1; } else if (out && j->data) sb_append(out, j->data, j->len);
    curl_slist_free_all(j->hdrs); curl_easy_cleanup(j->h);
    free(j->url); free(j->body); free(j->data); free(j);
    return rv;
}

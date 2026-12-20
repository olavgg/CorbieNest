#define _GNU_SOURCE
#include "common.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ---------- URLs and HTML (for the web_fetch tool) ----------
 * Kept here rather than as statics in tools.c so the unit tests can reach them: test_unit
 * links every object but main.o and sees only what common.h declares. */

/* Host (with :port) of an http(s) URL, lowercased. false if there is none. */
bool url_host(const char *url, char *out, size_t n) {
    if (!url || !n) return false;
    const char *p = strstr(url, "://");
    if (!p) return false;
    p += 3;
    size_t i = 0;
    for (; *p && *p != '/' && *p != '?' && *p != '#' && i + 1 < n; p++, i++)
        out[i] = (*p >= 'A' && *p <= 'Z') ? (char)(*p - 'A' + 'a') : *p;
    out[i] = 0;
    /* strip user@ if any — the host is what a permission rule is about */
    char *at = strrchr(out, '@');
    if (at) memmove(out, at + 1, strlen(at + 1) + 1);
    return out[0] != 0;
}

/* The host of a URL, or of a host setting as the user writes one — scheme, user@ and port all
 * optional ("gpu-box:11434", "http://[::1]:8080/v1") — lowercased, without the port. */
bool url_hostname(const char *url, char *out, size_t n) {
    if (!url || !n) return false;
    out[0] = 0;
    const char *p = strstr(url, "://"); p = p ? p + 3 : url;
    while (*p == ' ') p++;
    size_t len = strcspn(p, "/?#\\");
    for (size_t i = len; i > 0; i--) if (p[i - 1] == '@') { p += i; len -= i; break; }
    size_t h = p[0] == '[' ? (memchr(p, ']', len) ? (size_t)((const char *)memchr(p, ']', len) - p) + 1 : len) : strcspn(p, ":/?#");
    if (h > len) h = len;
    if (h >= n) h = n - 1;
    for (size_t i = 0; i < h; i++) out[i] = (p[i] >= 'A' && p[i] <= 'Z') ? (char)(p[i] - 'A' + 'a') : p[i];
    out[h] = 0;
    return out[0] != 0;
}

/* This machine: localhost, an IPv4 loopback address (a literal one — "127.evil.example" is a
 * name like any other), ::1, 0.0.0.0, or no host at all (":11434"). */
bool url_is_local(const char *url) {
    char h[256];
    if (!url_hostname(url, h, sizeof h)) return true;
    if (!strcmp(h, "localhost") || !strcmp(h, "[::1]") || !strcmp(h, "::1") || !strcmp(h, "0.0.0.0")) return true;
    return !strncmp(h, "127.", 4) && strspn(h, "0123456789.") == strlen(h);
}

/* Not encrypted on the way: anything but https — a host without a scheme is plain http */
bool url_cleartext(const char *url) {
    while (url && *url == ' ') url++;
    return !url || strncasecmp(url, "https://", 8) != 0;
}

/* The cloud metadata service, however the host is spelled: the resolver takes 169.254.169.254
 * as 2852039166, 0xa9fea9fe or 0251.0376.0251.0376 too, and an IPv6 literal has many
 * spellings, so the address is parsed and its bytes compared. The whole 169.254.0.0/16
 * link-local range is refused, also inside an IPv4-mapped, -compatible or NAT64 address.
 * `h` is url_hostname()'s: lowercased, an IPv6 literal still in brackets. A DNS name that
 * resolves there is out of reach of any check on the text. */
static bool host_is_metadata(const char *h) {
    char b[512];
    size_t n = strlen(h);
    if (n >= sizeof b) return false;
    memcpy(b, h, n + 1);
    while (n && b[n - 1] == '.') b[--n] = 0;   /* "169.254.169.254." resolves the same */
    if (!strcmp(b, "metadata.google.internal") || !strcmp(b, "metadata.goog")) return true;
    struct in_addr a4;
    if (b[0] != '[') return inet_aton(b, &a4) && (ntohl(a4.s_addr) >> 16) == 0xa9fe;
    char *end = strchr(b, ']');
    if (!end) return false;
    *end = 0;
    char *zone = strchr(b, '%'); if (zone) *zone = 0;
    unsigned char a6[16];
    if (inet_pton(AF_INET6, b + 1, a6) != 1) return false;
    static const unsigned char EC2[16] = { 0xfd, 0, 0x0e, 0xc2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x02, 0x54 };
    if (!memcmp(a6, EC2, 16)) return true;
    static const unsigned char MAPPED[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
    static const unsigned char NAT64[12] = { 0, 0x64, 0xff, 0x9b, 0, 0, 0, 0, 0, 0, 0, 0 };
    static const unsigned char ZERO[12] = { 0 };
    bool v4 = !memcmp(a6, MAPPED, 12) || !memcmp(a6, NAT64, 12) || !memcmp(a6, ZERO, 12);
    return v4 && a6[12] == 169 && a6[13] == 254;
}

/* Is this a URL we are willing to hand to curl? http(s) only, sane length, no control
 * characters or whitespace (it goes through sh_quote, but a URL with a newline in it is
 * never what the user meant). The cloud metadata addresses are refused outright: the model
 * reads files it does not control, and that is the one target where a talked-into fetch
 * hands out credentials. The user can still reach them with bash if they mean to. */
bool url_ok(const char *url) {
    if (!url) return false;
    size_t n = strlen(url);
    if (n < 11 || n > 2048) return false;
    if (strncasecmp(url, "http://", 7) && strncasecmp(url, "https://", 8)) return false;
    for (const char *p = url; *p; p++)
        if ((unsigned char)*p <= 0x20 || (unsigned char)*p == 0x7f) return false;
    char host[512];
    if (!url_hostname(url, host, sizeof host)) return false;
    return !host_is_metadata(host);
}

/* ---------- HTML -> text ---------- */
static bool url_is_http(const char *s) {
    return s && (!strncasecmp(s, "http://", 7) || !strncasecmp(s, "https://", 8));
}
static bool url_has_ctrl(const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; p && *p; p++)
        if (*p <= 0x20 || *p == 0x7f) return true;
    return false;
}
static bool tag_is(const char *p, const char *end, const char *name, size_t nlen) {
    /* p points just past '<' (or '</'); does the tag name match within [p, end)? */
    if (p >= end || (size_t)(end - p) <= nlen) return false;
    if (strncasecmp(p, name, nlen)) return false;
    char c = p[nlen];
    return c == '>' || c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '/';
}

/* Named entities worth knowing; everything else numeric is decoded, the rest passed through. */
static const struct { const char *name; const char *utf8; } ENTITIES[] = {
    { "amp", "&" }, { "lt", "<" }, { "gt", ">" }, { "quot", "\"" }, { "apos", "'" },
    { "nbsp", " " }, { "mdash", "—" }, { "ndash", "–" }, { "hellip", "…" },
    { "rsquo", "’" }, { "lsquo", "‘" }, { "ldquo", "“" }, { "rdquo", "”" },
    { "middot", "·" }, { "bull", "•" }, { "copy", "©" }, { "reg", "®" }, { "trade", "™" },
    { "laquo", "«" }, { "raquo", "»" }, { "times", "×" }, { "deg", "°" }, { "hyphen", "-" },
    { NULL, NULL }
};

static void put_codepoint(sbuf *b, unsigned long cp) {
    if (cp == 0 || cp > 0x10FFFF) return;
    if (cp >= 0xD800 && cp <= 0xDFFF) return;                 /* UTF-16 surrogates are invalid UTF-8 */
    if (cp < 0x20 && cp != '\n' && cp != '\t') return;        /* strip C0 controls (including ESC/BEL/CR) */
    if (cp == 0x7F || (cp >= 0x80 && cp <= 0x9F)) return;     /* strip DEL and C1 controls */
    if (cp < 0x80) sb_putc(b, (char)cp);
    else if (cp < 0x800) { sb_putc(b, (char)(0xC0 | (cp >> 6))); sb_putc(b, (char)(0x80 | (cp & 0x3F))); }
    else if (cp < 0x10000) { sb_putc(b, (char)(0xE0 | (cp >> 12))); sb_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F))); sb_putc(b, (char)(0x80 | (cp & 0x3F))); }
    else { sb_putc(b, (char)(0xF0 | (cp >> 18))); sb_putc(b, (char)(0x80 | ((cp >> 12) & 0x3F))); sb_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F))); sb_putc(b, (char)(0x80 | (cp & 0x3F))); }
}

/* Decode one entity at *p (which points at '&'); advances *p past it and appends. Bounded by end. */
static void decode_entity(sbuf *b, const char **p, const char *end) {
    const char *s = *p + 1;
    const char *semi = NULL;
    for (const char *q = s; q < end && q - s < 12; q++) if (*q == ';') { semi = q; break; }
    if (!semi) { sb_putc(b, '&'); (*p)++; return; }
    size_t n = (size_t)(semi - s);
    if (n > 1 && *s == '#') {
        bool hex = (s[1] == 'x' || s[1] == 'X');
        const char *q = s + (hex ? 2 : 1);
        unsigned long cp = 0;
        bool any = false;
        while (q < semi) {
            unsigned d;
            if (*q >= '0' && *q <= '9') d = (unsigned)(*q - '0');
            else if (hex && *q >= 'a' && *q <= 'f') d = (unsigned)(*q - 'a' + 10);
            else if (hex && *q >= 'A' && *q <= 'F') d = (unsigned)(*q - 'A' + 10);
            else break;
            any = true;
            if (cp <= 0x10FFFF) cp = cp * (hex ? 16u : 10u) + d;
            q++;
        }
        if (any) put_codepoint(b, cp);
        *p = semi + 1;
        return;
    }
    for (int i = 0; ENTITIES[i].name; i++)
        if (strlen(ENTITIES[i].name) == n && !strncasecmp(ENTITIES[i].name, s, n)) {
            sb_puts(b, ENTITIES[i].utf8);
            *p = semi + 1;
            return;
        }
    sb_putc(b, '&'); (*p)++;
}

/* Value of an attribute inside a tag body (p .. end), malloc'd, or NULL. */
static char *attr_value(const char *start, const char *end, const char *name) {
    size_t nlen = strlen(name);
    for (const char *p = start; p + nlen < end; p++) {
        if (strncasecmp(p, name, nlen)) continue;
        if (p > start && !(p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\n' || p[-1] == '\r')) continue;
        const char *q = p + nlen;
        while (q < end && (*q == ' ' || *q == '\t')) q++;
        if (q >= end || *q != '=') continue;
        q++;
        while (q < end && (*q == ' ' || *q == '\t')) q++;
        char quote = (q < end && (*q == '"' || *q == '\'')) ? *q : 0;
        if (quote) q++;
        const char *v = q;
        while (q < end && (quote ? *q != quote : (*q != ' ' && *q != '\t' && *q != '>'))) q++;
        if (q == v) return NULL;
        sbuf b; sb_init(&b);
        for (const char *c = v; c < q; ) { if (*c == '&') decode_entity(&b, &c, q); else sb_putc(&b, *c++); }
        return sb_detach(&b);
    }
    return NULL;
}

/* Collapse the assembled text: trailing spaces off, runs of blank lines down to two. */
static char *tidy_text(sbuf *raw) {
    sbuf out; sb_init(&out);
    const char *p = raw->data ? raw->data : "";
    int blanks = 0;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        while (n && (p[n-1] == ' ' || p[n-1] == '\t' || p[n-1] == '\r')) n--;
        size_t lead = 0;
        while (lead < n && (p[lead] == ' ' || p[lead] == '\t')) lead++;
        if (lead == n) {
            if (++blanks <= 1) sb_putc(&out, '\n');
        } else {
            blanks = 0;
            sb_append(&out, p, n);
            sb_putc(&out, '\n');
        }
        if (!e) break;
        p = e + 1;
    }
    sb_free(raw);
    return sb_detach(&out);
}

/* A readable-text rendering of an HTML page: what the model should see instead of markup.
 * <script>/<style>/comments go away, block elements become line breaks, list items get a
 * "- ", <pre> keeps its whitespace inside a ``` fence (API docs are mostly code samples),
 * and links keep their target so the model can follow the docs to the next page — a rooted
 * href is resolved against `base` ("scheme://host") so what it sees is fetchable as it is. */
char *html_to_text(const char *html, size_t len, const char *base) {
    sbuf b; sb_init(&b);
    const char *p = html, *end = html + len;
    int pre = 0;            /* inside <pre>: keep whitespace verbatim */
    bool sol = true;        /* at the start of a line (for collapsing whitespace) */
    char *link = NULL;      /* href of the <a> we are inside */
    size_t link_at = 0;     /* where its text started */

    while (p < end) {
        if (*p != '<') {
            if (*p == '&') { const char *q = p; decode_entity(&b, &q, end); p = q; sol = false; continue; }
            if (pre) { sb_putc(&b, *p); if (*p == '\n') sol = true; else sol = false; p++; continue; }
            if (*p == '\n' || *p == '\r' || *p == '\t' || *p == ' ') {
                if (!sol) { sb_putc(&b, ' '); sol = true; }   /* one space stands for any run */
                p++;
                continue;
            }
            sb_putc(&b, *p++);
            sol = false;
            continue;
        }
        /* a tag (or something that only looks like one) */
        if (p + 3 < end && !strncmp(p, "<!--", 4)) {
            const char *e = NULL;
            for (const char *q = p + 4; q + 2 < end; q++) if (!strncmp(q, "-->", 3)) { e = q + 3; break; }
            p = e ? e : end;
            continue;
        }
        const char *name = p + 1;
        bool closing = (name < end && *name == '/');
        if (closing) name++;
        if (name >= end || !((*name >= 'a' && *name <= 'z') || (*name >= 'A' && *name <= 'Z') || *name == '!')) {
            sb_putc(&b, *p++);   /* a bare '<' in the text */
            sol = false;
            continue;
        }
        const char *gt = memchr(p, '>', (size_t)(end - p));
        if (!gt) break;
        const char *body_end = gt;

        /* elements whose entire content is dropped */
        if (!closing && (tag_is(name, end, "script", 6) || tag_is(name, end, "style", 5) || tag_is(name, end, "head", 4) ||
                         tag_is(name, end, "noscript", 8) || tag_is(name, end, "svg", 3))) {
            const char *close = NULL;
            size_t nlen = tag_is(name, end, "script", 6) ? 6 : tag_is(name, end, "style", 5) ? 5 :
                          tag_is(name, end, "head", 4) ? 4 : tag_is(name, end, "noscript", 8) ? 8 : 3;
            for (const char *q = gt; q + nlen + 2 < end; q++)
                if (*q == '<' && q[1] == '/' && !strncasecmp(q + 2, name, nlen)) { close = memchr(q, '>', (size_t)(end - q)); break; }
            /* <head> is skipped except for its <title>, which is worth the first line */
            if (nlen == 4) {
                const char *head_end = close ? close : end;
                const char *t = NULL;
                for (const char *q = gt; q + 6 < head_end; q++)
                    if (*q == '<' && tag_is(q + 1, head_end, "title", 5)) { t = memchr(q, '>', (size_t)(head_end - q)); break; }
                if (t) {
                    for (const char *q = t + 1; q < head_end && *q != '<'; ) {
                        if (*q == '&') decode_entity(&b, &q, head_end);
                        else if (*q == '\n' || *q == '\t' || *q == '\r') { sb_putc(&b, ' '); q++; }
                        else sb_putc(&b, *q++);
                    }
                    sb_puts(&b, "\n\n");
                    sol = true;
                }
            }
            p = close ? close + 1 : end;
            continue;
        }
        if (tag_is(name, end, "pre", 3)) {
            if (closing) { if (pre > 0 && --pre == 0) { sb_puts(&b, "\n```\n"); sol = true; } }
            else { if (pre++ == 0) { sb_puts(&b, "\n```\n"); sol = true; } }
            p = gt + 1;
            continue;
        }
        if (tag_is(name, end, "li", 2) && !closing) {
            sb_puts(&b, "\n- ");
            sol = true;
            p = gt + 1;
            continue;
        }
        if (tag_is(name, end, "a", 1)) {
            if (closing) {
                if (link) {
                    /* "text (href)" — but not when the text already is the URL */
                    size_t tl = b.len > link_at ? b.len - link_at : 0;
                    if (tl && (tl != strlen(link) || strncmp(b.data + link_at, link, tl)))
                        sb_printf(&b, " (%s)", link);
                    free(link); link = NULL;
                }
            } else {
                free(link);
                link = attr_value(name, body_end, "href");
                if (link && (link[0] == '#' || url_has_ctrl(link) || (!url_is_http(link) && link[0] != '/'))) { free(link); link = NULL; }
                if (link && !strncmp(link, "//", 2)) {   /* protocol-relative: "//host/path" */
                    sbuf u; sb_init(&u); sb_printf(&u, "https:%s", link);
                    free(link); link = sb_detach(&u);
                } else if (link && link[0] == '/' && base && *base) {   /* "/docs/x" -> "https://host/docs/x" */
                    sbuf u; sb_init(&u); sb_puts(&u, base); sb_puts(&u, link);
                    free(link); link = sb_detach(&u);
                }
                link_at = b.len;
            }
            p = gt + 1;
            continue;
        }
        if (!pre) {
            static const char *BLOCK[] = { "p", "div", "br", "tr", "h1", "h2", "h3", "h4", "h5", "h6",
                                           "ul", "ol", "section", "article", "header", "footer", "table",
                                           "blockquote", "dt", "dd", "hr", "nav", "form", NULL };
            for (int i = 0; BLOCK[i]; i++)
                if (tag_is(name, end, BLOCK[i], strlen(BLOCK[i]))) {
                    if (!sol || b.len) sb_putc(&b, '\n');
                    sol = true;
                    break;
                }
            if (tag_is(name, end, "td", 2) || tag_is(name, end, "th", 2)) { if (!sol) { sb_putc(&b, '\t'); sol = true; } }
        }
        p = gt + 1;
    }
    free(link);
    return tidy_text(&b);
}

/* ---------- search results ----------
 * A search engine's result page, turned into the few lines the model actually needs. The
 * shape is generic on purpose (title link, then the same href again for the display URL and
 * the snippet — which is how DuckDuckGo's HTML endpoint, SearXNG and most others render):
 * collect <a> targets in order, keep the first text as the title, the longest prose repeat
 * as the snippet, and drop everything pointing back at the engine itself. */

/* Percent-encode for a query string value. */
char *url_encode(const char *s) {
    static const char *HEX = "0123456789ABCDEF";
    sbuf b; sb_init(&b);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
            *p == '-' || *p == '_' || *p == '.' || *p == '~') sb_putc(&b, (char)*p);
        else if (*p == ' ') sb_putc(&b, '+');
        else { sb_putc(&b, '%'); sb_putc(&b, HEX[*p >> 4]); sb_putc(&b, HEX[*p & 15]); }
    }
    return sb_detach(&b);
}

/* The reverse, for the redirect wrappers engines put around result links. */
char *url_decode(const char *s, size_t n) {
    sbuf b; sb_init(&b);
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '%' && i + 2 < n) {
            int hi = -1, lo = -1;
            for (int k = 0; k < 16; k++) {
                if ("0123456789abcdef"[k] == (s[i+1] | 32)) hi = k;
                if ("0123456789abcdef"[k] == (s[i+2] | 32)) lo = k;
            }
            if (hi >= 0 && lo >= 0) { sb_putc(&b, (char)(hi * 16 + lo)); i += 2; continue; }
        }
        sb_putc(&b, s[i] == '+' ? ' ' : s[i]);
    }
    return sb_detach(&b);
}

/* "…/l/?uddg=https%3A%2F%2Fx" -> "https://x"; also Google/SearXNG's "?url=" and "?q=". */
static char *unwrap_redirect(char *href) {
    static const char *KEYS[] = { "uddg=", "url=", "q=", NULL };
    for (int i = 0; KEYS[i]; i++) {
        const char *p = strstr(href, KEYS[i]);
        if (!p || (p != href && p[-1] != '?' && p[-1] != '&')) continue;
        p += strlen(KEYS[i]);
        size_t n = strcspn(p, "&");
        if (!n) continue;
        char *dec = url_decode(p, n);
        if (url_is_http(dec) && !url_has_ctrl(dec)) { free(href); return dec; }   /* a real target, not the query text */
        free(dec);
    }
    return href;
}

/* Tag-free, entity-decoded, whitespace-collapsed text of an HTML fragment. */
static char *flatten(const char *s, const char *end) {
    sbuf b; sb_init(&b);
    bool space = true;
    while (s < end) {
        if (*s == '<') { const char *gt = memchr(s, '>', (size_t)(end - s)); if (!gt) break; s = gt + 1; continue; }
        if (*s == '&') { const char *q = s; decode_entity(&b, &q, end); s = q; space = false; continue; }
        if (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') { if (!space) { sb_putc(&b, ' '); space = true; } s++; continue; }
        sb_putc(&b, *s++);
        space = false;
    }
    while (b.len && b.data[b.len-1] == ' ') b.data[--b.len] = 0;
    return sb_detach(&b);
}

#define SEARCH_MAX_HITS 40
typedef struct { char *url, *title, *snippet; } hit_t;

char *search_results_text(const char *html, size_t len, const char *engine_url, int max, int *count) {
    char ehost[512] = "";
    url_host(engine_url, ehost, sizeof ehost);
    char base[600] = "";
    if (engine_url) {
        const char *sep = strstr(engine_url, "://");
        const char *sl = sep ? strchr(sep + 3, '/') : NULL;
        snprintf(base, sizeof base, "%.*s", sl ? (int)(sl - engine_url) : (int)strlen(engine_url), engine_url);
    }
    if (max < 1) max = 1;
    if (max > SEARCH_MAX_HITS) max = SEARCH_MAX_HITS;

    hit_t hits[SEARCH_MAX_HITS];
    int n = 0;
    const char *p = html, *end = html + len;
    while (p < end && (p = memchr(p, '<', (size_t)(end - p)))) {
        if (!(p + 2 < end && (p[1] == 'a' || p[1] == 'A') && (p[2] == ' ' || p[2] == '\t' || p[2] == '\n'))) { p++; continue; }
        const char *gt = memchr(p, '>', (size_t)(end - p));
        if (!gt) break;
        char *href = attr_value(p + 2, gt, "href");
        const char *close = NULL;
        for (const char *q = gt; q + 3 < end; q++)
            if (q[0] == '<' && q[1] == '/' && (q[2] == 'a' || q[2] == 'A')) { close = q; break; }
        const char *text_end = close ? close : gt + 1;
        char *text = flatten(gt + 1, text_end);
        p = close ? close + 3 : gt + 1;
        if (!href) { free(text); continue; }

        if (!strncmp(href, "//", 2)) { sbuf u; sb_init(&u); sb_printf(&u, "https:%s", href); free(href); href = sb_detach(&u); }
        else if (href[0] == '/' && base[0]) { sbuf u; sb_init(&u); sb_printf(&u, "%s%s", base, href); free(href); href = sb_detach(&u); }
        href = unwrap_redirect(href);

        char hhost[512] = "";
        if (!url_is_http(href) || url_has_ctrl(href) || !url_host(href, hhost, sizeof hhost) ||
            (ehost[0] && !strcmp(hhost, ehost))) { free(href); free(text); continue; }

        int at = -1;
        for (int i = 0; i < n; i++) if (!strcmp(hits[i].url, href)) { at = i; break; }
        if (at < 0) {
            if (n == max || n == SEARCH_MAX_HITS) { free(href); free(text); continue; }
            hits[n].url = href; hits[n].title = text; hits[n].snippet = NULL;
            n++;
            continue;
        }
        /* a repeat of a result we have: prose (has spaces, has length) is its snippet */
        if (strchr(text, ' ') && strlen(text) > 40 && (!hits[at].snippet || strlen(text) > strlen(hits[at].snippet))) {
            free(hits[at].snippet); hits[at].snippet = text;
        } else free(text);
        free(href);
    }

    sbuf out; sb_init(&out);
    for (int i = 0; i < n; i++) {
        sb_printf(&out, "%d. %s\n   %s\n", i + 1, hits[i].title && *hits[i].title ? hits[i].title : "(no title)", hits[i].url);
        if (hits[i].snippet) {
            const char *s = hits[i].snippet;
            size_t sl = strlen(s);
            if (sl > 300) { size_t cut = 300; while (cut && ((unsigned char)s[cut] & 0xC0) == 0x80) cut--; sb_printf(&out, "   %.*s…\n", (int)cut, s); }
            else sb_printf(&out, "   %s\n", s);
        }
        free(hits[i].url); free(hits[i].title); free(hits[i].snippet);
    }
    if (count) *count = n;
    return sb_detach(&out);
}

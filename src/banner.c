/* Startup and modal banner: framed box, flapping crow, and border spark. */
#define _GNU_SOURCE
#include "app.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The crow: 32x8 braille cells (a 64x32 dot silhouette), one picture per wing position, coloured per cell (SGR in the
 * string, so widths are the braille's). Frames 0-2 are the flap; frame 3 is the folded wing. */
#define CROW_ROWS 8
static const char *CROW[4][CROW_ROWS] = {
    {   /* wings up */
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[38;2;169;182;204m⢀⣴⣿⣷⡶⠂[0m⠀⠀⠀⠀⠀⠀⠀⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀[38;2;107;120;144m⣀⣤⣶⣶⣶⣤[0m⠀⠀⠀[38;2;169;182;204m⣴⣿⣿⣿⡿⠁[0m⠀⠀⠀⠀⠀⠀⠀⠀⠀[0m",
        "[38;2;107;120;144m⢀⣀⣠⣤⣴⣶⣿⣿⣿⣿⣿⣿⣿⣿⡇[38;2;169;182;204m⣠⣾⣿⣿⣿⣟[38;2;107;120;144m⣀[0m⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[0m",
        "⠀⠀⠀[38;2;107;120;144m⠈⠉⠉⠛⠛⠛⣿⣿⣿⣿⣿[38;2;169;182;204m⣿⣿⣿⣿⣿⣿[38;2;107;120;144m⣿⣿⣿⣆[0m⠀⠀⠀⠀⠀⠀⠀⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[38;2;107;120;144m⠉⣽⣿⣿⣿[38;2;169;182;204m⣿⣿⣿⣿[38;2;107;120;144m⣿⣿⣿⣿⠟[0m⠀⠀⠀⠀⠀⠀⠀⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[38;2;107;120;144m⠹⣿⣿⣿⣿⣿⣿⣿⣿⡿⠟⢿⣿⣶⣦⣤⣀⡀[0m⠀⠀⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[38;2;107;120;144m⠉⠉⣿⠉⢹⡏[0m⠀⠀⠀[38;2;107;120;144m⠘⠻⠿⠿⣿⣿⣿⣿⡖[0m⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[38;2;122;102;80m⣤⣤⣤⣤⣤[38;2;107;120;144m⣿[38;2;122;102;80m⣤[38;2;107;120;144m⣼⣧[38;2;122;102;80m⣤⣤⣤⣤⣤[0m⠀⠀⠀⠀[38;2;107;120;144m⠈⠉[0m⠀⠀[0m",
    },
    {   /* wings mid */
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀[38;2;107;120;144m⣀⣤⣶⣶⣶⣤[0m⠀⠀⠀⠀⠀⠀⠀⠀[38;2;169;182;204m⣀⣠⣄[0m⠀⠀⠀⠀⠀⠀⠀[0m",
        "[38;2;107;120;144m⢀⣀⣠⣤⣴⣶⣿⣿⣿⣿⣿⣿⣿⣿⡇[0m⠀[38;2;107;120;144m⣀[38;2;169;182;204m⣀⣠⣴⣶⣿⣿⣿⣿⣿⠆[0m⠀⠀⠀⠀⠀[0m",
        "⠀⠀⠀[38;2;107;120;144m⠈⠉⠉⠛⠛⠛⣿⣿⣿⣿⣿[38;2;169;182;204m⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⠋[0m⠀⠀⠀⠀⠀⠀⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[38;2;107;120;144m⠉⣽⣿⣿⣿[38;2;169;182;204m⣿⣿⣿⣿⣿⣿⣿⣿[38;2;107;120;144m⠟[0m⠀⠀⠀⠀⠀⠀⠀⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[38;2;107;120;144m⠹⣿⣿⣿⣿⣿⣿⣿⣿⡿⠟⢿⣿⣶⣦⣤⣀⡀[0m⠀⠀⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[38;2;107;120;144m⠉⠉⣿⠉⢹⡏[0m⠀⠀⠀[38;2;107;120;144m⠘⠻⠿⠿⣿⣿⣿⣿⡖[0m⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[38;2;122;102;80m⣤⣤⣤⣤⣤[38;2;107;120;144m⣿[38;2;122;102;80m⣤[38;2;107;120;144m⣼⣧[38;2;122;102;80m⣤⣤⣤⣤⣤[0m⠀⠀⠀⠀[38;2;107;120;144m⠈⠉[0m⠀⠀[0m",
    },
    {   /* wings low */
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀[38;2;107;120;144m⣀⣤⣶⣶⣶⣤[0m⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[0m",
        "[38;2;107;120;144m⢀⣀⣠⣤⣴⣶⣿⣿⣿⣿⣿⣿⣿⣿⡇[0m⠀[38;2;107;120;144m⣀⣀⣀⣀⣀⣀[0m⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[0m",
        "⠀⠀⠀[38;2;107;120;144m⠈⠉⠉⠛⠛⠛⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣆[0m⠀⠀⠀⠀⠀⠀⠀⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[38;2;107;120;144m⠉⣽⣿⣿[38;2;169;182;204m⣿⣿⣿⣿⣿⣿⣿⣿⣿⣟⣀⡀[0m⠀⠀⠀⠀⠀⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[38;2;107;120;144m⠹⣿⣿⣿[38;2;169;182;204m⣿⣿⣿⣿⣿⡿⠿⢿⣿⣿⣿⣯[38;2;107;120;144m⣀⡀[0m⠀⠀⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[38;2;107;120;144m⠉⠉⣿⠉⢹⡏[0m⠀⠀⠀[38;2;107;120;144m⠘⠻⠿[38;2;169;182;204m⠿[38;2;107;120;144m⣿⣿⣿⣿⡖[0m⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[38;2;122;102;80m⣤⣤⣤⣤⣤[38;2;107;120;144m⣿[38;2;122;102;80m⣤[38;2;107;120;144m⣼⣧[38;2;122;102;80m⣤⣤⣤⣤⣤[0m⠀⠀⠀⠀[38;2;107;120;144m⠈⠉[0m⠀⠀[0m",
    },
    {   /* wings folded (holds) */
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀[38;2;107;120;144m⣀⣤⣶⣶⣶⣤[0m⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[0m",
        "[38;2;107;120;144m⢀⣀⣠⣤⣴⣶⣿⣿⣿⣿⣿⣿⣿⣿⡇[0m⠀[38;2;107;120;144m⣀⣀⣀⣀⣀⣀[0m⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[0m",
        "⠀⠀⠀[38;2;107;120;144m⠈⠉⠉⠛⠛⠛⣿⣿⣿⣿⣿[38;2;169;182;204m⣿⣿⣿[38;2;107;120;144m⣿⣿⣿⣿⣿⣿⣆[0m⠀⠀⠀⠀⠀⠀⠀⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[38;2;107;120;144m⠉⣽⣿[38;2;169;182;204m⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣶⣶⣄[0m⠀⠀⠀⠀⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[38;2;107;120;144m⠹⣿⣿⣿[38;2;169;182;204m⣿⣿⣿⣿⣿⡿⠿⢿⣿⣿⣿⣯⣁[38;2;107;120;144m⡀[0m⠀⠀⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[38;2;107;120;144m⠉⠉⣿⠉⢹⡏[0m⠀⠀⠀[38;2;107;120;144m⠘⠻⠿⠿⣿⣿⣿⣿⡖[0m⠀[0m",
        "⠀⠀⠀⠀⠀⠀⠀⠀⠀⠀[38;2;122;102;80m⣤⣤⣤⣤⣤[38;2;107;120;144m⣿[38;2;122;102;80m⣤[38;2;107;120;144m⣼⣧[38;2;122;102;80m⣤⣤⣤⣤⣤[0m⠀⠀⠀⠀[38;2;107;120;144m⠈⠉[0m⠀⠀[0m",
    },
};

/* ---------- the banner: a framed box, centred, its crow flapping and a spark round the border ----------
 * The box is built again on every tick (banner_tick) and kept in the scrollback's lines, so the screen and
 * the modal (term.c: term_banner_draw) shows the same thing on both screens. Items are lines of the box; the crow's
 * rows are items of their own (kind 2) so the picture can change with its wings. */
#define BANNER_MAX_W 84   /* the box is as wide as the terminal less one column, up to this, and centred */
#define BOX_ITEMS 24
#define BOX_ROWS (BOX_ITEMS + 2)
#define CROW_FLAP_TICKS 10                      /* the flap: frames 0,1,2,1,0,1,2,1,0 then the folded wing (3) */
#define SPARK_TICKS 30                          /* the spark's lap: 30 ticks of TICK_MS (100 ms), once every 3 s */
#define SPARK_TAIL 4
static const int CROW_FLAP[CROW_FLAP_TICKS] = { 0, 1, 2, 1, 0, 1, 2, 1, 0, 3 };
#define BOX_EDGE (th_fg(g_theme->crow_dark))   /* the box's outline: a slate blue, the crow's dark (theme.c) */
/* the spark's colours, head first: the theme's (theme.c) */
static unsigned spark_col(int d) { return d == 0 ? g_theme->brand : d == 1 ? g_theme->spark_hi : d == 2 ? g_theme->spark_mid : g_theme->spark_lo; }
/* the crow's art in the theme's colours: the art is written with the default palette's RGB, which are read here as roles */
static void crow_out(sbuf *o, const char *art) {
    static const unsigned from[5] = { 0x4A6A8Au, 0x6B7890u, 0xA9B6CCu, 0x7A6650u, 0xE6FBFFu };
    const unsigned to[5] = { g_theme->crow_dark, g_theme->crow_body, g_theme->crow_light, g_theme->crow_beak, g_theme->brand };
    theme_recolor(art, o, from, to, 5);
}

struct box_item { int kind; int crow; sbuf text; };   /* kind: 0 left, 1 centred, 2 a row of the crow */
static struct { int bw, n, t; struct box_item it[BOX_ITEMS]; } g_box;
static sbuf g_box_out[BOX_ROWS];                     /* the lines of the box as drawn now */

static void box_add(int kind, const char *fmt, ...) {
    if (g_box.n >= BOX_ITEMS) return;
    struct box_item *b = &g_box.it[g_box.n++];
    b->kind = kind; b->crow = -1; sb_init(&b->text);
    char buf[2048]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    sb_puts(&b->text, buf);
}

/* `s` in `cols` columns (its escapes kept); when it is longer, the first cols-1 columns and an ellipsis */
static void box_cut(sbuf *o, const char *s, int cols) {
    if (plain_width(s) <= cols) { sb_puts(o, s); return; }
    int w = 0; const char *p = s;
    while (*p) {
        if (*p == 27) { const char *q = p; while (*q && *q != 'm') q++; if (*q) q++; sb_append(o, p, (size_t)(q - p)); p = q; continue; }
        size_t len = 1; while (((unsigned char)p[len] & 0xC0) == 0x80) len++;
        if (w + 1 > cols - 1) break;
        sb_append(o, p, len); w++; p += len;
    }
    sb_puts(o, "…" C_RESET);
}

/* the border's cells run round once: index k of the perimeter, from the top left corner, clockwise */
static int box_perim(int bw, int H) { return 2 * (bw - 1) + 2 * (H - 1); }
static int box_k(int bw, int H, int row, int x) {
    if (row == 0) return x;
    if (row == H - 1) return (bw - 1) + (H - 1) + (bw - 1 - x);
    if (x == bw - 1) return (bw - 1) + row;
    return 2 * (bw - 1) + (H - 1) + (H - 1 - row);
}
/* one border cell: the spark's colours on its tail, the edge's elsewhere */
/* one border cell. `*last` is the colour the terminal already has (-1: none, 0: the edge, 1..: the spark's tail):
 * a colour is sent only when it changes, so a run of edge cells costs one escape (over ssh every byte counts) */
static void box_edge(sbuf *o, int k, int spark, int P, const char *glyph, int *last) {
    int d = spark < 0 ? -1 : ((spark - k) % P + P) % P;
    int want = d >= 0 && d < SPARK_TAIL ? 1 + d : 0;
    if (*last != want) {
        if (want) sb_puts(o, th_fg(spark_col(d)));
        else sb_puts(o, BOX_EDGE);
        *last = want;
    }
    sb_puts(o, glyph);
}

/* the box as it is drawn: the crow's `frame`, the spark at perimeter index `spark` (-1: none). Returns its rows. */
static int box_lines(int frame, int spark) {
    int bw = g_box.bw, H = g_box.n + 2, P = box_perim(bw, H), inner = bw - 4;
    for (int row = 0; row < H; row++) {
        sbuf *o = &g_box_out[row]; sb_clear(o);
        int last = -1;   /* the colour the terminal has, along this row */
        if (row == 0 || row == H - 1) {
            int bx, bx1; close_x_cols(0, bw, &bx, &bx1);   /* the close button's first cell */
            for (int x = 0; x < bw; x++) {
                if (row == 0 && x >= bx && x < bx + BANNER_X_W) {   /* "[×]": bold, the × brightest: the close button */
                    if (x == bx + 1) sb_printf(o, "\x1b[1m%s×", th_fg(g_theme->brand));
                    else sb_printf(o, "\x1b[1m%s%s", th_fg(g_theme->spark_lo), x == bx ? "[" : "]");
                    last = -1;   /* the button's colours: the next edge cell names its own */
                    continue;
                }
                const char *g = x == 0 ? (row == 0 ? "╭" : "╰") : x == bw - 1 ? (row == 0 ? "╮" : "╯") : "─";
                box_edge(o, box_k(bw, H, row, x), spark, P, g, &last);
            }
            sb_puts(o, C_RESET);
            continue;
        }
        const struct box_item *it = &g_box.it[row - 1];
        box_edge(o, box_k(bw, H, row, 0), spark, P, "│", &last);
        sb_puts(o, C_RESET " ");
        sbuf t; sb_init(&t);
        if (it->kind == 2) crow_out(&t, CROW[frame][it->crow]);
        else box_cut(&t, it->text.data ? it->text.data : "", inner);
        int w = plain_width(t.data ? t.data : ""), lp = it->kind == 0 ? 0 : (inner - w) / 2;
        for (int i = 0; i < lp; i++) sb_putc(o, ' ');
        if (t.data) sb_append(o, t.data, t.len);
        for (int i = lp + w; i < inner; i++) sb_putc(o, ' ');
        sb_free(&t);
        sb_puts(o, C_RESET " ");
        last = -1;   /* the text may have set any colour: the right edge names its own */
        box_edge(o, box_k(bw, H, row, bw - 1), spark, P, "│", &last);
        sb_puts(o, C_RESET);
    }
    return H;
}

/* the frame and the spark at tick t (still: the folded wing, no spark) */
static void box_state(int t, bool still, int *frame, int *spark) {
    if (still) { *frame = 3; *spark = -1; return; }
    int c = t % SPARK_TICKS;
    *frame = c < CROW_FLAP_TICKS ? CROW_FLAP[c] : 3;
    int P = box_perim(g_box.bw, g_box.n + 2);
    *spark = (int)(((long)t * P) / SPARK_TICKS) % P;
}

static void banner_tick(bool still) {
    if (!term_banner_open()) return;   /* the animation runs while the modal is up */
    int frame, spark;
    box_state(g_box.t, still, &frame, &spark);
    if (!still) g_box.t++;
    int H = box_lines(frame, spark);
    const char *ls[BOX_ROWS];
    for (int i = 0; i < H; i++) ls[i] = g_box_out[i].data ? g_box_out[i].data : "";
    term_banner_draw(ls, H, g_box.bw);
}

/* the warning about plain http, as text for the box (host_warning prints it for /host) */
static bool host_warning_text(char *out, size_t n) {
    if (!url_cleartext(g_cfg.host) || url_is_local(g_cfg.host)) return false;
    char h[256] = ""; url_hostname(g_cfg.host, h, sizeof h);
    snprintf(out, n, C_YELLOW "⚠ plain http to %s: the conversation crosses the network unencrypted" C_RESET C_DIM " (an https:// host keeps it private)" C_RESET, h);
    return true;
}

static char g_host_note[400] = "";      /* the plain-http warning, for the transcript under the entry line */
static char g_advisor_note[200] = "";   /* a hosted advisor without its key: said in the transcript too */

static void banner_size(void) {
    int w = term_width(); if (w < 40) w = 40;
    g_box.bw = w - 1 < BANNER_MAX_W ? w - 1 : BANNER_MAX_W;   /* one column short of the screen: a full row would wrap */
    g_box.n = 0;
}

/* the title "CORBIE NEST" in block letters, three rows (box_title); the letters the title uses */
static const struct { char ch; const char *row[3]; } BLOCK_FONT[] = {
    { 'C', { "▄▀▀", "█  ", "▀▀▀" } }, { 'O', { "▄▀▀▄", "█  █", "▀▀▀▀" } }, { 'R', { "█▀▀▄", "█▀▀▄", "▀  ▀" } },
    { 'B', { "█▀▀▄", "█▀▀▄", "▀▀▀ " } }, { 'I', { "▀█▀", " █ ", "▀▀▀" } }, { 'E', { "█▀▀", "█▀▀", "▀▀▀" } },
    { 'N', { "█▄ █", "█ ▀█", "▀  ▀" } }, { 'S', { "▄▀▀", "▀▀▄", "▄▄▀" } }, { 'T', { "▀█▀", " █ ", " ▀ " } },
    { ' ', { "  ", "  ", "  " } },
};
/* the title in block letters as three box items, a gap between the letters when the box has room for it; a box
 * too narrow for the letters keeps the plain name (false, nothing added) */
static bool box_title(void) {
    static const char *WORD = "CORBIE NEST";
    int inner = g_box.bw - 4;
    for (int gap = 1; gap >= 0; gap--) {
        sbuf r[3]; for (int i = 0; i < 3; i++) sb_init(&r[i]);
        int w = 0;
        for (const char *p = WORD; *p; p++) {
            size_t g = 0;
            while (BLOCK_FONT[g].ch != *p) g++;
            int gw = 0;
            for (int i = 0; i < 3; i++) if (plain_width(BLOCK_FONT[g].row[i]) > gw) gw = plain_width(BLOCK_FONT[g].row[i]);
            for (int i = 0; i < 3; i++) {
                if (p != WORD && gap) sb_putc(&r[i], ' ');
                sb_puts(&r[i], BLOCK_FONT[g].row[i]);
                for (int c = plain_width(BLOCK_FONT[g].row[i]); c < gw; c++) sb_putc(&r[i], ' ');
            }
            w += gw + (p != WORD && gap ? 1 : 0);
        }
        if (w <= inner) {
            for (int i = 0; i < 3; i++) { box_add(1, C_BOLD "%s%s" C_RESET, th_fg(g_theme->brand), r[i].data ? r[i].data : ""); }
            for (int i = 0; i < 3; i++) sb_free(&r[i]);
            return true;
        }
        for (int i = 0; i < 3; i++) sb_free(&r[i]);
    }
    return false;
}

/* the box's items, read now: the model, the host, the advisor, the mode; and the two warnings */
static void banner_items(bool need_ollama, int ok) {
    g_host_note[0] = g_advisor_note[0] = 0;
    box_title();   /* the block letters, when the box is wide enough (the name is on the line below either way) */
    box_add(1, C_BOLD "Corbie Nest" C_RESET " v%s — a coding agent for local and hosted models", CORBIE_VERSION);
    for (int r = 0; r < CROW_ROWS; r++) { box_add(2, ""); g_box.it[g_box.n - 1].crow = r; }
    box_add(0, "");   /* a gap between the crow and the lines below it */
    const char *eff = model_set() ? effort_resolve(&g_model_info, effort_get(g_cfg.model), NULL) : NULL;
    box_add(0, C_DIM "model:" C_RESET " %s%s" C_DIM " · ctx %s%s%s%s%s" C_RESET, model_set() ? g_cfg.model : "(none)", g_model_tools ? "" : C_DIM " (chat-only)" C_RESET,
            fmt_ctx(g_cfg.num_ctx), g_model_max_ctx > 0 ? " of " : "", g_model_max_ctx > 0 ? fmt_ctx(g_model_max_ctx) : "", eff ? " · effort " : "", eff ? eff : "");
    if (g_cfg.advisor) {
        /* a hosted advisor without its key is one that will not answer: say so here, not at the first consultation.
         * The same variable already named for the working model is not said again. */
        const provider_def *pv = provider_find(g_cfg.advisor, NULL);
        const char *key = pv ? getenv(pv->key_env) : NULL;
        if (pv && !(key && *key)) {
            char lead[96]; snprintf(lead, sizeof lead, "%s is not set", pv->key_env);
            if (!(g_model_bad && strstr(g_model_err, lead)))
                snprintf(g_advisor_note, sizeof g_advisor_note, C_YELLOW "%s is not set — export it before starting corbienest" C_RESET, pv->key_env);
        }
        box_add(0, C_DIM "advisor:" C_RESET " %s%s%s", g_cfg.advisor,
                g_cfg.advisor_guidance != GUIDANCE_NORMAL ? C_DIM " · guidance " C_RESET : "", g_cfg.advisor_guidance != GUIDANCE_NORMAL ? advisor_guidance()->name : "");
    }
    if (model_hosted()) {
        const provider_def *pv = provider_find(g_cfg.model, NULL);
        const char *key = pv ? getenv(pv->key_env) : NULL;
        box_add(0, C_DIM "api:  " C_RESET " %s · %s %s", pv ? provider_base_url(pv) : "", pv ? pv->key_env : "", key && *key ? C_GREEN "set" C_RESET : C_RED "not set" C_RESET);
        if (need_ollama) box_add(0, C_DIM "host: " C_RESET " %s %s" C_DIM " (the advisor)" C_RESET, g_cfg.host, ok == 0 ? C_GREEN "● connected" C_RESET : C_RED "● unreachable" C_RESET);
    } else {
        if (model_set()) box_add(0, C_DIM "host: " C_RESET " %s %s", g_cfg.host, ok == 0 ? C_GREEN "● connected" C_RESET : C_RED "● unreachable" C_RESET);   /* no model yet: Ollama was not asked */
        host_warning_text(g_host_note, sizeof g_host_note);
    }
    box_add(0, C_DIM "cwd:  " C_RESET " %s%s", g_cwd, g_project_instructions ? C_DIM " (project instructions loaded)" C_RESET : "");
    if (g_cfg.mode != MODE_MANUAL) box_add(0, C_DIM "mode:  " C_RESET " %s%s" C_RESET, g_cfg.mode == MODE_AUTO ? C_RED : g_cfg.mode == MODE_PLAN ? C_CYAN : C_ORANGE, mode_label(g_cfg.mode));
    box_add(0, C_DIM "ui:   " C_RESET " %s" C_DIM " · /ui to switch" C_RESET, g_ui_nc ? "notcurses" : "ansi");
}

/* the box as a modal: animated while it is up, on a screen a person watches (the prompt's tick). Without a
 * screen to put it on, its lines go to the transcript as they always did. */
static void banner_modal(bool animate) {
    int frame, spark;
    box_state(0, !animate, &frame, &spark);
    int H = box_lines(frame, spark);
    const char *ls[BOX_ROWS];
    for (int i = 0; i < H; i++) ls[i] = g_box_out[i].data ? g_box_out[i].data : "";
    if (term_banner_show(ls, H, g_box.bw)) { if (animate) term_tick_set(banner_tick); return; }
    for (int i = 0; i < H; i++) printf("%s\n", ls[i]);
}

void banner(void) {
    bool need_ollama = ollama_needed();
    char ver[128] = "";
    int ok = need_ollama ? ollama_ping(ver, sizeof ver) : 0;
    banner_size();
    banner_items(need_ollama, ok);
    /* the transcript keeps one line for it; the box is the modal (/banner brings it back) */
    printf(C_BOLD "Corbie Nest" C_RESET C_DIM " v%s · /banner shows the box again" C_RESET "\n", CORBIE_VERSION);
    if (g_advisor_note[0]) printf("%s\n", g_advisor_note);
    if (g_host_note[0]) printf("%s\n", g_host_note);
    if (!model_set()) printf(C_YELLOW "%s" C_RESET "\n", g_model_err);
    if (need_ollama && ok != 0) {
        if (model_hosted()) printf(C_YELLOW "cannot reach ollama at %s: %s — the advisor's consultations need it" C_RESET "\n" C_DIM "start it with `ollama serve`, or set the host with /host or OLLAMA_HOST" C_RESET "\n", g_cfg.host, ver);
        else printf(C_RED "cannot reach ollama at %s: %s" C_RESET "\n" C_DIM "start it with `ollama serve`, or set the host with /host or OLLAMA_HOST" C_RESET "\n", g_cfg.host, ver);
    }
    bool animate = g_cfg.interactive && (g_ui_nc || term_is_fullscreen());
    banner_modal(animate);
    if (animate) term_banner_dismiss_on_key();
    printf(C_DIM "/help for commands · @file to attach · !cmd for shell · shift+tab to switch mode · Ctrl-D to quit" C_RESET "\n\n");
}

/* /banner: the box again, as the modal (its animation with it) */
void cmd_banner(void) {
    bool need_ollama = ollama_needed();
    char ver[128] = "";
    int ok = need_ollama ? ollama_ping(ver, sizeof ver) : 0;
    banner_size();
    banner_items(need_ollama, ok);
    bool animate = g_cfg.interactive && (g_ui_nc || term_is_fullscreen());
    banner_modal(animate);
}

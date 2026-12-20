/* Terminal handling: raw mode, key decoding, a small multi-line line editor
 * (linenoise-style, UTF-8 aware) with history + slash-command completion,
 * an interactive list picker, and a streaming markdown-ish printer. */
#define _GNU_SOURCE
#include "common.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

static struct termios g_orig;
static bool g_have_orig = false, g_raw = false;
bool g_ui_nc = false;   /* the notcurses frontend is the screen (term_nc.c): every term_* below that differs asks it */
bool term_confirm_quiet = false;   /* see common.h */
static int vis_width(const char *s);   /* display width of a UTF-8 string, ignoring SGR escapes */
static volatile sig_atomic_t g_winch = 0;
static void sb_hook_stdout(void);       /* scrollback capture (see "scrollback" below) */
static void sb_pause(bool on);
static bool g_sb_pause = false;         /* ... is off: what is written is not conversation output */
static void sb_note(const char *text);
static size_t u8_next(const char *s, size_t pos, size_t len);
static size_t u8_prev(const char *s, size_t pos);
static bool is_word(char c);
static size_t vis_offset(const char *s, size_t len, int col);
static int vis_width_n(const char *s, size_t len);

static void term_size(int *rows, int *cols);
static void term_banner_hide(void);
static void term_overlay_close(void);
static char *term_ask_line(const char *prompt);
static void nc_echo_line(const char *prompt, const char *s);
static void on_winch(int s) { (void)s; g_winch = 1; }

/* ---------- trace (CORBIENEST_TRACE=FILE) ----------
 * A drawing problem that shows in one terminal and not in another cannot be found by reading
 * the code, and "it looks wrong when I scroll" is nothing to go by. With CORBIENEST_TRACE set,
 * everything written to the terminal and everything read from it goes to that file as it
 * happens, with the time and the layout it was drawn for: tools/trace_replay.py plays the file
 * back into any terminal of the same size, and what the keyboard and the mouse really sent can
 * be read off it. One record per line, "<ms since the start> <kind> <payload>":
 *   O  bytes written to the terminal
 *   H  conversation output held back while scrolled back (recorded, not painted)
 *   I  bytes read from the terminal: keys, mouse reports
 *   L  the layout changed: the size, the scroll region, the rows of the chrome
 *   V  the scrollback viewer moved or was left          B  the status bar's activity label
 *   S  scrollback lines spilled to the file or loaded back from it (sb_spill_oldest, term_sb_load_older)
 *   N  an input event as notcurses decoded it (its thread reads the terminal, so that UI has no I records),
 *      and where a left press landed against the modal that was up (term_trace_note() from term_nc.c)
 * Bytes stand for themselves, except control characters and the backslash: \e \n \r \t \\ \xHH.
 * The file holds the conversation and all that was typed, so it is created readable by its owner
 * alone, and it is theirs to pass on or not. */
static FILE *g_trace = NULL;
static const char *g_trace_path = NULL;
static struct timeval g_trace_t0;

static void trace_stamp(char kind) {
    struct timeval t; gettimeofday(&t, NULL);
    fprintf(g_trace, "%.3f %c ", (double)(t.tv_sec - g_trace_t0.tv_sec) * 1e3 + (double)(t.tv_usec - g_trace_t0.tv_usec) / 1e3, kind);
}
static void trace_bytes(char kind, const void *data, size_t n) {
    if (!g_trace) return;
    trace_stamp(kind);
    for (const unsigned char *p = data, *e = p + n; p < e; p++) {
        if (*p == 27) fputs("\\e", g_trace);
        else if (*p == '\n') fputs("\\n", g_trace);
        else if (*p == '\r') fputs("\\r", g_trace);
        else if (*p == '\t') fputs("\\t", g_trace);
        else if (*p == '\\') fputs("\\\\", g_trace);
        else if (*p < 32 || *p == 127) fprintf(g_trace, "\\x%02x", *p);
        else fputc(*p, g_trace);
    }
    fputc('\n', g_trace); fflush(g_trace);   /* (as it happens: the trace of a hang or a crash ends where that did) */
}
static void trace_note(char kind, const char *fmt, ...) {
    if (!g_trace) return;
    trace_stamp(kind);
    va_list ap; va_start(ap, fmt); vfprintf(g_trace, fmt, ap); va_end(ap);
    fputc('\n', g_trace); fflush(g_trace);
}
static void trace_open(void) {
    const char *path = getenv("CORBIENEST_TRACE");
    if (!path || !*path) return;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);   /* (not handed down to the commands the tools run) */
    if (fd < 0 || !(g_trace = fdopen(fd, "w"))) {
        fprintf(stderr, "corbienest: cannot write the trace to %s: %s\n", path, strerror(errno));
        if (fd >= 0) close(fd);
        return;
    }
    g_trace_path = path;
    gettimeofday(&g_trace_t0, NULL);
    int rows, cols; term_size(&rows, &cols);
    const char *term = getenv("TERM");
    trace_note('#', "corbienest %s trace 1 · TERM=%s · %d rows x %d columns", CORBIE_VERSION, term ? term : "", rows, cols);
}
const char *term_trace_path(void) { return g_trace_path; }
void term_trace_note(char kind, const char *fmt, ...) {
    if (!g_trace) return;
    trace_stamp(kind);
    va_list ap; va_start(ap, fmt); vfprintf(g_trace, fmt, ap); va_end(ap);
    fputc('\n', g_trace); fflush(g_trace);
}

/* read() from the terminal: every place that takes input goes through here, so the trace has it */
static ssize_t in_read(void *buf, size_t n) {
    ssize_t k = read(STDIN_FILENO, buf, n);
    if (k > 0) trace_bytes('I', buf, (size_t)k);
    return k;
}

/* ---------- a crash or a kill leaves the terminal as it was left ----------
 * atexit() does not run on a fatal signal, and notcurses' own restore is off (NCOPTION_NO_QUIT_SIGHANDLERS).
 * So the handler puts the terminal back with async-signal-safe calls only: the tty's termios, and a fixed
 * string that turns off the modes the program sets (mouse, the kitty and modifyOtherKeys keyboard modes,
 * bracketed paste, the alternate screen). The signal is then raised again with its default action (a core
 * dump, or macOS's crash report). Without this, every key after a crash comes out as escape text. */
#define FATAL_UNDO TERM_FATAL_UNDO
/* SIGTERM and SIGHUP are the background jobs' (tools.c bg_on_signal), which calls term_fatal_restore() itself */
static const int g_fatal_sigs[] = { SIGABRT, SIGBUS, SIGFPE, SIGILL, SIGQUIT, SIGSEGV };
static char g_altstack[64 * 1024];   /* a crash by stack overflow still runs the handler */
/* set while the program has the terminal (raw, full screen or notcurses); cleared by term_restore(). A signal
 * that comes when it has not (a SIGTERM before any screen, a run with -p) writes nothing. */
static volatile sig_atomic_t g_tty_dirty = 0;
static volatile sig_atomic_t g_title_state = 0, g_title_iterm = 0;   /* the window title's state (term_title_set); the fatal handler reads both */

void term_fatal_restore(void) {   /* async-signal-safe: tcsetattr, isatty, write */
    if (!g_tty_dirty) return;
    if (g_ui_nc) nc_fatal_restore();
    else if (g_have_orig) tcsetattr(STDIN_FILENO, TCSANOW, &g_orig);
    if (isatty(STDOUT_FILENO)) {
        ssize_t w = write(STDOUT_FILENO, FATAL_UNDO, sizeof FATAL_UNDO - 1);
        (void)w;   /* nothing more to do if it fails: the process is going down */
        if (g_title_state) {   /* no "working" left on the tab (fixed strings: async-signal-safe) */
            static const char POP[] = "\x1b[23;0t", CLR[] = "\x1b]21337;status=;indicator=;status-color=\x07";
            w = write(STDOUT_FILENO, POP, sizeof POP - 1);
            if (g_title_iterm) w = write(STDOUT_FILENO, CLR, sizeof CLR - 1);
            (void)w;
        }
    }
}

static void on_fatal(int sig) {
    term_fatal_restore();
    signal(sig, SIG_DFL);
    raise(sig);
}

void term_fatal_default(void) {   /* a forked child that is not ours to restore: its signals do what they do */
    for (size_t i = 0; i < sizeof g_fatal_sigs / sizeof g_fatal_sigs[0]; i++) signal(g_fatal_sigs[i], SIG_DFL);
}

static void term_fatal_guard(void) {
    stack_t ss; memset(&ss, 0, sizeof ss);
    ss.ss_sp = g_altstack; ss.ss_size = sizeof g_altstack;
    bool alt = sigaltstack(&ss, NULL) == 0;
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_fatal;
    sa.sa_flags = SA_RESETHAND | (alt ? SA_ONSTACK : 0);
    sigemptyset(&sa.sa_mask);
    for (size_t i = 0; i < sizeof g_fatal_sigs / sizeof g_fatal_sigs[0]; i++) sigaction(g_fatal_sigs[i], &sa, NULL);
}

void term_init(void) {
    trace_open();
    term_fatal_guard();   /* before the notcurses branch: a crash restores the terminal in either UI */
    if (g_ui_nc) { atexit(term_restore); return; }   /* notcurses sets up its own signals and terminal */
    if (tcgetattr(STDIN_FILENO, &g_orig) == 0) g_have_orig = true;
    /* A resize is SIGWINCH. A launcher may have blocked it, and a blocked mask is inherited across exec: then the
     * signal stays pending, no handler runs, and the screen keeps its old size until a key. Let it through. */
    sigset_t winch; sigemptyset(&winch); sigaddset(&winch, SIGWINCH);
    sigprocmask(SIG_UNBLOCK, &winch, NULL);
    signal(SIGWINCH, on_winch);
    atexit(term_restore);
}

void term_raw(bool on) {
    if (g_ui_nc || !g_have_orig) return;   /* notcurses keeps the terminal in its own mode */
    if (on && !g_raw) {
        struct termios t = g_orig;
        t.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
        t.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
        /* keep OPOST/ONLCR so "\n" still becomes CRLF */
        t.c_cc[VMIN] = 1; t.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &t);
        g_raw = true; g_tty_dirty = 1;
        /* bracketed paste stays on for the whole raw session, not only while a prompt is read: a paste during a turn
         * (type-ahead) must come as one marked block, or each of its newlines is an Enter that sends a message */
        fputs("\x1b[?2004h", stdout); fflush(stdout);
    } else if (!on && g_raw) {
        fputs("\x1b[?2004l", stdout); fflush(stdout);
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_orig);
        g_raw = false;
    }
}

void term_restore(void) {
    term_title_set(0);   /* the title as it was (before the terminal is given back) */
    g_tty_dirty = 0;   /* what follows puts the terminal back itself */
    if (g_ui_nc) { nc_stop(); return; }
    term_fullscreen(false);
    if (g_raw) {
        fputs("\x1b[?2004l" C_RESET, stdout);   /* disable bracketed paste */
        fflush(stdout);
        term_raw(false);
    }
}

static void sb_spill_close_at_exit(void);
static void term_size(int *rows, int *cols) {
    if (g_ui_nc && nc_size(rows, cols)) return;
    struct winsize ws;
    int r = 24, c = 80;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) { if (ws.ws_row > 0) r = ws.ws_row; if (ws.ws_col > 0) c = ws.ws_col; }
    if (rows) *rows = r;
    if (cols) *cols = c;
}
int term_width(void) { int c; term_size(NULL, &c); return c; }

/* ---------- key input ---------- */
enum {
    K_NONE = 0, K_UP = 1000, K_DOWN, K_LEFT, K_RIGHT, K_HOME, K_END, K_DEL,
    K_PGUP, K_PGDN, K_ALT_ENTER, K_ESC, K_PASTE_START, K_PASTE_END, K_ALT_B, K_ALT_F, K_ALT_BS,
    K_CTRL_LEFT, K_CTRL_RIGHT, K_SHIFT_TAB,
    K_CTRL_END,                 /* Ctrl+End (CSI 1;5F): back to the newest line when scrolled back; at the end of a line elsewhere, as End */
    K_WHEEL_UP, K_WHEEL_DOWN,   /* the mouse wheel, over the conversation */
    K_CLOSE_X,                  /* the close button "[×]" of a modal (banner, overlay, paste view, menu): a click on it; every modal takes it as its Esc */
    K_MOUSE,                    /* any other mouse report: nothing acts on it */
    K_MOUSE_X10                 /* the old three-byte report: its bytes are still to come */
};

/* ---------- full screen + input field + status bar ---------- */
/* In full-screen mode the app owns the alternate screen. The bottom rows are the app's
 * chrome — the input field (a rule, the prompt, a rule) and the status bar on the last
 * row — and the rows above them form the scrolling region for the conversation. Every
 * redraw that uses "\x1b[J" (erase to end of screen) also wipes the chrome, so the
 * editor / menus append it again after each redraw (see chrome_append). */
static bool g_fs = false;
static int  g_fs_rows = 0, g_fs_cols = 0;   /* size the scroll region was set up for */
static int  g_fs_reserved = 0;              /* ... and how many bottom rows it left out */
static int  g_conv_row = 1, g_conv_col = 1; /* where conversation output continues while the editor owns the cursor */
static long g_live_out = 0;                 /* output tokens of the generation in flight */
static struct timeval g_live_t;             /* last live redraw (throttle) */
static const char *g_busy = NULL;           /* activity label shown (animated) in the bar; NULL = idle */
static struct timeval g_busy_t;             /* last spinner advance (throttle) */
static int g_queue_n;                       /* messages queued while busy (see term_queue_*) */
static int  g_view_top = -1;                /* scrolled back: the first row shown (see "scrolling back"); -1 = the live view */
/* the mouse highlight on the conversation (see "mouse selection" below): a point is a scrollback line and a byte index */
typedef struct { int line; int idx; } ansi_pt;
static bool g_sel_on = false;        /* a highlight is on the conversation */
static bool g_sel_down = false;      /* the button is held: a gesture is in progress */
static bool g_sel_moved = false;     /* the gesture has moved since the press */
static ansi_pt g_sel_a, g_sel_b;     /* where the gesture began and where it is now */
static int g_sel_row = 0;            /* the screen row of the press: a release that did not move is a click there (fold_click) */
static bool g_view_stale = false;           /* ... and its window has to be painted again (the geometry changed) */
static char *g_ov_text = NULL;              /* the overlay's text (term_overlay_show): a centred window over the conversation; NULL = none */
/* the banner's modal (term_banner_show): the box's lines, drawn as they are, with the close button at (g_bn_xr, g_bn_xc) */
static bool g_banner_on = false;
static bool g_bn_key = false;   /* the banner now up goes away with the first key typed (set for the start-up box only) */
static sbuf *g_bn = NULL;
static int g_bn_n = 0, g_bn_bw = 0, g_bn_xr = -1, g_bn_xc0 = -1, g_bn_xc1 = -1;
/* The close button of the modals that are not the banner: where it was painted (screen row, first and last column, 1-based;
 * -1 = none). Set by the drawer, reset when the modal closes; close_hit() checks the cell only while its modal is up. */
enum { MX_OVERLAY, MX_BAND, MX_PASTE, MX_N };
static int g_mx[MX_N][3] = { { -1, -1, -1 }, { -1, -1, -1 }, { -1, -1, -1 } };
static bool g_band_x = false;   /* the band's first row carries a close button: a menu is up (band_set), none otherwise */
static bool g_paste_open = false;   /* the paste view is up */
static char g_view_hint[200];               /* ... and what the line under that window says meanwhile */
static bool field_shown(void);              /* the terminal is tall enough for the input field (else only the bar is kept) */

static char *ta_pending_text(size_t *caret);   /* text typed while busy, not yet submitted (malloc'd or NULL); *caret: its caret's byte offset */

void fmt_tokens(long n, char *out, size_t sz) {
    if (n < 1000) snprintf(out, sz, "%ld", n);
    else if (n < 10000) snprintf(out, sz, "%.1fk", n / 1000.0);
    else if (n < 1000000) snprintf(out, sz, "%ldk", n / 1000);
    else snprintf(out, sz, "%.1fM", n / 1e6);
}

/* Appends the status bar text, at most `cols - 1` visible columns wide. Segments are
 * dropped from the right when the terminal is narrow. */
/* the mode, as the field's rule shows it: an icon, its name, and how to switch it */
static void mode_text(sbuf *o, bool hint) {
    const char *icon, *col, *text;
    switch (g_cfg.mode) {
        case MODE_ACCEPT_EDITS: icon = "⏵⏵"; col = C_ORANGE; text = "accept edits on"; break;
        case MODE_PLAN:         icon = "⏸ "; col = C_CYAN;   text = "plan mode on";    break;
        case MODE_AUTO:         icon = "⏵⏵"; col = C_RED;    text = "auto mode on";    break;
        default:                icon = "⏵ "; col = C_DIM;    text = "manual mode";     break;
    }
    sb_printf(o, "%s%s %s" C_RESET, col, icon, text);
    if (hint) sb_printf(o, "\x1b[38;5;240m (shift+tab to cycle)" C_RESET);   /* a dark grey, more muted than the dim text beside it */
}
/* the mode for the field's lower rule: with its hint when the row has room for it, without when it has not */
int term_mode_text(sbuf *o, int cols) {
    for (int hint = 1; hint >= 0; hint--) {
        sbuf m; sb_init(&m); mode_text(&m, hint);
        int mw = vis_width(m.data);
        if (mw + 2 <= cols) { sb_append(o, m.data, m.len); sb_free(&m); return mw; }
        sb_free(&m);
    }
    return 0;
}

/* the model's name as the bar shows it: the provider's prefix and a ":latest" tag are dropped
 * ("anthropic:claude-haiku-5-5" is "claude-haiku-5-5"; "qwen3:latest" is "qwen3") */
static void model_short(char *out, size_t n, const char *m) {
    const char *p = m;
    if (strchr(m, ':') && provider_find(m, NULL)) p = strchr(m, ':') + 1;
    snprintf(out, n, "%s", p);
    size_t l = strlen(out);
    if (l > 7 && !strcmp(out + l - 7, ":latest")) out[l - 7] = 0;
}

/* the folder (the path is cut from the left) and the git branch, in the muted rose, within maxw columns */
static void loc_text(sbuf *o, int maxw) {
    char cwd[4096];
    if (!getcwd(cwd, sizeof cwd)) snprintf(cwd, sizeof cwd, "?");
    char br[128] = "";
    char tail[160] = "";
    if (git_branch(cwd, br, sizeof br) == 1) snprintf(tail, sizeof tail, "  · branch %s", br);
    size_t w = maxw > 1 ? (size_t)maxw : 1, pl = strlen(cwd), tl = strlen(tail);
    if (tl > w) {
        size_t cut = w;
        while (cut > 0 && ((unsigned char)tail[cut] & 0xC0) == 0x80) cut--;
        tail[cut] = 0; tl = cut;
    }
    char shown[4200];
    if (pl + tl > w) {
        size_t keep = w > tl + 1 ? w - tl - 1 : 0;   /* one column for the … */
        if (keep > pl) keep = pl;
        const char *q = cwd + (pl - keep);
        while (*q && (*q & 0xC0) == 0x80) q++;   /* not in the middle of a character */
        snprintf(shown, sizeof shown, "…%s", q);
    } else snprintf(shown, sizeof shown, "%s", cwd);
    sb_printf(o, "%s%s%s" C_RESET, th_fg(g_theme->loc), shown, tail);   /* the location line: a muted rose, a tint not an accent */
}

static void bar_build(sbuf *o, int cols) {
    if (g_view_top >= 0 && !field_shown()) {   /* scrolled back on a terminal too short for a line that says so (view_note): the bar does */
        sbuf t; sb_init(&t);
        sb_puts(&t, g_view_hint);
        if (vis_width(t.data) > cols - 1) { t.len = vis_offset(t.data, t.len, cols - 2); t.data[t.len] = 0; sb_puts(&t, "…"); }
        sb_printf(o, C_DIM "%s" C_RESET, t.data); sb_free(&t); return;
    }
    char mshort[200];
    const char *model = "(no model)";
    if (g_cfg.model && *g_cfg.model) { model_short(mshort, sizeof mshort, g_cfg.model); model = mshort; }
    char mbuf[384];   /* tier (Google) and effort go with the model's name: they govern price and speed */
    const char *tier = NULL;
    if (g_cfg.model && *g_cfg.model) {
        const char *mid = NULL;
        const provider_def *pv = provider_find(g_cfg.model, &mid);
        if (pv && !strcmp(pv->name, "google")) {
            tier = provider_service_tier(pv, mid);
            if (!tier) tier = "standard";
        }
    }
    const char *eff = g_cfg.model && *g_cfg.model ? effort_resolve(&g_model_info, effort_get(g_cfg.model), NULL) : NULL;
    if (tier && eff) { snprintf(mbuf, sizeof mbuf, "%s %s · %s", model, tier, eff); model = mbuf; }
    else if (tier)   { snprintf(mbuf, sizeof mbuf, "%s %s", model, tier); model = mbuf; }
    else if (eff)    { snprintf(mbuf, sizeof mbuf, "%s · %s", model, eff); model = mbuf; }
    char tin[32], tout[32], ttot[32];
    long out_now = g_session.eval_tokens + g_live_out;
    /* the input the model read is the total: the part it had from the prompt cache is shown on its own (⟳), so ↑ is what was billed as input */
    long cached = g_session.cache_read > 0 ? g_session.cache_read : 0;
    long input_now = g_session.prompt_tokens > cached ? g_session.prompt_tokens - cached : 0;
    fmt_tokens(input_now, tin, sizeof tin);
    fmt_tokens(out_now, tout, sizeof tout);
    fmt_tokens(g_session.prompt_tokens + out_now, ttot, sizeof ttot);
    char ctx[32] = "";
    if (g_cfg.num_ctx > 0 && g_session.last_prompt_tokens > 0)
        snprintf(ctx, sizeof ctx, "ctx %d%%", (int)(100.0 * g_session.last_prompt_tokens / g_cfg.num_ctx));
    /* segments in priority order: model, tokens, ctx; then the queue. The folder and branch are at the right end. */
    char seg_tok[96], seg_tok_long[192];
    snprintf(seg_tok, sizeof seg_tok, "%s tokens", ttot);
    if (cached) { char tc[32]; fmt_tokens(cached, tc, sizeof tc); snprintf(seg_tok_long, sizeof seg_tok_long, "%s tokens ↑%s ⟳ %s ↓%s", ttot, tin, tc, tout); }
    else snprintf(seg_tok_long, sizeof seg_tok_long, "%s tokens ↑%s ↓%s", ttot, tin, tout);
    #define SEP_W 3   /* " │ " */
    /* the folder and branch take the right end; the segments have what is left */
    sbuf loc; sb_init(&loc);
    loc_text(&loc, (cols - 1) * 2 / 3);   /* two thirds of the row at most: the branch stays whole where it can */
    int lw = vis_width(loc.data ? loc.data : "");
    int room = cols - 1 - (lw ? lw + 1 : 0);
    int used = 0;
    sb_puts(o, " "); used = 1;
    /* model (truncate if needed) */
    {
        int mw = vis_width(model), avail = room - used - SEP_W;
        if (avail >= 6) {
            sb_puts(o, " ");
            if (mw <= avail) { sb_puts(o, model); used += 1 + mw; }
            else {   /* keep the tail, e.g. ":7b" is more useful than the registry prefix */
                int cut = mw - (avail - 1);
                const char *p = model; while (cut > 0 && *p) { if (((unsigned char)p[1] & 0xC0) != 0x80) cut--; p++; }
                while (*p && ((unsigned char)*p & 0xC0) == 0x80) p++;
                sb_printf(o, "…%s", p); used += 1 + avail;
            }
        }
    }
    /* tokens */
    {
        int lw2 = vis_width(seg_tok_long), sw = vis_width(seg_tok), avail = room - used - SEP_W;
        const char *pick = lw2 <= avail ? seg_tok_long : sw <= avail ? seg_tok : NULL;
        if (pick) {
            sb_puts(o, C_DIM " │ " C_RESET);
            if (g_live_out) sb_printf(o, C_ORANGE "%s" C_RESET, pick); else sb_puts(o, pick);
            used += SEP_W + vis_width(pick);
        }
    }
    if (ctx[0]) {
        int cw = vis_width(ctx), avail = room - used - SEP_W;
        if (cw <= avail) {
            int pct = atoi(ctx + 4);
            sb_puts(o, C_DIM " │ " C_RESET);
            sb_printf(o, "%s%s" C_RESET, pct >= 85 ? C_YELLOW : "", ctx);
            used += SEP_W + cw;
        }
    }
    /* queued messages (typed + Enter while the model was busy) */
    if (g_queue_n) {
        char q[32]; snprintf(q, sizeof q, "%d queued", g_queue_n);
        int qw = vis_width(q), avail = room - used - SEP_W;
        if (qw <= avail) { sb_puts(o, C_DIM " │ " C_RESET); sb_printf(o, C_ORANGE "%s" C_RESET, q); used += SEP_W + qw; }
    }
    if (lw) {
        for (int i = used; i < cols - 1 - lw; i++) sb_putc(o, ' ');
        sb_append(o, loc.data, loc.len);
    }
    sb_free(&loc);
    #undef SEP_W
}

/* ---------- the input field ----------
 * The bottom of the screen always shows the prompt, framed by a rule above and below,
 * with the status bar underneath — so it is visible that input is accepted even while
 * the model works (Claude Code does the same):
 *
 *     ──────────────────────────────────────────
 *     ❯ what you are typing
 *     ──────────────────────────────────────────
 *      ⏵  manual mode │ qwen2.5-coder:7b │ 4.3k tokens
 *
 * The editor (readline_impl) draws into it and owns the cursor there (g_field_focus);
 * while the model works the field shows the type-ahead instead, so keystrokes are
 * visible before Enter turns them into a queued message. The field grows with the text
 * up to FIELD_MAX_ROWS rows (then it scrolls, keeping the cursor row visible), and the
 * scroll region shrinks to match (see layout_sync).
 * All of this is drawn with absolute cursor moves inside sb_pause(): it is not
 * conversation content, and the DECSC slot belongs to the editor (see conv_save). */
#define FIELD_MAX_ROWS 10
static const char *FIELD_PROMPT = C_BOLD C_ORANGE "❯ " C_RESET;
static const char *g_field_prompt = NULL;   /* NULL = FIELD_PROMPT (the editor overrides it for Ctrl-R) */
static const char *field_prompt(void) { return g_field_prompt ? g_field_prompt : FIELD_PROMPT; }
static int  g_field_rows = 1;          /* input rows the field currently shows */
static bool g_field_focus = false;     /* the editor owns the terminal cursor */
/* The cursor while a turn runs rests in the input field, on the type-ahead's caret, so the user sees where
 * typing goes. Conversation output is written at the transcript's end, so the cursor is moved there first
 * (sb_write_fn) and parked back afterwards. g_away: the cursor is not known to be at the transcript's end.
 * g_no_park: a question or menu is up and owns the cursor. */
static bool g_away = false;
static int  g_no_park = 0;
static int  g_ta_caret_row = -1, g_ta_caret_col = 0;   /* the type-ahead's caret, 1-based, as field_draw put it */
static bool want_box(void);
static void transcript_move(sbuf *o, bool flush);
static void box_move(sbuf *o);
static void chrome_park(sbuf *o);
static const char *g_field_text = "";  /* text shown in the field (the editor's buffer) */
static size_t g_field_len = 0, g_field_cur = 0;
static int  g_field_view = 0;          /* first visible wrapped row, when the text is taller */

/* Suggestions while a "/command" or an "@file" is being typed (see "suggestions" below). They
 * are chrome too: their rows sit between the field's lower rule and the status bar. */
#define SUG_MAX_ROWS 8
static term_sug *g_sug = NULL;         /* what term_suggest offered for the word at the cursor */
static int    g_sug_n = 0;
static int    g_sug_sel = -1;          /* the highlighted one; -1 = none, the list is only a preview */
static int    g_sug_top = 0;           /* first one shown, when there are more than fit */
static size_t g_sug_from = 0;          /* where the word they would replace starts */
static int    g_sug_rows = 0;          /* rows of the chrome the list holds */
/* A menu under the field (the pickers, the task list, the permission question): the lines of its text, held in rows of
 * the chrome between the field and the bar, where the suggestion list goes (and instead of it: a menu has the keys). The
 * height is fixed when it opens, so a filter that narrows the items does not move the conversation. */
static char  *g_band_text = NULL;      /* the menu's lines, each ended by \n, with their escapes */
static int    g_band_n = 0;            /* … and their number */
static int    g_band_rows = 0;         /* rows of the chrome it holds: its lines, cut to the room there is */
/* the agents strip: the running tasks, one row each, between the field and the status bar (main.c
 * supplies the lines through term_agents_strip). It grows with the room under the conversation;
 * g_strip_sel is the row the keys are on (-1: the field). */
#define STRIP_KEEP 8   /* conversation rows left alone when the strip grows */
static sbuf g_strip;
static int  g_strip_rows = 0, g_strip_sel = -1;
static int  g_strip_limit = -1;   /* notcurses sets how many rows fit this frame; -1 until it does */
int  (*term_agents_strip)(sbuf *o, int cols, int max) = NULL;
void (*term_agents_open)(int idx) = NULL;
static char  *g_ta_sug_for = NULL;     /* the list is the type-ahead's (the model is working): the text it is for */
static void sug_draw(sbuf *o, int row);
static void band_draw(sbuf *o, int row);
static int band_room(void);
static void band_set(const char *text);
static void band_clear(void);
static void sug_clear(void);
static void put_clipped(sbuf *o, const char *s, int w, bool keep_tail);
static void ta_sug_sync(void);
static bool ta_sug_key(int k);

/* rows the app owns at the bottom: the two rules, the input rows, the suggestions and the
 * status bar — and, while the conversation is scrolled back, a line above them that says so
 * (view_note). On a terminal too short to spare them, only the bar is kept. */
#define FIELD_MIN_ROWS 6
static bool field_shown(void) { return g_fs && g_fs_rows >= FIELD_MIN_ROWS; }
static int fs_reserved_for(int rows) { return g_fs && rows >= FIELD_MIN_ROWS ? g_field_rows + 3 + g_sug_rows + g_band_rows + g_strip_rows + (g_view_top >= 0) : 1; }
static int fs_reserved(void) { return fs_reserved_for(g_fs_rows); }
/* last row of the scrolling region (the conversation) */
static int fs_region(void) { int r = g_fs_rows - fs_reserved(); return r < 1 ? 1 : r; }

/* The field's text wrapped at `width` columns, starting at column `col0`, at word boundaries: a row breaks
 * after its last space, and a word longer than a row is cut. Walks the text once: the (row, col) reached
 * at byte `target`, and the byte where row `want` starts (-1 when `want` is not reached: start_out is then
 * len). Shared by the ANSI field, the editor's cursor arithmetic and the notcurses field (term_wrap). */
void term_wrap(const char *s, size_t len, int width, int col0, size_t target, int want, size_t *start_out, int *row_out, int *col_out) {
    if (width < 1) width = 1;
    int r = 0, c = col0;
    if (c >= width) { r = c / width; c %= width; }
    size_t rowstart = 0, brk = (size_t)-1;   /* brk: byte after the last space of this row (a break point) */
    int brk_c = 0;                           /* the column that break point is at */
    size_t start = len; bool have_start = false;
    if (want == 0) { start = 0; have_start = true; }
    size_t i = 0;
    while (i <= len) {
        if (i == target || i == len) break;
        unsigned char ch = (unsigned char)s[i];
        if (ch == '\n') {
            r++; c = 0; i++; rowstart = i; brk = (size_t)-1;
            if (!have_start && r == want) { start = i; have_start = true; }
            continue;
        }
        size_t nx = u8_next(s, i, len);
        if (c + 1 > width) {                 /* the character does not fit: break at the last space, or cut here */
            if (brk != (size_t)-1 && brk > rowstart) {
                r++; c = c - brk_c; rowstart = brk; brk = (size_t)-1;
                if (!have_start && r == want) { start = rowstart; have_start = true; }
            } else {
                r++; c = 0; rowstart = i;
                if (!have_start && r == want) { start = i; have_start = true; }
            }
        }
        c++;
        if (ch == ' ') { brk = nx; brk_c = c; }
        i = nx;
    }
    if (c >= width) { /* the cursor at the very edge of a full row stays on it */ }
    *row_out = r; *col_out = c;
    if (start_out) *start_out = have_start ? start : len;
}
static void wrap_pos(const char *s, size_t len, int width, int col0, int *row, int *col) {
    term_wrap(s, len, width, col0, len, -1, NULL, row, col);
}

/* byte offset where wrapped row `want` of the field text starts */
static size_t field_row_start(int width, int col0, int want) {
    if (want <= 0) return 0;
    size_t st = g_field_len; int r, c;
    term_wrap(g_field_text, g_field_len, width, col0, g_field_len, want, &st, &r, &c);
    return st;
}

/* How many rows the current field text needs, and where its cursor sits. */
/* the field is a box: "│ " before its text and " │" after it, so the text starts at column FIELD_X0 + 1
 * and is field_width() columns wide */
#define FIELD_X0 2
static int field_width(void) { int w = g_fs_cols - 2 * FIELD_X0; return w > 2 ? w : 2; }
static void field_metrics(int *need, int *crow, int *ccol) {
    int width = field_width();
    int plen = vis_width(field_prompt());
    int erow, ecol;
    wrap_pos(g_field_text, g_field_len, width, plen, &erow, &ecol);
    wrap_pos(g_field_text, g_field_cur, width, plen, crow, ccol);
    (void)ecol;
    *need = erow + 1;
}

/* Recompute how tall the field and the suggestions under it have to be; returns true when
 * that changed (the caller re-applies the scroll region through layout_sync). */
static bool field_sync_rows(void) {
    int need, crow, ccol;
    field_metrics(&need, &crow, &ccol);
    int max = FIELD_MAX_ROWS;
    if (max > g_fs_rows - FIELD_MIN_ROWS) max = g_fs_rows - FIELD_MIN_ROWS;   /* always leave room to read */
    if (max < 1) max = 1;
    int rows = need < max ? need : max;
    if (crow < g_field_view) g_field_view = crow;
    if (crow >= g_field_view + rows) g_field_view = crow - rows + 1;
    if (g_field_view > need - rows) g_field_view = need - rows;
    if (g_field_view < 0) g_field_view = 0;
    /* The suggestions get what the terminal can spare beyond that. While the list is up it does
     * not shrink again: the field would jump with every letter that narrows it down. */
    int sug = 0, band = 0;
    if (g_band_n > 0) {   /* a menu is up: it has the rows and the keys, no suggestions meanwhile */
        band = g_band_n;
        if (band > g_fs_rows - FIELD_MIN_ROWS - rows) band = g_fs_rows - FIELD_MIN_ROWS - rows;
        if (band < 2) band = 0;
    } else if (g_sug_n > 0) {
        sug = (g_sug_n < SUG_MAX_ROWS ? g_sug_n : SUG_MAX_ROWS) + 1;   /* + the row that says which keys work */
        if (sug < g_sug_rows) sug = g_sug_rows;
        if (sug > g_fs_rows - FIELD_MIN_ROWS - rows) sug = g_fs_rows - FIELD_MIN_ROWS - rows;
        if (sug < 2) sug = 0;
    }
    if (rows == g_field_rows && sug == g_sug_rows && band == g_band_rows) return false;
    g_field_rows = rows; g_sug_rows = sug; g_band_rows = band;
    return true;
}

/* A paste of more than a few lines is shown in the field as a token, "[Pasted text #K +N lines]",
 * and the text is kept here until the prompt is submitted (paste_expand() puts it back). */
typedef struct { char *text; int lines; } paste_rec;
static paste_rec g_paste[PASTE_MAX]; static int g_paste_n = 0;   /* this prompt's pastes, K = index + 1 */
static void paste_reset(void) { for (int i = 0; i < g_paste_n; i++) free(g_paste[i].text); g_paste_n = 0; }

static bool g_ready = false;   /* the top-level prompt is waiting: the field's rules are green and say [ready] */

/* The line the conversation gets under it while it is scrolled back: where the window is and how
 * to get back. It is a row of its own, which the region gives up for as long as one reads. The
 * bar is not the place: mode, tokens and what the model is doing are looked for there, scrolled
 * back or not, and a bar that turns into something else looks like a drawing error. */
static void view_note(sbuf *o, int row) {
    sb_printf(o, "\x1b[%d;1H" C_DIM " ", row);
    put_clipped(o, g_view_hint, g_fs_cols - 2, false);
    sb_puts(o, C_RESET "\x1b[K");
}

static int field_top(void) { return g_fs_rows - g_field_rows - 2 - g_sug_rows - g_band_rows - g_strip_rows; }   /* row of the upper rule (the bar is the last row, below the field's lower rule and the suggestions) */

/* Append text[from, from + n) with the "@path" mentions that name something that is there in
 * colour: a mention that took is one the message will carry, and one that did not is a typo
 * seen before it is sent. The escapes take no columns, so the wrapping worked out for the plain
 * text still holds. A "/command" or a "!line" has no mentions: those are not expanded. */
#define MENTION_MAX 16
static int field_mentions(const char *text, size_t len, size_t (*sp)[2]) {
    return len && text[0] != '/' && text[0] != '!' ? mention_spans(text, len, sp, MENTION_MAX) : 0;
}
/* what is typed in the field: the theme's text colour on the window's own background (no fill; notcurses does the same) */
static void put_field_on(sbuf *o, const char *text) {   /* a `!command` is typed in the shell line's colour, as it is shown once sent */
    sb_puts(o, th_fg(text && text[0] == '!' ? g_theme->shell_text : g_theme->field_text));
}
/* kind[i] 1 = a paste token (reverse video), anything else a mention (cyan); kind may be NULL */
static void put_mentions(sbuf *o, const char *text, size_t from, size_t n, size_t (*sp)[2], const int *kind, int ns) {
    size_t at = from, end = from + n;
    for (int i = 0; i < ns && at < end; i++) {
        if (sp[i][1] <= at) continue;
        if (sp[i][0] >= end) break;
        size_t a = sp[i][0] > at ? sp[i][0] : at, b = sp[i][1] < end ? sp[i][1] : end;
        sb_append(o, text + at, a - at);
        if (kind && kind[i] == 1) { sb_puts(o, "\x1b[7m"); sb_append(o, text + a, b - a); sb_puts(o, "\x1b[27m"); }
        else { sb_puts(o, C_CYAN); sb_append(o, text + a, b - a); sb_puts(o, th_fg(g_theme->field_text)); }
        at = b;
    }
    if (at < end) sb_append(o, text + at, end - at);
}

/* Draw the field with absolute moves. `typed` is the type-ahead shown when the editor
 * is not the one holding the field (i.e. the model is working). A field that shrinks hands
 * its upper rows back to the conversation; layout_sync() paints those again, so nothing the
 * field drew there stays behind. */
static long mono_ms(void);
#define PARALLEL_LABEL "[parallel]"
#define RAINBOW_MS 80   /* the ANSI prompt redraws the label this often while /effort parallel is on (the notcurses loop redraws on its own) */
int term_parallel_text(sbuf *o, long ms) {
    if (!g_cfg.parallel_tasks) return 0;
    int i = 0;
    for (const char *p = PARALLEL_LABEL; *p; p++, i++) sb_printf(o, "%s%c", th_fg(rainbow_rgb(i, ms)), *p);
    sb_puts(o, C_RESET);
    return i;
}
/* the top or bottom edge of the field: rounded corners, green while the prompt waits */
static void field_edge(sbuf *o, int row, bool top) {
    sb_printf(o, "\x1b[%d;1H%s%s", row, th_fg(g_ready ? g_theme->edge_ready : g_theme->edge_idle), top ? "╭" : "╰");
    for (int i = 0; i < g_fs_cols - 2; i++) sb_puts(o, "─");
    sb_puts(o, top ? "╮" : "╯");
    sb_puts(o, C_RESET);
}
/* rows the strip may take: what is left after the field, the suggestions, the bar and a conversation
 * tall enough to read. Notcurses says how many fit (its field height is its own); 0 draws nothing. */
void term_strip_limit(int rows) { g_strip_limit = rows < 0 ? 0 : rows; }
static int strip_budget(void) {
    if (g_ui_nc) return g_strip_limit < 0 ? 0 : g_strip_limit;
    if (!g_fs || g_fs_rows < FIELD_MIN_ROWS) return 0;
    int chrome = g_field_rows + 3 + g_sug_rows + g_band_rows + (g_view_top >= 0);   /* the field's box, the suggestions or a menu, the bar, the scroll note */
    int room = g_fs_rows - chrome - STRIP_KEEP;
    int fit = g_fs_rows - chrome - 1;   /* never less than one conversation row */
    if (fit < 1) fit = 1;
    if (room > fit) room = fit;
    if (room < 1) room = 1;
    return room;
}
/* the strip's lines, from the running tasks; the selected row is highlighted */
static void strip_refresh(void) {
    sb_clear(&g_strip);
    int budget = strip_budget();
    int rows = (g_fs || g_ui_nc) && term_agents_strip && budget > 0 ? term_agents_strip(&g_strip, term_width(), budget) : 0;
    g_strip_rows = rows;
    if (g_strip_sel >= rows) g_strip_sel = rows - 1;
    if (rows == 0) g_strip_sel = -1;
}
static void strip_draw(sbuf *o, int top) {
    if (!g_strip_rows) return;
    const char *p = g_strip.data ? g_strip.data : "";
    int cols = g_fs_cols > 1 ? g_fs_cols : 1;
    for (int i = 0; i < g_strip_rows; i++) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        sbuf line; sb_init(&line);
        sb_append(&line, p, len);
        sb_printf(o, "\x1b[%d;1H", top + i);
        if (i == g_strip_sel) sb_puts(o, th_bg(g_theme->select));   /* the row the keys are on: a dark band, padded with spaces */
        sb_append(o, line.data ? line.data : "", line.len);
        for (int w = vis_width(line.data ? line.data : ""); w < cols; w++) sb_putc(o, ' ');
        sb_puts(o, C_RESET);
        sb_free(&line);
        p = e ? e + 1 : p + len;
    }
}
static void field_draw(sbuf *o, const char *typed, size_t caret) {
    if (!g_fs || g_fs_rows < FIELD_MIN_ROWS) return;
    int top = field_top();
    g_ta_caret_row = top + 1;   /* where the caret is when nothing is typed: after the prompt (the typed branch moves it) */
    g_ta_caret_col = FIELD_X0 + (g_field_view ? 0 : vis_width(field_prompt())) + 1;
    int width = field_width();
    if (g_view_top >= 0) view_note(o, top - 1);
    field_edge(o, top, true);
    int rc = g_fs_cols - 7 - 1;   /* where [ready] starts, upper right, two cells in from the edge (as the mode is on the lower rule) */
    if (g_ready && rc >= 1) sb_printf(o, "\x1b[%d;%dH%s[ready]" C_RESET, top, rc, th_fg(g_theme->edge_ready));
    if (g_cfg.parallel_tasks) {   /* [parallel] in an animated rainbow, before [ready] (or at its place while the model works) */
        sbuf pl; sb_init(&pl);
        int pw = term_parallel_text(&pl, mono_ms()), start = g_ready ? rc - 1 - pw : rc + 7 - pw;
        if (pw && start >= 3) { sb_printf(o, "\x1b[%d;%dH", top, start); sb_append(o, pl.data, pl.len); if (g_ready) sb_puts(o, " "); }
        sb_free(&pl);
    }
    for (int i = 0; i < g_field_rows; i++) sb_printf(o, "\x1b[%d;%dH\x1b[49m\x1b[K" C_RESET, top + 1 + i, FIELD_X0);
    sb_printf(o, "\x1b[%d;%dH", top + 1, FIELD_X0 + 1);
    if (!g_field_view) sb_puts(o, field_prompt());
    put_field_on(o, typed ? typed : g_field_text);
    if (typed) {
        /* not the editor's text: one line, with the block for the caret where the type-ahead's caret is (the arrow keys
         * move it). A line too long for the field keeps the caret in view: the text before it is cut at the front, with
         * a …, and the text after it at the end. */
        int avail = width - vis_width(field_prompt()) - 2;
        char *t = xstrdup(typed);
        for (char *p = t; *p; p++) if (*p == '\n') *p = ' ';   /* a byte for a byte: the caret's offset still holds */
        size_t len = strlen(t), ci = caret < len ? caret : len;
        size_t from = 0, to = len; int mark = 0;
        if (avail > 1 && vis_width(t) + 1 > avail) {
            /* the text after the caret keeps a third of the row (or all of it, when it is shorter), so the caret is
             * not at the edge with nothing to edit after it; the text before it is cut at the front to make room */
            int text_w = avail - 1, after_all = vis_width_n(t + ci, len - ci);
            int after_cap = after_all < text_w / 3 ? after_all : text_w / 3;
            int before_cap = text_w - after_cap - 1;   /* (one cell more for the … of a front cut) */
            for (;;) {   /* the front cut: the text before the caret, with the … the cut shows */
                if (from >= ci || vis_width_n(t + from, ci - from) <= before_cap) break;
                from = u8_next(t, from, len);
            }
            mark = from > 0;
            int room = avail - mark - 1 - vis_width_n(t + from, ci - from);
            to = ci;
            while (to < len) {   /* the text after the caret, as far as the row has room */
                size_t nx = u8_next(t, to, len);
                if (vis_width_n(t + ci, nx - ci) > room) break;
                to = nx;
            }
        }
        size_t sp[MENTION_MAX][2]; int ns = field_mentions(t, len, sp);
        if (mark) sb_puts(o, "…");
        put_mentions(o, t, from, ci - from, sp, NULL, ns);
        sb_puts(o, C_DIM "▏" C_RESET); put_field_on(o, t);
        put_mentions(o, t, ci, to - ci, sp, NULL, ns);
        g_ta_caret_col = FIELD_X0 + (g_field_view ? 0 : vis_width(field_prompt())) + mark + vis_width_n(t + from, ci - from) + 1;
        free(t);
    } else if (!g_field_len && term_hint) {   /* the placeholder: muted, after the prompt; the caret stays in front of it */
        sb_puts(o, C_DIM); put_clipped(o, term_hint, width - vis_width(field_prompt()), false); sb_puts(o, C_RESET);
    } else if (g_field_len) {
        int plen = vis_width(field_prompt());
        size_t from = field_row_start(width, plen, g_field_view);
        /* mentions and paste tokens, in one list in the order they stand */
        size_t ms[MENTION_MAX][2], ps[PASTE_MAX][2], sp[MENTION_MAX + PASTE_MAX][2]; int kind[MENTION_MAX + PASTE_MAX];
        int nm = field_mentions(g_field_text, g_field_len, ms);
        size_t np = paste_tokens(g_field_text, g_field_len, ps, NULL, NULL, PASTE_MAX);
        int ns = 0;
        for (int i = 0, j = 0; i < nm || j < (int)np; ) {
            if (j >= (int)np || (i < nm && ms[i][0] <= ps[j][0])) { sp[ns][0] = ms[i][0]; sp[ns][1] = ms[i][1]; kind[ns++] = 0; i++; }
            else { sp[ns][0] = ps[j][0]; sp[ns][1] = ps[j][1]; kind[ns++] = 1; j++; }
        }
        for (int i = 0; i < g_field_rows; i++) {
            size_t to = field_row_start(width, plen, g_field_view + i + 1);
            if (from >= g_field_len && i) break;
            if (to > g_field_len) to = g_field_len;
            sb_printf(o, "\x1b[%d;%dH", top + 1 + i, FIELD_X0 + 1);
            if (i == 0 && g_field_view == 0) sb_puts(o, field_prompt());
            put_field_on(o, g_field_text);
            size_t n = to > from ? to - from : 0;
            while (n && g_field_text[from + n - 1] == '\n') n--;
            put_mentions(o, g_field_text, from, n, sp, kind, ns);
            sb_puts(o, "\x1b[K" C_RESET);
            from = to;
        }
    }
    /* the side borders of the text rows (after the text, which is cut short of them) */
    for (int i = 0; i < g_field_rows; i++) {
        int r = top + 1 + i;
        sb_printf(o, "\x1b[%d;1H%s│" C_RESET, r, th_fg(g_ready ? g_theme->edge_ready : g_theme->edge_idle));
        sb_printf(o, "\x1b[%d;%dH%s│" C_RESET, r, g_fs_cols, th_fg(g_ready ? g_theme->edge_ready : g_theme->edge_idle));
    }
    field_edge(o, top + g_field_rows + 1, false);
    {   /* the mode, on the lower rule: its last cell two columns in from the edge (the hint goes first when it does not fit) */
        sbuf m; sb_init(&m);
        int mw = term_mode_text(&m, g_fs_cols);
        int c = g_fs_cols - mw - 1;
        if (mw && c >= 1) { sb_printf(o, "\x1b[%d;%dH", top + g_field_rows + 1, c); sb_append(o, m.data, m.len); sb_puts(o, C_RESET); }
        sb_free(&m);
    }
    sug_draw(o, top + g_field_rows + 2);
    band_draw(o, top + g_field_rows + 2);
}

/* Where conversation output continues on screen, without asking the terminal: the
 * scrollback model has produced N visual rows since the last clear and the region shows
 * their tail, so the cursor sits on row min(N, region) — at the bottom once it is full. */
typedef struct { int line; size_t off, len; } sb_row;
static sb_row *sb_rows(int width, int *count);
static int  g_sb_col;                 /* visual column of the scrollback cursor in its line */
static bool g_sb_active;              /* stdout is hooked (see sb_hook_stdout) */
/* where the transcript ends, as a row and column. flush: the stdio buffer goes first (the model only sees
 * what left it); the stdout hook passes false, since it is called from inside that flush. */
static int sb_rows_upto(int width, int need);
static void conv_pos_x(int region, int *row, int *col, bool flush) {
    int n = 1;
    if (flush) fflush(stdout);
    if (g_sb_active && g_fs_cols > 0) { int c = sb_rows_upto(g_fs_cols, region); if (c > 0) n = c; }
    *row = n > region ? region : n;
    *col = (g_fs_cols > 0 ? g_sb_col % g_fs_cols : 0) + 1;
}
static void conv_pos(int region, int *row, int *col) { conv_pos_x(region, row, col, true); }

/* Put the terminal cursor where the editor's cursor is inside the field. */
static void field_cursor(sbuf *o) {
    if (!g_fs || g_fs_rows < FIELD_MIN_ROWS) return;
    int need, crow, ccol;
    field_metrics(&need, &crow, &ccol);
    int first = field_top() + 1, row = first + (crow - g_field_view);
    if (row < first) row = first;
    if (row > first + g_field_rows - 1) row = first + g_field_rows - 1;
    sb_printf(o, "\x1b[%d;%dH", row, FIELD_X0 + ccol + 1);
    g_away = true;
}

/* Must run before any redraw. When the terminal was resized, or the chrome grew or shrank
 * (the input field, the suggestions under it), re-apply the scroll region for the new geometry
 * and paint the conversation into it again from the scrollback model (conv_repaint). What a
 * terminal makes of the old picture when its size changes differs from one to the next — cropped,
 * reflowed, a multiplexer's own idea of it — and asking where that left the cursor does not say
 * what is on the rows around it; the model is what the screen is meant to show anyway. Returns
 * true when it painted, i.e. the cursor is now where the transcript ends: a caller with something
 * transient drawn below that (a menu, the inline editor) starts over from there. None of this is
 * conversation content, so it is written with the scrollback capture paused. */
static void conv_repaint(sbuf *o);
static void chrome_invalidate(void);   /* forget what the chrome last sent: the screen may have changed under it */
static void chrome_send(sbuf *o);
static bool layout_sync(void) {
    if (!g_fs) return false;
    int rows, cols; term_size(&rows, &cols);
    int reserved = fs_reserved_for(rows);
    if (rows == g_fs_rows && cols == g_fs_cols && reserved == g_fs_reserved) return false;
    chrome_invalidate();   /* a resize: the screen is not what the chrome last sent */
    g_fs_rows = rows; g_fs_cols = cols; g_fs_reserved = reserved;
    trace_note('L', "rows=%d cols=%d region=1-%d chrome=%d field=%d suggestions=%d view=%d", rows, cols, fs_region(), reserved, g_field_rows, g_sug_rows + g_band_rows, g_view_top);
    sbuf o; sb_init(&o);
    sb_printf(&o, "\x1b[1;%dr", fs_region());
    if (g_view_top >= 0) g_view_stale = true;   /* scrolled back: the window shown is the viewer's to paint */
    else conv_repaint(&o);
    bool was = g_sb_pause; sb_pause(true);
    fwrite(o.data, 1, o.len, stdout); fflush(stdout);
    sb_pause(was);
    sb_free(&o);
    return g_view_top < 0;
}

/* The location line, on the last row, right-aligned: the working directory as an absolute path, and the git branch it is on
 * when it is in a repository. Too long for the width, the path loses its start (…) and the branch stays. */
/* The two bottom rows have the window's own background, the terminal's: no fill of their own, so they read as part
 * of the window (the notcurses UI draws them on its default background too). The row is padded to its full width,
 * so a reset in the text leaves nothing undrawn. */
static void sb_bar_row(sbuf *o, const char *text, int cols) {
    for (const char *p = text; *p; ) sb_putc(o, *p++);
    for (int w = vis_width(text); w < cols; w++) sb_putc(o, ' ');
    sb_puts(o, C_RESET);
}

/* Draw the status bar on the last row (absolute; the caller preserves the cursor). On a terminal too short
 * for the field the bar is all there is. */
static void bar_draw(sbuf *o) {
    int bar_row = g_fs_rows >= 1 ? g_fs_rows : 1;
    sbuf t; sb_init(&t);
    sb_printf(o, "\x1b[%d;1H", bar_row);
    bar_build(&t, g_fs_cols);
    sb_bar_row(o, t.data ? t.data : "", g_fs_cols);
    sb_free(&t);
}

/* Append the whole chrome — input field + status bar — without disturbing the cursor
 * (DECSC/DECRC). For callers that erase to the end of the screen and redraw.
 * Callers run layout_sync() first, and draw with the capture paused. */
static void chrome_append(sbuf *o) {
    chrome_invalidate();   /* written in full here: the next refresh sends what differs from this */
    if (!g_fs) return;
    size_t ci = 0;
    char *typed = g_busy && !g_field_focus ? ta_pending_text(&ci) : NULL;
    sb_puts(o, "\x1b" "7");
    field_draw(o, typed, ci);
    bar_draw(o);
    sb_puts(o, "\x1b" "8");
    free(typed);
}

/* the chrome's text as the ANSI bar draws it, escapes included (term_nc.c parses it into cells) */
void term_status_text(sbuf *o, int cols) { bar_build(o, cols); }

static void view_paint(void);
void term_status_refresh(void) {
    if (g_ui_nc) { nc_render(); return; }
    if (!g_fs) return;
    layout_sync();
    ta_sug_sync();
    bool fchanged = field_sync_rows();   /* the field changed height: re-cut the region */
    int strip_before = g_strip_rows;
    strip_refresh();
    if (fchanged || strip_before != g_strip_rows) layout_sync();
    if (g_view_top >= 0 && g_view_stale) view_paint();
    size_t ci = 0;
    char *typed = g_busy && !g_field_focus ? ta_pending_text(&ci) : NULL;
    sbuf o; sb_init(&o);
    if (!g_field_focus) sb_puts(&o, "\x1b" "7");
    field_draw(&o, typed, ci);
    strip_draw(&o, field_top() + g_field_rows + 2 + g_sug_rows + g_band_rows);
    bar_draw(&o);
    if (g_field_focus) field_cursor(&o); else { sb_puts(&o, "\x1b" "8"); chrome_park(&o); }
    chrome_send(&o);
    sb_free(&o);
    free(typed);
    gettimeofday(&g_live_t, NULL);
}

void term_status_live(long out_tokens) {
    g_live_out = out_tokens;
    if (g_ui_nc) { nc_render_soon(); return; }
    if (!g_fs) return;
    if (out_tokens == 0) return;   /* the caller refreshes once the final stats are in */
    struct timeval t; gettimeofday(&t, NULL);
    double dt = (double)(t.tv_sec - g_live_t.tv_sec) + (double)(t.tv_usec - g_live_t.tv_usec) / 1e6;
    if (dt >= 0.15 || dt < 0) term_status_refresh();
}

void term_busy(const char *label) {
    if (label != g_busy) trace_note('B', "%s", label ? label : "-");
    g_busy = label;
    gettimeofday(&g_busy_t, NULL);
    term_status_refresh();
}

void term_busy_tick(void) {
    if (!g_busy || !(g_fs || g_ui_nc)) return;
    struct timeval t; gettimeofday(&t, NULL);
    double dt = (double)(t.tv_sec - g_busy_t.tv_sec) + (double)(t.tv_usec - g_busy_t.tv_usec) / 1e6;
    if (dt < 0.1 && dt >= 0) return;
    g_busy_t = t;
    term_status_refresh();
}

/* The mouse is asked for (press/release reports, SGR coordinates) because of the wheel. On the
 * alternate screen a terminal that is not asked sends the wheel as ↑/↓ keys, which here walk the
 * prompt history instead of scrolling anything, and tmux with its own mouse on keeps the wheel
 * for its copy mode — of a screen that has no history. Asked, both hand the wheel over as what it
 * is (read_key: K_WHEEL_*), and the arrows stay the input field's. The price is the usual one
 * for a full-screen program. A drag selects the conversation's text (button-event tracking, ?1002h, reports
 * the moves while the button is held); a click on a fold's head still toggles it. Shift still gives the terminal's own selection. */
#define MOUSE_ON  "\x1b[?1000h\x1b[?1002h\x1b[?1006h"
#define MOUSE_OFF "\x1b[?1006l\x1b[?1002l\x1b[?1000l"
/* DECSCUSR: a blinking block for the cursor the output and the editor share, and the terminal's own
 * style back on the way out (0 = the default) */
#define CURSOR_BLINK   "\x1b[?25h\x1b[1 q"
#define CURSOR_DEFAULT "\x1b[0 q"

void term_finish(void) {
    term_restore();
    sb_spill_close_at_exit();
    g_ui_nc = false;   /* the program is ending: what is printed from here (the goodbye) goes to the terminal itself */
}

void term_fullscreen(bool on) {
    chrome_invalidate();
    if (g_ui_nc) {
        if (!on) { nc_stop(); return; }
        sb_hook_stdout();   /* the conversation is still captured: the pane is drawn from it */
        if (nc_start()) { g_tty_dirty = 1; return; }
        g_ui_nc = false;    /* could not start: the ANSI screen from here on (nc_start said why) */
    }
    if (on && !g_fs) {
        sb_hook_stdout();   /* start recording the conversation for PgUp */
        g_tty_dirty = 1;
        g_fs = true; g_fs_rows = g_fs_cols = g_fs_reserved = 0; g_live_out = 0;
        g_field_rows = 1; g_field_view = 0; g_conv_row = g_conv_col = 1;
        g_sug_rows = 0; g_band_rows = 0; g_view_top = -1;
        theme_paint_window(true);
        fputs("\x1b[?1049h", stdout);
        fputs(theme_base_sgr(), stdout);             /* the window's ground, before the clear (an erase takes it) */
        fputs("\x1b[H\x1b[2J" MOUSE_ON CURSOR_BLINK, stdout);   /* alternate screen, cleared; a blinking cursor where the output goes on */
        term_status_refresh();                       /* also sets the scroll region */
    } else if (!on && g_fs) {
        g_fs = false; g_view_top = -1;
        fputs(C_RESET MOUSE_OFF CURSOR_DEFAULT "\x1b[r\x1b[?1049l", stdout);      /* reset margins, back to the main screen */
        fflush(stdout);
        theme_paint_window(false);
    }
}

void term_clear_screen(void) {
    if (g_ui_nc) { nc_clear(); return; }
    g_view_top = -1;               /* nothing left to be scrolled back in */
    fputs("\x1b[H\x1b[2J", stdout);
    g_conv_row = g_conv_col = 1;   /* the conversation starts over at the top of the region */
    term_status_refresh();
    fflush(stdout);
}

/* ---------- scrollback (PgUp / PgDn) ----------
 * The alternate screen has no scrollback of its own, so the app keeps one: everything the
 * conversation prints to stdout is teed (see sb_hook_stdout) into a list of logical lines,
 * with SGR colours kept and the few cursor movements we use (CR, cursor up/down/right,
 * erase line / erase below, DECSC…DECRC around the status bar) interpreted so the model
 * tracks what is on screen. Drawing that is not conversation content — the bottom chrome, the
 * menus, the viewer itself — runs with the capture paused (sb_pause); the field editor prints
 * its submitted line as ordinary output, the inline one notes it (sb_note). It is also what
 * tells the field editor where the transcript ended (conv_pos). PgUp at the prompt opens the viewer
 * (scroll_view): the region shows a window into the buffer, PgDn/End/Esc go back. */
/* Lines past SB_MAX_LINES go to the spill file (sb_spill, util.c), down to SB_KEEP_LINES, and come back when the view
 * reads above them (term_sb_load_older). Not while the view is scrolled back: then SB_HARD_LINES, so reading back
 * through a long session does not write and read the same lines again with each line of output. */
#define SB_MAX_LINES  8000
#define SB_KEEP_LINES 6000
#define SB_HARD_LINES 100000
static sb_spill g_spill;              /* the lines before g_sb[0], oldest first */
static sbuf *g_sb = NULL;             /* logical lines */
static int   g_sb_n = 0, g_sb_cap = 0;
static int   g_sb_epoch = 0;      /* bumped whenever line numbers stop meaning what they did (lines dropped, cleared) */
/* Folds: a long result is one line that stays (the head, with a ▸) and a body that is in the
 * model but not on screen until the head is clicked. A body line is `hidden`: sb_rows() leaves
 * it out, so the region, the viewer and conv_pos() all see the transcript without it, and the
 * cursor movements step over it. */
enum { SB_PLAIN, SB_FOLD_HEAD, SB_FOLD_BODY };
static sb_meta *g_sb_meta = NULL;     /* one per line of g_sb (sb_meta: common.h, the spill file keeps it too) */
static int   g_fold_seq = 0;          /* the last fold's number */
static int   g_fold_rec = 0;          /* the fold whose body is being written (term_fold_begin…end): recorded, not painted */
static int   g_click_frow = 0, g_click_fcol = 0;   /* a left click in the field below the conversation: its row and column (paste_click) */
static int   g_click_row = 0;         /* a left click on this row of the conversation is waiting to be acted on (fold_click) */
static bool sb_hidden(int line) { return line >= 0 && line < g_sb_n && g_sb_meta[line].hidden; }
/* what term_nc.c draws the conversation pane from: the scrollback model's lines, SGR escapes included */
int         term_sb_nlines(void) { return g_sb_n; }
int         term_sb_epoch(void) { return g_sb_epoch; }
bool        term_is_fullscreen(void) { return g_fs; }
static void sb_spill_close_at_exit(void) { sb_spill_close(&g_spill); }
const char *term_sb_line(int i) { return i >= 0 && i < g_sb_n && g_sb[i].data ? g_sb[i].data : ""; }
bool        term_sb_hidden(int i) { return sb_hidden(i); }
static int   g_sb_line = 0;           /* cursor: line index ... */
/* g_sb_col: visual column in that line (>= width means a wrapped row), declared with the field */
/* g_sb_pause (not conversation output: don't record) is declared at the top: the layout code uses it */
/* g_sb_active / g_sb_col are declared with the input field, which uses them */
static int   g_sb_decsc = 0;          /* inside DECSC…DECRC (status bar): ignore */
static char  g_sb_seq[48]; static int g_sb_seqn = -1;   /* escape sequence being collected (-1 = none) */
static bool  g_sb_cr = false;         /* a CR was seen; \r\n must not clear the line */
static char  g_sb_sgr[96]; static int g_sb_sgrn = 0;    /* colours set since the last reset: what output continues in */

static int sb_width(void) { return g_fs_cols > 0 ? g_fs_cols : term_width(); }

/* byte offset where the visible column `col` starts in s (escapes are zero width) */
static size_t vis_offset(const char *s, size_t len, int col) {
    int w = 0; size_t i = 0;
    while (i < len) {
        if ((unsigned char)s[i] == 27) { size_t sk = term_esc_skip(s + i, len - i); i += sk ? sk : 1; continue; }
        if (w >= col) break;
        i = u8_next(s, i, len); w++;
    }
    return i;
}
static int vis_width_n(const char *s, size_t len) {
    int w = 0;
    for (size_t i = 0; i < len; ) {
        if ((unsigned char)s[i] == 27) { size_t sk = term_esc_skip(s + i, len - i); i += sk ? sk : 1; continue; }
        if (((unsigned char)s[i] & 0xC0) != 0x80) w++;
        i++;
    }
    return w;
}
static void sb_spill_oldest(int drop);
static void sb_ensure_line(void) {
    if (g_sb_n == 0) { g_sb_line = 0; g_sb_col = 0; }
    while (g_sb_line >= g_sb_n) {
        if (g_sb_n == g_sb_cap) {
            g_sb_cap = g_sb_cap ? g_sb_cap * 2 : 256;
            g_sb = xrealloc(g_sb, sizeof *g_sb * (size_t)g_sb_cap); g_sb_meta = xrealloc(g_sb_meta, sizeof *g_sb_meta * (size_t)g_sb_cap);
        }
        g_sb_meta[g_sb_n] = (sb_meta){ g_fold_rec, g_fold_rec ? SB_FOLD_BODY : SB_PLAIN, g_fold_rec != 0 };
        sb_init(&g_sb[g_sb_n]); sb_append(&g_sb[g_sb_n], "", 0); g_sb_n++;
    }
    bool held = g_view_top >= 0 || (g_ui_nc && nc_scrolled_back());   /* scrolled back: older lines are being read */
    if (g_sb_n > (held ? SB_HARD_LINES : SB_MAX_LINES)) sb_spill_oldest(g_sb_n - (held ? SB_HARD_LINES * 3 / 4 : SB_KEEP_LINES));
}

/* The oldest `drop` lines go to the spill file, in order, with their fold state; the rest are renumbered from 0. A
 * line that cannot be written takes the file's lines with it (they would no longer join up with memory): the old
 * behaviour, the oldest lines lost. A viewer scrolled back keeps its place (its top row moves up with the lines). */
static void sb_spill_oldest(int drop) {
    if (drop > g_sb_line) drop = g_sb_line;   /* never the line output is on */
    if (drop <= 0) return;
    if (g_view_top >= 0) {
        int width = g_fs_cols > 0 ? g_fs_cols : 1, rows = 0;
        for (int i = 0; i < drop; i++) {
            if (g_sb_meta[i].hidden) continue;
            size_t len = g_sb[i].len, off = 0;
            do { off = vis_offset(g_sb[i].data + off, len - off, width) + off; rows++; } while (off < len);
        }
        g_view_top = g_view_top > rows ? g_view_top - rows : 0;
    }
    bool kept = true;
    for (int i = 0; i < drop; i++) {
        if (kept && !sb_spill_append(&g_spill, g_sb[i].data ? g_sb[i].data : "", g_sb[i].len, g_sb_meta[i])) { kept = false; sb_spill_reset(&g_spill); }
        sb_free(&g_sb[i]);
    }
    if (!kept) sb_spill_reset(&g_spill);
    memmove(g_sb, g_sb + drop, sizeof *g_sb * (size_t)(g_sb_n - drop));
    memmove(g_sb_meta, g_sb_meta + drop, sizeof *g_sb_meta * (size_t)(g_sb_n - drop));
    g_sb_n -= drop; g_sb_line -= drop;
    g_sb_epoch++;   /* the line numbers moved: a row map made before is not to be read */
    g_sel_on = g_sel_down = false;
    trace_note('S', "spilled %d lines%s (%d in the file, %d in memory)", drop, kept ? "" : " (the file failed: lost)", g_spill.n, g_sb_n);
}

/* Up to k lines from the spill file back in front of line 0 (the newest of the file's first). A fold head among them
 * gets its mark from its body's state, which Ctrl+O may have changed while it was in the file. */
int term_sb_load_older(int k) {
    if (k > g_spill.n) k = g_spill.n;
    if (k <= 0) return 0;
    if (g_sb_n + k > g_sb_cap) {
        while (g_sb_n + k > g_sb_cap) g_sb_cap = g_sb_cap ? g_sb_cap * 2 : 256;
        g_sb = xrealloc(g_sb, sizeof *g_sb * (size_t)g_sb_cap); g_sb_meta = xrealloc(g_sb_meta, sizeof *g_sb_meta * (size_t)g_sb_cap);
    }
    memmove(g_sb + k, g_sb, sizeof *g_sb * (size_t)g_sb_n);
    memmove(g_sb_meta + k, g_sb_meta, sizeof *g_sb_meta * (size_t)g_sb_n);
    int from = g_spill.n - k;
    for (int j = 0; j < k; j++) {
        sb_meta m = { 0, SB_PLAIN, false };
        char *t = sb_spill_read(&g_spill, from + j, &m);
        sb_init(&g_sb[j]); sb_puts(&g_sb[j], t ? t : ""); free(t);
        if (!g_sb[j].data) sb_append(&g_sb[j], "", 0);
        g_sb_meta[j] = m;
    }
    sb_spill_pop(&g_spill, k);
    g_sb_n += k; g_sb_line += k;
    for (int j = 0; j < k; j++)
        if (g_sb_meta[j].kind == SB_FOLD_HEAD && j + 1 < g_sb_n && g_sb_meta[j + 1].kind == SB_FOLD_BODY && g_sb_meta[j + 1].fold == g_sb_meta[j].fold) {
            char *turned = fold_head_turn(g_sb[j].data, !g_sb_meta[j + 1].hidden);
            sb_clear(&g_sb[j]); sb_puts(&g_sb[j], turned); free(turned);
        }
    g_sb_epoch++;
    g_sel_on = g_sel_down = false;
    trace_note('S', "loaded %d lines back (%d in the file, %d in memory)", k, g_spill.n, g_sb_n);
    return k;
}
int term_sb_first(void) { return g_spill.n; }

static void sb_feed(const char *p, size_t n);
/* tests only (test_unit.c): the model fed directly, without a screen or the stdout hook */
static void sb_clear_all(void) {
    for (int i = 0; i < g_sb_n; i++) sb_free(&g_sb[i]);
    g_sb_n = 0; g_sb_line = 0; g_sb_col = 0; g_sb_epoch++; g_fold_rec = 0;
    g_sel_on = g_sel_down = g_sel_moved = false;
    g_sb_seqn = -1; g_sb_cr = false; g_sb_sgrn = 0; g_sb_decsc = 0;
    sb_spill_close(&g_spill);
}
void term_sb_test(bool on) { sb_clear_all(); g_sb_active = on; g_view_top = -1; }
void term_sb_test_feed(const char *s) { if (g_sb_active) sb_feed(s, strlen(s)); }
/* a closed fold as term_fold_begin()…term_fold_end() make it, written into the model instead of through stdout */
void term_sb_test_fold(const char *head, const char *body) {
    if (!g_sb_active || g_fold_rec) return;
    if (g_sb_col > 0) sb_feed("\n", 1);
    sbuf h; sb_init(&h); sb_puts(&h, head); fold_hint_put(&h, false);
    sb_feed(h.data, h.len); sb_free(&h);
    sb_ensure_line();
    g_sb_meta[g_sb_line] = (sb_meta){ ++g_fold_seq, SB_FOLD_HEAD, false };
    sb_feed("\n", 1);
    g_fold_rec = g_fold_seq;
    sb_ensure_line();
    g_sb_meta[g_sb_line] = (sb_meta){ g_fold_rec, SB_FOLD_BODY, true };
    sb_feed(body, strlen(body));
    term_fold_end();
}
/* the cursor is about to write: cut the line at the cursor column (a redraw overwrites the rest) */
static void sb_cut_at_cursor(void) {
    sb_ensure_line();
    sbuf *l = &g_sb[g_sb_line];
    int w = vis_width_n(l->data, l->len);
    if (g_sb_col < w) { size_t off = vis_offset(l->data, l->len, g_sb_col); l->len = off; l->data[off] = 0; sb_puts(l, C_RESET); }
    else while (w < g_sb_col) { sb_putc(l, ' '); w++; }   /* cursor beyond the text: pad */
}
static void sb_drop_after(int line) {
    if (line < 0) line = -1;
    while (g_sb_n > line + 1) sb_free(&g_sb[--g_sb_n]);
    g_sb_epoch++;
    g_sel_on = g_sel_down = g_sel_moved = false;
}
static void sb_cursor_up(int n) {
    int width = sb_width(); if (width < 1) width = 1;
    while (n > 0) {
        int vrow = g_sb_col == 0 ? 0 : (g_sb_col - 1) / width;
        int col = g_sb_col - vrow * width;
        if (vrow >= n) { g_sb_col -= n * width; return; }
        n -= vrow + 1;
        if (g_sb_line == 0) { g_sb_col = col; return; }
        g_sb_line--;
        while (g_sb_line > 0 && sb_hidden(g_sb_line)) g_sb_line--;   /* a folded body is not on screen */
        sb_ensure_line();
        int pw = vis_width_n(g_sb[g_sb_line].data, g_sb[g_sb_line].len);
        int prow = pw == 0 ? 0 : (pw - 1) / width;
        g_sb_col = prow * width + col;
    }
}
static void sb_cursor_down(int n) {
    int width = sb_width(); if (width < 1) width = 1;
    while (n-- > 0) {
        int w = vis_width_n(g_sb[g_sb_line].data, g_sb[g_sb_line].len);
        int lastrow = w == 0 ? 0 : (w - 1) / width, vrow = g_sb_col == 0 ? 0 : (g_sb_col - 1) / width;
        if (vrow < lastrow) { g_sb_col += width; continue; }
        int next = g_sb_line + 1;
        while (sb_hidden(next)) next++;
        if (next >= g_sb_n) return;
        g_sb_line = next; g_sb_col = g_sb_col - vrow * width;
    }
}
static void sb_newline(void) {
    sb_ensure_line();
    int next = g_sb_line + 1;
    while (!g_fold_rec && sb_hidden(next)) next++;
    if (next < g_sb_n) { g_sb_line = next; g_sb_col = 0; return; }   /* (a "\n" after cursor-up: move down) */
    g_sb_line = g_sb_n; g_sb_col = 0; sb_ensure_line();
}
static void sb_escape_done(void) {
    const char *q = g_sb_seq; int n = g_sb_seqn; g_sb_seqn = -1;
    if (n < 2 || q[0] != '[') {   /* two-byte ESC sequences: DECSC / DECRC bracket the status bar; the rest is ignored */
        if (n == 1 && q[0] == '7') g_sb_decsc = 1;
        else if (n == 1 && q[0] == '8') g_sb_decsc = 0;
        return;
    }
    char fin = q[n - 1]; int a = q[1] >= '0' && q[1] <= '9' ? atoi(q + 1) : 0;
    if (fin == 'm') {
        sb_ensure_line(); sb_cut_at_cursor(); sbuf *l = &g_sb[g_sb_line]; sb_putc(l, 27); sb_append(l, q, (size_t)n);
        if (n == 2 || (n == 3 && q[1] == '0')) g_sb_sgrn = 0;                       /* "[m" / "[0m": back to plain */
        else if (g_sb_sgrn + n + 1 <= (int)sizeof g_sb_sgr) { g_sb_sgr[g_sb_sgrn++] = 27; memcpy(g_sb_sgr + g_sb_sgrn, q, (size_t)n); g_sb_sgrn += n; }
        return;
    }
    if (q[1] == '?') return;                                  /* private modes (bracketed paste, alt screen) */
    switch (fin) {
        case 'A': sb_cursor_up(a ? a : 1); break;
        case 'B': sb_cursor_down(a ? a : 1); break;
        case 'C': g_sb_col += a ? a : 1; break;
        case 'D': g_sb_col -= a ? a : 1; if (g_sb_col < 0) g_sb_col = 0; break;
        case 'K': if (a == 2) { int width = sb_width(); if (width < 1) width = 1; g_sb_col = ((g_sb_col == 0 ? 0 : (g_sb_col - 1) / width)) * width; }
                  sb_cut_at_cursor(); break;
        case 'J': if (a == 2) { for (int i = 0; i < g_sb_n; i++) sb_free(&g_sb[i]); g_sb_n = 0; g_sb_line = 0; g_sb_col = 0; g_sb_epoch++; g_fold_rec = 0; g_sel_on = g_sel_down = g_sel_moved = false; sb_spill_reset(&g_spill); }
                  else { sb_cut_at_cursor(); sb_drop_after(g_sb_line); }
                  break;
        default: break;                                       /* H, r, n … : absolute moves and queries, not tracked */
    }
}
static void sb_feed(const char *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        if (g_sb_seqn >= 0) {   /* collecting an escape sequence */
            if (g_sb_seqn < (int)sizeof g_sb_seq - 1) g_sb_seq[g_sb_seqn++] = (char)c;
            bool csi = g_sb_seq[0] == '[';
            if (!csi) { if (g_sb_seqn == 1 && c != '[') sb_escape_done(); }        /* ESC x */
            else if (g_sb_seqn > 1 && c >= 0x40 && c <= 0x7E) sb_escape_done();      /* final byte */
            continue;
        }
        if (c == 27) { g_sb_seqn = 0; continue; }
        if (g_sb_decsc) continue;
        if (c == '\r') { g_sb_cr = true; continue; }
        if (g_sb_cr) { g_sb_cr = false; if (c != '\n') { int width = sb_width(); if (width < 1) width = 1; sb_ensure_line(); g_sb_col = ((g_sb_col == 0 ? 0 : (g_sb_col - 1) / width)) * width; } }
        if (c == '\n') { sb_newline(); continue; }
        if (c == '\b') { if (g_sb_col > 0) g_sb_col--; continue; }
        if (c == '\a' || c == 0) continue;
        if (c == '\t') { sb_cut_at_cursor(); sbuf *l = &g_sb[g_sb_line]; do { sb_putc(l, ' '); g_sb_col++; } while (g_sb_col % 8); continue; }
        sb_cut_at_cursor();
        sbuf *l = &g_sb[g_sb_line];
        sb_putc(l, (char)c);
        if ((c & 0xC0) != 0x80) g_sb_col++;   /* count code points, not continuation bytes */
    }
}

/* ---------- the cursor while a turn runs (see g_away) ---------- */
/* All of b[0..n) to a descriptor, whatever it takes. The terminal's descriptor can be non-blocking: notcurses makes stdin
 * so, and stdin, stdout and stderr are usually one open file description, so a write right after a big frame can come back
 * EAGAIN with the tty's queue full. Giving up there cut an escape sequence short (an OSC with no end), and the next ESC
 * notcurses sent ended it: "ESC[73G" printed as "3G", and the cells after it were drawn where the screen was not what
 * notcurses believed. So it waits for the descriptor (poll) and goes on. */
bool fd_write_all(int fd, const char *b, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, b + off, n - off);
        if (w >= 0) { off += (size_t)w; continue; }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            struct pollfd p = { fd, POLLOUT, 0 };
            poll(&p, 1, 1000);   /* a terminal that takes nothing for a second is gone: the next write says so */
            continue;
        }
        return false;
    }
    return true;
}
static void fd1_write(const char *b, size_t n) {   /* to fd 1 itself (never through stdio: the hook calls this) */
    trace_bytes('O', b, n);
    fd_write_all(STDOUT_FILENO, b, n);
}
void term_write_tty(const char *b, size_t n) { fd1_write(b, n); }
/* ---------- the terminal window's title and status ----------
 * The title is the folder's name. It says what the program is doing, so a tab in the background shows it: a 🟢 while the
 * prompt waits, a 🟠 while a turn runs, a 🟡 while a question waits for the user. A plain terminal gets the marker in front
 * of the title (a title has no colour of its own). iTerm2 has a status of its own, OSC 21337: the line under the tab's
 * title and the dot on the tab (https://iterm2.com/documentation-session-status.html); it says the state there, once,
 * so iTerm2's title has no marker. It is sent only there (TERM_PROGRAM, or LC_TERMINAL, which an ssh session keeps),
 * and cleared on the way out. The title as the program found it is pushed (CSI 22;0 t) at the first
 * change and popped (CSI 23;0 t) when the terminal is given back. */
static bool title_iterm(void) {
    const char *tp = getenv("TERM_PROGRAM"), *lc = getenv("LC_TERMINAL");
    return (tp && !strcmp(tp, "iTerm.app")) || (lc && !strcmp(lc, "iTerm2"));
}
void term_title_bytes(int state, bool iterm, const char *dir, sbuf *out) {
    static const struct { const char *marker, *status, *dot; } S[] = {
        { NULL, NULL, NULL },
        { "\xF0\x9F\x9F\xA2 ", "Idle",    "#5fd75f" },   /* 🟢 */
        { "\xF0\x9F\x9F\xA0 ", "Working", "#ffa500" },   /* 🟠 */
        { "\xF0\x9F\x9F\xA1 ", "Waiting", "#f1c40f" },   /* 🟡 */
    };
    if (state < 0 || state > 3) return;
    if (!state) {   /* leaving: the title as it was, and no status on the tab */
        sb_puts(out, "\x1b[23;0t");
        if (iterm) sb_puts(out, "\x1b]21337;status=;indicator=;status-color=\x07");
        return;
    }
    /* the folder's name: in iTerm2 the status says the state (dot and subtitle), so the title does not; elsewhere a marker does */
    sb_puts(out, "\x1b]0;");
    if (!iterm) sb_puts(out, S[state].marker);
    for (const char *p = dir && *dir ? dir : "?"; *p; p++) if ((unsigned char)*p >= 0x20 && *p != 0x7f) sb_putc(out, *p);   /* no control byte ends the title early */
    sb_putc(out, 7);
    if (iterm) sb_printf(out, "\x1b]21337;status=%s;indicator=%s\x07", S[state].status, S[state].dot);
}
static void title_dir(char *dir, size_t n) {   /* the working folder's name (the last part of its path) */
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof cwd)) { snprintf(dir, n, "?"); return; }
    const char *b = strrchr(cwd, '/'), *name = b && b[1] ? b + 1 : cwd;
    size_t l = strlen(name);
    if (l >= n) { l = n - 1; while (l && ((unsigned char)name[l] & 0xC0) == 0x80) l--; }   /* cut between characters */
    memcpy(dir, name, l); dir[l] = 0;   /* (not snprintf: a path is up to PATH_MAX, and gcc -Werror=format-truncation says so) */
}
void term_title_set(int state) {
    static char shown[256];   /* the folder the title last named: a /cd changes it while the state stays */
    if (!g_cfg.title || !g_cfg.interactive || !isatty(STDOUT_FILENO)) return;
    char dir[256]; title_dir(dir, sizeof dir);
    if (state == g_title_state && (!state || !strcmp(dir, shown))) return;
    sbuf o; sb_init(&o);
    if (!g_title_state) { sb_puts(&o, "\x1b[22;0t"); g_title_iterm = title_iterm(); }
    term_title_bytes(state, g_title_iterm, dir, &o);
    snprintf(shown, sizeof shown, "%s", dir);
    fflush(stdout);
    fd1_write(o.data, o.len);   /* to fd 1 itself: the stdout hook would record it as conversation */
    sb_free(&o);
    g_title_state = state;
}
static bool want_box(void) {
    return g_fs && g_busy && !g_field_focus && g_view_top < 0 && !g_fold_rec && !g_no_park && g_ta_caret_row > 0;
}
static void transcript_move(sbuf *o, bool flush) {
    int row, col;
    conv_pos_x(fs_region(), &row, &col, flush);
    sb_printf(o, "\x1b[%d;%dH", row, col);
    g_away = false;
}
static void box_move(sbuf *o) {
    sb_printf(o, "\x1b[%d;%dH", g_ta_caret_row, g_ta_caret_col);
    g_away = true;
}
/* the end of the chrome: the cursor goes to the type-ahead's caret, or back to the transcript if it was in the box */
static void chrome_park(sbuf *o) {
    if (want_box()) box_move(o);
    else if (g_away) transcript_move(o, true);
}
/* A question or menu is about to draw at the transcript's end: the cursor is brought there, and kept
 * there until park_free (the chrome does not park the cursor while one is up). */
static void park_hold(void) {
    if (g_away && g_fs && g_sb_active) {
        sbuf o; sb_init(&o); transcript_move(&o, true);
        sb_pause(true); fwrite(o.data, 1, o.len, stdout); fflush(stdout); sb_pause(false);
        sb_free(&o);
    }
    g_no_park++;
}
static void park_free(void) { if (g_no_park > 0) g_no_park--; }

/* the conversation painted again from the model: a colour theme changed, so what is on screen takes its colours */
void term_repaint(void) {
    if (!g_fs || g_ui_nc || !g_sb_active) return;
    sbuf o; sb_init(&o);
    conv_repaint(&o);
    fwrite(o.data, 1, o.len, stdout); fflush(stdout);
    sb_free(&o);
}

static theme_map g_th_map;   /* an escape sequence a write ended inside (see theme_map_bytes) */
/* stdout hook: every byte goes to fd 1 and, unless paused, into the model above */
static ssize_t sb_write_fn(void *cookie, const char *buf, size_t n) {
    (void)cookie;
    /* Scrolled back: the screen shows an earlier window, so conversation output is only
     * recorded. Leaving the viewer paints what came meanwhile from the record (conv_repaint). */
    if ((g_view_top >= 0 || g_fold_rec || g_ov_text) && !g_sb_pause) { trace_bytes('H', buf, n); sb_feed(buf, n); return (ssize_t)n; }   /* (or it is the body of a fold) */
    /* the cursor rests in the input field during a turn: the transcript's end is where this goes.
     * The position comes from the model before these bytes are in it (conv_pos_x, no flush here). */
    if (g_away && !g_sb_pause && !g_ui_nc) { sbuf mv; sb_init(&mv); transcript_move(&mv, false); fd1_write(mv.data, mv.len); sb_free(&mv); }
    trace_bytes('O', buf, n);
    if (!g_ui_nc) {   /* notcurses draws the screen itself: the output is only recorded */
        /* the basic colour codes become the theme's RGB here, on the way out; the model keeps them as they came */
        sbuf mapped; sb_init(&mapped);
        theme_map_bytes(&g_th_map, buf, n, &mapped);
        size_t off = 0;
        while (off < mapped.len) {
            ssize_t w = write(STDOUT_FILENO, mapped.data + off, mapped.len - off);
            if (w < 0) { if (errno == EINTR) continue; sb_free(&mapped); return -1; }
            off += (size_t)w;
        }
        sb_free(&mapped);
    }
    if (!g_sb_pause) sb_feed(buf, n);
    if (g_ui_nc) nc_output();
    /* parked again only where the chunk ends between sequences: a chunk can end anywhere in a large write,
     * and a cursor move spliced into an escape would corrupt it. Until the next refresh the cursor stays at
     * the transcript, where the next chunk goes anyway. */
    else if (!g_sb_pause && want_box() && !tail_incomplete(buf, n) && !theme_map_pending(&g_th_map)) { sbuf mv; sb_init(&mv); box_move(&mv); fd1_write(mv.data, mv.len); sb_free(&mv); }
    return (ssize_t)n;
}
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
static int sb_write_bsd(void *cookie, const char *buf, int n) { return (int)sb_write_fn(cookie, buf, (size_t)n); }
#endif
static void sb_hook_stdout(void) {
    if (g_sb_active) return;
    fflush(stdout);
    FILE *f = NULL;
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    f = funopen(NULL, NULL, sb_write_bsd, NULL, NULL);
#else
    cookie_io_functions_t io = { NULL, sb_write_fn, NULL, NULL };
    f = fopencookie(NULL, "w", io);
#endif
    if (!f) return;
    setvbuf(f, NULL, _IOFBF, 1 << 16);
    stdout = f;
    g_sb_active = true;
}
/* ---------- the chrome as sent: a row whose text did not change is not sent again ----------
 * The chrome (field, rules, bar, caret) is one buffer of cursor moves, each followed by its row's text. Each
 * segment (from one cursor move to the next) that has text is kept with its position; a segment equal to the
 * one kept is not sent. Segments without text (the cursor, the saved-cursor escapes) are always sent. The
 * cache is cleared whenever something else may have drawn over the chrome (sb_pause(true): menus, overlays,
 * the viewer; a repaint; a resize; an erase). Over ssh, a keystroke then sends the row it changed. */
#define CHROME_KEYS 96
static struct { int row; char *text; size_t n; } g_chrome[CHROME_KEYS];
static int g_chrome_n = 0;
static void chrome_invalidate(void) {
    for (int i = 0; i < g_chrome_n; i++) { free(g_chrome[i].text); g_chrome[i].text = NULL; }
    g_chrome_n = 0;
}
/* a cursor move "ESC [ row ; col H" at p: its length, and its position */
static size_t cup_len(const char *p, const char *end, int *row, int *col) {
    if (end - p < 6 || p[0] != 27 || p[1] != '[') return 0;
    const char *q = p + 2; int r = 0, c = 0; int nr = 0, nc = 0;
    while (q < end && *q >= '0' && *q <= '9') { r = r * 10 + (*q - '0'); q++; nr++; }
    if (!nr || q >= end || *q != ';') return 0;
    q++;
    while (q < end && *q >= '0' && *q <= '9') { c = c * 10 + (*q - '0'); q++; nc++; }
    if (!nc || q >= end || *q != 'H') return 0;
    *row = r; *col = c;
    return (size_t)(q + 1 - p);
}
/* whether [p, end) has text on the screen (not only escapes) */
static bool seg_has_text(const char *p, const char *end) {
    while (p < end) {
        if (*p == 27) {
            p++;
            if (p < end && *p == '[') { p++; while (p < end && !(*p >= 0x40 && *p <= 0x7e)) p++; if (p < end) p++; }
            else if (p < end) p++;
            continue;
        }
        if ((unsigned char)*p >= 0x20) return true;
        p++;
    }
    return false;
}
/* whether [p, end) erases (ESC [ K, ESC [ J): part of a row's text, as the field clears a row before drawing it */
static bool seg_erases(const char *p, const char *end) {
    for (const char *q = p; q + 2 < end; q++) if (q[0] == 27 && q[1] == '[' && (q[2] == 'K' || q[2] == 'J')) return true;
    return false;
}
static void chrome_send(sbuf *o) {
    if (!o->len) return;
    const char *p = o->data, *end = o->data + o->len;
    sbuf out; sb_init(&out);
    /* a row is the group of its segments (its clear, its text, its borders): kept and compared as one. A
     * segment with no text and no erase (a bare cursor move, the caret), or one with the saved cursor, is a
     * barrier: it ends the group and is always sent. */
    sbuf grp; sb_init(&grp);
    int grow = -1; bool gtext = false;
    #define CHROME_FLUSH() do { \
        if (grp.len) { \
            bool sent = true; \
            if (grow >= 0 && gtext) { \
                int hit = -1; \
                for (int i = 0; i < g_chrome_n; i++) if (g_chrome[i].row == grow) { hit = i; break; } \
                if (hit >= 0 && g_chrome[hit].n == grp.len && !memcmp(g_chrome[hit].text, grp.data, grp.len)) sent = false; \
                else if (hit < 0 && g_chrome_n >= CHROME_KEYS) { } \
                else { int i = hit >= 0 ? hit : g_chrome_n++; free(g_chrome[i].text); g_chrome[i].row = grow; g_chrome[i].text = xmalloc(grp.len); g_chrome[i].n = grp.len; memcpy(g_chrome[i].text, grp.data, grp.len); } \
            } else if (grow >= 0) { /* an erase with no text: the row is blank now, whatever the cache held. Forget it, or the next \
                                       text that equals the old one is skipped and the row stays blank (the busy list's hint) */ \
                for (int i = 0; i < g_chrome_n; i++) if (g_chrome[i].row == grow) g_chrome[i].n = 0; \
            } \
            if (sent) { sb_puts(&out, C_RESET); sb_append(&out, grp.data, grp.len); } \
            sb_clear(&grp); grow = -1; gtext = false; \
        } \
    } while (0)
    while (p < end) {
        const char *stop = end;
        for (const char *q = p + 1; q < end; q++) { int r, c; if (cup_len(q, end, &r, &c)) { stop = q; break; } }
        int sr = 0, sc = 0;
        bool keyed = cup_len(p, end, &sr, &sc) > 0;
        bool saved = false;
        for (const char *q = p; q + 1 < stop; q++) if (q[0] == 27 && (q[1] == '7' || q[1] == '8')) { saved = true; break; }
        bool text = seg_has_text(p, stop), erase = seg_erases(p, stop);
        size_t n = (size_t)(stop - p);
        if (!keyed || saved || (!text && !erase)) {
            CHROME_FLUSH();
            sb_puts(&out, C_RESET); sb_append(&out, p, n);
        } else {
            if (grow != sr) { CHROME_FLUSH(); grow = sr; }
            sb_append(&grp, p, n);
            if (text) gtext = true;
        }
        p = stop;
    }
    CHROME_FLUSH();
    #undef CHROME_FLUSH
    bool was = g_sb_pause;
    if (g_sb_active) { fflush(stdout); g_sb_pause = true; }   /* not conversation */
    fwrite(out.data, 1, out.len, stdout); fflush(stdout);
    g_sb_pause = was;
    sb_free(&grp);
    sb_free(&out);
}
static void sb_pause(bool on) {
    if (!g_sb_active) return;
    fflush(stdout);
    if (on) chrome_invalidate();   /* something else is about to draw on the screen: the chrome is sent in full next time */
    g_sb_pause = on;
}
/* record text that was drawn while paused (the editor's submitted line) */
static void sb_note(const char *text) { if (g_sb_active) { fflush(stdout); sb_feed(text, strlen(text)); } }

/* The scrollback model knows which column the conversation output sits in, so anything
 * that has to start on its own line (a command run while the model is mid-sentence) can
 * ask for the break here instead of guessing. */
void term_line_break(void) {
    fflush(stdout);
    if (!g_sb_active || g_sb_col > 0) fputs("\n", stdout);
}

/* visual rows of the buffer at the given width: (line, byte offset, byte length) triples */
/* the visual rows of the transcript, counted from its end, up to `need` of them (the same wrap as sb_rows):
 * where the transcript ends needs no more, and the whole scrollback is not walked for it on every write */
static int sb_rows_upto(int width, int need) {
    if (width < 1) width = 1;
    int n = 0;
    for (int i = g_sb_n - 1; i >= 0 && n < need; i--) {
        if (g_sb_meta[i].hidden) continue;
        const char *d = g_sb[i].data; size_t len = g_sb[i].len, off = 0;
        do { off = vis_offset(d + off, len - off, width) + off; n++; } while (off < len);
    }
    return n;
}
static sb_row *sb_rows(int width, int *count) {
    if (width < 1) width = 1;
    int cap = 256, n = 0; sb_row *r = xmalloc(sizeof *r * (size_t)cap);
    for (int i = 0; i < g_sb_n; i++) {
        if (g_sb_meta[i].hidden) continue;
        const char *d = g_sb[i].data; size_t len = g_sb[i].len, off = 0;
        do {
            size_t end = vis_offset(d + off, len - off, width) + off;
            if (n == cap) { cap *= 2; r = xrealloc(r, sizeof *r * (size_t)cap); }
            r[n++] = (sb_row){ i, off, end - off };
            off = end;
        } while (off < len);
    }
    *count = n; return r;
}

/* Paint the conversation region from the model: the tail of the transcript, at the bottom of
 * the region once it fills it, and the cursor back where output continues. That place is reached
 * by printing the cursor's row once more up to the cursor instead of by an absolute move: an
 * absolute move would lose a wrap that is pending in the last column, and would land wrong
 * wherever the terminal counts a character wider than the model does. The rows themselves are
 * painted with autowrap off for the same reason — one the terminal finds too wide is clipped at
 * the margin rather than spilling into the row below. */
/* Apply the SGR sequences in d[0..len) to st: the colours in effect at the end of it (a reset
 * empties st). A row cut from a long line starts mid-line, so the colours set before its first
 * character must be sent again when it is painted, or the rest of the line loses them. */
void term_sgr_track(sbuf *st, const char *d, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (d[i] != 27 || i + 1 >= len || d[i + 1] != '[') continue;
        size_t j = i + 2;
        while (j < len && !((unsigned char)d[j] >= 0x40 && (unsigned char)d[j] <= 0x7E)) j++;
        if (j >= len) break;
        if (d[j] == 'm') {
            size_t pl = j - (i + 2);
            if (pl == 0 || (pl == 1 && d[i + 2] == '0')) sb_clear(st);
            else sb_append(st, d + i, j - i + 1);
        }
        i = j;
    }
}
/* Paint rows [from, from+count) of the model on the region's lines 1..count (the rest of them
 * blank). Each row starts with the colours in effect where its text starts, which is the same
 * screen as printing the transcript straight through. When `mark` is a row, the colours in effect
 * at its start go to `at_mark` (the cursor's row is printed again after this). */
/* one row's text, with the part of it that is highlighted in reverse video. `t` is the row's escaped text (the
 * line's bytes from `off`, `len` long): the highlight is the bytes between the two points, in the scrollback's
 * coordinates (a line index and a byte index into the line). */
static int sel_after(int line, int idx);   /* with the mouse selection, below */
static void sel_row_paint(sbuf *o, const char *t, int len, int line, int off) {
    int a = 0, b = 0;
    if (g_sel_on) {   /* during a drag too (g_sel_on is set once it has moved): the highlight follows the pointer */
        ansi_pt lo = g_sel_a, hi = g_sel_b;
        if (lo.line > hi.line || (lo.line == hi.line && lo.idx > hi.idx)) { ansi_pt q = lo; lo = hi; hi = q; }
        if (line >= lo.line && line <= hi.line && line >= 0 && line < g_sb_n && hi.line >= 0 && hi.line < g_sb_n) {
            int from = line == lo.line ? lo.idx : 0;
            int to = line == hi.line ? sel_after(hi.line, hi.idx) : (int)strlen(term_sb_line(line));   /* the character under the end is in it */
            a = from - off; b = to - off;
            if (a < 0) a = 0;
            if (b > len) b = len;
        }
    }
    if (b <= a) { sb_append(o, t, (size_t)len); return; }
    sb_append(o, t, (size_t)a);
    sb_puts(o, "\x1b[7m");          /* reverse video: the highlighted text */
    int i = a;
    while (i < b) {   /* an SGR in the span (a reset in coloured text) would end the reverse video: it is set again after each */
        if (t[i] == 0x1b && i + 1 < len && t[i + 1] == '[') {
            int j = i + 2;
            while (j < len && !(t[j] >= '@' && t[j] <= '~')) j++;
            if (j < len) j++;
            sb_append(o, t + i, (size_t)(j - i));
            if (t[j - 1] == 'm') sb_puts(o, "\x1b[7m");
            i = j; continue;
        }
        sb_putc(o, t[i]); i++;
    }
    sb_puts(o, "\x1b[27m");         /* back to normal, the colours the row carried are re-applied by the next SGR */
    sb_append(o, t + i, (size_t)(len - i));
}

/* a change to the highlight repaints the conversation at once (the view when scrolled back, the live screen otherwise) */
static void repaint_conv_soon(void) {
    if (g_view_top >= 0) view_paint();
    else if (g_sb_active && !g_ov_text) {   /* the live screen: painted as the rest of the conversation is */
        sbuf o; sb_init(&o);
        sb_printf(&o, "\x1b[1;%dr", fs_region());
        conv_repaint(&o);
        if (g_field_focus) field_cursor(&o);   /* the editor keeps its cursor: back in the field, not at the transcript */
        bool was = g_sb_pause; sb_pause(true);
        fwrite(o.data, 1, o.len, stdout); fflush(stdout);
        sb_pause(was);
        sb_free(&o);
    }
}

static void paint_rows(sbuf *o, const sb_row *r, int n, int from, int count, int mark, sbuf *at_mark) {
    sbuf st; sb_init(&st);
    for (int idx = 0; idx < n && idx < from + count; idx++) {
        const char *t = g_sb[r[idx].line].data ? g_sb[r[idx].line].data + r[idx].off : "";
        if (idx == mark && at_mark) { sb_clear(at_mark); sb_append(at_mark, st.data, st.len); }
        if (idx >= from) {
            sb_printf(o, "\x1b[%d;1H" C_RESET "\x1b[2K", idx - from + 1);   /* a reset first: the erase takes the ground it is left with */
            sb_puts(o, C_RESET); sb_append(o, st.data, st.len);
            sel_row_paint(o, t, r[idx].len, r[idx].line, r[idx].off);
            sb_puts(o, C_RESET);
        }
        term_sgr_track(&st, t, r[idx].len);
    }
    for (int i = n > from ? n - from : 0; i < count; i++) sb_printf(o, "\x1b[%d;1H" C_RESET "\x1b[2K", i + 1);
    sb_free(&st);
}

/* The overlay's window, appended to `o` as cursor-addressed paint: its text in a box centred on the
 * region and painted over the rows, so what it covers is hidden. Lines are wrapped to the box's width
 * (the colours they carry are carried over to the next row); a text taller than the region ends in
 * a row that says the rest is cut. */
typedef struct { const char *p; size_t n; } ov_row;
/* the banner's modal: its lines as they are, centred on the conversation's region; the close button is the
 * top right cell of the box (the top border's last column) */
static void banner_box(sbuf *o, const bool *only) {
    int region = fs_region(), cols = g_fs_cols > 0 ? g_fs_cols : term_width();
    if (!g_bn_n || region < g_bn_n || cols < g_bn_bw) return;
    int top = (region - g_bn_n) / 2 + 1, left = (cols - g_bn_bw) / 2 + 1; if (left < 1) left = 1;
    g_bn_xr = top; close_x_cols(left, g_bn_bw, &g_bn_xc0, &g_bn_xc1);
    for (int i = 0; i < g_bn_n; i++) {
        if (only && !only[i]) continue;   /* a row that did not change is not sent again (over ssh every byte counts) */
        sb_printf(o, "\x1b[%d;%dH" C_RESET "%s" C_RESET, top + i, left, g_bn[i].data ? g_bn[i].data : "");
    }
}
/* "[×]" as the banner's box draws it: bold, the × in the brand colour, the brackets in the spark's. The cursor is where
 * the caller put it; the three cells are close_x_cols()'. */
static void close_x_put(sbuf *o) {
    sb_puts(o, "\x1b[1m"); sb_puts(o, th_fg(g_theme->spark_lo)); sb_puts(o, "[");
    sb_puts(o, "\x1b[1m"); sb_puts(o, th_fg(g_theme->brand)); sb_puts(o, "×");
    sb_puts(o, "\x1b[1m"); sb_puts(o, th_fg(g_theme->spark_lo)); sb_puts(o, "]" C_RESET);
}
/* A left press at (row, col) on a close button whose modal is up. */
static bool close_hit(int row, int col) {
    for (int i = 0; i < MX_N; i++) {
        bool up = i == MX_OVERLAY ? (g_ov_text && !g_banner_on) : i == MX_BAND ? (g_band_text && g_band_x) : g_paste_open;
        if (up && row == g_mx[i][0] && col >= g_mx[i][1] && col <= g_mx[i][2]) return true;
    }
    return false;
}
static void term_sanitize_keep_sgr(sbuf *out, const char *s, size_t len);
static void overlay_box(sbuf *o) {
    g_mx[MX_OVERLAY][0] = -1;
    if (!g_ov_text) return;
    if (g_banner_on) { banner_box(o, NULL); return; }
    int region = fs_region(), cols = g_fs_cols > 0 ? g_fs_cols : term_width();
    if (region < 4 || cols < 16) return;
    sbuf san; sb_init(&san);
    term_sanitize_keep_sgr(&san, g_ov_text, strlen(g_ov_text));
    const char *base = san.data ? san.data : "";
    size_t len = san.len; while (len && base[len - 1] == '\n') len--;
    const char *end = base + len;
    int maxw = cols - 8; if (maxw < 10) maxw = 10;
    int W = 0;   /* the widest line, up to the box's width */
    for (const char *p = base; ; ) {
        const char *e = memchr(p, '\n', (size_t)(end - p));
        int w = vis_width_n(p, e ? (size_t)(e - p) : (size_t)(end - p)); if (w > W) W = w;
        if (!e) break;
        p = e + 1;
    }
    if (W > maxw) W = maxw;
    if (W < 20) W = maxw < 20 ? maxw : 20;
    /* the rows: each line cut where it no longer fits */
    size_t cap = 32; int R = 0; ov_row *rows = xmalloc(sizeof *rows * cap);
    for (const char *p = base; ; ) {
        const char *e = memchr(p, '\n', (size_t)(end - p));
        size_t ll = e ? (size_t)(e - p) : (size_t)(end - p), done = 0;
        do {
            size_t off = done < ll ? vis_offset(p + done, ll - done, W) : 0;
            if (off == 0) off = ll - done;   /* (an empty line is one empty row) */
            if (R == (int)cap) { cap *= 2; rows = xrealloc(rows, sizeof *rows * cap); }
            rows[R++] = (ov_row){ p + done, off };
            done += off;
        } while (done < ll);
        if (!e) break;
        p = e + 1;
    }
    int maxh = region - 2, show = R > maxh ? maxh - 1 : R;   /* the last row says the rest is cut */
    int bh = show + 2 + (R > maxh ? 1 : 0), bw = W + 4;
    int top = (region - bh) / 2 + 1, left = (cols - bw) / 2 + 1; if (left < 1) left = 1;
    sb_printf(o, "\x1b[%d;%dH" C_DIM "┌", top, left);
    for (int i = 0; i < bw - 2; i++) sb_puts(o, "─");
    sb_puts(o, "┐" C_RESET);
    if (bw >= 12) {   /* the close button, in the top border as the banner's box has it */
        int c0, c1; close_x_cols(left, bw, &c0, &c1);
        sb_printf(o, "\x1b[%d;%dH", top, c0); close_x_put(o);
        g_mx[MX_OVERLAY][0] = top; g_mx[MX_OVERLAY][1] = c0; g_mx[MX_OVERLAY][2] = c1;
    }
    sbuf st; sb_init(&st);   /* the colours in effect at the start of the row being painted */
    for (int row = 0; row < bh - 2; row++) {
        sb_printf(o, "\x1b[%d;%dH" C_DIM "│" C_RESET " " C_RESET, top + 1 + row, left);
        int vis = 0;
        if (row < show) {
            sb_append(o, st.data, st.len);
            sb_append(o, rows[row].p, rows[row].n);
            vis = vis_width_n(rows[row].p, rows[row].n);
            term_sgr_track(&st, rows[row].p, rows[row].n);
        } else if (row == show && R > maxh) { sb_puts(o, C_DIM "… more than fits here" C_RESET); vis = 22; }
        sb_puts(o, C_RESET);
        for (; vis < W; vis++) sb_putc(o, ' ');
        sb_printf(o, " " C_DIM "│" C_RESET);
    }
    sb_printf(o, "\x1b[%d;%dH" C_DIM "└", top + bh - 1, left);
    for (int i = 0; i < bw - 2; i++) sb_puts(o, "─");
    sb_puts(o, "┘" C_RESET);
    sb_free(&st); free(rows); sb_free(&san);
}

/* which of the model's rows is the region's first on the live screen; *cur and *ccol: the cursor's row, and its column in it */
static int conv_first(const sb_row *r, int n, int region, int cols, int *cur_out, int *ccol_out) {
    int cur = n ? n - 1 : 0, ccol = g_sb_col;
    for (int i = 0; i < n; i++) if (r[i].line == g_sb_line) {
        cur = i;
        while (ccol > cols && cur + 1 < n && r[cur + 1].line == g_sb_line) { cur++; ccol -= cols; }
        break;
    }
    if (ccol > cols) ccol = cols;
    int first = n > region ? n - region : 0;
    if (cur < first) first = cur;
    if (cur_out) *cur_out = cur;
    if (ccol_out) *ccol_out = ccol;
    return first;
}
static void conv_repaint(sbuf *o) {
    chrome_invalidate();   /* the region is painted again, which may have erased rows of the chrome */
    fflush(stdout);   /* the model only sees what left stdio's buffer */
    int region = fs_region(), cols = g_fs_cols > 0 ? g_fs_cols : 1, n = 0;
    sb_row *r = sb_rows(cols, &n);
    int cur, ccol;   /* the cursor's visual row, and its column in that row */
    int first = conv_first(r, n, region, cols, &cur, &ccol);
    sb_puts(o, "\x1b[?7l");
    sbuf at_cur; sb_init(&at_cur);
    paint_rows(o, r, n, first, region, cur, &at_cur);
    overlay_box(o);
    sb_puts(o, "\x1b[?7h");
    int srow = cur - first + 1;
    sb_printf(o, "\x1b[%d;1H", srow);
    if (n && ccol > 0) {
        const char *d = g_sb[r[cur].line].data + r[cur].off;
        size_t off = vis_offset(d, r[cur].len, ccol);
        int have = vis_width_n(d, off);
        sb_puts(o, C_RESET); sb_append(o, at_cur.data, at_cur.len);
        sb_append(o, d, off);
        if (have < ccol) sb_printf(o, "\x1b[%dC", ccol - have);   /* the cursor stood beyond the text */
    }
    sb_puts(o, C_RESET); sb_append(o, g_sb_sgr, (size_t)g_sb_sgrn);
    g_conv_row = srow; g_conv_col = ccol % cols + 1;
    g_away = false;   /* the cursor is where the transcript ends */
    sb_free(&at_cur);
    free(r);
}

/* ---------- scrolling back ----------
 * The wheel (over the conversation) and PgUp/PgDn move a window over the scrollback, at the
 * prompt and while the model works alike. g_view_top says which rows the region shows; while it
 * is set, conversation output is recorded but not painted (sb_write_fn), a line under the window
 * says where it is (view_note: one row of the region goes to the chrome for it — the bar stays
 * the bar), and the chrome goes on being drawn as ever — the input field keeps taking what is
 * typed. Scrolling down to the last row, or anything that needs the live screen (a question, a
 * menu), goes back to it: view_leave() paints the tail again, with what arrived meanwhile. */
#define WHEEL_ROWS 3
/* rows the window has while scrolled back: the line under it takes one of the region's */
static int view_rows(void) { int r = fs_region() - (g_view_top < 0 && field_shown()); return r < 1 ? 1 : r; }

static void view_paint(void) {
    bool was = g_sb_pause; sb_pause(true);
    layout_sync(); g_view_stale = false;
    int rows = fs_region(), nrows; sb_row *r = sb_rows(g_fs_cols, &nrows);
    int maxtop = nrows > rows ? nrows - rows : 0;
    if (g_view_top > maxtop) g_view_top = maxtop;
    trace_note('V', "top=%d window=%d of=%d", g_view_top, rows, nrows);
    sbuf o; sb_init(&o);
    sb_puts(&o, "\x1b[?7l");
    paint_rows(&o, r, nrows, g_view_top, rows, -1, NULL);
    overlay_box(&o);
    sb_puts(&o, "\x1b[?7h");
    snprintf(g_view_hint, sizeof g_view_hint, g_field_focus ? "↑ scrollback · rows %d-%d of %d · wheel/PgUp/PgDn ↑/↓ scroll · End/Esc/Enter back"
                                                           : "↑ scrollback · rows %d-%d of %d · Esc, Ctrl+End or scrolling down: back to the output",
             nrows ? g_view_top + 1 : 0, g_view_top + rows < nrows ? g_view_top + rows : nrows, nrows);
    chrome_append(&o);
    fwrite(o.data, 1, o.len, stdout); fflush(stdout); sb_free(&o); free(r);
    sb_pause(was);
}

/* Back to the live screen: the tail of the transcript, the cursor where output continues. */
static void view_leave(void) {
    if (g_view_top < 0) return;
    trace_note('V', "left (was top=%d)", g_view_top);
    g_view_top = -1; g_view_stale = false;
    bool was = g_sb_pause; sb_pause(true);
    if (!layout_sync()) {   /* (a layout change paints it by itself) */
        sbuf o; sb_init(&o); conv_repaint(&o);
        fwrite(o.data, 1, o.len, stdout); fflush(stdout); sb_free(&o);
    }
    sb_pause(was);
    term_status_refresh();   /* the chrome without the viewer's line; the editor gets its cursor back */
}

/* The overlay: a text in a centred window while the conversation goes on underneath (the output is
 * recorded, not painted, until it is closed — the same as while scrolled back). Esc or Ctrl-C closes
 * it; anything that needs the live screen does too. */
static void overlay_paint(void) {
    bool was = g_sb_pause; sb_pause(true);
    fflush(stdout);
    sbuf o; sb_init(&o); conv_repaint(&o);
    fwrite(o.data, 1, o.len, stdout); fflush(stdout); sb_free(&o);
    sb_pause(was);
}
/* the banner's modal: its lines (kept here for the redraws), with its width; the ANSI screen draws it
 * over the conversation, the notcurses screen draws it on its own (term_nc.c) */
static void banner_store(const char **lines, int n, int bw) {
    for (int i = 0; i < g_bn_n; i++) sb_free(&g_bn[i]);
    free(g_bn); g_bn = NULL; g_bn_n = 0;
    if (n <= 0) return;
    g_bn = xmalloc(sizeof *g_bn * (size_t)n); g_bn_n = n; g_bn_bw = bw;
    for (int i = 0; i < n; i++) { sb_init(&g_bn[i]); sb_puts(&g_bn[i], lines[i]); }
}
bool term_banner_show(const char **lines, int n, int bw) {
    g_bn_key = false;   /* a box shown again (/banner) stays until its X or Esc; the start-up one sets the flag after */
    if (g_ui_nc) { nc_banner_set(lines, n, bw, true); return true; }
    if (!g_fs || !g_sb_active || n <= 0) return false;
    banner_store(lines, n, bw);
    if (!g_ov_text) g_ov_text = xstrdup("");   /* the overlay's state: Esc closes it, the conversation is recorded, not painted */
    g_banner_on = true; g_bn_xr = g_bn_xc0 = g_bn_xc1 = -1;
    overlay_paint();
    term_status_refresh();
    return true;
}
void term_banner_draw(const char **lines, int n, int bw) {
    if (g_ui_nc) { nc_banner_set(lines, n, bw, nc_banner_open()); return; }
    if (!g_banner_on) return;
    /* only the rows that changed are sent: a tick changes the crow and the spark, most rows of the box stay */
    bool *changed = xmalloc(sizeof *changed * (size_t)(n > 0 ? n : 1));
    for (int i = 0; i < n; i++) changed[i] = n != g_bn_n || !g_bn[i].data || strcmp(g_bn[i].data, lines[i]) != 0;
    banner_store(lines, n, bw);
    sbuf o; sb_init(&o);
    bool was = g_sb_pause; sb_pause(true);   /* the box only: the conversation is not repainted for a tick */
    sb_puts(&o, "\x1b" "7");   /* the cursor (it rests in the field) is saved and put back */
    banner_box(&o, changed);
    free(changed);
    sb_puts(&o, "\x1b" "8");
    fwrite(o.data, 1, o.len, stdout); fflush(stdout);
    sb_pause(was);
    sb_free(&o);
}
static void term_banner_hide(void) {
    if (g_ui_nc) { nc_banner_set(NULL, 0, 0, false); return; }
    if (g_banner_on) term_overlay_close();
}
bool term_banner_open(void) { return g_ui_nc ? nc_banner_open() : g_banner_on; }
void term_banner_dismiss_on_key(void) { g_bn_key = true; }
/* a key typed at the prompt: the start-up box makes way for it (term_banner_show clears the flag, so /banner's box stays) */
void term_banner_key(void) {
    if (!g_bn_key) return;
    g_bn_key = false;
    if (term_banner_open()) term_banner_hide();
}

bool term_overlay_show(const char *text) {
    if (g_ui_nc) { if (!text) return false; nc_overlay_set(text); return true; }   /* the notcurses UI draws it as a modal too */
    if (!g_fs || !g_sb_active || !text) return false;
    free(g_ov_text); g_ov_text = xstrdup(text);
    overlay_paint();
    term_status_refresh();
    return true;
}
static void term_overlay_close(void) {
    if (g_ui_nc) { nc_overlay_set(NULL); return; }
    if (!g_ov_text) return;
    free(g_ov_text); g_ov_text = NULL; g_banner_on = false; g_mx[MX_OVERLAY][0] = -1;
    bool was = g_sb_pause; sb_pause(true);
    if (!layout_sync()) { sbuf o; sb_init(&o); conv_repaint(&o); fwrite(o.data, 1, o.len, stdout); fflush(stdout); sb_free(&o); }
    sb_pause(was);
    term_status_refresh();
}

/* Move the window by `delta` rows (negative = back), entering or leaving the viewer as needed. */
static void view_scroll(int delta) {
    if (!g_fs || !g_sb_active) return;
    fflush(stdout);
    int live = view_rows() + field_shown(), nrows; free(sb_rows(g_fs_cols, &nrows));   /* the region when not scrolled back */
    int maxtop = nrows > live ? nrows - live : 0;
    long top = (long)(g_view_top >= 0 ? g_view_top : maxtop) + delta;
    while (top < 0 && term_sb_load_older(SB_LOAD_LINES) > 0) {   /* above the model: the spill file's lines come back in front */
        int was = nrows;
        free(sb_rows(g_fs_cols, &nrows));
        top += nrows - was; maxtop += nrows - was;
    }
    if (top < 0) top = 0;
    if (top >= maxtop) { view_leave(); return; }   /* the live screen starts there or above: back to it */
    g_view_top = (int)top;
    view_paint();
}


/* ---------- folds ----------
 * term_fold_begin(head) prints `head` — one line, with TERM_FOLD_CLOSED in it — and from there
 * to term_fold_end() what is printed goes into the model as that line's body without being
 * painted. A left click on the head (mouse_key notes the row, fold_click acts on it, at the
 * prompt, in the viewer and while the model works alike) shows or hides the body and turns the
 * mark; the region is then painted again from the model, as after a resize. False = no folds
 * here (no full-screen mode, so no model and no mouse): the caller prints a preview instead. */
bool term_fold_begin(const char *head) {
    if ((!g_fs && !g_ui_nc) || !g_sb_active || g_fold_rec) return false;   /* no folds without a screen to click (ANSI full-screen or notcurses); none inside one */
    fflush(stdout);
    if (g_sb_col > 0) fputs("\n", stdout);
    sbuf h; sb_init(&h); sb_puts(&h, head); fold_hint_put(&h, false);   /* "(ctrl+o to expand)" after it */
    fputs(h.data, stdout); fflush(stdout); sb_free(&h);
    sb_ensure_line();
    g_sb_meta[g_sb_line] = (sb_meta){ ++g_fold_seq, SB_FOLD_HEAD, false };
    fputs("\n", stdout); fflush(stdout);
    g_fold_rec = g_fold_seq;
    sb_ensure_line();
    g_sb_meta[g_sb_line] = (sb_meta){ g_fold_rec, SB_FOLD_BODY, true };
    return true;
}
void term_fold_end(void) {
    if (!g_fold_rec) return;
    fflush(stdout);
    if (g_sb_col > 0) sb_feed("\n", 1);
    g_fold_rec = 0;
    sb_ensure_line();
    g_sb_meta[g_sb_line] = (sb_meta){ 0, SB_PLAIN, false };   /* the line output continues on is no part of the body */
}
/* The block stays up in the viewer, as after PgUp: Esc, Enter or End return to the prompt. A block
 * of plain text shown as an open fold, and the view moved to its head: what ← at the
 * prompt shows a sub-agent's log with. The lines go into the model as the fold's body without
 * being painted (the view is painted from the model below). Off full-screen mode: printed. */
static void show_block_impl(const char *head, const char *body);
void term_show_block(const char *head, const char *body) { park_hold(); show_block_impl(head, body); park_free(); }
static void show_block_impl(const char *head, const char *body) {
    size_t blen = strlen(body);
    if (!g_fs || !g_sb_active) { printf("%s\n%s%s", head, body, blen && body[blen - 1] != '\n' ? "\n" : ""); fflush(stdout); return; }
    fflush(stdout);
    if (g_sb_col > 0) sb_feed("\n", 1);
    int id = ++g_fold_seq;
    sb_ensure_line();
    g_fold_rec = id;
    g_sb_meta[g_sb_line] = (sb_meta){ id, SB_FOLD_HEAD, false };
    sb_feed(head, strlen(head));
    if (strstr(head, TERM_FOLD_OPEN)) { sbuf h; sb_init(&h); fold_hint_put(&h, true); sb_feed(h.data, h.len); sb_free(&h); }   /* open: "(ctrl+o to collapse)" */
    sb_feed("\n", 1);
    sb_feed(body, blen);
    if (blen && body[blen - 1] != '\n') sb_feed("\n", 1);
    g_fold_rec = 0;
    sb_ensure_line();
    g_sb_meta[g_sb_line] = (sb_meta){ 0, SB_PLAIN, false };   /* the prompt's line is no part of the block */
    for (int i = 0; i < g_sb_n; i++) if (g_sb_meta[i].fold == id) g_sb_meta[i].hidden = false;   /* open */
    int n, top = -1; sb_row *r = sb_rows(g_fs_cols, &n);
    int head_line = -1;
    for (int i = 0; i < g_sb_n && head_line < 0; i++) if (g_sb_meta[i].fold == id && g_sb_meta[i].kind == SB_FOLD_HEAD) head_line = i;
    for (int i = 0; i < n && top < 0 && head_line >= 0; i++) if (r[i].line == head_line) top = i;
    free(r);
    if (top < 0) return;
    g_view_top = top;
    view_paint();
}

/* The head at scrollback line `line` is shown or hidden: its body lines (line+1 … line+n) are flipped and
 * its mark turned. Returns n, the body lines flipped; -1 when `line` is no fold's head (or a fold is being
 * written). Only the model changes; the caller repaints the screen it draws. Shared by the ANSI screen's
 * clicks and the notcurses pane's. */
int term_fold_toggle(int line) {
    if (g_fold_rec || line < 0 || line >= g_sb_n || g_sb_meta[line].kind != SB_FOLD_HEAD) return -1;
    fflush(stdout);
    int id = g_sb_meta[line].fold, nb = 0; bool open = false;
    for (int i = line + 1; i < g_sb_n && g_sb_meta[i].fold == id && g_sb_meta[i].kind == SB_FOLD_BODY; i++) { g_sb_meta[i].hidden = !g_sb_meta[i].hidden; open = !g_sb_meta[i].hidden; nb++; }
    char *turned = fold_head_turn(g_sb[line].data, open);   /* the mark, and the hint: expand ↔ collapse */
    sb_clear(&g_sb[line]); sb_puts(&g_sb[line], turned); free(turned);
    trace_note('F', "fold %d %s (line %d)", id, open ? "opened" : "closed", line);
    return nb;
}

/* Ctrl+O: every fold opens when one of them is shut, and they all close when none is. The heads are found from the
 * model's marks (a head's first body line says whether it is shut). Returns the folds turned. */
/* the fold state of the conversation's line `a`, counted from the first line ever: in the spill file or in memory */
static sb_meta *meta_at(int a) { return a < g_spill.n ? &g_spill.meta[a] : &g_sb_meta[a - g_spill.n]; }
static bool fold_head_at(int a, int total) {
    return a + 1 < total && meta_at(a)->kind == SB_FOLD_HEAD && meta_at(a + 1)->kind == SB_FOLD_BODY && meta_at(a + 1)->fold == meta_at(a)->fold;
}
int term_fold_all(void) {
    if (g_fold_rec || !g_sb_active) return 0;
    int total = g_spill.n + g_sb_n;   /* the spill file's folds too: their heads are turned when they come back (term_sb_load_older) */
    bool any_shut = false;
    for (int a = 0; a < total && !any_shut; a++) if (fold_head_at(a, total) && meta_at(a + 1)->hidden) any_shut = true;
    int turned = 0;
    for (int a = 0; a < total; a++) {
        if (!fold_head_at(a, total) || meta_at(a + 1)->hidden != any_shut) continue;   /* (already as wanted) */
        if (a >= g_spill.n) { if (term_fold_toggle(a - g_spill.n) >= 0) turned++; continue; }
        int id = meta_at(a)->fold;
        for (int b = a + 1; b < total && meta_at(b)->fold == id && meta_at(b)->kind == SB_FOLD_BODY; b++) meta_at(b)->hidden = !any_shut;
        turned++;
    }
    trace_note('F', "ctrl+o: %d folds %s", turned, any_shut ? "opened" : "closed");
    return turned;
}

static void fold_repaint(void);
static void fold_click(void) {
    int row = g_click_row; g_click_row = 0;
    if (!row || !g_fs || !g_sb_active || g_fold_rec || row > fs_region()) return;
    fflush(stdout);
    int n; sb_row *r = sb_rows(g_fs_cols, &n);
    int first = g_view_top >= 0 ? g_view_top : conv_first(r, n, fs_region(), g_fs_cols > 0 ? g_fs_cols : 1, NULL, NULL);
    int idx = first + row - 1, line = idx >= 0 && idx < n ? r[idx].line : -1;
    free(r);
    if (term_fold_toggle(line) < 0) return;
    fold_repaint();
}
/* the region painted again from the model after folds turned: the viewer's window, or the live conversation */
static void fold_repaint(void) {
    if (g_view_top >= 0) view_paint();
    else {
        bool was = g_sb_pause; sb_pause(true);
        sbuf o; sb_init(&o); conv_repaint(&o);
        fwrite(o.data, 1, o.len, stdout); fflush(stdout); sb_free(&o);
        sb_pause(was);
    }
    term_status_refresh();   /* the chrome, and the editor's cursor back in the field */
}
/* Ctrl+O on the full-screen ANSI screen: every fold opens or closes (term_fold_all), and the view goes to the bottom */
static void fold_all_key(void) {
    if (!g_fs || !g_sb_active || g_fold_rec) return;
    fflush(stdout);
    if (term_fold_all() <= 0) return;
    view_leave();
    fold_repaint();
}

/* Type-ahead: bytes typed while the model was generating are kept here so
 * they are not lost; read_key() consumes them before touching stdin. */
/* It grows as it fills (a paste of tens of KB while the model works must not be cut); TA_MAX is the one limit. */
#define TA_MAX ((size_t)16 << 20)
static unsigned char *g_ta = NULL;
static size_t g_ta_cap = 0, g_ta_len = 0, g_ta_pos = 0;
static int ta_get(void) { return g_ta_pos < g_ta_len ? g_ta[g_ta_pos++] : -1; }
static void ta_put(unsigned char c) {
    if (g_ta_pos == g_ta_len) g_ta_pos = g_ta_len = 0;
    if (g_ta_len == g_ta_cap) {
        if (g_ta_cap >= TA_MAX) return;
        size_t nc = g_ta_cap ? g_ta_cap * 2 : 8192;
        g_ta = xrealloc(g_ta, nc);
        g_ta_cap = nc;
    }
    g_ta[g_ta_len++] = c;
}
/* Set the pending type-ahead aside (so it cannot answer a question the user
 * has not seen yet) and bring it back afterwards for the next prompt. */
typedef struct { unsigned char *data; size_t len; } ta_stash;
static ta_stash ta_take(void) {
    ta_stash st = { NULL, 0 };
    if (g_ta_pos < g_ta_len) {
        st.len = g_ta_len - g_ta_pos;
        st.data = xmalloc(st.len);
        memcpy(st.data, g_ta + g_ta_pos, st.len);
    }
    g_ta_pos = g_ta_len = 0;
    if (g_ta_sug_for) term_status_refresh();   /* its suggestions go with it (ta_sug_sync) */
    return st;
}
static void ta_restore(ta_stash st) {
    if (!st.data) return;
    /* the text set aside was typed before the question; what was typed during it comes after, so the order is kept */
    size_t cur = g_ta_len - g_ta_pos;
    unsigned char *tmp = cur ? xmalloc(cur) : NULL;
    if (cur) memcpy(tmp, g_ta + g_ta_pos, cur);
    g_ta_pos = g_ta_len = 0;
    for (size_t i = 0; i < st.len; i++) ta_put(st.data[i]);
    for (size_t i = 0; i < cur; i++) ta_put(tmp[i]);
    free(tmp);
    free(st.data);
}
/* The width a modal's rows are fitted to: inset from the screen, and capped so a row of
 * multibyte characters still fits the notcurses menu's line buffer. */
int term_modal_cols(void) {
    int rows, cols;
    term_size(&rows, &cols);
    (void)rows;
    int maxw = cols - 8;
    if (maxw < 16) maxw = cols > 4 ? cols - 4 : 16;
    int w = cols - 14;
    if (w > 140) w = 140;
    if (w < 16) w = 16;
    if (w > maxw) w = maxw;
    if (w < 8) w = 8;
    return w;
}

static int read_key(void);   /* defined with the decoder; the modal's loop calls it */

/* one modal row, padded to `width` and, when selected, in reverse for the whole row */
static void modal_line(sbuf *o, const char *s, int width, bool sel) {
    sbuf row; sb_init(&row);
    if (sel) sb_puts(&row, "\x1b[7m");
    sbuf clean; sb_init(&clean);
    if (s) term_sanitize_keep_sgr(&clean, s, strlen(s));
    const char *cs = clean.data ? clean.data : "";
    int w = vis_width(cs);
    if (w > width) {
        size_t cut = vis_offset(cs, clean.len, width > 1 ? width - 1 : 0);
        sb_append(&row, cs, cut);
        if (width > 1) sb_puts(&row, "…");
        w = width;
    } else sb_puts(&row, cs);
    sb_free(&clean);
    for (; w < width; w++) sb_putc(&row, ' ');
    if (sel) sb_puts(&row, C_RESET);
    sb_puts(o, row.data ? row.data : "");
    sb_putc(o, '\n');
    sb_free(&row);
}

static int scroll_modal_impl(const char *title, const char **lines, int n, int start) {
    if (!g_fs || !g_sb_active || n <= 0 || band_room() < 5) return -1;
    term_raw(true);
    ta_stash stash = ta_take();
    view_leave();
    bool was = g_sb_pause;
    sb_pause(true);
    int sel = start >= 0 && start < n ? start : 0, top = 0, result = -1;
    static const char HINT[] = "↑/↓ PgUp/PgDn scroll · Enter opens the log · Esc closes";
    for (;;) {
        layout_sync();
        int bodyw = (g_fs_cols > 0 ? g_fs_cols : term_width()) - 3;   /* the menu is under the field: the whole width */
        if (bodyw < 20) bodyw = 20;
        int show = band_room() - 3;   /* the rows it may have, less the title, the count and the hint */
        if (show < 1) show = 1;
        if (show > n) show = n;
        if (sel < top) top = sel;
        if (sel >= top + show) top = sel - show + 1;
        if (top < 0) top = 0;
        sbuf o; sb_init(&o);
        modal_line(&o, title && *title ? title : "running tasks", bodyw, false);
        for (int i = 0; i < show; i++) {
            int idx = top + i;
            modal_line(&o, idx < n ? lines[idx] : "", bodyw, idx == sel);
        }
        char count[64];
        if (n > show) snprintf(count, sizeof count, "%d-%d of %d", top + 1, top + show < n ? top + show : n, n);
        else count[0] = 0;
        modal_line(&o, count, bodyw, false);
        modal_line(&o, HINT, bodyw, false);
        band_set(o.data);
        term_status_refresh();
        sb_free(&o);
        int k = read_key();
        if (k == K_CLOSE_X) k = K_ESC;   /* the button is the Esc */
        if (k == -2 || k == -1 || k == K_ESC || k == 3) { result = -1; break; }
        if (k == '\r' || k == '\n') { result = sel; break; }
        if (k == K_UP || k == 'k') { if (sel > 0) sel--; }
        else if (k == K_DOWN || k == 'j') { if (sel + 1 < n) sel++; }
        else if (k == K_PGUP) { sel -= show; if (sel < 0) sel = 0; }
        else if (k == K_PGDN || k == ' ') { sel += show; if (sel >= n) sel = n - 1; }
        else if (k == K_WHEEL_UP) { sel -= 3; if (sel < 0) sel = 0; }
        else if (k == K_WHEEL_DOWN) { sel += 3; if (sel >= n) sel = n - 1; }
        else if (k == K_HOME || k == 'g') sel = 0;
        else if (k == K_END || k == K_CTRL_END || k == 'G') sel = n - 1;
    }
    band_clear();
    term_status_refresh();
    sb_pause(was);
    ta_restore(stash);
    return result;
}

int term_scroll_modal(const char *title, const char **lines, int n, int start) {
    if (n <= 0 || !lines) return -1;
    if (g_ui_nc) return nc_scroll_modal(title, lines, n, start);
    park_hold();
    int r = scroll_modal_impl(title, lines, n, start);
    park_free();
    return r;
}


/* ---------- message queue (Enter while the model is busy) ----------
 * Like Claude Code: text typed while the model is generating or a tool runs is
 * kept, and pressing Enter queues it as a message. Queued messages are shown in
 * the status bar and delivered by main.c at the next opportunity (between tool
 * rounds, or right after the turn ends). A queued message never stops the work in flight:
 * it waits. Text without Enter stays type-ahead and simply reappears in the editor. Slash
 * commands that main.c can answer without touching the conversation run right away instead
 * (term_run_while_busy). */
#define QUEUE_MAX 32
static char *g_queue[QUEUE_MAX];
int (*term_run_while_busy)(const char *line) = NULL;   /* set by main.c; see common.h */
static bool  g_ta_paste = false;     /* inside a bracketed paste (ESC[200~ … ESC[201~) */
static unsigned char g_ta_tail[6];   /* last bytes appended, to spot the paste brackets */

/* Whether a queued line is a message for the model (a /command or !line is the REPL's). */
static bool queue_is_plain(const char *m) { return m && *m != '/' && *m != '!'; }

int term_queue_count(void) { return g_queue_n; }
const char *term_queue_peek(void) { return g_queue_n ? g_queue[0] : NULL; }
char *term_queue_pop(void) {
    if (!g_queue_n) return NULL;
    char *m = g_queue[0];
    memmove(g_queue, g_queue + 1, sizeof(char*) * (size_t)(g_queue_n - 1));
    g_queue_n--;
    return m;
}
void term_queue_push(const char *msg) {
    if (!msg || !*msg) return;
    if (g_queue_n >= QUEUE_MAX) { free(g_queue[0]); memmove(g_queue, g_queue + 1, sizeof(char*) * (QUEUE_MAX - 1)); g_queue_n--; }
    g_queue[g_queue_n++] = xstrdup(msg);
}
void term_queue_clear(void) { while (g_queue_n) free(g_queue[--g_queue_n]); }

/* The oldest plain message, stepping over any /command or !line queued in front of it: those
 * wait for the REPL at the end of the turn, and a message behind one would otherwise wait
 * with them — for the whole turn — instead of reaching the model at the next round. */
char *term_queue_pop_plain(void) {
    for (int i = 0; i < g_queue_n; i++) {
        if (!queue_is_plain(g_queue[i])) continue;
        char *m = g_queue[i];
        memmove(g_queue + i, g_queue + i + 1, sizeof(char*) * (size_t)(g_queue_n - i - 1));
        g_queue_n--;
        return m;
    }
    return NULL;
}

/* Insert n bytes at the caret c of o; the caret moves past them. */
static void kb_insert(sbuf *o, size_t *c, const char *s, size_t n) {
    size_t tl = o->len - *c;
    char *tail = tl ? xstrndup(o->data + *c, tl) : NULL;
    o->len = *c;
    sb_append(o, s, n);
    if (tail) sb_append(o, tail, tl);
    free(tail);
    *c += n;
}
/* Remove the bytes [from, to) of o; the caret ends at from. */
static void kb_cut(sbuf *o, size_t *c, size_t from, size_t to) {
    memmove(o->data + from, o->data + to, o->len - to);
    o->len -= to - from; o->data[o->len] = 0;
    *c = from;
}
/* A caret move or edit of the keys typed while busy, with the editor's meaning: 'L' left, 'R' right, 'H' line start,
 * 'F' line end, 'W' word left, 'X' word right, 'D' delete after the caret, 'K' delete to the line's end (Ctrl-K). */
static void kb_move(sbuf *o, size_t *c, int key) {
    switch (key) {
        case 'L': if (*c > 0) *c = u8_prev(o->data, *c); break;
        case 'R': if (*c < o->len) *c = u8_next(o->data, *c, o->len); break;
        case 'H': while (*c > 0 && o->data[*c - 1] != '\n') (*c)--; break;
        case 'F': while (*c < o->len && o->data[*c] != '\n') (*c)++; break;
        case 'W': { size_t p = *c; while (p > 0 && !is_word(o->data[p-1])) p--; while (p > 0 && is_word(o->data[p-1])) p--; *c = p; break; }
        case 'X': { size_t p = *c; while (p < o->len && !is_word(o->data[p])) p++; while (p < o->len && is_word(o->data[p])) p++; *c = p; break; }
        case 'D': if (*c < o->len) kb_cut(o, c, *c, u8_next(o->data, *c, o->len)); break;
        case 'K': kb_cut(o, c, *c, o->len); break;
    }
}
/* The keys typed while busy, as the editor would have them: printable bytes are text at the caret; backspace and
 * Delete remove a character; the caret keys (arrows, Home, End, Ctrl-A/B/E/F, Alt+b/f, Ctrl+arrows) move it; Ctrl-U deletes
 * from the start to the caret, Ctrl-K to the end, Ctrl-W and Alt+Backspace the word before the caret; Alt+Enter, Ctrl-J and
 * CR are line breaks; other escape sequences are dropped (Up and Down are the history's, taken before this). Returns malloc'd text, trimmed when trim is set; *caret (when not NULL) is the
 * caret's byte offset in it. The editor replays the same keys after the turn, so the two agree. */
static char *keys_text(const unsigned char *b, size_t n, bool trim, size_t *caret) {
    sbuf o; sb_init(&o); sb_append(&o, "", 0);
    size_t c = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = b[i];
        /* a bracketed paste is text, not keys: its bytes are cleaned as the ANSI reader cleans a paste, so an escape
         * sequence or DEL in it does not move the caret or delete. An unfinished paste runs to the end. */
        if (ch == 27 && n - i >= 6 && !memcmp(b + i, "\x1b[200~", 6)) {
            size_t s = i + 6, e = s;
            while (e < n && !(n - e >= 6 && !memcmp(b + e, "\x1b[201~", 6))) e++;
            size_t cl = 0; char *t = paste_clean((const char *)b + s, e - s, &cl);
            kb_insert(&o, &c, t, cl);
            free(t);
            i = e < n ? e + 5 : n;      /* the loop's i++ steps past the end marker */
            continue;
        }
        if (ch == 27) {
            if (i + 1 >= n) break;
            unsigned char a = b[++i];
            if (a == '\r' || a == '\n') { kb_insert(&o, &c, "\n", 1); continue; }   /* Alt+Enter */
            if (a == '[') {   /* CSI params final: the caret keys, and ESC [ 3 ~ (Delete) */
                size_t s = i + 1;
                while (++i < n && !(b[i] >= 0x40 && b[i] <= 0x7E)) {}
                if (i >= n) break;
                int fin = b[i];
                bool ctrl = i == s + 3 && b[s] == '1' && b[s + 1] == ';' && b[s + 2] == '5';   /* ESC [ 1 ; 5 x: Ctrl+arrow */
                if (fin == 'D' || fin == 'C') kb_move(&o, &c, ctrl ? (fin == 'D' ? 'W' : 'X') : (fin == 'D' ? 'L' : 'R'));
                else if (fin == 'H' || fin == 'F') kb_move(&o, &c, (int)fin);
                else if (fin == '~' && i == s + 1 && b[s] == '3') kb_move(&o, &c, 'D');
                continue;
            }
            if (a == 'O') {   /* SS3 x: the same keys from a terminal in application-cursor mode */
                if (i + 1 < n) {
                    unsigned char f = b[++i];
                    if (f == 'D') kb_move(&o, &c, 'L'); else if (f == 'C') kb_move(&o, &c, 'R');
                    else if (f == 'H') kb_move(&o, &c, 'H'); else if (f == 'F') kb_move(&o, &c, 'F');
                }
                continue;
            }
            if (a == 'b') kb_move(&o, &c, 'W');   /* Alt+b, Alt+f: word left and right */
            else if (a == 'f') kb_move(&o, &c, 'X');
            else if (a == 127 || a == 8) { size_t p = c; kb_move(&o, &p, 'W'); kb_cut(&o, &c, p, c); }   /* Alt+Backspace */
            continue;   /* other Alt+letters: ignored */
        }
        if (ch == 127 || ch == 8) { if (c > 0) { size_t p = u8_prev(o.data, c); kb_cut(&o, &c, p, c); } continue; }   /* backspace: a whole UTF-8 char */
        if (ch == 21) { kb_cut(&o, &c, 0, c); continue; }                                                                 /* Ctrl-U: from the start to the caret */
        if (ch == 23) { size_t p = c; kb_move(&o, &p, 'W'); kb_cut(&o, &c, p, c); continue; }                            /* Ctrl-W: the word before the caret */
        if (ch == 1) { kb_move(&o, &c, 'H'); continue; }      /* Ctrl-A, Ctrl-E, Ctrl-B, Ctrl-F: as the editor */
        if (ch == 5) { kb_move(&o, &c, 'F'); continue; }
        if (ch == 2) { kb_move(&o, &c, 'L'); continue; }
        if (ch == 6) { kb_move(&o, &c, 'R'); continue; }
        if (ch == 4) { kb_move(&o, &c, 'D'); continue; }      /* Ctrl-D: delete after the caret (on an empty line the editor ends the prompt; here it does nothing) */
        if (ch == 11) { kb_move(&o, &c, 'K'); continue; }     /* Ctrl-K: delete to the end of the line */
        if (ch == '\r' || ch == '\n') { if (ch == '\r' && i + 1 < n && b[i+1] == '\n') i++; kb_insert(&o, &c, "\n", 1); continue; }
        if (ch < 32 && ch != '\t') continue;
        kb_insert(&o, &c, (const char *)&b[i], 1);
    }
    if (!trim) { if (caret) *caret = c; return sb_detach(&o); }
    size_t st = 0; while (st < o.len && (o.data[st] == ' ' || o.data[st] == '\t' || o.data[st] == '\n')) st++;
    size_t en = o.len; while (en > st && (o.data[en-1] == ' ' || o.data[en-1] == '\t' || o.data[en-1] == '\n')) en--;
    char *r = xstrndup(o.data + st, en - st);
    if (caret) *caret = c < st ? 0 : (c > en ? en : c) - st;
    sb_free(&o);
    return r;
}
char *term_keys_to_text(const unsigned char *b, size_t n, size_t *caret) { return keys_text(b, n, true, caret); }

/* The pending type-ahead as text, exactly as typed (a space at its end is where the next word
 * starts, which is what the suggestions go by); NULL when there is none. */
static char *ta_text(size_t *caret) {
    if (g_ta_pos >= g_ta_len) return NULL;
    char *t = keys_text(g_ta + g_ta_pos, g_ta_len - g_ta_pos, false, caret);
    if (!*t) { free(t); return NULL; }
    return t;
}
static void ta_set_text(const char *s) {
    g_ta_pos = g_ta_len = 0;
    for (; *s; s++) ta_put((unsigned char)*s);
}

/* What the field shows of it: from its first letter on; NULL when there is nothing to see. */
static char *ta_pending_text(size_t *caret) {
    size_t c = 0;
    char *t = ta_text(&c);
    size_t st = 0;
    while (t && (t[st] == ' ' || t[st] == '\t' || t[st] == '\n')) st++;
    if (!t || !t[st]) { free(t); return NULL; }
    memmove(t, t + st, strlen(t + st) + 1);
    if (caret) *caret = c > st ? c - st : 0;
    return t;
}

static int g_ta_hist = -1;   /* ↑/↓ while busy: the history entry shown (g_hist_n: none, -1: not browsing) */
static char *g_ta_draft;     /* what was typed before the history browse (↓ to the end brings it back) */
/* Enter pressed while busy: the pending type-ahead becomes a queued message — unless it
 * is a slash command main.c can run right there and then (/status, /mode, …). */
static void ta_submit(void) {
    size_t n = g_ta_len - g_ta_pos;
    char *text = n ? term_keys_to_text(g_ta + g_ta_pos, n, NULL) : xstrdup("");   /* (g_ta may be empty: NULL) */
    g_ta_pos = g_ta_len = 0;
    g_ta_hist = -1; free(g_ta_draft); g_ta_draft = NULL;   /* the history browse ends with the line */
    if (*text) {
        view_leave();   /* sending is the end of reading back: what the line does shows on the live screen */
        if (!(*text == '/' && term_run_while_busy && term_run_while_busy(text))) term_queue_push(text);
        term_status_refresh();
    }
    free(text);
}

/* Append a byte typed while busy; Enter (outside a paste, not Alt+Enter, not after
 * a trailing backslash) submits the pending text as a queued message. */
static int csi_key(const char *params, int fin);
static int mouse_key(int cb, int row, int col);
static void fold_click(void);
static void fold_all_key(void);
static void ta_act(int k) {
    int page = view_rows() - 1;
    switch (k) {
        case K_SHIFT_TAB:  g_cfg.mode = (g_cfg.mode + 1) % MODE_COUNT; term_status_refresh(); break;
        case K_WHEEL_UP:   view_scroll(-WHEEL_ROWS); break;
        case K_WHEEL_DOWN: view_scroll(WHEEL_ROWS); break;
        case K_PGUP:       view_scroll(page > 1 ? -page : -1); break;
        case K_PGDN:       view_scroll(page > 1 ? page : 1); break;
        case K_CTRL_END:   view_leave(); break;   /* Ctrl+End: back to the newest line */
        case K_MOUSE:      fold_click(); break;
        case K_CLOSE_X:    if (g_ov_text) term_overlay_close(); break;   /* an overlay's close button, while the model works */
        case 15:           fold_all_key(); break;                            /* Ctrl+O: every fold opens or closes */
        default: break;
    }
}
static int g_ta_x10 = 0;             /* bytes of an old-style mouse report (ESC [ M b x y) still to come */
/* ↑/↓ while the suggestions are up are theirs (ta_sug_key): the bytes of the key that are pending
 * already, from `at` on, go — or stay, for the next prompt, when the list has no use for it. */
static bool ta_sug_arrow(int k, size_t at) {
    size_t whole = g_ta_len;
    g_ta_len = at;
    if (ta_sug_key(k)) return true;
    g_ta_len = whole;
    return false;
}
/* The pending type-ahead ends in a CSI sequence that is not finished yet: where its parameters
 * start (just after "ESC ["), or 0 when it does not. */
static size_t ta_csi(void) {
    size_t st = g_ta_len;
    while (st > g_ta_pos && g_ta[st - 1] >= 0x30 && g_ta[st - 1] <= 0x3F) st--;
    return st >= g_ta_pos + 2 && g_ta[st - 1] == '[' && g_ta[st - 2] == 27 ? st : 0;
}
static void ta_hist(int k);   /* ↑/↓ while busy: the queue first, then the history (below) */
static void ta_type(unsigned char c) {
    if (g_ta_x10) {   /* button, column, row — each offset by 32 */
        static unsigned char rep[3];
        rep[3 - g_ta_x10] = c;
        if (--g_ta_x10 == 0) {
            if (rep[0] >= 32 && rep[1] >= 32 && rep[2] >= 32)
                ta_act(mouse_key(rep[0] - 32, rep[2] - 32, rep[1] - 32));
        }
        return;
    }
    bool was_paste = g_ta_paste;
    memmove(g_ta_tail, g_ta_tail + 1, sizeof g_ta_tail - 1); g_ta_tail[sizeof g_ta_tail - 1] = c;
    if (!memcmp(g_ta_tail, "\x1b[200~", 6)) g_ta_paste = true;
    else if (!memcmp(g_ta_tail, "\x1b[201~", 6)) g_ta_paste = false;
    if (c == '\r' && !g_ta_paste && g_cfg.interactive) {
        size_t n = g_ta_len - g_ta_pos;
        bool alt = n > 0 && g_ta[g_ta_len - 1] == 27;                          /* ESC CR = Alt+Enter */
        bool bs  = n > 0 && g_ta[g_ta_len - 1] == '\\';                        /* trailing \ = newline */
        if (!alt && !bs) { if (!ta_sug_key('\r')) ta_submit(); return; }   /* (a highlighted suggestion is taken instead) */
        if (bs) { g_ta_len--; c = '\n'; }
    }
    /* Keys that act at once instead of being replayed at the next prompt. Shift+Tab cycles the
     * permission mode, like in the editor: it applies to the tool confirmations still to come in
     * this turn. The wheel and PgUp/PgDn scroll the conversation — reading back is what one does
     * while the model works. Any other mouse report is dropped: replayed, it would be noise. */
    if (c >= 0x40 && c <= 0x7E && !g_ta_paste) {   /* this byte may end a CSI sequence */
        size_t st = ta_csi();
        if (st && g_ta_len - st < 24) {
            char par[24]; memcpy(par, g_ta + st, g_ta_len - st); par[g_ta_len - st] = 0;
            int k = csi_key(par, c);
            if (k == K_SHIFT_TAB || k == K_PGUP || k == K_PGDN || k == K_CTRL_END || k == K_WHEEL_UP || k == K_WHEEL_DOWN || k == K_MOUSE || k == K_MOUSE_X10 || k == K_CLOSE_X) {
                g_ta_len = st - 2;
                if (k == K_MOUSE_X10) g_ta_x10 = 3; else ta_act(k);
                return;
            }
            if ((k == K_UP || k == K_DOWN) && ta_sug_arrow(k, st - 2)) return;
            if (k == K_UP || k == K_DOWN) { g_ta_len = st - 2; ta_hist(k); return; }   /* the arrow is taken here */
        }
        if ((c == 'A' || c == 'B') && g_ta_len - g_ta_pos >= 2 && g_ta[g_ta_len - 1] == 'O' && g_ta[g_ta_len - 2] == 27) {
            if (ta_sug_arrow(c == 'A' ? K_UP : K_DOWN, g_ta_len - 2)) return;   /* (ESC O A: a terminal in application-cursor mode) */
            g_ta_len -= 2; ta_hist(c == 'A' ? K_UP : K_DOWN); return;
        }
    }
    if (!g_ta_paste && (c == 14 || c == 16) && ta_sug_key(c == 14 ? K_DOWN : K_UP)) return;
    if (!g_ta_paste && (c == 14 || c == 16)) { ta_hist(c == 14 ? K_DOWN : K_UP); return; }   /* Ctrl-N / Ctrl-P: as ↓ / ↑ */
    if (!g_ta_paste && c == '\t' && g_fs) { ta_sug_key(c); return; }   /* Tab completes, or does nothing: it is not text */
    if (!g_ta_paste && c == 15 && g_fs) { ta_act(15); return; }          /* Ctrl+O: the folds, at once (a token in the pending text unfolds at the prompt) */
    ta_put(c);
    /* show it in the field — unless it is a byte of a key sequence still arriving (a wheel
     * report is a dozen of them), which is not text and changes nothing there */
    if (g_fs && g_cfg.interactive && ((was_paste && !g_ta_paste) || (!g_ta_paste && !ta_csi() && (c >= 32 || c == 127 || c == 8 || c == 21 || c == 23 || c == '\n')))) term_status_refresh();
}

/* Give queued messages back to the user (after an interrupt): they reappear in the
 * editor, one per line, together with whatever was typed but not yet sent. */
void term_queue_to_editor(void) {
    if (!g_queue_n) return;
    ta_stash pending = ta_take();
    for (int i = 0; i < g_queue_n; i++) {
        if (i) ta_put('\n');
        for (const char *p = g_queue[i]; *p; p++) ta_put((unsigned char)*p);
    }
    term_queue_clear();
    if (pending.len) { ta_put('\n'); for (size_t i = 0; i < pending.len; i++) ta_put(pending.data[i]); }
    free(pending.data);
    term_status_refresh();
}

void term_editor_prefill(const char *text) {
    if (!text) return;
    if (g_ui_nc) { nc_prefill(text); return; }
    for (const char *p = text; *p; p++) ta_put((unsigned char)*p);
}

int term_interrupt_fd(void) { return g_ui_nc ? nc_input_fd() : STDIN_FILENO; }

int term_strip_sel(void) { return g_strip_sel; }
/* The strip for the notcurses screen (which draws it itself): refreshes it, and gives its lines and rows. */
int term_strip_update(const char **text) {
    strip_refresh();
    if (text) *text = g_strip.data ? g_strip.data : "";
    return g_strip_rows;
}
/* A key on the strip (STRIP_*; STRIP_OTHER returns to the field and is not taken).
 * may_enter: the field is empty, so ↓ goes into the strip. Returns whether the strip took the key. */
bool term_strip_key(int key, bool may_enter) {
    if (!g_strip_rows) return false;
    if (g_strip_sel < 0) { if (key == STRIP_DOWN && may_enter) { g_strip_sel = 0; return true; } return false; }
    if (key == STRIP_DOWN) { if (g_strip_sel < g_strip_rows - 1) g_strip_sel++; return true; }
    if (key == STRIP_UP) { g_strip_sel--; return true; }
    if (key == STRIP_ESC) { g_strip_sel = -1; return true; }
    if (key == STRIP_ENTER) { if (term_agents_open) term_agents_open(g_strip_sel); return true; }
    g_strip_sel = -1;
    return false;
}

/* While a turn runs, the agents strip takes the keys that are on it: ↓ from an empty type-ahead goes into it,
 * ↑/↓ move, Enter opens the log picked, Esc returns to the field. Returns the bytes it took (0: none). */
static ssize_t busy_strip_key(const unsigned char *kb, ssize_t k, ssize_t i) {
    if (!g_strip_rows || g_ta_paste) return 0;   /* (a paste's newlines are text, not keys) */
    int code = 0; ssize_t used = 0;
    if (kb[i] == 27 && i + 2 < k && (kb[i + 1] == '[' || kb[i + 1] == 'O') && (kb[i + 2] == 'A' || kb[i + 2] == 'B')) { code = kb[i + 2] == 'A' ? K_UP : K_DOWN; used = 3; }
    else if (kb[i] == 27 && i == k - 1) { code = K_ESC; used = 1; }
    else if (kb[i] == '\r' || kb[i] == '\n') { code = '\r'; used = 1; }
    if (!code) return 0;
    if (g_strip_sel < 0) {
        if (code == K_DOWN && g_ta_len == 0) { g_strip_sel = 0; term_status_refresh(); return used; }
        return 0;
    }
    if (code == K_DOWN) { if (g_strip_sel < g_strip_rows - 1) g_strip_sel++; term_status_refresh(); return used; }
    if (code == K_UP) { g_strip_sel--; term_status_refresh(); return used; }
    if (code == K_ESC) { g_strip_sel = -1; term_status_refresh(); return used; }
    if (code == '\r') { if (term_agents_open) term_agents_open(g_strip_sel); term_status_refresh(); return used; }
    return 0;
}

static void sel_copy(void);
int term_poll_interrupt(void) {
    if (g_ui_nc) return nc_poll_interrupt();
    unsigned char kb[256];
    for (;;) {
        fd_set rf; FD_ZERO(&rf); FD_SET(STDIN_FILENO, &rf);
        struct timeval tv = { 0, 0 };
        if (select(STDIN_FILENO + 1, &rf, NULL, NULL, &tv) <= 0) return 0;
        ssize_t k = in_read(kb, sizeof kb);
        if (k <= 0) return 0;
        for (ssize_t i = 0; i < k; i++) {
            if (kb[i] == 3 && g_sel_on) { sel_copy(); continue; }                /* Ctrl-C copies a highlight: not an interrupt */
            if (kb[i] == 3) { term_overlay_close(); view_leave(); return 1; }     /* Ctrl-C */
            { ssize_t took = busy_strip_key(kb, k, i); if (took) { i += took - 1; continue; } }
            if (kb[i] == 27 && i == k - 1 && !g_ta_x10) {   /* bare Esc, or a split escape sequence? */
                fd_set rf2; FD_ZERO(&rf2); FD_SET(STDIN_FILENO, &rf2);
                struct timeval tv2 = { 0, 40 * 1000 };
                if (select(STDIN_FILENO + 1, &rf2, NULL, NULL, &tv2) <= 0) {
                    /* Scrolled back, Esc is "back to the output", as it is in the viewer at the
                     * prompt — it takes a second one to stop the model. */
                    if (g_ov_text) { term_overlay_close(); continue; }   /* the overlay goes first, like the viewer */
                    if (g_view_top >= 0) { view_leave(); continue; }
                    if (g_strip_sel >= 0) { g_strip_sel = -1; term_status_refresh(); continue; }   /* the strip first: Esc back to the field */
                    if (ta_sug_key(K_ESC)) continue;   /* and with the suggestions up, it closes those */
                    return 1;
                }
                ta_type(kb[i]);   /* more bytes follow: it is a sequence, keep it */
                continue;
            }
            ta_type(kb[i]);
        }
    }
}

/* Idle work at the prompt (see common.h): main.c sets these before each term_readline(). */
void (*term_idle_hook)(void) = NULL;
void (*term_agents_menu)(void) = NULL;
int term_idle_ms = 0;
bool (*term_bg_ready)(void) = NULL;
void (*term_bg_run)(void) = NULL;
char *term_hint = NULL;   /* the placeholder of an empty prompt (common.h) */
void term_hint_set(const char *s) { free(term_hint); term_hint = s && *s ? xstrdup(s) : NULL; }
void term_hint_clear(void) { free(term_hint); term_hint = NULL; }
bool term_typed_ahead(void) { return g_ta_len > 0; }

static int read_byte_timeout(int ms) {
    int t = ta_get(); if (t >= 0) return t;
    fd_set rf; FD_ZERO(&rf); FD_SET(STDIN_FILENO, &rf);
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
    int r = select(STDIN_FILENO + 1, &rf, NULL, NULL, &tv);
    if (r <= 0) return -1;
    unsigned char c;
    if (in_read(&c, 1) != 1) return -1;
    return c;
}

/* A mouse report as a key: button code and row (1-based). Only the wheel means anything here,
 * and only over the conversation — over the input field and the bar it does nothing, their keys
 * are the keyboard's. Clicks, releases and drags are reported too (there is no wheel-only mode). */
/* ---------- mouse selection on the conversation ----------
 * A press on a conversation row starts a gesture; a drag (the button held, reported with bit 32) extends it; the
 * release decides: a press that did not move is a click (a fold's head, as before), one that moved is a selection,
 * which stays highlighted until a key is pressed. Ctrl+C with a highlight copies it (OSC 52 for the terminal's
 * clipboard, and pbcopy where it is there). The text is read from the scrollback, so the highlight and the copy
 * are the same text whatever the screen shows. A point is a scrollback line and a byte index into its visible
 * text (escape sequences are not counted). */

/* the visible bytes of an escaped line: the index of the byte in `line` that the visible index `vis` lands on */
static int vis_to_raw(const char *line, int vis) {
    int seen = 0;
    const char *p = line;
    while (*p) {
        if (*p == 0x1b) {   /* a CSI sequence: skipped whole */
            const char *q = p + 1;
            if (*q == '[') { q++; while (*q && !((*q >= '@' && *q <= '~'))) q++; if (*q) q++; }
            else if (*q) q++;
            p = q; continue;
        }
        if (seen == vis) return (int)(p - line);
        seen++; p++;
        while (((unsigned char)*p & 0xC0) == 0x80) { p++; }   /* a UTF-8 continuation byte belongs to its character */
    }
    return (int)(p - line);
}

/* the scrollback position under a screen row and column (the conversation's rows as the screen shows them); false
 * where there is no conversation row (the field, the bar, a menu) */
static bool conv_point(int row, int col, ansi_pt *out) {
    if (!g_fs || !g_sb_active || row < 1 || row > fs_region()) return false;
    int n; sb_row *r = sb_rows(g_fs_cols, &n);
    int cur = 0, ccol = 0;
    int first = conv_first(r, n, fs_region(), g_fs_cols > 0 ? g_fs_cols : 1, &cur, &ccol);
    if (g_view_top >= 0) first = g_view_top;   /* scrolled back: the window is the viewer's */
    int idx = first + row - 1;
    bool ok = idx >= 0 && idx < n;
    if (ok) {
        out->line = r[idx].line;
        const char *text = term_sb_line(out->line);
        int want = col > 0 ? col - 1 : 0;   /* the column counts the row's visible characters */
        int raw = r[idx].off, rowend = r[idx].off + r[idx].len, got = 0;
        while (raw < rowend && text[raw] && got < want) {   /* step over whole characters, escapes included */
            int step = vis_to_raw(text + raw, 1);
            if (step <= 0) step = 1;
            raw += step; got++;
        }
        out->idx = raw;
    }
    free(r);
    return ok;
}

/* the highlight's text, from a to b (a before b in the scrollback), as plain text: the visible bytes */
static char *sel_text(ansi_pt a, ansi_pt b) {
    if (a.line > b.line || (a.line == b.line && a.idx > b.idx)) { ansi_pt t = a; a = b; b = t; }
    sbuf out; sb_init(&out);
    for (int i = a.line; i <= b.line && i < term_sb_nlines(); i++) {
        if (sb_hidden(i)) continue;   /* the body of a closed fold: not on the screen, not copied */
        const char *ln = term_sb_line(i);
        int from = i == a.line ? a.idx : 0;
        int to = i == b.line ? sel_after(i, b.idx) : (int)strlen(ln);   /* the character under the end is in it, as in the notcurses pane */
        for (int k = 0; ln[k] && k < to; ) {
            if (ln[k] == 0x1b) {
                int e = k + 1;
                if (ln[e] == '[') { e++; while (ln[e] && !(ln[e] >= '@' && ln[e] <= '~')) e++; if (ln[e]) e++; }
                else if (ln[e]) e++;
                k = e; continue;
            }
            if (k >= from) sb_putc(&out, ln[k]);
            k++;
        }
        if (i != b.line) sb_putc(&out, '\n');
    }
    return sb_detach(&out);
}

/* the byte after the character at idx (and the escapes right after it): a highlight's end, which takes that character in */
static int sel_after(int line, int idx) {
    const char *t = term_sb_line(line);
    int n = (int)strlen(t);
    return idx >= n ? n : idx + vis_to_raw(t + idx, 1);
}

void term_copy_clipboard(const char *text, size_t len) {
    if (!text || !len) return;
    char *enc = base64_encode(text, len);
    if (enc) {
        sbuf osc; sb_init(&osc);
        sb_printf(&osc, "\x1b]52;c;%s\x07", enc);   /* the terminal's clipboard (OSC 52) */
        if (!g_ui_nc) fflush(stdout);
        fd1_write(osc.data, osc.len);   /* to fd 1 itself: the stdout hook would record it as conversation */
        sb_free(&osc);
        free(enc);
    }
    struct stat st;
    if (stat("/usr/bin/pbcopy", &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111)) {
        int pf[2];
        if (pipe(pf) == 0) {
            (void)fcntl(pf[0], F_SETFD, FD_CLOEXEC);
            (void)fcntl(pf[1], F_SETFD, FD_CLOEXEC);
            pid_t pid = fork();
            if (pid == 0) {
                term_fatal_default();
                signal(SIGPIPE, SIG_DFL);
                dup2(pf[0], STDIN_FILENO);
                close(pf[0]);
                close(pf[1]);
                char *const argv[] = { "/usr/bin/pbcopy", NULL };
                execv("/usr/bin/pbcopy", argv);
                _exit(127);
            }
            close(pf[0]);
            if (pid > 0) {
                (void)fd_write_all(pf[1], text, len);
                close(pf[1]);
                int wst = 0;
                while (waitpid(pid, &wst, 0) < 0 && errno == EINTR) {}
            } else {
                close(pf[1]);
            }
        }
    }
}

static void sel_copy(void) {
    if (!g_sel_on) return;
    char *t = sel_text(g_sel_a, g_sel_b);
    if (!t || !*t) { free(t); return; }
    term_copy_clipboard(t, strlen(t));
    free(t);
}

static void sel_clear(void) { g_sel_on = false; g_sel_down = false; g_sel_moved = false; }

/* the button let go (SGR's 'm', or an X10 report's button 3): a gesture that moved is a selection, copied at once (Cmd+V
 * pastes it, no key needed); one that did not is a click on the row it was pressed on (a fold's head toggles) */
static int mouse_release(void) {
    g_click_row = g_click_frow = 0;
    if (!g_sel_down) return K_MOUSE;
    g_sel_down = false;
    if (g_sel_moved) { g_sel_on = true; sel_copy(); repaint_conv_soon(); }
    else g_click_row = g_sel_row;
    return K_MOUSE;
}

static int mouse_key(int cb, int row, int col) {
    if ((cb & 0xE3) == 3) return mouse_release();   /* X10's release (SGR says 'm' instead) */
    bool gesture = false;   /* this press started one: the click, if it stays one, is the release's (a drag from a fold's head must not toggle it) */
    if (g_fs && g_sb_active && !g_ov_text) {   /* the conversation's own gesture: a press, a drag (bit 32) */
        int btn = cb & 0xE3;
        if (btn == 0) {   /* a left press on a conversation row: its point starts the gesture (a click if it does not move) */
            ansi_pt p;
            if (conv_point(row, col, &p)) { g_sel_a = g_sel_b = p; g_sel_down = true; g_sel_moved = false; g_sel_on = false; g_sel_row = row; gesture = true; }
            else sel_clear();
        } else if (btn == 32 && g_sel_down) {   /* the drag: the same button held, a new cell */
            ansi_pt p;
            if (conv_point(row, col, &p)) {
                if (p.line != g_sel_a.line || p.idx != g_sel_a.idx) g_sel_moved = true;
                g_sel_b = p;
                if (g_sel_moved) g_sel_on = true;
                repaint_conv_soon();
            }
        }
    }
    if ((cb & 0xE3) == 0 && g_banner_on && row == g_bn_xr && col >= g_bn_xc0 && col <= g_bn_xc1) return K_CLOSE_X;   /* the banner's close button */
    if ((cb & 0xE3) == 0 && close_hit(row, col)) return K_CLOSE_X;   /* the other modals' */
    g_click_row = (cb & 0xE3) == 0 && !gesture && g_fs && row >= 1 && row <= fs_region() ? row : 0;   /* the left button, pressed, not dragged: whoever reads the key may act on it (fold_click) */
    g_click_frow = (cb & 0xE3) == 0 && g_fs && row > fs_region() ? row : 0; g_click_fcol = col;   /* ... or in the field below it (paste_click) */
    if ((cb & 0xC0) != 64 || (cb & 2)) return K_MOUSE;   /* not the vertical wheel */
    if (g_fs && row > fs_region()) return K_MOUSE;
    return (cb & 1) ? K_WHEEL_DOWN : K_WHEEL_UP;
}

/* What a CSI sequence is as a key: `params` is what came between "ESC [" and the final byte. */
static int csi_key(const char *params, int fin) {
    if (params[0] == '<') {   /* SGR mouse report: <button;column;row, M = pressed, m = released */
        int cb = 0, x = 0, y = 0;
        if ((fin != 'M' && fin != 'm') || sscanf(params + 1, "%d;%d;%d", &cb, &x, &y) != 3) return K_ESC;
        if (fin == 'm') return mouse_release();
        return mouse_key(cb, y, x);
    }
    switch (fin) {
        case 'M': return params[0] ? K_ESC : K_MOUSE_X10;   /* a terminal without SGR reports */
        case 'Z': return K_SHIFT_TAB;
        case 'A': return K_UP; case 'B': return K_DOWN;
        case 'C': return !strcmp(params, "1;5") ? K_CTRL_RIGHT : K_RIGHT;
        case 'D': return !strcmp(params, "1;5") ? K_CTRL_LEFT : K_LEFT;
        case 'H': return K_HOME; case 'F': return !strcmp(params, "1;5") ? K_CTRL_END : K_END;
        case '~':
            if (!strcmp(params, "1") || !strcmp(params, "7")) return K_HOME;
            if (!strcmp(params, "4;5") || !strcmp(params, "8;5")) return K_CTRL_END;
            if (!strcmp(params, "4") || !strcmp(params, "8")) return K_END;
            if (!strcmp(params, "3")) return K_DEL;
            if (!strcmp(params, "5")) return K_PGUP;
            if (!strcmp(params, "6")) return K_PGDN;
            if (!strcmp(params, "200")) return K_PASTE_START;
            if (!strcmp(params, "201")) return K_PASTE_END;
            return K_ESC;
        default: return K_ESC;
    }
}

/* Wait for a byte on stdin: 1 = there is one, -2 = the window was resized meanwhile, -1 = error.
 * Not a blocking read(): signal() makes the kernel restart a read() after the handler ran, so a
 * resize at an idle prompt went unnoticed until the next key — and under tmux, where panes are
 * split and zoomed all the time, the input field and the bar stayed where the old size had them.
 * SIGWINCH is held back around the check and let in by pselect() itself, so one that arrives
 * between the two is not lost either. */
static int stdin_wait(void) {
    sigset_t winch, old;
    sigemptyset(&winch); sigaddset(&winch, SIGWINCH);
    sigprocmask(SIG_BLOCK, &winch, &old);
    int r = 1;
    for (;;) {
        if (g_winch) { g_winch = 0; r = -2; break; }
        fd_set rf; FD_ZERO(&rf); FD_SET(STDIN_FILENO, &rf);
        int k = pselect(STDIN_FILENO + 1, &rf, NULL, NULL, NULL, &old);
        if (k > 0) break;
        if (k < 0 && errno != EINTR) { r = -1; break; }
    }
    sigprocmask(SIG_SETMASK, &old, NULL);
    return r;
}

/* Reads one key. Printable bytes returned as-is (0..255); specials as K_*.
 * Returns -1 on EOF/error, -2 when the window was resized (the caller redraws). */
static int read_key_raw(void);
/* the keys, with the mouse highlight: Ctrl+C copies a highlight (and is not an interrupt); a key ends it; a mouse
 * report does not, so the highlight stays while the mouse moves */
static int read_key(void) {
    for (;;) {
        int k = read_key_raw();
        if (k == 3 && g_sel_on) { sel_copy(); continue; }   /* Ctrl+C: copied, the highlight stays */
        if (k >= 0 && k != K_MOUSE && k != K_WHEEL_UP && k != K_WHEEL_DOWN && g_sel_on) {
            g_sel_on = false; repaint_conv_soon();          /* any other key ends the highlight */
        }
        return k;
    }
}

static int read_key_raw(void) {
    unsigned char c;
    int t = ta_get();
    if (t >= 0) c = (unsigned char)t;
    else {
        int w = stdin_wait();
        if (w < 0) return w;
        if (in_read(&c, 1) != 1) return -1;
    }
    if (c != 27) return c;
    int a = read_byte_timeout(40);
    if (a < 0) return K_ESC;
    if (a == '\r' || a == '\n') return K_ALT_ENTER;
    if (a == 'b') return K_ALT_B;
    if (a == 'f') return K_ALT_F;
    if (a == 127 || a == 8) return K_ALT_BS;
    if (a == 'O') {
        int b = read_byte_timeout(40);
        switch (b) { case 'H': return K_HOME; case 'F': return K_END; case 'A': return K_UP; case 'B': return K_DOWN; case 'C': return K_RIGHT; case 'D': return K_LEFT; }
        return K_ESC;
    }
    if (a != '[') return K_ESC;
    /* CSI: collect params */
    char params[24] = {0}; int pl = 0; int b;
    for (;;) {
        b = read_byte_timeout(40);
        if (b < 0) return K_ESC;
        if ((b >= '0' && b <= '9') || b == ';' || (b == '<' && pl == 0)) { if (pl < (int)sizeof params - 1) params[pl++] = (char)b; continue; }
        break;
    }
    int k = csi_key(params, b);
    if (k == K_MOUSE_X10) {   /* button, column, row follow, each offset by 32 */
        int cb = read_byte_timeout(40), x = read_byte_timeout(40), y = read_byte_timeout(40);
        return y < 0 ? K_ESC : mouse_key(cb - 32, y - 32, x - 32);
    }
    return k;
}

/* read_key(), but gives up after `ms` without a byte: -3 = nothing was typed. */
#define K_IDLE (-3)
#define K_BG   (-4)     /* the background check of the prompt is due (common.h: term_bg_ready) */
static long g_bg_next = 0;   /* mono_ms when that check is next due */
/* ---------- the banner's tick ----------
 * While the top-level prompt waits (term_readline) a tick runs every TICK_MS: the banner's modal is
 * redrawn with its next frame (main.c: banner_tick, term_banner_draw). The tick gets still=true once, when
 * the prompt returns, so the modal settles on its last frame. */
#define TICK_MS 100
static void (*g_tick_fn)(bool still) = NULL;
static bool g_tick_done = false;            /* the first task has stopped the ticks for good: no tick is set again */
static bool g_tick_live = false;
static long g_tick_next = 0;                   /* monotonic ms of the next tick */
static long mono_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L; }
static int tick_wait_ms(void) {
    if (!g_tick_fn || !g_tick_live) return -1;
    long left = g_tick_next - mono_ms();
    return left < 0 ? 0 : (int)left;
}
void term_tick_set(void (*fn)(bool still)) { if (!g_tick_done) g_tick_fn = fn; }
int  term_tick_wait(void) { return tick_wait_ms(); }
void term_tick_run(void) {
    if (!g_tick_fn || !g_tick_live || tick_wait_ms() > 0) return;
    g_tick_fn(false);
    g_tick_next = mono_ms() + TICK_MS;
}
static int read_key_wait(int ms);
/* A key at the prompt. A tick (when one runs) cuts the wait short; the idle work, when armed, is due
 * term_idle_ms after the prompt was last touched, whatever ticks come meanwhile (a deadline, not a wait).
 * Returns K_IDLE only for the idle work. */
static int read_key_prompt(bool idle) {
    long deadline = idle && term_idle_ms > 0 ? mono_ms() + term_idle_ms : -1;
    for (;;) {
        int wait = tick_wait_ms();
        if (deadline >= 0) {
            long left = deadline - mono_ms(); if (left < 0) left = 0;
            if (wait < 0 || left < wait) wait = (int)left;
        }
        if (term_bg_ready) {
            long left = g_bg_next - mono_ms(); if (left < 0) left = 0;
            if (wait < 0 || left < wait) wait = (int)left;
        }
        bool rainbow = g_fs && !g_ui_nc && g_cfg.parallel_tasks;   /* the [parallel] label moves: redraw it while the prompt waits */
        if (rainbow && (wait < 0 || wait > RAINBOW_MS)) wait = RAINBOW_MS;
        if (wait < 0) return read_key();
        int k = read_key_wait(wait);
        if (k != K_IDLE) return k;
        term_tick_run();
        if (rainbow) term_status_refresh();
        if (deadline >= 0 && mono_ms() >= deadline) return K_IDLE;
        if (term_bg_ready && mono_ms() >= g_bg_next) { g_bg_next = mono_ms() + TERM_BG_MS; return K_BG; }
    }
}

static int read_key_wait(int ms) {
    if (g_ta_pos >= g_ta_len) {   /* type-ahead counts as typed */
        sigset_t winch, old;
        sigemptyset(&winch); sigaddset(&winch, SIGWINCH);
        sigprocmask(SIG_BLOCK, &winch, &old);
        int res = 1;
        if (g_winch) { g_winch = 0; res = -2; }
        else {
            fd_set rf; FD_ZERO(&rf); FD_SET(STDIN_FILENO, &rf);
            struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
            int r = pselect(STDIN_FILENO + 1, &rf, NULL, NULL, &ts, &old);
            if (r == 0) res = K_IDLE;
            else if (r < 0) {
                if (errno == EINTR && g_winch) { g_winch = 0; res = -2; }
                else if (errno == EINTR) res = K_IDLE;
                else res = -1;
            }
        }
        sigprocmask(SIG_SETMASK, &old, NULL);
        if (res != 1) return res;
    }
    return read_key();
}

/* The viewer at the prompt: here the keyboard scrolls too, until the window is back at the last
 * row. `delta` is the first move (0 = carry on with a window that is already up, from the turn
 * that just ended). End, Esc and Enter go back to the prompt; so does anything typed, and that
 * key is the message's — it is handed on to the editor instead of being swallowed. */
static void scroll_view_impl(int delta);
static void scroll_view(int delta) { park_hold(); scroll_view_impl(delta); park_free(); }
static void scroll_view_impl(int delta) {
    if (!g_fs || !g_sb_active) return;
    ta_stash stash = ta_take();   /* what is still to be replayed into the editor is not for the viewer */
    int typed = -1;
    if (delta) view_scroll(delta); else if (g_view_top >= 0) view_paint();
    while (g_view_top >= 0) {
        int k = read_key();
        if (k == -2) { view_paint(); continue; }
        if (k == K_MOUSE) { fold_click(); continue; }
        if (k == 15) { fold_all_key(); continue; }   /* Ctrl+O: every fold, and the view goes to the bottom (out of the viewer) */
        int page = view_rows() - 1; if (page < 1) page = 1;
        if (k == K_PGUP) view_scroll(-page);
        else if (k == K_PGDN || k == ' ') view_scroll(page);
        else if (k == K_UP || k == 'k') view_scroll(-1);
        else if (k == K_DOWN || k == 'j') view_scroll(1);
        else if (k == K_WHEEL_UP) view_scroll(-WHEEL_ROWS);
        else if (k == K_WHEEL_DOWN) view_scroll(WHEEL_ROWS);
        else if (k == K_HOME || k == 'g') view_scroll(-(1 << 24));
        else { view_leave(); if (k > 32 && k < 256 && k != 'q' && k != 127) typed = k; }
    }
    ta_restore(stash);
    if (typed >= 0) ta_put((unsigned char)typed);
}

/* ---------- history ---------- */
#define HIST_MAX 100   /* the latest 100 queries are kept (and persisted) */
/* The file is shared: several corbienest sessions may have it open at once, each with its own
 * window of the last HIST_MAX queries. Rewriting it from that window would throw away whatever
 * the other sessions typed since we started, so the file is only ever *appended* to, and folded
 * back down to HIST_MAX entries once it has grown well past them. */
#define HIST_FILE_MAX (64 * 1024)   /* bytes; ~1000 queries, so folding is rare */
static char *g_hist[HIST_MAX];
static int g_hist_n = 0;
/* ↑/↓ while busy: the history the type-ahead shows (g_ta_hist = g_hist_n: none, -1: not browsing since the
 * last line), and what was typed before browsing (g_ta_draft), which ↓ back to the end brings back. */
/* A history browse ends (the turn is over, or the queue comes back): the line typed before it returns to the
 * field, so a message being written is not lost in the history. */
static void ta_end_browse(void) {
    if (g_ta_hist < 0) return;
    if (g_ta_hist < g_hist_n) ta_set_text(g_ta_draft ? g_ta_draft : "");   /* at g_hist_n the field already holds the draft */
    g_ta_hist = -1; free(g_ta_draft); g_ta_draft = NULL;
}
static void ta_hist(int k) {
    if (k == K_UP && term_queue_count()) { ta_end_browse(); term_queue_to_editor(); term_status_refresh(); return; }   /* the queue comes back first */
    if (g_ta_hist < 0) g_ta_hist = g_hist_n;
    if (k == K_UP) {
        if (g_ta_hist == 0) return;
        if (g_ta_hist == g_hist_n) { free(g_ta_draft); g_ta_draft = ta_text(NULL); }
        ta_set_text(g_hist[--g_ta_hist]);
    } else if (g_ta_hist < g_hist_n) {
        if (++g_ta_hist == g_hist_n) ta_set_text(g_ta_draft ? g_ta_draft : "");
        else ta_set_text(g_hist[g_ta_hist]);
    }
    term_status_refresh();
}
static int g_hist_pending = 0;   /* entries added since the last save: the tail of g_hist */

int hist_count(void) { return g_hist_n; }
const char *hist_get(int i) { return i >= 0 && i < g_hist_n ? g_hist[i] : NULL; }

static const char *hist_path(void) {
    static char p[1200];
    if (!p[0]) snprintf(p, sizeof p, "%s/history", config_dir());
    return p;
}

void hist_add(const char *line) {
    if (!line || !*line) return;
    if (g_hist_n && !strcmp(g_hist[g_hist_n - 1], line)) return;
    if (g_hist_n == HIST_MAX) { free(g_hist[0]); memmove(g_hist, g_hist + 1, sizeof(char*) * (HIST_MAX - 1)); g_hist_n--; }
    g_hist[g_hist_n++] = xstrdup(line);
    if (g_hist_pending < g_hist_n) g_hist_pending++;
}

bool hist_contains(const char *line) {
    for (int i = 0; i < g_hist_n; i++) if (!strcmp(g_hist[i], line)) return true;
    return false;
}

void hist_load(void) {
    size_t n; char *d = read_whole_file(hist_path(), &n, 4 << 20);
    if (!d) return;
    /* entries separated by \n; embedded newlines stored as \x1f */
    char *save = NULL;
    for (char *l = strtok_r(d, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        for (char *c = l; *c; c++) if (*c == 0x1f) *c = '\n';
        hist_add(l);
    }
    free(d);
    g_hist_pending = 0;   /* what is already in the file is not ours to append again */
}

/* Append-only means the file grows. Once it is well past the window, fold it back to the last
 * HIST_MAX entries — of the *file*, not of our own window, so the other sessions' queries are
 * kept too. The swap is atomic; a session appending in the same instant loses at worst those
 * few entries, which is why the threshold is high enough that this almost never happens. */
static void hist_compact(void) {
    struct stat st;
    if (stat(hist_path(), &st) != 0 || st.st_size <= HIST_FILE_MAX) return;
    /* read it whole: a cap here would fold the *oldest* part of the file back and throw the
       newest entries away, which is the opposite of what this is for */
    size_t n; char *d = read_whole_file(hist_path(), &n, (size_t)st.st_size + 1);
    if (!d) return;
    int lines = 0;
    for (size_t i = 0; i < n; i++) if (d[i] == '\n') lines++;
    size_t start = 0;
    for (size_t i = 0; i < n && lines > HIST_MAX; i++) if (d[i] == '\n') { lines--; start = i + 1; }
    write_whole_file_atomic(hist_path(), d + start, n - start);
    free(d);
}

void hist_save(void) {
    if (g_hist_pending <= 0) return;
    sbuf b; sb_init(&b);
    for (int i = g_hist_n - g_hist_pending; i < g_hist_n; i++) {
        for (const char *c = g_hist[i]; *c; c++) sb_putc(&b, *c == '\n' ? 0x1f : *c);
        sb_putc(&b, '\n');
    }
    /* O_APPEND: every write lands at the end of the file as it is *now*, so it goes after
     * whatever another session wrote in the meantime instead of on top of it. */
    int fd = open(hist_path(), O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) { sb_free(&b); return; }
    for (size_t off = 0; off < b.len; ) {
        ssize_t k = write(fd, b.data + off, b.len - off);
        if (k < 0) { if (errno == EINTR) continue; break; }
        off += (size_t)k;
    }
    close(fd);
    sb_free(&b);
    g_hist_pending = 0;
    hist_compact();
}

/* ---------- UTF-8, escape-skip, and sanitization helpers ---------- */
size_t u8_char_len(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c >> 5) == 6) return 2;
    if ((c >> 4) == 14) return 3;
    if ((c >> 3) == 30) return 4;
    return 1;
}
size_t u8_prev_pos(const char *s, size_t pos) {
    if (pos == 0) return 0;
    pos--;
    while (pos > 0 && ((unsigned char)s[pos] & 0xC0) == 0x80) pos--;
    return pos;
}
size_t u8_next_pos(const char *s, size_t pos, size_t len) {
    if (pos >= len) return len;
    size_t n = pos + u8_char_len((unsigned char)s[pos]);
    return n > len ? len : n;
}
int u8_encode(unsigned cp, char *b) {
    if (cp < 0x80) { b[0] = (char)cp; return 1; }
    if (cp < 0x800) { b[0] = (char)(0xC0 | (cp >> 6)); b[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) { b[0] = (char)(0xE0 | (cp >> 12)); b[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); b[2] = (char)(0x80 | (cp & 0x3F)); return 3; }
    b[0] = (char)(0xF0 | (cp >> 18)); b[1] = (char)(0x80 | ((cp >> 12) & 0x3F)); b[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); b[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}
static size_t esc_skip_string(const char *s, size_t i, size_t n) {
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c == 0x07) return i + 1;
        if (c == 0x9c && (i == 0 || (unsigned char)s[i - 1] < 0xc2 || (unsigned char)s[i - 1] > 0xf4)) return i + 1;
        if (c == 0x1b && i + 1 < n && s[i + 1] == '\\') return i + 2;
        if (c == 0xc2 && i + 1 < n && (unsigned char)s[i + 1] == 0x9c) return i + 2;
        i++;
    }
    return n;
}
size_t term_esc_skip(const char *s, size_t n) {
    if (n == 0) return 0;
    unsigned char c0 = (unsigned char)s[0];
    if (c0 == 0x1b) {
        if (n < 2) return 1;
        unsigned char c1 = (unsigned char)s[1];
        if (c1 == '[') {
            size_t i = 2;
            while (i < n && ((unsigned char)s[i] < 0x40 || (unsigned char)s[i] > 0x7e)) i++;
            return i < n ? i + 1 : n;
        }
        if (c1 == ']' || c1 == 'P' || c1 == '_' || c1 == '^' || c1 == 'X')
            return esc_skip_string(s, 2, n);
        return 2;
    }
    if (c0 == 0x9b) {
        size_t i = 1;
        while (i < n && ((unsigned char)s[i] < 0x40 || (unsigned char)s[i] > 0x7e)) i++;
        return i < n ? i + 1 : n;
    }
    if (c0 == 0x9d || c0 == 0x90 || c0 == 0x9e || c0 == 0x9f || c0 == 0x98)
        return esc_skip_string(s, 1, n);
    if (c0 == 0xc2 && n >= 2) {
        unsigned char c1 = (unsigned char)s[1];
        if (c1 == 0x9b) {
            size_t i = 2;
            while (i < n && ((unsigned char)s[i] < 0x40 || (unsigned char)s[i] > 0x7e)) i++;
            return i < n ? i + 1 : n;
        }
        if (c1 == 0x9d || c1 == 0x90 || c1 == 0x9e || c1 == 0x9f || c1 == 0x98)
            return esc_skip_string(s, 2, n);
        if (c1 >= 0x80 && c1 <= 0x9f) return 2;
    }
    return 0;
}
static bool is_sgr_seq(const char *s, size_t n) {
    return n >= 3 && (unsigned char)s[0] == 0x1b && s[1] == '[' && s[n - 1] == 'm';
}
static void sanitize_impl(sbuf *out, const char *s, size_t len, bool keep_nl, bool keep_tab, bool keep_sgr) {
    if (!s || !len) { sb_append(out, "", 0); return; }
    for (size_t i = 0; i < len; ) {
        unsigned char c = (unsigned char)s[i];
        if (c == 0x1b) {
            size_t sk = term_esc_skip(s + i, len - i);
            if (!sk) sk = 1;
            if (keep_sgr && is_sgr_seq(s + i, sk)) sb_append(out, s + i, sk);
            i += sk; continue;
        }
        if (c == '\n') { if (keep_nl) sb_putc(out, '\n'); i++; continue; }
        if (c == '\t') { if (keep_tab) sb_putc(out, '\t'); i++; continue; }
        if (c < 0x20 || c == 0x7f) { i++; continue; }
        if (c < 0x80) { sb_putc(out, (char)c); i++; continue; }
        if (c >= 0x80 && c <= 0x9f) {
            size_t sk = term_esc_skip(s + i, len - i);
            i += sk ? sk : 1; continue;
        }
        if (c == 0xc2 && i + 1 < len && (unsigned char)s[i + 1] >= 0x80 && (unsigned char)s[i + 1] <= 0x9f) {
            size_t sk = term_esc_skip(s + i, len - i);
            i += sk ? sk : 2; continue;
        }
        size_t cl = u8_char_len(c);
        if (cl > 1 && i + cl <= len) {
            bool ok = true;
            for (size_t j = 1; j < cl; j++) if (((unsigned char)s[i + j] & 0xC0) != 0x80) { ok = false; break; }
            if (ok) { sb_append(out, s + i, cl); i += cl; continue; }
        }
        i++;
    }
    sb_append(out, "", 0);
}
void term_sanitize_str(sbuf *out, const char *s, size_t len, bool keep_nl, bool keep_tab) {
    sanitize_impl(out, s, len, keep_nl, keep_tab, false);
}
static void term_sanitize_keep_sgr(sbuf *out, const char *s, size_t len) {
    sanitize_impl(out, s, len, true, true, true);
}
int term_sug_clamp(int n, int sel, int top, int show) {
    if (sel >= 0 && sel < top) top = sel;
    if (sel >= top + show) top = sel - show + 1;
    if (top > n - show) top = n - show;
    if (top < 0) top = 0;
    return top;
}
int term_confirm_opts(const char *always_label, const char *project_label, const char *labels[4], const char *keys[4], int *no_i) {
    labels[0] = "Yes";
    labels[1] = always_label ? always_label : "Yes, and don't ask again this session";
    labels[2] = project_label ? project_label : "No, and tell the model what to do instead";
    labels[3] = "No, and tell the model what to do instead";
    keys[0] = "y"; keys[1] = "a"; keys[2] = project_label ? "p" : "n"; keys[3] = "n";
    int nopt = project_label ? 4 : 3;
    if (no_i) *no_i = nopt - 1;
    return nopt;
}
static int u8_len(unsigned char c) { return (int)u8_char_len(c); }
static size_t u8_prev(const char *s, size_t pos) { return u8_prev_pos(s, pos); }
static size_t u8_next(const char *s, size_t pos, size_t len) { return u8_next_pos(s, pos, len); }
/* The byte offset in [ts, te] that is `col` characters into that line (a column kept in
 * characters, so a move between lines never lands inside a UTF-8 sequence). */
static size_t u8_col_to(const char *s, size_t ts, size_t te, size_t col) {
    size_t p = ts;
    while (col-- > 0 && p < te) p = u8_next(s, p, te);
    return p;
}
static int vis_width(const char *s) {   /* width of prompt ignoring escapes */
    return vis_width_n(s, strlen(s));
}

/* ---------- editor ----------
 * In full-screen mode the main prompt lives in the input field at the bottom of the
 * screen (in_field): the editor only hands its buffer to the field and lets
 * term_status_refresh() draw it, and it keeps the terminal cursor there. Conversation
 * output from inside the editor — completion candidates, hints, the submitted line —
 * goes through ed_conv_out(), which jumps back to where the transcript ended.
 * term_ask_line() (a question inside a turn) keeps drawing inline, as before. */
typedef struct {
    sbuf buf;
    size_t cur;          /* byte offset of cursor */
    const char *prompt;
    int plen;
    bool in_field;       /* drawn in the bottom input field rather than inline */
    int prev_cursor_row; /* row (relative to first line) where cursor was after last refresh (inline only) */
    int hist_idx;        /* g_hist_n == not browsing */
    char *hist_saved;    /* current line saved when browsing */
    bool sug_off;        /* no suggestions until the text is edited again (it was recalled, or Esc closed them) */
} editor;

/* compute (row,col) at byte offset `upto`, walking from prompt. Returns via out params. */
static void ed_pos(editor *e, size_t upto, int width, int *row, int *col) {
    wrap_pos(e->buf.data ? e->buf.data : "", upto < e->buf.len ? upto : e->buf.len, width, e->plen, row, col);
}

/* Print conversation content while the editor owns the cursor in the field. */
static void ed_conv_out(editor *e, const char *text) {
    if (!e->in_field) { fputs(text, stdout); return; }
    sb_pause(true);
    printf("\x1b[%d;%dH", g_conv_row, g_conv_col);
    fflush(stdout);
    sb_pause(false);
    fputs(text, stdout);
    fflush(stdout);
    conv_pos(fs_region(), &g_conv_row, &g_conv_col);
}

static void ed_refresh(editor *e);

/* Run term_idle_hook() with the terminal in the state a turn runs in: the field released and
 * the cursor back where the transcript ended, so the hook's own output (and the status bar it
 * refreshes) lands like any other conversation output. The prompt is redrawn afterwards. */
static void ed_hook_run(editor *e, void (*hook)(void)) {
    if (e->in_field) {
        g_field_focus = false;
        g_field_text = ""; g_field_len = g_field_cur = 0; g_field_view = 0;
        sb_pause(true);
        printf("\x1b[%d;%dH", g_conv_row, g_conv_col);
        fflush(stdout);
        sb_pause(false);
        term_status_refresh();
        hook();
        sug_clear();   /* (the type-ahead's, for what was typed meanwhile: those keys come to the editor now) */
        conv_pos(fs_region(), &g_conv_row, &g_conv_col);
        layout_sync();
        g_field_focus = true; g_field_view = 0;
    } else {
        fputs("\r\x1b[J", stdout); fflush(stdout);   /* wipe the prompt line; it is redrawn below */
        e->prev_cursor_row = 0;
        hook();
    }
    ed_refresh(e);
}
static void ed_idle_run(editor *e) {
    if (term_idle_hook) ed_hook_run(e, term_idle_hook);
}

static void ed_refresh(editor *e) {
    if (e->in_field) {
        g_field_text = e->buf.data ? e->buf.data : "";
        g_field_len = e->buf.len;
        g_field_cur = e->cur;
        term_status_refresh();
        return;
    }
    if (layout_sync()) e->prev_cursor_row = 0;   /* repainted: the cursor is back where the prompt starts */
    int width = term_width();
    sbuf o; sb_init(&o);
    sb_puts(&o, "\r");
    if (e->prev_cursor_row > 0) sb_printf(&o, "\x1b[%dA", e->prev_cursor_row);
    sb_puts(&o, "\x1b[J");
    sb_puts(&o, e->prompt);
    if (e->buf.len) sb_append(&o, e->buf.data, e->buf.len);
    bool hint = !e->buf.len && term_hint && vis_width(e->prompt) + vis_width(term_hint) < width - 1;
    if (hint) sb_printf(&o, C_DIM "%s" C_RESET, term_hint);   /* the placeholder (it fits: the rows below are not counted for it) */
    sb_puts(&o, C_RESET);
    int erow, ecol; ed_pos(e, e->buf.len, width, &erow, &ecol);
    /* pending-wrap fix: if we ended exactly at column 0 due to wrapping, force newline */
    if (ecol == 0 && erow > 0 && e->buf.len && e->buf.data[e->buf.len - 1] != '\n') sb_puts(&o, "\n");
    else if (ecol == 0 && erow > 0 && e->buf.len == 0) sb_puts(&o, "\n");
    /* move the cursor back up into the text */
    int crow, ccol; ed_pos(e, e->cur, width, &crow, &ccol);
    if (erow - crow > 0) sb_printf(&o, "\x1b[%dA", erow - crow);
    sb_puts(&o, "\r");
    if (ccol > 0) sb_printf(&o, "\x1b[%dC", ccol);
    if (hint) sb_puts(&o, "\r");   /* (the cursor is back at the prompt, not after the placeholder) */
    if (hint && ccol > 0) sb_printf(&o, "\x1b[%dC", ccol);
    e->prev_cursor_row = crow;
    chrome_append(&o);   /* the "\x1b[J" above wiped the status bar; the mode may have changed too */
    sb_pause(true);   /* the live editor is not conversation content (sb_note adds the submitted line) */
    fwrite(o.data, 1, o.len, stdout);
    fflush(stdout);
    sb_pause(false);
    sb_free(&o);
}

static void ed_insert(editor *e, const char *s, size_t n) {
    sbuf *b = &e->buf;
    sb_append(b, "", 0);   /* ensure alloc */
    if (b->len + n + 1 > b->cap) { size_t nc = (b->len + n + 1) * 2; b->data = xrealloc(b->data, nc); b->cap = nc; }
    memmove(b->data + e->cur + n, b->data + e->cur, b->len - e->cur);
    memcpy(b->data + e->cur, s, n);
    b->len += n; b->data[b->len] = 0; e->cur += n;
}
static void ed_delete_range(editor *e, size_t from, size_t to) {
    if (to > e->buf.len) to = e->buf.len;
    if (from >= to) return;
    memmove(e->buf.data + from, e->buf.data + to, e->buf.len - to);
    e->buf.len -= (to - from); e->buf.data[e->buf.len] = 0;
    if (e->cur > to) e->cur -= (to - from); else if (e->cur > from) e->cur = from;
}
static bool is_word(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || ((unsigned char)c >= 0x80); }
static size_t word_left(editor *e) {
    size_t p = e->cur;
    while (p > 0 && !is_word(e->buf.data[p-1])) p--;
    while (p > 0 && is_word(e->buf.data[p-1])) p--;
    return p;
}
static size_t word_right(editor *e) {
    size_t p = e->cur, n = e->buf.len;
    while (p < n && !is_word(e->buf.data[p])) p++;
    while (p < n && is_word(e->buf.data[p])) p++;
    return p;
}
static void ed_set(editor *e, const char *s) {
    sb_clear(&e->buf); sb_puts(&e->buf, s); e->cur = e->buf.len;
}

/* ---------- suggestions ----------
 * While a "/command", an "@file" or a "!line" is being typed, term_suggest (main.c) says what
 * the word at the cursor could become, and the list is shown under the input field, narrowing
 * with every letter. It is a preview until it is asked for: Enter still sends what was typed and
 * ↑ still walks the history. Tab completes — the one candidate, else as far as they all agree,
 * else it starts choosing — and ↓ steps into the list; with a row highlighted ↑/↓ move, Enter or
 * Tab take it, Esc closes. The same goes for what is typed while the model works (ta_sug_sync). */
int (*term_suggest)(const char *buf, size_t cur, size_t *from, term_sug **items) = NULL;

static void sug_clear(void) {
    for (int i = 0; i < g_sug_n; i++) { free(g_sug[i].text); free(g_sug[i].desc); }
    free(g_sug); g_sug = NULL; g_sug_n = 0; g_sug_sel = -1; g_sug_top = 0;
    free(g_ta_sug_for); g_ta_sug_for = NULL;   /* whoever fills the list next says whose it is */
}

/* Append `s` (plain text) in at most `w` columns, cut on a character boundary with an … — at
 * the end, or at the front when it is the tail that tells one entry from the next (a path). */
static void put_clipped(sbuf *o, const char *s, int w, bool keep_tail) {
    int sw = vis_width(s);
    if (w < 1) return;
    if (sw <= w) { sb_puts(o, s); return; }
    if (keep_tail) { sb_puts(o, "…"); sb_puts(o, s + vis_offset(s, strlen(s), sw - (w - 1))); }
    else { sb_append(o, s, vis_offset(s, strlen(s), w - 1)); sb_puts(o, "…"); }
}

/* Draw the list on its rows of the chrome, from `row` down: the candidates, then a line that
 * says which keys do what. Absolute moves, like the rest of the chrome. */
static void sug_draw(sbuf *o, int row) {
    if (g_sug_rows < 2) return;
    int show = g_sug_rows - 1, cols = g_fs_cols;
    g_sug_top = term_sug_clamp(g_sug_n, g_sug_sel, g_sug_top, show);
    int namew = 0; bool descs = false;
    for (int i = g_sug_top; i < g_sug_n && i < g_sug_top + show; i++) {
        int w = vis_width(g_sug[i].text);
        if (w > namew) namew = w;
        if (g_sug[i].desc && *g_sug[i].desc) descs = true;
    }
    int room = cols - 3;   /* the marker's two columns, and never the last one */
    if (descs && namew > room / 2) namew = room / 2 > 12 ? room / 2 : 12;
    if (namew > room) namew = room;
    int hint_row = row + (g_sug_n - g_sug_top < show ? g_sug_n - g_sug_top : show);   /* right under the last one */
    for (int i = 0; i <= show; i++) {
        int idx = g_sug_top + i;
        sb_printf(o, "\x1b[%d;1H\x1b[K", row + i);
        if (idx >= g_sug_n || i == show) continue;
        bool sel = idx == g_sug_sel;
        sb_puts(o, sel ? C_ORANGE "❯ " C_BOLD : "  ");
        put_clipped(o, g_sug[idx].text, namew, true);
        sb_puts(o, C_RESET);
        int droom = room - namew - 2;
        if (g_sug[idx].desc && *g_sug[idx].desc && droom > 3) {
            for (int k = vis_width(g_sug[idx].text); k < namew + 2; k++) sb_putc(o, ' ');
            sb_puts(o, C_DIM); put_clipped(o, g_sug[idx].desc, droom, false); sb_puts(o, C_RESET);
        }
    }
    if (!g_sug_n) return;   /* (its rows are still held: given back at the next field_sync_rows) */
    char hint[160], count[48] = "";
    if (g_sug_n > show) snprintf(count, sizeof count, " · %d-%d of %d", g_sug_top + 1, g_sug_top + show, g_sug_n);
    snprintf(hint, sizeof hint, "  %s%s", g_sug_sel >= 0 ? "enter take it · ↑/↓ move · esc close" : "tab complete · ↓ choose · esc close", count);
    sb_printf(o, "\x1b[%d;1H" C_GRAY, hint_row);
    put_clipped(o, hint, cols - 1, false);
    sb_puts(o, C_RESET);
}

/* ---------- a menu under the field ----------
 * The pickers, the task list and the permission question are drawn in the band (g_band_*): rows of the chrome between
 * the field and the bar. band_set() takes the menu's text, its lines each ended by \n and with their escapes; the
 * caller refreshes the chrome (term_status_refresh()), which sizes the band, re-cuts the region and draws it. */
static int band_room(void) {   /* the most rows a menu can have here: what is left of the screen after the field and a conversation to read */
    if (!g_fs || !g_sb_active || g_fs_rows < FIELD_MIN_ROWS) return 0;
    int r = g_fs_rows - FIELD_MIN_ROWS - g_field_rows;
    return r < 0 ? 0 : r;
}
static void band_set(const char *text) {
    free(g_band_text); g_band_text = xstrdup(text ? text : "");
    g_band_x = true;   /* every menu in the band has a title row, and a close button at the end of it */
    g_band_n = 0;
    for (const char *p = g_band_text; *p; p++) if (*p == '\n') g_band_n++;
}
static void band_clear(void) {
    free(g_band_text); g_band_text = NULL; g_band_n = 0; g_band_x = false; g_mx[MX_BAND][0] = -1;
}
static void band_draw(sbuf *o, int row) {
    g_mx[MX_BAND][0] = -1;
    if (!g_band_rows || !g_band_text) return;
    int cols = g_fs_cols > 1 ? g_fs_cols - 1 : 1;   /* never the last column */
    int x0 = 0, x1 = 0; bool x = g_band_x && cols >= 20;   /* the close button, on the first row */
    if (x) close_x_cols(1, cols, &x0, &x1);
    const char *s = g_band_text;
    for (int i = 0; i < g_band_rows; i++) {
        sb_printf(o, "\x1b[%d;1H" C_RESET "\x1b[K", row + i);
        if (!*s) continue;
        const char *e = strchr(s, '\n');
        size_t len = e ? (size_t)(e - s) : strlen(s);
        int room = i == 0 && x ? x0 - 2 : cols;   /* the title stops before the button */
        if (vis_width_n(s, len) > room) len = vis_offset(s, len, room);
        sb_append(o, s, len); sb_puts(o, C_RESET);
        if (i == 0 && x) {
            sb_printf(o, "\x1b[%d;%dH", row, x0); close_x_put(o);
            g_mx[MX_BAND][0] = row; g_mx[MX_BAND][1] = x0; g_mx[MX_BAND][2] = x1;
        }
        s = e ? e + 1 : s + strlen(s);
    }
}

/* What could the word at the cursor become? */
static void sug_fill(const char *buf, size_t cur) {
    sug_clear();
    if (!term_suggest) return;
    term_sug *items = NULL; size_t from = 0;
    int n = term_suggest(buf, cur, &from, &items);
    if (n > 0 && items && from <= cur) { g_sug = items; g_sug_n = n; g_sug_from = from; return; }
    for (int i = 0; items && i < n; i++) { free(items[i].text); free(items[i].desc); }
    free(items);
}
static void sug_update(editor *e) {
    if (e->in_field && !e->sug_off) sug_fill(e->buf.data, e->cur); else sug_clear();
}

/* Put suggestion `i` in place of the word at the cursor. */
static void sug_accept(editor *e, int i) {
    if (i < 0 || i >= g_sug_n) return;
    size_t end = e->cur;   /* the rest of the word goes too: the cursor may stand inside it */
    while (end < e->buf.len && e->buf.data[end] != ' ' && e->buf.data[end] != '\n' && e->buf.data[end] != '\t') end++;
    ed_delete_range(e, g_sug_from, end);
    e->cur = g_sug_from;
    ed_insert(e, g_sug[i].text, strlen(g_sug[i].text));
    if (g_sug[i].open) return;   /* a directory: what is in it comes next */
    if (e->cur < e->buf.len && e->buf.data[e->cur] == ' ') e->cur++; else ed_insert(e, " ", 1);
}

/* Tab. Returns true when the text changed (the list is then worked out again). */
static bool sug_tab(editor *e) {
    if (g_sug_sel >= 0 || g_sug_n == 1) { sug_accept(e, g_sug_sel >= 0 ? g_sug_sel : 0); return true; }
    const char *tok = e->buf.data + g_sug_from; size_t tl = e->cur - g_sug_from;
    size_t cp = strlen(g_sug[0].text);   /* what all candidates start with, if they start with what was typed */
    for (int i = 0; i < g_sug_n && cp > tl; i++) {
        if (strncmp(g_sug[i].text, tok, tl)) { cp = 0; break; }
        size_t k = 0; while (k < cp && g_sug[i].text[k] == g_sug[0].text[k]) k++;
        cp = k;
    }
    while (cp > tl && ((unsigned char)g_sug[0].text[cp] & 0xC0) == 0x80) cp--;   /* never inside a UTF-8 character */
    if (cp <= tl) { g_sug_sel = 0; return false; }   /* nothing more they agree on: start choosing */
    char *pre = xstrndup(g_sug[0].text, cp);
    ed_delete_range(e, g_sug_from, e->cur);
    e->cur = g_sug_from;
    ed_insert(e, pre, cp);
    free(pre);
    return true;
}

/* The same list while the model works. There the text is the pending type-ahead and the cursor
 * its end, and term_status_refresh() calls this, so the list follows whatever happens to that
 * text — a key, a line sent, a question that sets it aside. It is worked out once per change,
 * not per refresh (the spinner alone asks ten times a second), and it stays up through the
 * moments between two calls when nothing is "busy". With the editor in the field the list is
 * the editor's own. */
static void ta_sug_sync(void) {
    if (!g_fs || g_field_focus || g_ta_paste) return;
    char *t = ta_text(NULL);
    if (!t && !g_ta_sug_for) return;
    if (t && g_ta_sug_for && !strcmp(t, g_ta_sug_for)) { free(t); return; }
    if (t) sug_fill(t, strlen(t)); else sug_clear();
    g_ta_sug_for = t;
}

/* Its keys there act at once, as Shift+Tab does: replayed at the next prompt they would come too
 * late to choose anything. They are the editor's — Tab completes, ↓ steps into the list, ↑/↓ move,
 * Enter takes the highlighted row (with none it sends the line, as ever) — and Esc closes the list:
 * it is the Esc after that one which stops the model. False for a key the list has no use for. */
static bool ta_sug_key(int k) {
    ta_sug_sync();   /* (a newline typed with Alt+Enter is in the text without a refresh having seen it) */
    if (!g_ta_sug_for || g_field_focus) return false;
    if ((k == K_UP || k == K_DOWN) && g_ta_hist >= 0 && g_ta_hist < g_hist_n) return false;   /* browsing the history: ↑/↓ scroll it */
    editor e; memset(&e, 0, sizeof e);   /* the text as an editor's, for sug_tab() and sug_accept() */
    sb_init(&e.buf); sb_puts(&e.buf, g_ta_sug_for); e.cur = e.buf.len;
    if (k == '\t' && !g_sug_n) { sug_fill(e.buf.data, e.cur); g_ta_sug_for = xstrdup(e.buf.data); }   /* closed: Tab asks again */
    bool taken = true, edited = false;
    if (!g_sug_n) taken = false;   /* nothing to choose from */
    else if (k == K_DOWN) { if (g_sug_sel < g_sug_n - 1) g_sug_sel++; }
    else if (k == K_UP && g_sug_sel >= 0) g_sug_sel--;
    else if (k == '\t') edited = sug_tab(&e);
    else if (k == '\r' && g_sug_sel >= 0) { sug_accept(&e, g_sug_sel); edited = true; }
    else if (k == K_ESC) { sug_clear(); g_ta_sug_for = xstrdup(e.buf.data); }   /* closed until the text changes */
    else taken = false;
    if (edited) ta_set_text(e.buf.data);
    sb_free(&e.buf);
    if (taken) term_status_refresh();
    return taken;
}

/* Ctrl-R: incremental reverse search through the history, like bash/fish. The prompt
 * turns into (reverse-i-search)`query`: and the newest matching entry is shown; typing
 * refines, Ctrl-R again finds the next older match, Enter/→/End keeps the match in the
 * editor, Esc/Ctrl-G/Ctrl-C restores what was typed before. */
static bool ci_contains(const char *hay, const char *needle) {
    if (!*needle) return true;
    size_t n = strlen(needle);
    for (const char *p = hay; *p; p++) if (!strncasecmp(p, needle, n)) return true;
    return false;
}
static void ed_hist_search(editor *e) {
    char query[128] = {0}; size_t ql = 0;
    char *orig = xstrndup(e->buf.data, e->buf.len);
    const char *saved_prompt = e->prompt; int saved_plen = e->plen;
    char pbuf[200];
    int idx = g_hist_n;          /* current match, g_hist_n = none */
    bool keep = false;
    for (;;) {
        /* newest match at or below `idx` (when the query changed, from the newest entry again) */
        snprintf(pbuf, sizeof pbuf, C_DIM "(reverse-i-search)" C_RESET "`%s': ", query);
        e->prompt = pbuf; e->plen = vis_width(pbuf);
        if (e->in_field) g_field_prompt = pbuf;
        if (idx >= 0 && idx < g_hist_n) ed_set(e, g_hist[idx]); else if (ql) ed_set(e, ""); else ed_set(e, orig);
        ed_refresh(e);
        int k = read_key();
        if (k == -2) continue;
        if (k == -1 || k == 3 || k == 7 || k == K_ESC) { ed_set(e, orig); break; }          /* cancel */
        if (k == '\r' || k == '\n' || k == K_RIGHT || k == K_LEFT || k == K_END || k == K_CTRL_END || k == K_HOME || k == '\t') { keep = true; break; }
        if (k == 18) {                                                                    /* next older */
            int i = (idx < g_hist_n ? idx : g_hist_n) - 1;
            while (i >= 0 && !ci_contains(g_hist[i], query)) i--;
            if (i >= 0) idx = i;
            continue;
        }
        if (k == 127 || k == 8) { if (ql) { ql--; while (ql && ((unsigned char)query[ql] & 0xC0) == 0x80) ql--; query[ql] = 0; } }
        else if (k >= 32 && k < 256 && ql < sizeof query - 8) {
            query[ql++] = (char)k; int need = u8_len((unsigned char)k);
            while (need > 1 && ql < sizeof query - 1) { int c = read_byte_timeout(50); if (c < 0) break; query[ql++] = (char)c; need--; }
            query[ql] = 0;
        } else continue;
        int i = g_hist_n - 1;                                                             /* re-search from the newest */
        while (i >= 0 && !ci_contains(g_hist[i], query)) i--;
        idx = i >= 0 ? i : g_hist_n;
    }
    e->prompt = saved_prompt; e->plen = saved_plen;
    g_field_prompt = NULL;
    if (keep && idx < g_hist_n) e->hist_idx = idx;
    free(orig);
}

/* ---------- pasted text ----------
 * More than three lines, or more than 800 bytes, go in as a token; the rest is typed in as it is (paste_is_block). */
bool term_paste_token(const char *t, size_t n, char *tok, size_t cap) {
    int lines = 0;
    if (!paste_is_block(t, n, &lines) || g_paste_n >= PASTE_MAX) return false;
    snprintf(tok, cap, "[Pasted text #%d +%d lines]", g_paste_n + 1, lines);
    g_paste[g_paste_n].text = xstrndup(t, n); g_paste[g_paste_n].lines = lines; g_paste_n++;
    return true;
}
static void paste_insert(editor *e, const char *t, size_t n) {
    char tok[64];
    if (term_paste_token(t, n, tok, sizeof tok)) { ed_insert(e, tok, strlen(tok)); return; }
    ed_insert(e, t, n);
}
/* Ctrl-O unfolds the paste token the caret is on (or just after): its text goes into the field in its place,
 * where it can be read and edited, and is sent as it stands. The token's record stays unreferenced:
 * paste_result() only substitutes tokens still in the field. */
static bool paste_unfold(editor *e) {
    size_t sp[PASTE_MAX][2]; int ks[PASTE_MAX], ns[PASTE_MAX];
    size_t nt = paste_tokens(e->buf.data, e->buf.len, sp, ks, ns, PASTE_MAX);
    for (size_t i = 0; i < nt; i++) {
        if (e->cur < sp[i][0] || e->cur > sp[i][1]) continue;
        int k = ks[i] - 1;
        if (k < 0 || k >= g_paste_n || !g_paste[k].text) return false;
        const char *t = g_paste[k].text; size_t n = strlen(t);
        /* take the token out, then put the text in its place: the caret ends after the text */
        e->cur = sp[i][0];
        ed_delete_range(e, sp[i][0], sp[i][1]);
        ed_insert(e, t, n);
        return true;
    }
    return false;
}
/* Backspace (before the cursor) or Delete (after it) on a whole token takes the whole token. */
static bool paste_del(editor *e, bool before) {
    size_t sp[PASTE_MAX][2];
    size_t n = paste_tokens(e->buf.data, e->buf.len, sp, NULL, NULL, PASTE_MAX);
    for (size_t i = 0; i < n; i++)
        if (before ? sp[i][1] == e->cur : sp[i][0] == e->cur) { ed_delete_range(e, sp[i][0], sp[i][1]); e->cur = sp[i][0]; return true; }
    return false;
}
/* The prompt's text as it is sent: the tokens put back. */
static char *paste_result(const editor *e) {
    const char *t[PASTE_MAX]; int l[PASTE_MAX];
    for (int i = 0; i < g_paste_n; i++) { t[i] = g_paste[i].text; l[i] = g_paste[i].lines; }
    return paste_expand(e->buf.data, e->buf.len, t, l, g_paste_n);
}
/* The same for the notcurses field: the sent text with its tokens put back, the prompt's pastes forgotten (malloc'd) */
char *term_paste_expand(const char *s, size_t n) {
    const char *t[PASTE_MAX]; int l[PASTE_MAX];
    for (int i = 0; i < g_paste_n; i++) { t[i] = g_paste[i].text; l[i] = g_paste[i].lines; }
    char *r = paste_expand(s, n, t, l, g_paste_n);
    paste_reset();
    return r;
}
void term_paste_reset(void) { paste_reset(); }
/* the text of paste K of this prompt (NULL when there is none), and its line count */
const char *term_paste_text(int k, int *lines) {
    if (k < 1 || k > g_paste_n || !g_paste[k - 1].text) return NULL;
    if (lines) *lines = g_paste[k - 1].lines;
    return g_paste[k - 1].text;
}

/* The modal for one paste: its lines, wrapped to the width, with a title row and a footer row
 * and the rest scrolled with the keys the viewer uses. Esc (or anything else) closes it; the
 * conversation is painted again from the model underneath, and the field is left as it was. */
static void paste_modal_impl(int k, const char *text, int lines);
static void paste_modal(int k, const char *text, int lines) { park_hold(); paste_modal_impl(k, text, lines); park_free(); }
static void paste_modal_impl(int k, const char *text, int lines) {
    if (!g_fs || !g_sb_active) return;
    int region = fs_region();
    if (region < 4) return;
    fflush(stdout);
    bool was = g_sb_pause; sb_pause(true);
    char *t = xstrdup(text);
    for (char *p = t; *p; p++) if (*p == '\t') *p = ' ';
    int width = g_fs_cols > 1 ? g_fs_cols : 1, body = region - 2;
    int x0 = 0, x1 = 0; bool xbtn = width >= 20;   /* the close button, at the right end of the title row */
    if (xbtn) { close_x_cols(1, width, &x0, &x1); g_mx[MX_PASTE][0] = 1; g_mx[MX_PASTE][1] = x0; g_mx[MX_PASTE][2] = x1; }
    g_paste_open = true;
    size_t n = 0; size_t (*rw)[2] = paste_rows(t, width, &n);   /* visual rows: (offset, length), as the notcurses view has them */
    size_t top = 0, maxtop = n > (size_t)body ? n - body : 0;
    for (;;) {
        sbuf o; sb_init(&o);
        sb_puts(&o, "\x1b[?7l");
        sb_printf(&o, "\x1b[1;1H\x1b[2K" C_BOLD);
        char title[256];
        snprintf(title, sizeof title, " pasted text #%d · %d lines   ", k, lines);
        int room = xbtn ? x0 - 2 : width;   /* the text stops before the button */
        put_clipped(&o, title, room, false);
        int left = room - vis_width(title) - 1;
        if (left > 8) { sb_puts(&o, C_RESET " " C_DIM); put_clipped(&o, "↑/↓ PgUp/PgDn Home/End scroll · Esc or × closes", left, false); }
        sb_puts(&o, C_RESET);
        if (xbtn) { sb_printf(&o, "\x1b[1;%dH", x0); close_x_put(&o); }
        for (int i = 0; i < body; i++) {
            sb_printf(&o, "\x1b[%d;1H\x1b[2K", i + 2);
            size_t idx = top + (size_t)i;
            if (idx < n) sb_append(&o, t + rw[idx][0], rw[idx][1]);
        }
        sb_printf(&o, "\x1b[%d;1H\x1b[2K" C_DIM " rows %zu-%zu of %zu" C_RESET, region,
                  n ? top + 1 : 0, top + (size_t)body < n ? top + (size_t)body : n, n);
        sb_puts(&o, "\x1b[?7h");
        fwrite(o.data, 1, o.len, stdout); fflush(stdout); sb_free(&o);
        int key = read_key();
        if (key == -2) break;   /* resized: the modal is closed; the token is still in the field */
        if (key == K_MOUSE) continue;   /* clicks mean nothing in the modal */
        if (key == K_UP || key == 'k') { if (top) top--; }
        else if (key == K_DOWN || key == 'j') { if (top < maxtop) top++; }
        else if (key == K_PGUP) { top = top > (size_t)body - 1 ? top - ((size_t)body - 1) : 0; }
        else if (key == K_PGDN || key == ' ') { top += (size_t)body - 1; }
        else if (key == K_WHEEL_UP) { top = top > 3 ? top - 3 : 0; }
        else if (key == K_WHEEL_DOWN) { top += 3; }
        else if (key == K_HOME || key == 'g') top = 0;
        else if (key == K_END || key == K_CTRL_END || key == 'G') top = maxtop;
        else break;
        if (top > maxtop) top = maxtop;
    }
    free(rw); free(t);
    g_paste_open = false; g_mx[MX_PASTE][0] = -1;
    /* back to the conversation: painted again from the model, where the modal stood */
    if (!layout_sync()) { sbuf o; sb_init(&o); conv_repaint(&o); fwrite(o.data, 1, o.len, stdout); fflush(stdout); sb_free(&o); }
    sb_pause(was);
    term_status_refresh();
}

/* A click in the field: on a paste token it opens the paste. False = nothing was there. */
static bool paste_click(const editor *e) {
    int row = g_click_frow, col = g_click_fcol; g_click_frow = 0;
    if (!row || !e->in_field || !g_fs) return false;
    int top = field_top();
    if (row < top + 1 || row > top + g_field_rows) return false;
    int width = field_width(), plen = vis_width(field_prompt());
    int vrow = g_field_view + (row - (top + 1));
    size_t i = field_row_start(width, plen, vrow);
    int c = vrow == 0 ? plen : 0, want = col - 1 - FIELD_X0;   /* the column the click is on, counted in characters (a token is ASCII) */
    while (i < e->buf.len && e->buf.data[i] != '\n' && c < want) {
        i = u8_next(e->buf.data, i, e->buf.len); c++;
    }
    size_t sp[PASTE_MAX][2]; int ks[PASTE_MAX];
    size_t n = paste_tokens(e->buf.data, e->buf.len, sp, ks, NULL, PASTE_MAX);
    for (size_t j = 0; j < n; j++)
        if (i >= sp[j][0] && i < sp[j][1] && ks[j] >= 1 && ks[j] <= g_paste_n) {
            paste_modal(ks[j], g_paste[ks[j] - 1].text, g_paste[ks[j] - 1].lines);
            return true;
        }
    return false;
}

static char *readline_impl(const char *prompt, bool in_field) {
    paste_reset();   /* the pastes of the last prompt were sent (or dropped) with it */
    editor e; memset(&e, 0, sizeof e);
    sb_init(&e.buf); sb_append(&e.buf, "", 0);
    e.prompt = prompt; e.plen = vis_width(prompt);
    e.in_field = in_field && g_fs;
    e.hist_idx = g_hist_n;
    term_raw(true);   /* (bracketed paste is switched on with raw mode, term_raw) */
    /* Still scrolled back from the turn that just ended? A question needs the live screen, and
     * so does someone who has been typing; anyone else goes on reading (scroll_view, below). */
    if (g_view_top >= 0 && (!e.in_field || g_ta_pos < g_ta_len)) view_leave();
    sug_clear();   /* the type-ahead's list, if one was up: the editor works out its own as the keys come in */
    if (e.in_field) {
        layout_sync();
        conv_pos(fs_region(), &g_conv_row, &g_conv_col);
        g_field_focus = true; g_field_view = 0; g_field_prompt = NULL;
    }
    ed_refresh(&e);
    char *result = NULL;
    bool done = false;
    int ctrlc_count = 0;
    bool esc_pending = false;   /* Esc Esc on an empty line = /rewind (like Claude Code) */
    /* Pending background work (main.c: the memory extraction) runs once, if the prompt is
     * still untouched after term_idle_ms — typing anything at all cancels it for this prompt. */
    bool idle_armed = term_idle_hook && term_idle_ms > 0;
    while (!done) {
        if (g_view_top >= 0) { scroll_view(0); e.prev_cursor_row = 0; ed_refresh(&e); continue; }
        int k = read_key_prompt(idle_armed && e.buf.len == 0);
        if (k == K_BG) {   /* finished background work: collected whether or not the field has text */
            if (term_bg_ready && term_bg_ready()) ed_hook_run(&e, term_bg_run);
            continue;
        }
        if (g_bn_key && k != K_IDLE && k != K_BG && k != K_MOUSE && k != K_MOUSE_X10 && k != K_WHEEL_UP && k != K_WHEEL_DOWN && k != K_CLOSE_X
            && k != K_ESC && k != K_PGUP && k != K_PGDN && k != -1 && k != -2) { term_banner_key(); ed_refresh(&e); }
        if (term_hint && k != K_IDLE && k != K_MOUSE && k != K_WHEEL_UP && k != K_WHEEL_DOWN && k != -2 && k != -1 && k != '\t'
            && k != K_LEFT && k != K_RIGHT && k != K_HOME && k != K_END && k != K_CTRL_END) {
            /* the placeholder goes with the first key that is not a way of looking at the prompt; Esc takes it
             * away and is not the rewind's Esc (that one counts only with nothing shown) */
            term_hint_clear();
            if (k == K_ESC) { ed_refresh(&e); continue; }
            ed_refresh(&e);
        }
        if (term_hint && e.buf.len == 0 && k == '\t') {   /* Tab takes the placeholder: it is the text now, to send or to change */
            ed_insert(&e, term_hint, strlen(term_hint));
            term_hint_clear(); sug_update(&e); ed_refresh(&e);
            continue;
        }
        if (g_strip_rows) {   /* the agents strip: ↓ on an empty line goes into it; in it ↑/↓ move, Enter opens the log, Esc or a typed key returns to the field */
            if (g_strip_sel < 0 && k == K_DOWN && e.buf.len == 0 && !g_sug_rows) { g_strip_sel = 0; term_status_refresh(); continue; }
            if (g_strip_sel >= 0) {
                if (k == K_DOWN) { if (g_strip_sel < g_strip_rows - 1) g_strip_sel++; term_status_refresh(); continue; }
                if (k == K_UP) { g_strip_sel--; term_status_refresh(); continue; }
                if (k == K_ESC) { g_strip_sel = -1; term_status_refresh(); continue; }
                if (k == '\r' || k == '\n') { if (term_agents_open) term_agents_open(g_strip_sel); term_status_refresh(); continue; }
                g_strip_sel = -1; term_status_refresh();   /* any other key: back to the field, and that key is handled as usual */
            }
        }
        if (k == K_MOUSE) { if (!paste_click(&e)) fold_click(); continue; }   /* a click: a paste token opens it; on the head of a fold it opens or closes the fold */
        if (k == K_WHEEL_DOWN) continue;                   /* the wheel with nothing below to scroll to */
        if (k == K_IDLE) {
            idle_armed = false;
            ed_idle_run(&e);
            idle_armed = term_idle_hook && term_idle_ms > 0;   /* the hook may ask to be called again (main.c prompt_idle) */
            /* The idle work is a model call of its own (main.c: the memory extraction), and
             * Enter while it runs queues a message rather than reaching the editor. Nobody
             * else looks at the queue until a line is submitted here, so a message queued
             * meanwhile would sit and wait for the user to press Enter a second time:
             * submit the oldest one now instead, and the REPL runs it (and the rest behind
             * it) as if it had just been typed. */
            if (e.in_field && e.buf.len == 0 && g_queue_n) { result = term_queue_pop(); done = true; break; }
            continue;
        }
        if (k == -2) { ed_refresh(&e); continue; }   /* resized */
        idle_armed = false;
        if (k == -1) { result = NULL; break; }
        if (k != 3) ctrlc_count = 0;
        if ((k == K_ESC || k == K_CLOSE_X) && g_ov_text) { term_overlay_close(); continue; }   /* Esc, or a modal's close button, closes the overlay before anything else */
        if (k == K_CLOSE_X) continue;   /* a stale click on a button that is gone: nothing */
        if (k == K_ESC && e.buf.len == 0) {
            if (esc_pending) { result = xstrdup("/rewind"); done = true; break; }
            esc_pending = true;
            ed_conv_out(&e, e.in_field ? C_DIM "(press Esc again to rewind the conversation / files)" C_RESET "\n"
                                       : "\n" C_DIM "(press Esc again to rewind the conversation / files)" C_RESET "\n");
            e.prev_cursor_row = 0;
            ed_refresh(&e);
            continue;
        }
        esc_pending = false;
        if (k == '\t') {   /* complete the word at the cursor (see "suggestions") */
            if (!g_sug_n) { e.sug_off = false; sug_update(&e); }
            if (g_sug_n && sug_tab(&e)) sug_update(&e);
            ed_refresh(&e);
            continue;
        }
        if (g_sug_n > 0) {   /* the list under the field is up: these keys are its own — but ↑/↓ scroll the history while it is browsed */
            bool taken = true;
            bool arrow = k == K_UP || k == K_DOWN || k == 14 || k == 16;
            if (arrow && e.hist_idx < g_hist_n) taken = false;
            else if (k == K_DOWN || k == 14) { if (g_sug_sel < g_sug_n - 1) g_sug_sel++; }
            else if ((k == K_UP || k == 16) && g_sug_sel >= 0) g_sug_sel--;
            else if (k == '\r' && g_sug_sel >= 0) { sug_accept(&e, g_sug_sel); sug_update(&e); }
            else if (k == K_ESC) { e.sug_off = true; sug_update(&e); }
            else taken = false;
            if (taken) { ed_refresh(&e); continue; }
        }
        char *before = xstrndup(e.buf.data, e.buf.len);
        bool recalled = false;   /* the text came out of the history */
        switch (k) {
            case '\r':
                if (e.buf.len && e.buf.data[e.buf.len - 1] == '\\') {   /* trailing backslash = newline */
                    e.buf.data[e.buf.len - 1] = '\n'; e.cur = e.buf.len; break;
                }
                result = paste_result(&e); done = true; break;
            case '\n': case K_ALT_ENTER: ed_insert(&e, "\n", 1); break;
            case 3:   /* Ctrl-C */
                if (e.buf.len) { ed_set(&e, ""); }
                else {
                    ctrlc_count++;
                    if (ctrlc_count >= 2) { result = NULL; done = true; break; }
                    ed_conv_out(&e, e.in_field ? C_DIM "(press Ctrl-C again or Ctrl-D to exit, /help for help)" C_RESET "\n"
                                               : "\n" C_DIM "(press Ctrl-C again or Ctrl-D to exit, /help for help)" C_RESET "\n");
                    e.prev_cursor_row = 0;
                }
                break;
            case 4:   /* Ctrl-D */
                if (e.buf.len == 0) { result = NULL; done = true; }
                else ed_delete_range(&e, e.cur, u8_next(e.buf.data, e.cur, e.buf.len));
                break;
            case 127: case 8:   /* backspace */
                if (paste_del(&e, true)) break;
                if (e.cur > 0) { size_t p = u8_prev(e.buf.data, e.cur); ed_delete_range(&e, p, e.cur); e.cur = p; }
                break;
            case K_DEL: if (paste_del(&e, false)) break; ed_delete_range(&e, e.cur, u8_next(e.buf.data, e.cur, e.buf.len)); break;
            case K_LEFT: case 2:
                if (k == K_LEFT && e.buf.len == 0 && term_agents_menu) { ed_hook_run(&e, term_agents_menu); break; }   /* ← on an empty line: the sub-agents */
                e.cur = u8_prev(e.buf.data, e.cur); break;
            case K_RIGHT: case 6: e.cur = u8_next(e.buf.data, e.cur, e.buf.len); break;
            case K_HOME: case 1: {
                size_t p = e.cur; while (p > 0 && e.buf.data[p-1] != '\n') p--; e.cur = p; break; }
            case 15: if (!paste_unfold(&e)) fold_all_key(); break;   /* Ctrl-O: the paste token at the caret, else every fold */
            case K_END: case K_CTRL_END: case 5: {
                size_t p = e.cur; while (p < e.buf.len && e.buf.data[p] != '\n') p++; e.cur = p; break; }
            case K_ALT_B: case K_CTRL_LEFT: e.cur = word_left(&e); break;
            case K_ALT_F: case K_CTRL_RIGHT: e.cur = word_right(&e); break;
            case 23: case K_ALT_BS: { size_t p = word_left(&e); ed_delete_range(&e, p, e.cur); e.cur = p; break; }  /* Ctrl-W */
            case 11: ed_delete_range(&e, e.cur, e.buf.len); break;   /* Ctrl-K */
            case 21: ed_delete_range(&e, 0, e.cur); e.cur = 0; break;   /* Ctrl-U */
            case 12: term_clear_screen(); e.prev_cursor_row = 0; ed_refresh(&e); break;   /* Ctrl-L */
            case 18: ed_hist_search(&e); recalled = true; break;            /* Ctrl-R */
            case K_SHIFT_TAB: g_cfg.mode = (g_cfg.mode + 1) % MODE_COUNT; break;
            case K_UP: case 16: {   /* history prev (only if single line or at first line) */
                if (memchr(e.buf.data, '\n', e.cur)) { /* move up a line */
                    size_t ls = e.cur; while (ls > 0 && e.buf.data[ls-1] != '\n') ls--;
                    size_t col = 0;
                    for (size_t q = ls; q < e.cur; q = u8_next(e.buf.data, q, e.cur)) col++;
                    size_t pls = ls - 1; while (pls > 0 && e.buf.data[pls-1] != '\n') pls--;
                    e.cur = u8_col_to(e.buf.data, pls, ls - 1, col);
                    break;
                }
                if (e.hist_idx > 0) {
                    if (e.hist_idx == g_hist_n) { free(e.hist_saved); e.hist_saved = xstrndup(e.buf.data, e.buf.len); }
                    e.hist_idx--; ed_set(&e, g_hist[e.hist_idx]);
                    recalled = true;
                }
                break; }
            case K_DOWN: case 14: {
                const char *nl = memchr(e.buf.data + e.cur, '\n', e.buf.len - e.cur);
                if (nl) {
                    size_t ls = e.cur; while (ls > 0 && e.buf.data[ls-1] != '\n') ls--;
                    size_t col = 0;
                    for (size_t q = ls; q < e.cur; q = u8_next(e.buf.data, q, e.cur)) col++;
                    size_t nls = (size_t)(nl - e.buf.data) + 1;
                    size_t nle = nls; while (nle < e.buf.len && e.buf.data[nle] != '\n') nle++;
                    e.cur = u8_col_to(e.buf.data, nls, nle, col);
                    break;
                }
                if (e.hist_idx < g_hist_n) {
                    e.hist_idx++;
                    if (e.hist_idx == g_hist_n) ed_set(&e, e.hist_saved ? e.hist_saved : "");
                    else ed_set(&e, g_hist[e.hist_idx]);
                    recalled = true;
                }
                break; }
            case K_PASTE_START: {
                /* read raw until ESC[201~, capped at 4 MiB so an unterminated paste cannot OOM */
                #define PASTE_READ_MAX (4u << 20)
                sbuf p; sb_init(&p);
                unsigned char tail[6] = {0}; size_t total = 0;
                for (;;) {
                    int c = read_byte_timeout(2000);
                    if (c < 0) break;
                    memmove(tail, tail + 1, 5); tail[5] = (unsigned char)c;
                    total++;
                    if (p.len < PASTE_READ_MAX) sb_putc(&p, (char)c);
                    if (total >= 6 && !memcmp(tail, "\x1b[201~", 6)) {
                        if (p.len >= 6 && total <= PASTE_READ_MAX) p.len -= 6;
                        else if (total > PASTE_READ_MAX && total - PASTE_READ_MAX < 6) {
                            size_t trim = 6 - (total - PASTE_READ_MAX);
                            p.len = p.len > trim ? p.len - trim : 0;
                        }
                        break;
                    }
                }
                /* CRLF and CR become LF; other control characters and DEL are dropped, tab stays (paste_clean) */
                size_t ql = 0; char *q = paste_clean(p.data ? p.data : "", p.len, &ql);
                if (ql) paste_insert(&e, q, ql);
                free(q); sb_free(&p);
                break; }
            case K_PGUP: case K_WHEEL_UP: {
                int page = view_rows() - 1;
                scroll_view(k == K_WHEEL_UP ? -WHEEL_ROWS : page > 1 ? -page : -1);
                e.prev_cursor_row = 0;
                break; }
            case K_ESC: case K_PASTE_END: case K_PGDN: break;
            default:
                if (k >= 32 && k < 256) {
                    char u[8]; int n = 1; u[0] = (char)k;
                    int need = u8_len((unsigned char)k);
                    while (n < need) { int c = read_byte_timeout(50); if (c < 0) break; u[n++] = (char)c; }
                    ed_insert(&e, u, (size_t)n);
                }
                break;
        }
        /* Suggestions follow what is typed, not what is recalled: the list coming up over a
         * history entry would take the ↑ that was meant to go on to the one before it. */
        if (recalled) e.sug_off = true;
        else if (strlen(before) != e.buf.len || memcmp(before, e.buf.data, e.buf.len)) e.sug_off = false;
        free(before);
        if (!done) { sug_update(&e); ed_refresh(&e); }
    }
    sug_clear();   /* (the refresh below gives its rows back to the conversation) */
    /* Leave the field empty again and put what was submitted into the conversation, where
     * the transcript continues — the field itself keeps no history of the turn. */
    if (e.in_field) {
        g_field_focus = false;
        g_field_text = ""; g_field_len = g_field_cur = 0; g_field_view = 0; g_field_prompt = NULL;
        sb_pause(true);
        printf("\x1b[%d;%dH", g_conv_row, g_conv_col);
        fflush(stdout);
        sb_pause(false);
        if (result) { char *b = term_user_band(prompt, result); fputs(b, stdout); free(b); }
        else printf("\n");
        term_status_refresh();
    } else {   /* drawn inline (a question inside a turn): finish where it stands */
        int width = term_width();
        int erow, ecol, crow, ccol;
        ed_pos(&e, e.buf.len, width, &erow, &ecol);
        ed_pos(&e, e.cur, width, &crow, &ccol);
        sb_pause(true);
        if (erow > crow) printf("\x1b[%dB", erow - crow);
        printf("\n\r\x1b[J");   /* next line, clear anything below (candidates, hints) */
        term_status_refresh();   /* "\x1b[J" wiped the bar */
        sb_pause(false);
        if (result) {   /* what stays on screen: the prompt and the submitted text, on the user's ground */
            char *b = term_user_band(prompt, result); sb_note(b); free(b);
        } else sb_note("\n");
    }
    fflush(stdout);
    free(e.hist_saved);
    sb_free(&e.buf);
    return result;
}

bool term_is_ready(void) { return g_ready; }

/* The notcurses screen: a line the user sent goes into the conversation on the user's ground, as the ANSI
 * editor's submitted line does (readline_impl). An empty line leaves nothing, as it does there. */
static void nc_echo_line(const char *prompt, const char *s) {
    if (!s || !*s) return;
    char *b = term_user_band(prompt, s);
    fputs(b, stdout); fflush(stdout);
    free(b);
}
/* Append s to o with the user's ground in place, and again after every reset in s (a reset clears the ground). */
static void band_put(sbuf *o, const char *s, const char *bg) {
    size_t rl = strlen(C_RESET);
    for (const char *q = s; *q; ) {
        if (!strncmp(q, C_RESET, rl)) { sb_puts(o, C_RESET); sb_puts(o, bg); q += rl; }
        else sb_putc(o, *q++);
    }
}
/* A line the user sent, as the conversation shows it: the lead (its own colours) and the text on the user's
 * ground and in the user's text colour, as theme roles (THEME_ROLE_*): padded to the width so the band is whole; a line
 * longer than the width wraps as it is. Lines after the first have no lead. malloc'd, every line ends in a newline. */
char *term_user_band(const char *lead, const char *text) {
    /* the ground and the text colour, re-applied after every reset (the lead's included). Where stdout is the hook the
     * bytes are mapped on the way out, or parsed by notcurses, so they are theme roles; without the hook they go to the
     * terminal as they are, and the theme's RGB is written. */
    char roles[64];
    bool shell = text && text[0] == '!';   /* a `!command` line: the same band, a little redder */
    if (g_sb_active) snprintf(roles, sizeof roles, "\x1b[%dm\x1b[%dm", shell ? THEME_ROLE_SHELL_BG : THEME_ROLE_USER_BG,
                              shell ? THEME_ROLE_SHELL_TEXT : THEME_ROLE_USER_TEXT);
    else snprintf(roles, sizeof roles, "%s%s", th_bg(shell ? g_theme->shell_bg : g_theme->user_bg),
                  th_fg(shell ? g_theme->shell_text : g_theme->user_text));
    char *bg = xstrdup(roles);
    int width = term_width();
    sbuf o; sb_init(&o);
    const char *p = text ? text : "";
    bool first = true;
    for (;;) {
        const char *nl = strchr(p, '\n');
        size_t raw_len = nl ? (size_t)(nl - p) : strlen(p);
        sbuf clean; sb_init(&clean);
        term_sanitize_str(&clean, p, raw_len, false, true);
        const char *line = clean.data ? clean.data : "";
        int used = nc_text_width(line);
        sb_puts(&o, bg);
        if (first && lead) { band_put(&o, lead, bg); used += nc_text_width(lead); }
        sb_puts(&o, line);
        for (int pad = width - used; pad > 0; pad--) sb_putc(&o, ' ');
        sb_puts(&o, C_RESET "\n");
        sb_free(&clean);
        if (!nl) break;
        p = nl + 1; first = false;
    }
    free(bg);
    char *r = xstrndup(o.data, o.len);
    sb_free(&o);
    return r;
}
char *term_readline(const char *prompt) {
    term_hint_clear();   /* the placeholder is for this prompt only: the idle work of this one sets it again */
    g_ready = true; term_status_refresh();
    term_title_set(1);   /* 🟢 ready */
    g_tick_live = g_tick_fn != NULL; g_tick_next = mono_ms() + TICK_MS;
    if (g_ui_nc) nc_leave_browse(); else ta_end_browse();   /* the turn is over: the message being written is back in the field */
    char *s = g_ui_nc ? nc_readline(prompt, true) : readline_impl(prompt, true);
    if (g_ui_nc) nc_echo_line(prompt, s);   /* the notcurses field does not print what was sent; the ANSI editor does */
    if (g_tick_live && g_tick_fn) g_tick_fn(true);   /* the block settles on its last frame */
    /* the first task ends the banner's animation for good: a slash command or a shell line is not work */
    if (s && *s && *s != '/' && *s != '!' && !g_tick_done) { g_tick_fn = NULL; g_tick_done = true; }
    /* the modal is closed by any line that is sent: a reply, or a command's output, must not land under it */
    if (s && *s && term_banner_open()) term_banner_hide();
    g_tick_live = false;
    g_ready = false; term_status_refresh();
    if (s) term_title_set(2);   /* 🟠 working (the next prompt says ready again) */
    return s;
}
static char *term_ask_line(const char *prompt) {
    int before = g_title_state;
    if (before) term_title_set(3);   /* 🟡 a question waits for the user */
    char *r;
    if (g_ui_nc) { r = nc_readline(prompt, false); nc_echo_line(prompt, r); }
    else { park_hold(); r = readline_impl(prompt, false); park_free(); }
    if (before) term_title_set(before);
    return r;
}

/* ---------- confirmation menu ---------- */
static int confirm_impl(const char *question, const char *always_label, const char *project_label, char **reason);
int term_confirm(const char *question, const char *always_label, const char *project_label, char **reason) {
    int before = g_title_state;
    if (before) term_title_set(3);   /* 🟡 waiting for the user */
    int r;
    if (g_ui_nc) r = nc_confirm(question, always_label, project_label, reason);
    else { park_hold(); r = confirm_impl(question, always_label, project_label, reason); park_free(); }
    if (before) term_title_set(before);
    return r;
}
static int confirm_impl(const char *question, const char *always_label, const char *project_label, char **reason) {
    if (reason) *reason = NULL;
    term_raw(true);
    ta_stash stash = ta_take();
    const char *labels[4], *keys[4]; int no_i = 0;
    int nopt = term_confirm_opts(always_label, project_label, labels, keys, &no_i);
    int sel = 0, drawn = 0, choice = -1;
    sbuf qclean; sb_init(&qclean);
    term_sanitize_str(&qclean, question ? question : "", question ? strlen(question) : 0, false, false);
    const char *qtext = qclean.data ? qclean.data : "";
    /* on the full-screen ANSI screen the question is held in rows under the input field (the band); anywhere else it is
     * printed where the output stands and drawn again over itself */
    bool band = band_room() >= nopt + 2;   /* the question, the options and the keys */
    view_leave();     /* a question is asked on the live screen */
    sb_pause(true);   /* the menu is transient; only its collapsed final line is conversation content */
    for (;;) {
        if (layout_sync() && !band) drawn = 0;   /* repainted: the cursor is back where the menu starts */
        int width = term_width();
        sbuf o; sb_init(&o);
        if (!band) {
            if (drawn) sb_printf(&o, "\x1b[%dA", drawn);
            sb_puts(&o, "\r\x1b[J");
        }
        int lines = 0;
        sb_printf(&o, "  " C_YELLOW C_BOLD "%s" C_RESET "\n", qtext); lines++;
        for (int i = 0; i < nopt; i++) {
            sbuf lclean, line; sb_init(&lclean); sb_init(&line);
            term_sanitize_str(&lclean, labels[i], strlen(labels[i]), false, false);
            sb_printf(&line, "%d. %s", i + 1, lclean.data ? lclean.data : "");
            int room = width - 4 - 5 - 1;   /* "  ❯ " prefix, "  (x)" suffix, never touch the last column */
            if (room < 8) room = 8;
            if (i == sel) sb_puts(&o, "  " C_ORANGE "❯ " C_BOLD);
            else          sb_puts(&o, "    ");
            put_clipped(&o, line.data ? line.data : "", room, false);
            sb_printf(&o, C_RESET C_DIM "  (%s)" C_RESET "\n", keys[i]);
            sb_free(&line); sb_free(&lclean);
            lines++;
        }
        sb_puts(&o, "  " C_GRAY);
        if (nopt == 4)
            sb_puts(&o, width >= 72 ? "↑/↓ or j/k move · enter select · 1-4 / y / a / p / n · esc = no"
                      : width >= 44 ? "↑/↓ · enter · 1-4 / y / a / p / n · esc = no" : "↑/↓ enter y/a/p/n esc");
        else
            sb_puts(&o, width >= 72 ? "↑/↓ or j/k move · enter select · 1-3 / y / a / n · esc = no"
                      : width >= 44 ? "↑/↓ · enter · 1-3 / y / a / n · esc = no" : "↑/↓ enter y/a/n esc");
        sb_puts(&o, C_RESET);
        if (band) {
            sb_putc(&o, '\n');
            band_set(o.data);
            term_status_refresh();   /* sizes the band, re-cuts the region and draws it */
        } else {
            drawn = lines;   /* cursor sits on the hint line, `lines` rows below the question */
            chrome_append(&o);
            fwrite(o.data, 1, o.len, stdout); fflush(stdout);
        }
        sb_free(&o);

        int k = read_key();
        if (k == K_CLOSE_X) k = K_ESC;   /* the button is the Esc: no */
        if (k == -2) continue;                                   /* resize: redraw */
        if (k == -1 || k == 3) { choice = -1; break; }             /* EOF / Ctrl-C */
        if (k == K_ESC) { choice = no_i; break; }
        if (k == '\r' || k == '\n') { choice = sel; break; }
        if (k == '1' || k == 'y' || k == 'Y') { choice = 0; break; }
        if (k == '2' || k == 'a' || k == 'A') { choice = 1; break; }
        if (nopt == 4 && (k == '3' || k == 'p' || k == 'P')) { choice = 2; break; }
        if (k == '0' + nopt || k == 'n' || k == 'N') { choice = no_i; break; }
        if (k == K_UP || k == 'k' || k == 16) { if (sel > 0) sel--; continue; }
        if (k == K_DOWN || k == 'j' || k == 14) { if (sel < nopt - 1) sel++; continue; }
        if (k == '\t') { sel = (sel + 1) % nopt; continue; }
        if (k == K_HOME) { sel = 0; continue; }
        if (k == K_END || k == K_CTRL_END) { sel = no_i; continue; }
        /* anything else: ignore, keep the menu up */
    }
    /* collapse the menu into a single line */
    if (band) { band_clear(); term_status_refresh(); }   /* the rows go back to the conversation */
    else {
        if (drawn) printf("\x1b[%dA", drawn);
        printf("\r\x1b[J");
    }
    sb_pause(false);
    if (!term_confirm_quiet) printf("  " C_YELLOW "%s" C_RESET "  %s\n", qtext,
           choice == 0 ? C_GREEN "yes" C_RESET : choice == 1 ? C_GREEN "yes, always this session" C_RESET
           : (nopt == 4 && choice == 2) ? C_GREEN "yes, always in this project" C_RESET : C_RED "no" C_RESET);
    sb_free(&qclean);
    term_status_refresh();
    fflush(stdout);
    int rc = choice == 0 ? 1 : choice == 1 ? 2 : (nopt == 4 && choice == 2) ? 3 : 0;
    if (rc == 0 && reason && choice == no_i) {   /* (Ctrl-C / EOF skip the reason prompt) */
        char *r = term_ask_line(C_DIM "  tell the model why / what to do instead (enter to skip): " C_RESET);
        if (r && *r) *reason = r; else free(r);
    }
    ta_restore(stash);
    return rc;
}

/* ---------- markdown streaming printer ---------- */
void md_init(md_state *m) { memset(m, 0, sizeof *m); m->at_line_start = true; sb_init(&m->word); }

/* a code line of a fence is printed when it ends, highlighted by the fence's language */
/* ---------- word wrap of the prose ----------
 * On a full screen the prose breaks at word boundaries, not where the terminal would break a row (in the
 * middle of a word). The word being collected is held until its end (a space, a newline, or any escape
 * the printer writes), then printed; a word that does not fit on the rest of the line starts a new one. Off
 * a full screen (a pipe, -p) the text is printed as it comes. */
static int md_width(void) { return g_fs || g_ui_nc ? (term_width() > 2 ? term_width() - 1 : 0) : 0; }
static void md_word_flush(md_state *m) {
    if (!m->word.len) return;
    int ww = vis_width(m->word.data), width = md_width();
    if (width && m->col > 0 && m->col + ww > width) { fputc('\n', stdout); m->col = 0; }
    fwrite(m->word.data, 1, m->word.len, stdout);
    m->col += ww;
    sb_clear(&m->word);
}
static void md_prose(md_state *m, char c) {
    if (!md_width()) { fputc(c, stdout); return; }
    if (c == ' ' || c == '\t') {
        md_word_flush(m);
        if (m->col > 0) { fputc(' ', stdout); m->col++; }
        return;
    }
    if (c == '\n') { md_word_flush(m); fputc('\n', stdout); m->col = 0; return; }
    sb_putc(&m->word, c);
}
static void md_fputs(md_state *m, const char *s) { md_word_flush(m); fputs(s, stdout); }
/* The colour of code in a reply: the theme's own (a role, so a switch recolours it and both screens draw it the same) where
 * the conversation is kept and mapped; the terminal's cyan where it is not (a pipe, -p), which has no theme to say. */
static const char *md_code_sgr(void) { return g_sb_active ? "\x1b[1005m" : C_CYAN; }
static void md_code_line(md_state *m) {
    md_word_flush(m);   /* the word before it goes out first */
    sbuf out; sb_init(&out);
    highlight_line(m->lang, m->line.data ? m->line.data : "", &out, md_code_sgr());
    fputs(out.data ? out.data : "", stdout);
    sb_free(&out);
    sb_clear(&m->line);
}

static void md_flush_ticks(md_state *m) {
    int t = m->pending_ticks;
    m->pending_ticks = 0;
    if (t == 0) return;
    md_word_flush(m);   /* the word before the marker goes out first */
    if (t >= 3 && m->at_line_start) {
        m->in_fence = !m->in_fence;
        fputs(m->in_fence ? C_GRAY "```" : "```" C_RESET, stdout);
        if (m->in_fence) {   /* the info string follows: it names the language */
            fputs(C_RESET, stdout); fputs(md_code_sgr(), stdout);
            m->in_info = true; sb_clear(&m->info); sb_clear(&m->line); m->lang[0] = 0;
        } else { m->in_info = false; }
        for (int i = 3; i < t; i++) fputc('`', stdout);
        return;
    }
    if (m->in_fence && !m->in_info) { for (int i = 0; i < t; i++) sb_putc(&m->line, '`'); return; }
    if (m->in_fence) { for (int i = 0; i < t; i++) fputc('`', stdout); return; }
    if (t == 1) {
        m->in_code = !m->in_code;
        if (m->in_code) { fputs(md_code_sgr(), stdout); fputc('`', stdout); } else fputs("`" C_RESET, stdout);
        if (!m->in_code && m->in_bold) fputs(C_BOLD, stdout);
        return;
    }
    for (int i = 0; i < t; i++) fputc('`', stdout);
}

static void md_flush_star(md_state *m) {
    if (!m->pending_star) return;
    md_word_flush(m);   /* the word before the marker goes out first */
    fputc('*', stdout); m->pending_star = false;
}

void md_feed(md_state *m, const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char uc = (unsigned char)s[i];
        char c = (char)uc;
        if (m->u8_rem > 0) {
            if ((uc & 0xC0) == 0x80) {
                m->u8_rem--;
                if (m->c1_lead) {
                    m->c1_lead = false;
                    if (uc <= 0x9f) continue;   /* drop UTF-8 C1 controls U+0080..U+009F */
                    if (m->in_fence && m->in_info) { md_prose(m, (char)0xc2); sb_putc(&m->info, (char)0xc2); }
                    else if (m->in_fence) sb_putc(&m->line, (char)0xc2);
                    else md_prose(m, (char)0xc2);
                }
            } else {
                m->u8_rem = 0; m->c1_lead = false;   /* truncated sequence: handle uc fresh */
                goto fresh_byte;
            }
        } else {
        fresh_byte:
            if (uc == 0xc2) {
                md_flush_star(m);
                if (m->pending_ticks) { md_flush_ticks(m); m->at_line_start = false; }
                m->c1_lead = true; m->u8_rem = 1; continue;
            }
            if (uc >= 0x80 && uc <= 0x9f) continue;   /* drop raw C1 controls */
            if (uc >= 0xc0 && uc <= 0xf7) m->u8_rem = (int)u8_char_len(uc) - 1;
        }
        if ((uc < 32 && c != '\n' && c != '\t') || uc == 127) continue;   /* no escapes from model text */
        if (c == '`') { md_flush_star(m); m->pending_ticks++; continue; }
        if (m->pending_ticks) { md_flush_ticks(m); m->at_line_start = false; }
        if (m->in_fence && m->in_info) {   /* the info string: printed as it comes, and kept for the language */
            md_prose(m, c);
            if (c != '\n') { sb_putc(&m->info, c); continue; }
            m->in_info = false;
            char *w = m->info.data ? m->info.data : "";
            while (*w == ' ' || *w == '\t') w++;
            size_t k = strcspn(w, " \t");
            if (k >= sizeof m->lang) k = sizeof m->lang - 1;
            for (size_t j = 0; j < k; j++) m->lang[j] = (char)tolower((unsigned char)w[j]);
            m->lang[k] = 0;
            m->at_line_start = true;
            md_fputs(m, md_code_sgr());
            continue;
        }
        if (m->in_fence) {   /* the code: a line is printed when it ends, highlighted */
            if (c == '\n') { md_code_line(m); md_word_flush(m); fputc('\n', stdout); m->col = 0; m->at_line_start = true; md_fputs(m, md_code_sgr()); }
            else { sb_putc(&m->line, c); m->at_line_start = false; }
            continue;
        }
        if (!m->in_fence && !m->in_code) {
            if (c == '*') {
                if (m->pending_star) { m->pending_star = false; m->in_bold = !m->in_bold; md_fputs(m, m->in_bold ? C_BOLD : C_RESET); continue; }
                m->pending_star = true; continue;
            }
            md_flush_star(m);
            if (m->at_line_start && c == '#') { md_fputs(m, C_BOLD); m->in_bold = true; }
        }
        md_prose(m, c);
        if (c == '\n') {
            m->at_line_start = true;
            if (m->in_bold && !m->in_fence) { m->in_bold = false; md_fputs(m, C_RESET); if (m->in_code) md_fputs(m, md_code_sgr()); }
            if (m->in_fence) md_fputs(m, md_code_sgr());
        } else if (c != ' ' && c != '\t') m->at_line_start = false;
    }
    fflush(stdout);
}

void md_finish(md_state *m) {
    md_word_flush(m);
    md_flush_star(m);
    if (m->pending_ticks) md_flush_ticks(m);
    if (m->in_fence && m->line.len) md_code_line(m);   /* a last line that never ended */
    fputs(C_RESET, stdout);
    m->in_fence = m->in_code = m->in_bold = m->in_info = false;
    m->u8_rem = 0; m->c1_lead = false;
    sb_free(&m->line); sb_free(&m->info); sb_free(&m->word);   /* (the word was flushed above) */
    fflush(stdout);
}

/* A menu's text wrapped at word boundaries to width cells (counted in code points, as the menus count): the byte
 * range of each line goes into ln (at most cap). Returns the number of lines, at least 1. A word longer than a
 * line is cut. Plain text: no escapes. */
static int menu_wrap(const char *s, int width, size_t (*ln)[2], int cap) {
    size_t len = strlen(s), st = 0; int n = 0;
    if (width < 1) width = 1;
    for (;;) {
        while (st < len && s[st] == ' ') st++;
        if (st >= len) break;
        size_t end = st; int w = 0;
        while (end < len && w < width) { end = u8_next(s, end, len); w++; }
        size_t line_end = end, next = end;
        if (end < len && s[end] != ' ') {   /* a break inside the line: after its last space, when it has one */
            size_t k = end;
            while (k > st && s[k - 1] != ' ') k--;
            if (k > st) { line_end = k - 1; next = k; }
        }
        while (line_end > st && s[line_end - 1] == ' ') line_end--;
        if (n < cap) { ln[n][0] = st; ln[n][1] = line_end - st; }
        n++;
        st = next;
    }
    if (n == 0) { if (cap > 0) { ln[0][0] = 0; ln[0][1] = 0; } return 1; }
    return n;
}
#define MENU_DESC_INDENT 3   /* a block item's description rows start this far in from its title */
#define MENU_MODAL_ROWS 18   /* the most rows a modal picker's list takes */
#define MENU_LABEL_MAX 44    /* the widest label column of a one-line picker */

/* s cut to `width` cells into r, the cut ended by … */
static void cells_cut(sbuf *r, const char *s, int width) {
    if (vis_width(s) <= width) { sb_puts(r, s); return; }
    sb_append(r, s, vis_offset(s, strlen(s), width > 1 ? width - 1 : 0));
    sb_puts(r, "…");
}
/* The label column of a one-line picker: the widest label, at most MENU_LABEL_MAX and half the row. */
int menu_label_width(const char **items, int n, int room) {
    int lmax = 0;
    for (int i = 0; i < n; i++) { int lw = vis_width(items[i]); if (lw > lmax) lmax = lw; }
    if (lmax > MENU_LABEL_MAX) lmax = MENU_LABEL_MAX;
    if (lmax > room / 2) lmax = room / 2;
    return lmax < 1 ? 1 : lmax;
}
/* One menu item as rows, width cells wide. A one-line item (block false, with a description) puts its label in namew
 * cells and the description beside it, the rest wrapping under it; kind 0 marks a row with the label. A block item
 * (block true) is its label, then its description indented under it: kind 0 is a title row, kind MENU_DESC_INDENT a
 * description row. An item without a description is its label, wrapped to width. The rows go into rows[] and kind[]
 * (sbufs; the caller frees them) up to cap, when they are not NULL. Returns the number of rows, at least 1. */
int menu_item_rows(const char *label, const char *desc, int width, int namew, bool block, sbuf *rows, int *kind, int cap) {
    bool has = desc && *desc;
    size_t lr[MENU_LINES_MAX][2], dr[MENU_LINES_MAX][2];
    if (!has || block) {
        int nl = menu_wrap(label, width, lr, MENU_LINES_MAX), nd = 0;
        if (has) { int dw = width - MENU_DESC_INDENT; nd = menu_wrap(desc, dw < 8 ? 8 : dw, dr, MENU_LINES_MAX); }
        int n = nl + nd;
        for (int r = 0; rows && kind && r < n && r < cap; r++) {
            sb_init(&rows[r]); sb_append(&rows[r], "", 0);
            if (r < nl) { kind[r] = 0; sb_append(&rows[r], label + lr[r][0], lr[r][1]); }
            else { kind[r] = MENU_DESC_INDENT; sb_append(&rows[r], desc + dr[r - nl][0], dr[r - nl][1]); }
        }
        return n;
    }
    int nw = namew < 1 ? 1 : namew;
    if (nw > width - 9) nw = width - 9 < 1 ? 1 : width - 9;
    int dw = width - nw - 1; if (dw < 4) dw = 4;
    int nl = menu_wrap(label, nw, lr, MENU_LINES_MAX), nd = menu_wrap(desc, dw, dr, MENU_LINES_MAX);
    int n = nl > nd ? nl : nd;
    for (int r = 0; rows && kind && r < n && r < cap; r++) {
        sb_init(&rows[r]); sb_append(&rows[r], "", 0);
        int lw = 0;
        if (r < nl) { sb_append(&rows[r], label + lr[r][0], lr[r][1]); lw = vis_width_n(label + lr[r][0], lr[r][1]); }
        kind[r] = r < nl ? 0 : nw + 1;
        if (r < nd) {   /* the label column is padded so the description starts in its column */
            for (; lw < nw; lw++) sb_putc(&rows[r], ' ');
            sb_putc(&rows[r], ' ');
            sb_append(&rows[r], desc + dr[r][0], dr[r][1]);
        }
    }
    return n;
}
/* A blank row goes between items a and b when either has a description (block pickers only). */
bool menu_item_sep(const char **descs, int a, int b) {
    return descs && ((descs[a] && *descs[a]) || (descs[b] && *descs[b]));
}

static int select_impl(const char *title, const char **items, const char **descs, int n, int current, int mark, bool block);
int term_select(const char *title, const char **items, const char **descs, int n, int current) {
    if (g_ui_nc) return nc_select(title, items, descs, n, current, false);
    park_hold(); int r = select_impl(title, items, descs, n, current, current, false); park_free();
    return r;
}
/* The picker whose items are blocks: the title, then the description under it, a blank row between items that have
 * one, and no current marker (the start is the selection only). The options block uses it. */
int term_select_block(const char *title, const char **items, const char **descs, int n, int start) {
    if (g_ui_nc) return nc_select(title, items, descs, n, start, true);
    park_hold(); int r = select_impl(title, items, descs, n, start, -1, true); park_free();
    return r;
}

/* The picker. mark is the item that gets the current marker (-1: none); block is the layout (see menu_item_rows). */
static int select_impl(const char *title, const char **items, const char **descs, int n, int current, int mark, bool block) {
    if (n <= 0) return -1;
    term_raw(true);
    int sel = current >= 0 && current < n ? current : 0;
    char filter[128] = {0}; int flen = 0;
    int *vis = xmalloc(sizeof(int) * (size_t)n); int nvis = 0;
    int *ih = xmalloc(sizeof(int) * (size_t)n);   /* the rows each visible item takes at this width, its separator too */
    int drawn = 0;            /* lines drawn last time */
    int max_show = 12;        /* the list's budget, in rows */
    int top = 0;              /* the first item shown */
    int page = 1;             /* what PgUp/PgDn move by: the items the last paint showed */
    int result = -1;
    /* on the full-screen ANSI screen the menu is held in rows under the input field (the band), so it does not depend on
     * counting the lines it drew. Anything else (a pipe, a terminal too short for the band) keeps the menu inline. */
    bool modal = !g_ov_text && band_room() >= 5;
    static const char HINT[] = "type to filter · ↑/↓ move · enter · esc cancel";   /* 44 cells: fits a 60-column window */
    /* the band keeps one height while the menu changes under the filter: it has max_show rows whatever the filter leaves.
     * Its width and rows are worked out on every pass, so a resize sizes it too. */
    int bodyw = 0;
    view_leave();     /* a menu is drawn on the live screen */
    sb_pause(true);   /* transient: not conversation content */
    for (;;) {
        int lead = 2 + (mark >= 0 ? 2 : 0);   /* the columns before an item's text: the selection, and the current marker */
        if (modal) {
            layout_sync();
            bodyw = (g_fs_cols > 0 ? g_fs_cols : term_width()) - 3;   /* the whole width: nothing is boxed */
            if (bodyw < 20) bodyw = 20;
            int avail = band_room() - 4;   /* the rows it may have, less the title, the filter, the count and the hint */
            max_show = avail < 1 ? 1 : avail > MENU_MODAL_ROWS ? MENU_MODAL_ROWS : avail;
        }
        int w = term_width();
        int room = (modal ? bodyw : w - 2) - lead;   /* the text of a row, after its marker columns */
        if (room < 8) room = 8;
        int namew = menu_label_width(items, n, room);
        if (modal) {   /* the band is no taller than its items need, whatever the filter leaves */
            int all = 0;
            for (int i = 0; i < n; i++)
                all += menu_item_rows(items[i], descs ? descs[i] : NULL, room, namew, block, NULL, NULL, 0) + (block && i > 0 && menu_item_sep(descs, i - 1, i));
            if (max_show > all) max_show = all;
        }
        /* filter */
        nvis = 0;
        for (int i = 0; i < n; i++) if (!flen || strcasestr(items[i], filter)) vis[nvis++] = i;
        /* keep sel valid within visible list */
        int selpos = -1;
        for (int i = 0; i < nvis; i++) if (vis[i] == sel) selpos = i;
        if (selpos < 0) { selpos = 0; sel = nvis ? vis[0] : -1; }
        for (int i = 0; i < nvis; i++)
            ih[i] = menu_item_rows(items[vis[i]], descs ? descs[vis[i]] : NULL, room, namew, block, NULL, NULL, 0)
                  + (block && i > 0 && menu_item_sep(descs, vis[i - 1], vis[i]));
        /* the window: from top on, the items whose rows fit the budget; the selected one is always in it */
        if (nvis) {
            if (selpos < top) top = selpos;
            for (;;) {
                int used = 0;
                for (int i = top; i <= selpos; i++) used += ih[i];
                if (used <= max_show || top >= selpos) break;
                top++;
            }
        } else top = 0;
        /* draw */
        if (!modal && layout_sync()) drawn = 0;   /* repainted: the cursor is back where the menu starts */
        sbuf o; sb_init(&o);
        if (!modal) {
            if (drawn) sb_printf(&o, "\x1b[%dA", drawn);
            sb_puts(&o, "\r\x1b[J");
        }
        int lines = 0;
        int mw = (g_fs_cols > 0 ? g_fs_cols : w) - 3;   /* a menu's lines fit the width it is drawn in */
        /* one row, whatever the width: a title that wraps is still counted as one */
        sbuf tclean; sb_init(&tclean);
        term_sanitize_str(&tclean, title ? title : "", title ? strlen(title) : 0, false, false);
        const char *ctitle = tclean.data ? tclean.data : "";
        int tw = vis_width(ctitle);
        if (modal) { sbuf t; sb_init(&t); cells_cut(&t, ctitle, mw); sb_printf(&o, C_BOLD "%s" C_RESET "\n", t.data ? t.data : ""); sb_free(&t); }
        else if (tw > w - 1) sb_printf(&o, C_BOLD "%.*s…" C_RESET "\n", (int)vis_offset(ctitle, tclean.len, w > 2 ? w - 2 : 0), ctitle);
        else if (tw + 2 + vis_width(HINT) > w - 1) sb_printf(&o, C_BOLD "%s" C_RESET "\n", ctitle);
        else sb_printf(&o, C_BOLD "%s" C_RESET "  " C_DIM "%s" C_RESET "\n", ctitle, HINT);
        sb_free(&tclean);
        lines++;
        sb_printf(&o, "  " C_DIM "filter:" C_RESET " %s" C_DIM "▏" C_RESET "\n", filter); lines++;
        int rows = 0, shown = 0;   /* the list's rows drawn, and the items they are of */
        for (int i = top; i < nvis; i++) {
            if (rows > 0 && rows + ih[i] > max_show) break;   /* the next item's rows do not fit: the next paint shows it */
            int idx = vis[i];
            bool is_sel = i == selpos;
            if (block && i > top && menu_item_sep(descs, vis[i - 1], idx)) { sb_puts(&o, "\n"); rows++; lines++; }
            sbuf rw[MENU_LINES_MAX]; int kind[MENU_LINES_MAX];
            int nr = menu_item_rows(items[idx], descs ? descs[idx] : NULL, room, namew, block, rw, kind, MENU_LINES_MAX);
            int nk = nr < MENU_LINES_MAX ? nr : MENU_LINES_MAX;
            for (int r = 0; r < nk && rows < max_show; r++) {
                sbuf rclean; sb_init(&rclean);
                term_sanitize_str(&rclean, rw[r].data ? rw[r].data : "", rw[r].len, false, true);
                if (kind[r] == 0) {   /* a title: the selection marker on its first row, the title in bold while selected */
                    sb_puts(&o, is_sel && r == 0 ? C_ORANGE "❯" C_RESET " " : "  ");
                    if (mark >= 0) sb_puts(&o, r == 0 && idx == mark ? "* " : "  ");
                    sb_printf(&o, "%s%s" C_RESET "\n", is_sel ? C_BOLD : "", rclean.data ? rclean.data : "");
                } else sb_printf(&o, "%*s" C_DIM "%s" C_RESET "\n", lead + kind[r], "", rclean.data ? rclean.data : "");
                sb_free(&rclean);
                rows++; lines++;
            }
            for (int r = 0; r < nk; r++) sb_free(&rw[r]);
            shown++;
        }
        if (nvis == 0) { sb_puts(&o, C_DIM "  (no matches)" C_RESET "\n"); lines++; rows++; shown++; }
        if (modal) {   /* the same rows whatever the filter leaves; then the count (blank when all are shown); then the hint */
            for (; rows < max_show; rows++) sb_puts(&o, "\n");
            if (shown < nvis) sb_printf(&o, C_DIM "  … %d of %d shown" C_RESET "\n", shown, nvis); else sb_puts(&o, "\n");
            sbuf h; sb_init(&h); cells_cut(&h, HINT, mw);
            sb_printf(&o, C_DIM "%s" C_RESET "\n", h.data ? h.data : ""); sb_free(&h);
            band_set(o.data);
            term_status_refresh();   /* sizes the band, re-cuts the region and draws it */
        } else {
            if (shown < nvis) { sb_printf(&o, C_DIM "  … %d of %d shown" C_RESET "\n", shown, nvis); lines++; }
            drawn = lines;
            chrome_append(&o); fwrite(o.data, 1, o.len, stdout); fflush(stdout);
        }
        page = shown > 0 ? shown : 1;
        sb_free(&o);

        int k = read_key();
        if (k == K_CLOSE_X) k = K_ESC;   /* the button is the Esc: cancel */
        if (k == -2) continue;
        if (k == -1 || k == K_ESC || k == 3) { result = -1; break; }
        if (k == '\r') { result = sel; break; }
        if (k == K_UP || k == 16) { if (selpos > 0) sel = vis[selpos - 1]; continue; }
        if (k == K_DOWN || k == 14) { if (selpos + 1 < nvis) sel = vis[selpos + 1]; continue; }
        if (k == K_PGUP) { selpos -= page; if (selpos < 0) selpos = 0; if (nvis) sel = vis[selpos]; continue; }
        if (k == K_PGDN) { selpos += page; if (selpos >= nvis) selpos = nvis - 1; if (nvis) sel = vis[selpos]; continue; }
        if (k == K_HOME) { if (nvis) sel = vis[0]; continue; }
        if (k == K_END || k == K_CTRL_END) { if (nvis) sel = vis[nvis - 1]; continue; }
        if (k == 127 || k == 8) { if (flen) filter[--flen] = 0; continue; }
        if (k == 21) { flen = 0; filter[0] = 0; continue; }
        if (k >= 32 && k < 127 && flen < (int)sizeof filter - 1) { filter[flen++] = (char)k; filter[flen] = 0; continue; }
    }
    /* clear menu */
    if (modal) band_clear();   /* the rows go back to the conversation: the refresh below re-cuts the region */
    else { if (drawn) printf("\x1b[%dA", drawn); printf("\r\x1b[J"); }
    term_status_refresh();
    fflush(stdout);
    sb_pause(false);
    free(vis); free(ih);
    return result;
}

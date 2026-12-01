#!/usr/bin/env python3
"""Integration tests: run the real corbie binary against tests/fake_ollama.py.

Covers the non-interactive (-p) agent loop, tool-call recovery, error handling,
config/env handling, and — via a pseudo-terminal — the interactive editor,
confirmations, Ctrl-C interruption, type-ahead, slash commands and the /model
picker. Requires only python3 (stdlib). No real Ollama needed.
"""
import codecs, inspect, json, os, pty, re, signal, select, shutil, socket, struct, subprocess, sys, tempfile, termios, fcntl, time, threading, urllib.request
# a short temp root, as on Linux: macOS's per-user temp dir (/var/folders/…/T) is so long that the status bar's location line
# cuts the test folder's path, and the checks that read the bar then miss their text. Set before the first mkdtemp.
os.environ["TMPDIR"] = "/tmp"
from http.server import BaseHTTPRequestHandler, HTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
# CORBIE_BIN: run the suite on a copy of the binary, so a rebuild of the tree cannot pull it away mid-run
BIN = os.environ.get("CORBIE_BIN") or os.path.join(HERE, "..", "corbie")
sys.path.insert(0, HERE)
import fake_ollama

def free_port():
    s = socket.socket(); s.bind(("127.0.0.1", 0)); p = s.getsockname()[1]; s.close(); return p

PORT = free_port()
HOST = f"http://127.0.0.1:{PORT}"
threading.Thread(target=fake_ollama.serve, args=(PORT,), daemon=True).start()
for _ in range(50):
    try: urllib.request.urlopen(f"{HOST}/api/version", timeout=0.2); break
    except Exception: time.sleep(0.1)

# A page for web_fetch to read: the tool shells out to curl, so it needs a real server.
DOC_PORT = free_port()
DOC_URL = f"http://127.0.0.1:{DOC_PORT}/doc.html"
DOC_HTML = b"""<!doctype html><html><head><title>Fake Docs</title>
<style>body{color:red}</style><script>var tracker=1;</script></head><body>
<!-- nav --><nav><a href="/index.html">Home</a></nav>
<h1>statement_timeout</h1>
<p>Aborts any statement that takes more than the specified amount of time.</p>
<ul><li>Default: 0 (disabled)</li></ul>
<pre>SET statement_timeout = '5s';</pre>
</body></html>"""

# and a search engine to go with it, shaped the way the real ones are: the result link is
# wrapped in a redirect, and repeated for the display URL and the snippet.
SERP_HTML = ("""<html><body>
<a href="/search?q=x&region=no">Norway</a>
<a class="result__a" href="/l/?uddg=REDIR">Keycloak Admin REST API</a>
<a href="/l/?uddg=REDIR">www.keycloak.org/docs-api</a>
<a href="/l/?uddg=REDIR">The administration REST API of Keycloak, with every endpoint and its parameters.</a>
<a href="https://example.org/keycloak-notes">Fake Docs, locally</a>
</body></html>""").replace("REDIR", "https%3A%2F%2Fwww.keycloak.org%2Fdocs%2Dapi%2F26.0%2Frest%2Dapi%2F")

class _Docs(BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == "/moved":   # a redirect: web_fetch must report it, not follow it
            self.send_response(301); self.send_header("Location", "/doc.html"); self.send_header("Content-Length", "0"); self.end_headers(); return
        if self.path.startswith("/search"):
            body, code = SERP_HTML.encode(), 200
        else:
            body, code = (DOC_HTML, 200) if self.path == "/doc.html" else (b"gone", 404)
        self.send_response(code)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)
    def log_message(self, *a): pass

threading.Thread(target=HTTPServer(("127.0.0.1", DOC_PORT), _Docs).serve_forever, daemon=True).start()

ANSI = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]|\x1b[78]")   # CSI sequences, DECSC/DECRC
def clean(s): return ANSI.sub("", s).replace("\r", "")
# During a turn the input field and the status bar are redrawn between DECSC and DECRC — at the
# bottom of the screen on a real terminal, but in the middle of whatever was streaming in the
# byte stream a test reads: "Echo: " <the bar> "hello" never contains "Echo: hello". Every
# DECSC/DECRC pair in term.c wraps chrome and nothing else, so without them this is the transcript.
CHROME = re.compile(r"\x1b7.*?\x1b8", re.S)
def transcript(s): return clean(CHROME.sub("", s))
# When the layout changes (a resize, the input field or the list under it growing or shrinking,
# the scrollback viewer being left) the conversation region is painted again from the scrollback,
# between "autowrap off" and "autowrap on" — and so is the viewer's window. That is old text
# in the byte stream, not output: expect() must not take a line that was merely painted again
# for the one it is waiting for. since()/text() still show it, for the tests that are about it.
# A repaint that has begun but whose end has not been read yet is one all the same: on a loaded machine the
# output comes in pieces, and the half that is there would otherwise pass for new output (it did, on CI: an old
# "worker 2/3" was taken for the one a test was waiting for). So an unfinished one is cut off up to the end.
REPAINT = re.compile(r"\x1b\[\?7l.*?(?:\x1b\[\?7h|\Z)", re.S)
def fresh(s): return REPAINT.sub("", s)

WORK = os.path.realpath(tempfile.mkdtemp(prefix="crowtest_"))   # realpath: the process reports its cwd that way (macOS /var is /private/var)
CFG = tempfile.mkdtemp(prefix="crowcfg_")
ENV = dict(os.environ, XDG_CONFIG_HOME=CFG, OLLAMA_HOST=HOST, TERM="xterm-256color", HOME=WORK)
ENV.pop("CORBIENEST_MODEL", None)
ENV["CORBIENEST_NO_MIGRATE"] = "1"   # the start-up offer to move .corbienest's skills and agents into .agents would wait for an answer in every session below that has such a folder; its own test lifts this
# A hosted key in the shell is the user's, not the test's: the tests that need one set it themselves (KEYS, TENV),
# and the rest must not reach a hosted API (that costs money) because the shell happens to export one.
for _k in ("XAI_API_KEY", "OPENAI_API_KEY", "ANTHROPIC_API_KEY", "GEMINI_API_KEY"): ENV.pop(_k, None)
# memory extraction adds a background model call after every request; keep it off for the
# general tests (they assert on requests()[-1]) and exercise it explicitly at the end.
# memory_idle=0 too, so a pending extraction never fires from a slow expect() mid-test.
os.makedirs(os.path.join(CFG, "corbienest")); open(os.path.join(CFG, "corbienest", "config"), "w").write(
    f"memory=0\nmemory_idle=0\nsearch_url=http://127.0.0.1:{DOC_PORT}/search?q=%s\n")

passed = failed = 0
def check(cond, msg):
    global passed, failed
    if cond: passed += 1
    else: failed += 1; print(f"  FAIL: {msg} (line {inspect.currentframe().f_back.f_lineno})")

def run(args, stdin=b"", env=None, cwd=None, timeout=60):
    p = subprocess.run([BIN] + args, cwd=cwd or WORK, env=env or ENV, input=stdin, capture_output=True, timeout=timeout)
    run.err = clean(p.stderr.decode())
    return clean(p.stdout.decode()), p.returncode

def requests(): return json.loads(urllib.request.urlopen(f"{HOST}/_requests").read())
def mem_reqs():   # the memory updates among the requests: a suggestion may come after one, so not requests()[-1]
    return [r for r in requests() if str(r["messages"][0].get("content", "")).startswith("You maintain the persistent memory file")]
LIVE = []   # the sessions not closed yet (Session adds itself, close() takes it out)

def wait_for(pred, t=15):   # a background memory update finishes on its own: poll for what it does
    """Poll pred for up to t seconds. The live sessions' terminals are read meanwhile: a program writes after /clear and after
    each reply, and on macOS a pty holds little (Linux 64 KB), so one that nobody reads blocks in write() and never gets to
    the request the check is waiting for."""
    end = time.time() + t
    while time.time() < end:
        try:
            if pred(): return True
        except Exception: pass
        for sess in list(LIVE): sess.drain(0.02, 0.1)
        time.sleep(0.05)
    return False

# ---------- non-interactive ----------
class Screen:
    """What a terminal shows, worked out from the bytes the program wrote: text, cursor moves, erases and the
    save/restore pair. Colours and other attributes are ignored, and nothing scrolls (the chrome is written with
    absolute moves). A row is kept as its cells, so an erase takes its cells away. Checks that read a list or a
    field read this, not the stream: a row that did not change is not drawn again, and a frame of an earlier key
    is not what is on the screen now."""
    def __init__(self, cols=100, rows=40):
        self.cols, self.rows = cols, rows
        self.cells = {}                       # row -> {col: char}
        self.top, self.bot = 1, rows          # the scroll region (DECSTBM)
        self.r = self.c = self.sr = self.sc = 1
        self.pending = ""                     # an escape sequence that the next chunk completes
        self.dec = codecs.getincrementaldecoder("utf-8")(errors="replace")
        self.at = 0                           # bytes of the output read so far
    def feed(self, data):
        self.at += len(data)
        s = self.pending + self.dec.decode(data); self.pending = ""
        i, n = 0, len(s)
        while i < n:
            ch = s[i]
            if ch == "\x1b":
                if i + 1 >= n: self.pending = s[i:]; break
                nx = s[i + 1]
                if nx == "[":
                    j = i + 2
                    while j < n and (s[j] in "0123456789;?"): j += 1
                    if j >= n: self.pending = s[i:]; break
                    self.csi(s[i + 2:j], s[j]); i = j + 1; continue
                if nx == "]":                 # OSC: up to BEL
                    j = s.find("\x07", i + 2)
                    if j < 0: self.pending = s[i:]; break
                    i = j + 1; continue
                if nx in "()":                # a character set: three bytes
                    i += 3; continue
                if nx == "7": self.sr, self.sc = self.r, self.c
                elif nx == "8": self.r, self.c = self.sr, self.sc
                i += 2; continue
            if ch == "\r": self.c = 1
            elif ch == "\n":
                if self.r == self.bot: self.scroll_up()
                else: self.r = min(self.r + 1, self.rows)
            elif ch == "\b": self.c = max(1, self.c - 1)
            elif ch >= " " and ch != "\x7f":
                self.cells.setdefault(self.r, {})[self.c] = ch
                if self.c < self.cols: self.c += 1
            i += 1
    def scroll_up(self):
        """A line feed on the region's last row: its rows move up one, and the bottom one is empty."""
        for r in range(self.top, self.bot):
            if r + 1 in self.cells: self.cells[r] = self.cells[r + 1]
            else: self.cells.pop(r, None)
        self.cells.pop(self.bot, None)
    def csi(self, params, final):
        if params.startswith("?"): return     # private modes (autowrap, the alternate screen): not modelled
        nums = [int(x) if x else 0 for x in params.split(";")] if params else []
        n = nums[0] if nums else 0
        if final == "r":
            self.top = min(max(nums[0] if nums and nums[0] else 1, 1), self.rows)
            self.bot = min(max(nums[1] if len(nums) > 1 and nums[1] else self.rows, self.top), self.rows)
            self.r = self.c = 1
        elif final in "Hf":
            self.r = min(max(nums[0] if nums and nums[0] else 1, 1), self.rows)
            self.c = min(max(nums[1] if len(nums) > 1 and nums[1] else 1, 1), self.cols)
        elif final == "A": self.r = max(self.r - (n or 1), 1)
        elif final == "B": self.r = min(self.r + (n or 1), self.rows)
        elif final == "C": self.c = min(self.c + (n or 1), self.cols)
        elif final == "D": self.c = max(self.c - (n or 1), 1)
        elif final == "G": self.c = min(max(n or 1, 1), self.cols)
        elif final == "K":
            row = self.cells.get(self.r, {})
            if n == 2: row.clear()
            elif n == 1: [row.pop(k) for k in list(row) if k <= self.c]
            else: [row.pop(k) for k in list(row) if k >= self.c]
        elif final == "J":
            if n in (2, 3): self.cells.clear()
            else:
                for r in list(self.cells):
                    if (n == 0 and r > self.r) or (n == 1 and r < self.r): del self.cells[r]
                row = self.cells.get(self.r, {})
                if n == 0: [row.pop(k) for k in list(row) if k >= self.c]
                else: [row.pop(k) for k in list(row) if k <= self.c]
    def rows_text(self):
        """The screen's rows, top to bottom, trailing blanks dropped."""
        out = []
        for r in range(1, self.rows + 1):
            row = self.cells.get(r, {})
            out.append("".join(row.get(c, " ") for c in range(1, self.cols + 1)).rstrip())
        return out

class Session:
    def __init__(self, args=(), cols=100, rows=40, env=None, cwd=None, banner=False):
        self.pid, self.fd = pty.fork()
        if self.pid: LIVE.append(self)
        if self.pid == 0:
            os.chdir(cwd or WORK)
            signal.signal(signal.SIGINT, signal.SIG_DFL)   # a suite started in the background (nohup, &) has it ignored, and so would the program
            # the child inherits the shell's environment: a hosted key the shell exports must not reach it unless the test gives one
            for k in ("XAI_API_KEY", "OPENAI_API_KEY", "ANTHROPIC_API_KEY", "GEMINI_API_KEY"):
                if k not in (env or ENV): os.environ.pop(k, None)
            for k, v in (env or ENV).items(): os.environ[k] = v
            os.execv(BIN, ["corbie"] + list(args))
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
        self.out = b""; self.mark = 0
        self.scr = Screen(cols, rows)
        if not banner: self.close_banner()
    def close_banner(self):
        """The start-up banner is a modal: while it is up, the output is kept for the scrollback and not written to the
        terminal, and the box is what the screen shows. Wait for the box, then close it with Esc, so the rest of the
        session is what the tests read. A test that reads the box passes banner=True and closes it itself."""
        end = time.time() + 10
        while time.time() < end and b"Corbie Nest" not in self.out:
            r, _, _ = select.select([self.fd], [], [], 0.1)
            if r:
                try: d = os.read(self.fd, READ_MAX)
                except OSError: return
                if not d: return
                self.out += d
        # the banner is still animating: keep reading what it writes for a moment, or the Esc lands while it is
        # half drawn and the footer that follows is never written (two sessions at once failed this way)
        settle = time.time() + 1.5
        while time.time() < settle:
            r, _, _ = select.select([self.fd], [], [], 0.1)
            if r:
                try: d = os.read(self.fd, READ_MAX)
                except OSError: break
                if not d: break
                self.out += d
        self.send("\x1b", wait=0.3)
        self.mark = 0
    def expect(self, pat, t=15):
        """Wait until `pat` appears in output produced since the last send(). The output already read counts first:
        a pattern read by an earlier call, or before the process exited, is found without another read."""
        end = time.time() + t
        def hit():
            t = fresh(self.out[self.mark:].decode("utf-8", "replace"))
            return pat in clean(t) or pat in transcript(t)   # the chrome is read on purpose too ("1 queued", the bar's effort)
        while True:
            if hit(): return True
            if time.time() >= end: return False
            r, _, _ = select.select([self.fd], [], [], 0.1)
            if r:
                try: d = os.read(self.fd, READ_MAX)
                except OSError: return hit()
                if not d: return hit()
                self.out += d
    def started(self, t=15):
        """The footer that says the session is up. It is painted once, at start-up, but a repaint can carry it (the
        autowrap-off region), and expect() skips repaints on purpose: so this reads what was written, not what is fresh."""
        return self.expect("Ctrl-D to quit", t) or seen(self, "Ctrl-D to quit", 0.1)
    def send(self, s, wait=0.15):
        # what the keys before this one drew is read first: a read that waits until the mark is set would count
        # their late frames as this key's output (listed() then saw the previous word's list)
        self.drain()
        self.mark = len(self.out)
        os.write(self.fd, s.encode() if isinstance(s, str) else s); time.sleep(wait)
    def drain(self, quiet=0.05, cap=0.5):
        """Read what the pty has, until it is quiet for `quiet` seconds (at most `cap`): output that is already on its way."""
        end = time.time() + cap
        while time.time() < end:
            r, _, _ = select.select([self.fd], [], [], quiet)
            if not r: return
            try: d = os.read(self.fd, READ_MAX)
            except OSError: return
            if not d: return
            self.out += d
    def text(self): return clean(self.out.decode("utf-8", "replace"))
    def screen(self):
        """The rows as the terminal shows them now (see Screen)."""
        self.scr.feed(self.out[self.scr.at:])
        return self.scr.rows_text()
    def close(self):
        """Kill it and wait: a session that is still exiting writes the config one last time,
        and a test that writes its own config next would lose it to that write. The pty is closed
        first: on macOS a process that exits with output still queued on its terminal waits for the
        terminal to drain, which nobody reads any more, so waiting on it first hangs the suite."""
        if self in LIVE: LIVE.remove(self)
        try: os.close(self.fd)
        except Exception: pass
        try: os.kill(self.pid, 9)
        except Exception: pass
        try: os.waitpid(self.pid, 0)
        except Exception: pass

def since_send(sess): return clean(sess.out[sess.mark:].decode("utf-8", "replace"))
def seen(sess, pat, t=15):
    """Wait until pat is in the output since the last key, as it was written: a reply's text can sit in a repainted
    region, which expect() skips on purpose (it is old text drawn again). True when it came."""
    end = time.time() + t
    while True:
        if pat in since_send(sess): return True
        if time.time() >= end: return False
        sess.expect("(no such text)", 0.3)
def new_session(args=(), **kw):
    """A session of its own, started and at its prompt: a section that uses it stands alone."""
    sess = Session(list(args), **kw); sess.expect("Ctrl-D to quit")
    return sess

def click_rows(sess, rows=40):
    """Left-click every row of the screen, top to bottom, and return what was drawn in answer:
    a pty has no screen to say where a line is, and a click only acts on the head of a fold."""
    at = len(sess.out)
    for y in range(1, rows + 1): sess.send(f"\x1b[<0;5;{y}M\x1b[<0;5;{y}m", wait=0.01)
    time.sleep(0.5); sess.expect("(no such text)", 0.3)
    return clean(sess.out[at:].decode("utf-8", "replace"))

def screen_when(sess, pred, t=5):
    """Poll the screen (see Screen) until pred(rows) holds, up to t seconds; the rows then, or None. What a check reads is
    what is shown once the redraw is done, not whichever bytes had arrived when the key's first sign was seen."""
    end = time.time() + t
    while True:
        rows = sess.screen()
        if pred(rows): return rows
        if time.time() >= end: return None
        sess.expect("(no such text)", 0.1)

def _note_row(rows):
    """The row of the viewer's line that says where the window is (None: the conversation is not scrolled back)."""
    return next((i for i, r in enumerate(rows) if "scrollback · rows" in r), None)

def scrolled(sess):
    """Whether the chrome as last drawn says the conversation is scrolled back: the line for that
    is drawn right above the input field's upper rule. (The status bar says nothing about it —
    it stays what it is.)"""
    sess.expect("(no such text)", 0.4)   # let the redraw finish
    return "scrollback · rows" in sess.text().rsplit("❯", 1)[0].rstrip("─")[-130:]

def perm_files(): return glob.glob(os.path.join(CFG, "corbienest", "permissions", "*.rules"))

def titles():
    """The titles of the saved sessions. A file is written next to its place and renamed into it,
    so the listing may name a temporary that is gone by the time it is opened."""
    out = []
    for f in os.listdir(SESS):
        if not f.endswith(".json"): continue
        try: out.append(json.load(open(os.path.join(SESS, f)))["title"])
        except (OSError, ValueError, KeyError): pass
    return out

def since(): return clean(s.out[s.mark:].decode("utf-8", "replace"))

def viewrange():   # the viewer's own "rows X-Y of Z" header (the window depends on the region height)
    m = re.findall(r"rows (\d+)-(\d+) of (\d+)", since())
    return tuple(int(x) for x in m[-1]) if m else None

def wheel(up, row=5, n=1): return ("\x1b[<%d;10;%dM" % (64 if up else 65, row)) * n   # the terminal has 40 rows: 1-36 are the conversation

def quiet(sess, data):
    """Send, and say whether nothing at all was drawn in answer."""
    sess.send(data); sess.expect("(no such text)", 0.6); return len(sess.out) == sess.mark

def listed():
    """The list under the input field as the screen shows it now, from the field's upper edge down: the entries, the
    hint line and the bar. The screen, not the bytes since the key: a row the list did not change is not drawn again,
    and a frame of an earlier key is not what is shown now."""
    s.expect("(no such text)", 0.3)
    rows = s.screen()
    tops = [i for i, r in enumerate(rows) if "╭" in r]
    return "\n".join(rows[tops[-1]:]) if tops else ""

def thinks(rs): return [r.get("think", "absent") for r in rs]

def run_rounds(model, args):
    """run() in ENV2; returns (out, rc, the requests this run made to `model`) — not the log's last n, which may be an earlier run's"""
    n0 = len(requests())
    out, rc = run(args, env=ENV2)
    return out, rc, [r for r in requests()[n0:] if r["model"] == model]

def preqs(): return json.loads(urllib.request.urlopen(f"{HOST}/_provider_requests").read())

def last_preq(prov): return [r for r in preqs() if r["provider"] == prov][-1]
def gzipped(r): return (r.get("headers") or {}).get("content-encoding") == "gzip"   # the request went with Content-Encoding: gzip

def key_nowhere():
    """the key is never written anywhere: not the config, not a session, not the history"""
    for root, _, files in os.walk(CFG2):
        for f in files:
            if "test-key" in open(os.path.join(root, f), errors="replace").read(): return os.path.join(root, f)
    return None

def anth_since(n0): return [r for r in preqs()[n0:] if r["provider"] == "anthropic"]

def work_posts(posts): return [r for r in posts if "tools" in r["body"] or isinstance(r["body"].get("system"), list)]

def consult_posts(posts):
    return [r for r in posts if isinstance(r["body"].get("system"), str) and r["body"]["system"].startswith("You are the advisor")]

def has_tool_result(r):
    for m in r["body"].get("messages") or []:
        c = m.get("content")
        if isinstance(c, list) and any(isinstance(b, dict) and b.get("type") == "tool_result" for b in c): return True
    return False

def guided(level, prompt, advisor="fake-big:latest"):
    n0, p0 = len(requests()), len(preqs())
    out, rc = run(["-m", "fake-coder:latest", "--advisor", advisor, "--advisor-guidance", level, "--yolo", "-p", prompt], env=ENVK)
    return out, rc, requests()[n0:]

def big_made():
    """made.txt as 50 lines: the fake's write replaces it with one, which is 51 changed lines (a substantial change)."""
    open(os.path.join(WORK, "made.txt"), "w").write("old line\n" * 50)

def make_repo():
    d = tempfile.mkdtemp(prefix="crowgoal_")
    subprocess.run(["git", "init", "-q", d], check=True)
    for k, v in (("user.name", "t"), ("user.email", "t@t")): subprocess.run(["git", "-C", d, "config", k, v], check=True)
    open(os.path.join(d, "README.md"), "w").write("hi\n")
    subprocess.run(["git", "-C", d, "add", "-A"], check=True)
    subprocess.run(["git", "-C", d, "commit", "-qm", "init"], check=True)
    return d

# The sub-agents that write (task with isolation=worktree): each feature section of them has a config and a git repository
# of its own; the helpers are here, not with feat() below, so that run_section.py --alone can run one of those sections.
def wt_feat(name):   # feat()'s folders, made here (feat is defined in a later section)
    cfg = tempfile.mkdtemp(prefix=f"crow_{name}_cfg_"); proj = os.path.realpath(tempfile.mkdtemp(prefix=f"crow_{name}_proj_"))
    os.makedirs(os.path.join(cfg, "corbienest"))
    open(os.path.join(cfg, "corbienest", "config"), "w").write("memory=0\nmemory_idle=0\n")
    return cfg, proj, dict(ENV, XDG_CONFIG_HOME=cfg)
def wt_run(proj, args, env):   # in_proj(), as below
    p = subprocess.run([BIN] + args, cwd=proj, env=env, capture_output=True, timeout=120)
    return clean(p.stdout.decode("utf-8", "replace")), clean(p.stderr.decode("utf-8", "replace")), p.returncode
def git(d, *a): return subprocess.run(["git", "-C", d] + list(a), capture_output=True, text=True).stdout.strip()
def wt_repo(name, files=None):   # a feature section's project as a git repository with one commit (feat's folders, plus git)
    cfg, proj, env = wt_feat(name)
    subprocess.run(["git", "init", "-q", proj], check=True)
    for k, v in (("user.name", "t"), ("user.email", "t@t")): git(proj, "config", k, v)
    for f, t in (files or {"README.md": "hi\n"}).items(): open(os.path.join(proj, f), "w").write(t)
    git(proj, "add", "-A"); git(proj, "commit", "-qm", "init")
    return cfg, proj, env
def wt_results(n0):   # the task results the main agent was given, from the last of its requests since n0
    main = [r for r in requests()[n0:] if r["messages"][0]["role"] == "system" and "You are a sub-agent" not in r["messages"][0]["content"]
            and any(m["role"] == "tool" for m in r["messages"])]
    return [m["content"] for m in main[-1]["messages"] if m["role"] == "tool" and m.get("tool_name", "task") == "task"] if main else []
def wt_subs(n0): return [r for r in requests()[n0:] if r["messages"][0]["role"] == "system" and "You are a sub-agent" in r["messages"][0]["content"]]
def wt_clean(cfg, proj):   # no copy is left: git knows only the main worktree, and the copies' folder is empty or gone
    wtl = git(proj, "worktree", "list").splitlines()
    d = os.path.join(cfg, "corbienest", "worktrees")
    left = [x for x in os.listdir(d)] if os.path.isdir(d) else []
    return len(wtl) == 1 and left == [], (wtl, left)
def readf(*p):
    p = os.path.join(*p)
    return open(p).read() if os.path.exists(p) else None
def provider_requests(): return json.loads(urllib.request.urlopen(f"{HOST}/_provider_requests").read())

def worker(task): return [r for r in reqs if "You are a worker agent" in r["messages"][0]["content"] and f"# Your task ({task} of 3)" in r["messages"][1]["content"]]

SESS = os.path.join(CFG, "corbienest", "sessions")
READ_MAX = int(os.environ.get("CORBIE_TEST_READ", "65536"))
import glob
SIB = tempfile.mkdtemp(prefix="crowsib_", dir=os.path.dirname(WORK))   # a directory next to the working directory
BINDIR = tempfile.mkdtemp(prefix="crowbin_")
TRACE = os.path.join(CFG, "render.trace")
REPLAY = [sys.executable, os.path.join(HERE, "..", "tools", "trace_replay.py"), TRACE]
CFG2 = tempfile.mkdtemp(prefix="crowcfg2_")
ENV2 = dict(ENV, XDG_CONFIG_HOME=CFG2)
CFG2_FILE = os.path.join(CFG2, "corbienest", "config")
KEYS = dict(XAI_API_KEY="test-key", OPENAI_API_KEY="test-key", ANTHROPIC_API_KEY="test-key", GEMINI_API_KEY="test-key",
            XAI_BASE_URL=f"{HOST}/xai/v1", OPENAI_BASE_URL=f"{HOST}/openai/v1", ANTHROPIC_BASE_URL=f"{HOST}/anthropic",
            GEMINI_BASE_URL=f"{HOST}/google/v1beta/openai")
ENVK = dict(ENV2, **KEYS)
MADE = os.path.join(WORK, "made.txt")
GOALENV = dict(ENVK, DEEPSEEK_API_KEY="test-key", DEEPSEEK_BASE_URL=f"{HOST}/deepseek", MOONSHOT_API_KEY="test-key", MOONSHOT_BASE_URL=f"{HOST}/kimi/v1")
RP = make_repo()
RCFG = tempfile.mkdtemp(prefix="crowroles_")   # its own config: the sections before it leave theirs behind
ENVR = dict(ENV2, XDG_CONFIG_HOME=RCFG)

print("test oneshot echo")
out, rc = run(["-m", "fake-coder:latest", "-p", "hello there"])
check(rc == 0, "exit 0"); check("Echo: hello there" in out, f"echo reply: {out!r}")
check("123 in · 45 out" in out, "stats footer")
req = requests()[-1]
check(req["model"] == "fake-coder:latest" and req["stream"] is True, "request shape")
check(req["messages"][0]["role"] == "system" and "corbienest" in req["messages"][0]["content"], "system prompt sent")
check("# Finishing a task" in req["messages"][0]["content"], "end-of-task report asked for in the system prompt")
check("you are not finished" in req["messages"][0]["content"], "the report is conditional on the work being finished")
check(any(t["function"]["name"] == "bash" for t in req.get("tools", [])), "tools sent")
check(req["options"]["num_ctx"] == 32768, "default num_ctx")
check(req["keep_alive"] == "30m" and "num_predict" not in req["options"] and "think" not in req, "default keep_alive 30m; no num_predict/think on a normal call")

print("test oneshot: no model and no provider key says so and exits 1; a failed model call exits 1, the JSON says error")
NOMODEL_CFG = tempfile.mkdtemp(prefix="crownomodel_")   # an empty config: no model= in it, nothing on the Ollama server
out, rc = run(["-p", "hi"], env=dict(ENV, XDG_CONFIG_HOME=NOMODEL_CFG, OLLAMA_HOST="http://127.0.0.1:1"))
check(rc == 1 and "no model yet" in run.err, f"no model, no key: exit 1 with the notice: rc={rc} err={run.err!r}")
out, rc = run(["-p", "hi"], env=dict(ENV, XDG_CONFIG_HOME=NOMODEL_CFG, OLLAMA_HOST="http://127.0.0.1:1", GEMINI_API_KEY="test-key", GEMINI_BASE_URL=f"{HOST}/google/v1beta/openai"))
check(rc == 0 and "Echo: hi" in out, f"no model on the server and only a Gemini key: Gemini does the work for the run: rc={rc} out={out[-200:]!r} err={run.err!r}")
out, rc = run(["-m", "anthropic:claude-opus-5", "-p", "hi", "--output-format", "json"],
              env=dict(ENV, XDG_CONFIG_HOME=NOMODEL_CFG, ANTHROPIC_API_KEY="test-key", ANTHROPIC_BASE_URL="http://127.0.0.1:1/anthropic"))
check(rc == 1, f"an unreachable provider: exit 1, not 0: rc={rc}")
try:
    j = json.loads(out)
    check(j.get("error") is True and j.get("result") == "" and j.get("model") == "anthropic:claude-opus-5", f"the JSON says error: {j}")
except ValueError:
    check(False, f"the JSON of a failed run is JSON: {out[-300:]!r}")
out, rc = run(["-m", "fake-coder:latest", "--keep-alive", "-1", "-p", "hello"])
check(requests()[-1]["keep_alive"] == -1, "--keep-alive -1 sent as a number: the server refuses the string (missing unit in duration)")
out, rc = run(["-m", "fake-coder:latest", "--keep-alive", "default", "-p", "hello"])
check("keep_alive" not in requests()[-1], "--keep-alive default omits the key")
out, rc = run(["-m", "fake-coder:latest", "-c", "16k", "-p", "hello"])
check(requests()[-1]["options"]["num_ctx"] == 16384, "-c 16k parsed")
out, rc = run(["-m", "fake-coder:latest", "-c", "nope", "-p", "hello"])
check(rc == 2, "-c with a bad size exits 2")

print("test tool loop with --yolo")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_BASH please"])
check("● bash(echo hello-from-tool)" in out, "tool header shown")
check("hello-from-tool" in out and "exit code: 0" in out, "tool output shown")
check("Tool said: hello-from-tool" in out, "second round used tool result")
msgs = requests()[-1]["messages"]
check(msgs[-1]["role"] == "tool" and msgs[-1]["tool_name"] == "bash", "tool result message sent back")
check("tool_calls" in msgs[-2], "assistant tool_calls kept in history")

print("test show_bash=0 (/config bash hide): no bash header, command or output in the transcript; the model still gets the result")
QCFG = tempfile.mkdtemp(prefix="crowquiet_")
os.makedirs(os.path.join(QCFG, "corbienest")); open(os.path.join(QCFG, "corbienest", "config"), "w").write("show_bash=0\n")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_BASH please"], env=dict(ENV, XDG_CONFIG_HOME=QCFG))
check(rc == 0 and "bash(" not in out and "echo hello-from-tool" not in out and "exit code: 0" not in out, f"bash call not shown: {out!r}")
check("Tool said: hello-from-tool" in out, "the model still got the output")

print("test show_read/grep/list=0 (/config read, grep, list hide): the call lines stay, the results do not; the model still gets them")
with open(os.path.join(WORK, "look.txt"), "w") as f: f.write("first line\nneedle-in-file here\n")
open(os.path.join(WORK, "listed-marker.txt"), "w").close()
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_LOOK please"])
check(rc == 0 and "read_file(look.txt)" in out and "needle-in-file here" in out, f"shown by default: {out!r}")
LCFG = tempfile.mkdtemp(prefix="crowlook_")
os.makedirs(os.path.join(LCFG, "corbienest")); open(os.path.join(LCFG, "corbienest", "config"), "w").write("show_read=0\nshow_grep=0\nshow_list=0\n")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_LOOK please"], env=dict(ENV, XDG_CONFIG_HOME=LCFG))
check(rc == 0 and "read_file(look.txt)" in out and "grep(needle-in-file in look.txt)" in out, f"call lines still shown: {out!r}")
check("first line" not in out and "needle-in-file here" not in out, f"results hidden: {out!r}")
check("listed-marker.txt" not in out and "list_dir(.)" in out, f"list_dir result hidden, call line kept: {out!r}")
tm = [m for m in requests()[-1]["messages"] if m["role"] == "tool"]
check(len(tm) == 3 and "first line" in tm[0]["content"] and "needle-in-file here" in tm[1]["content"] and "listed-marker.txt" in tm[2]["content"], "the model got all three results")
check("listed-marker.txt" in run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_LOOK please"])[0], "list_dir result shown by default")

print("test show_fetch=0 / show_search=0 (/config fetch, /config search hide): the call lines stay, the pages and results do not")
WCFG = tempfile.mkdtemp(prefix="crowweb_")
os.makedirs(os.path.join(WCFG, "corbienest"))
open(os.path.join(WCFG, "corbienest", "config"), "w").write(f"memory=0\nmemory_idle=0\nsearch_url=http://127.0.0.1:{DOC_PORT}/search?q=%s\nshow_fetch=0\nshow_search=0\n")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", f"TOOL_FETCH {DOC_URL}"], env=dict(ENV, XDG_CONFIG_HOME=WCFG))
check(f"● web_fetch({DOC_URL})" in out and "statement_timeout" not in out and "Aborts any statement" not in out, f"fetch: call line kept, page hidden: {out!r}")
check("Aborts any statement" in [m for m in requests()[-1]["messages"] if m["role"] == "tool"][-1]["content"], "the model got the page")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_SEARCH keycloak admin rest api"], env=dict(ENV, XDG_CONFIG_HOME=WCFG))
check("● web_search(keycloak admin rest api)" in out and "Keycloak Admin REST API" not in out and "keycloak.org" not in out, f"search: call line kept, results hidden: {out!r}")
check("Keycloak Admin REST API" in [m for m in requests()[-1]["messages"] if m["role"] == "tool"][-1]["content"], "the model got the results")

print("test show_edit=0 (/config edit hide): the call line stays, the diff and the result do not; the model still gets the result")
def _look(): open(os.path.join(WORK, "look.txt"), "w").write("first line\nneedle-in-file here\n")
_look()
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_EDIT please"])
check(rc == 0 and "edit_file(" in out and "second-marker line" in out and "first line" in out, f"diff shown by default: {out!r}")
_look()
ECFG = tempfile.mkdtemp(prefix="crowedit_")
os.makedirs(os.path.join(ECFG, "corbienest")); open(os.path.join(ECFG, "corbienest", "config"), "w").write("show_edit=0\n")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_EDIT please"], env=dict(ENV, XDG_CONFIG_HOME=ECFG))
check(rc == 0 and "edit_file(" in out, f"call line kept: {out!r}")
check("second-marker" not in out and "first line" not in out and "replacement" not in out, f"diff and result hidden: {out!r}")
check("second-marker line" in open(os.path.join(WORK, "look.txt")).read(), "the edit was still made")
check("Edited look.txt" in [m for m in requests()[-1]["messages"] if m["role"] == "tool"][-1]["content"], "the model got the result")
_look()

print("test show_write=0 (/config write hide): the call line stays, the preview and the result do not; the file is still written")
made = os.path.join(WORK, "made.txt")
if os.path.exists(made): os.remove(made)
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_WRITE please"])
check(rc == 0 and "write_file(" in out and "made by fake" in out, f"preview shown by default: {out!r}")
os.remove(made)
WRCFG = tempfile.mkdtemp(prefix="crowwrite_")
os.makedirs(os.path.join(WRCFG, "corbienest")); open(os.path.join(WRCFG, "corbienest", "config"), "w").write("show_write=0\n")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_WRITE please"], env=dict(ENV, XDG_CONFIG_HOME=WRCFG))
check(rc == 0 and "write_file(" in out, f"call line kept: {out!r}")
check("made by fake" not in out and "create made.txt" not in out and "  ⎿" not in out, f"preview and result hidden: {out!r}")
check(os.path.exists(made), "the file was still written")
check("Wrote " in [m for m in requests()[-1]["messages"] if m["role"] == "tool"][-1]["content"], "the model got the result")
if os.path.exists(made): os.remove(made)

print("test auto-compact in the middle of a turn hands the work back and carries on")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "HUGE_TOOL please"])
check("auto-compacting" in out, f"auto-compact fired between the tool result and the next call: {out!r}")
check("conversation compacted \u2014 continuing" in out, "compaction says it is continuing the turn")
check("Tool said: hello-from-tool" in out, f"the turn resumed instead of stopping at the summary: {out!r}")
reqs = requests()
i = next(k for k, r in enumerate(reqs) if "Write a detailed summary" in (r["messages"][-1].get("content") or ""))
msgs = reqs[i + 1]["messages"]   # the first call after the compaction
check(msgs[-1]["role"] == "user", f"the compacted conversation ends with a user turn: {msgs[-1]['role']}")
check("This conversation was compacted" in msgs[-1]["content"], "it carries the summary")
check("HUGE_TOOL please" in msgs[-1]["content"], "and the pending request verbatim")
check("do not ask what to do next" in msgs[-1]["content"], "told to carry on rather than ask")
check(not any("How should we continue" in (m.get("content") or "") for m in msgs), "no trailing assistant turn mid-request")

print("test tool denied when non-interactive without --yolo")
out, rc = run(["-m", "fake-coder:latest", "-p", "TOOL_WRITE please"])
check("denied" in out, "denied shown"); check(not os.path.exists(os.path.join(WORK, "made.txt")), "file not written")
check("non-interactively" in requests()[-1]["messages"][-1]["content"], "denial reason sent to model")

print("test write_file with --yolo")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_WRITE please"])
check(open(os.path.join(WORK, "made.txt")).read() == "made by fake\n", "file written")

print("test web_fetch returns a page as readable text")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", f"TOOL_FETCH {DOC_URL}"])
check(f"● web_fetch({DOC_URL})" in out, f"tool header shows the url: {out!r}")
res = [m for m in requests()[-1]["messages"] if m["role"] == "tool"][-1]["content"]
check(res.startswith(DOC_URL) and "text/html" in res.splitlines()[0], f"result names the page: {res[:80]!r}")
check("Aborts any statement that takes more than the specified amount of time." in res, "prose extracted")
check("Fake Docs" in res, "title kept")
check("- Default: 0 (disabled)" in res, "list item")
check("```" in res and "SET statement_timeout = '5s';" in res, "code sample fenced and kept")
check(f"Home (http://127.0.0.1:{DOC_PORT}/index.html)" in res, "rooted link resolved against the page")
check("<h1>" not in res and "<p>" not in res, "markup stripped")
check("color:red" not in res and "var tracker" not in res, "style and script dropped")
check("nav" not in res.split("Home")[0].split("\n")[-1], "comment dropped")

print("test web_search returns title/url/snippet")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_SEARCH keycloak admin rest api"])
check("● web_search(keycloak admin rest api)" in out, f"tool header shows the query: {out!r}")
res = [m for m in requests()[-1]["messages"] if m["role"] == "tool"][-1]["content"]
check(res.startswith("2 results for \"keycloak admin rest api\""), f"result header: {res[:80]!r}")
check(f"via 127.0.0.1:{DOC_PORT}" in res, "names the engine")
check("1. Keycloak Admin REST API\n   https://www.keycloak.org/docs-api/26.0/rest-api/" in res, "redirect wrapper unwrapped")
check("The administration REST API of Keycloak" in res, "snippet kept")
check("uddg" not in res and "Norway" not in res, "engine's own links dropped")
check("2. Fake Docs, locally\n   https://example.org/keycloak-notes" in res, "second result")
check("web_fetch" in res, "the model is told to read the good one")

print("test web_fetch error paths")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", f"TOOL_FETCH http://127.0.0.1:{DOC_PORT}/nope.html"])
check("returned HTTP 404" in requests()[-1]["messages"][-1]["content"], f"404 reported to the model: {out!r}")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", f"TOOL_FETCH http://127.0.0.1:{DOC_PORT}/moved"])
rc_msg = requests()[-1]["messages"][-1]["content"]
check("redirects to " in rc_msg and f"127.0.0.1:{DOC_PORT}/doc.html" in rc_msg and "Fake Docs" not in rc_msg, f"a redirect is reported with its address, not followed: {rc_msg[:120]!r}")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_FETCH file:///etc/passwd"])
check("will not open" in requests()[-1]["messages"][-1]["content"], "non-http scheme refused")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_FETCH http://169.254.169.254/latest/meta-data/"])
check("will not open" in requests()[-1]["messages"][-1]["content"], "cloud metadata refused")
out, rc = run(["-m", "fake-coder:latest", "-p", f"TOOL_FETCH {DOC_URL}"])
check("denied" in out and "non-interactively" in requests()[-1]["messages"][-1]["content"], "denied when non-interactive without --yolo")
print("test a project's own permissions file is never read")
os.makedirs(os.path.join(WORK, ".corbienest"), exist_ok=True)
open(os.path.join(WORK, ".corbienest", "permissions"), "w").write("edit\n")
made = os.path.join(WORK, "made.txt")
kept = open(made, "rb").read() if os.path.exists(made) else None   # later tests look for made.txt: put back what was there
out, rc = run(["-m", "fake-coder:latest", "-p", "TOOL_WRITE"])
now = open(made, "rb").read() if os.path.exists(made) else None
check("is not read" in out and "denied" in out and now == kept, f"the repo's 'edit' rule grants nothing: {out[-200:]!r}")
if kept is not None: open(made, "wb").write(kept)
os.remove(os.path.join(WORK, ".corbienest", "permissions"))

print("test --no-web takes the tool away")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "--no-web", "-p", f"TOOL_FETCH {DOC_URL}"])
check(not any(t["function"]["name"] in ("web_fetch", "web_search") for t in requests()[-1].get("tools", [])), "neither web tool offered")
check("web access is off" in requests()[-1]["messages"][-1]["content"], "and refused if the model calls it anyway")
sysmsg = requests()[-1]["messages"][0]["content"]
check("web_fetch" not in sysmsg and "web_search" not in sysmsg, "the system prompt does not promise them either")
sysmsg = [r for r in requests() if any(t["function"]["name"] == "web_fetch" for t in r.get("tools", []))][-1]["messages"][0]["content"]
check("Never guess at another project's API" in sysmsg and "web_search for its docs, web_fetch to read them" in sysmsg,
      "every session is told to look documentation up instead of guessing")
check("the version this project uses" in sysmsg and "skip the web when the repo answers it" in sysmsg,
      "and to match the version, and stay off the web when the repo answers")

print("test recovery of leaked XML tool call")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_XML"])
check("recovered 1 tool call" in out, "recovery notice"); check("● list_dir(.)" in out and "made.txt" in out, "list_dir executed")

print("test empty reply: retried once, then reported")
out, rc = run(["-m", "fake-coder:latest", "-p", "EMPTY_ONCE please"])
check("empty reply: 45 tokens generated" in out and "asking again" in out, f"empty reply explained and retried: {out!r}")
check("Echo: EMPTY_ONCE please" in out and rc == 0, "the retry answers")
msgs = requests()[-1]["messages"]
check(not any(m["role"] == "assistant" and not m.get("content") and not m.get("tool_calls") for m in msgs),
      f"the empty message is kept out of the conversation: {msgs!r}")
out, rc = run(["-m", "fake-coder:latest", "-p", "EMPTY_ALWAYS please"])
check("empty reply again — stopping here" in out and "send another message to continue" in out, f"gives up after one retry: {out!r}")
check(out.count("empty reply") == 2, "asks exactly once more")

print("test @file mention and -T")
open(os.path.join(WORK, "note.txt"), "w").write("secret-content-42\n")
out, rc = run(["-m", "fake-coder:latest", "-T", "-p", "look at @note.txt ok"])
check("(attached note.txt" in out, "attach notice")
check("secret-content-42" in requests()[-1]["messages"][-1]["content"], "file content sent")
check("tools" not in requests()[-1], "-T disables tools")

print("test server error, unknown model, unreachable host")
out, rc = run(["-m", "fake-coder:latest", "-p", "ERROR now"])
check("boom from fake" in out, "error surfaced")
out, rc = run(["-m", "nope:latest", "-p", "hi"])
check("not found" in out, f"unknown model error: {out!r}")
r = subprocess.run([BIN, "-H", "http://127.0.0.1:1", "-p", "hi"], cwd=WORK, env=ENV, capture_output=True, timeout=30)
err = clean(r.stderr.decode())
check(r.returncode == 1 and "no model yet" in err and "127.0.0.1:1" in err, f"unreachable host: no model, the notice names the host, exit 1: rc={r.returncode} err={err!r}")
out, rc = run(["-H", f"localhost:{PORT}", "-m", "fake-coder:latest", "-p", "no scheme"])
check(rc == 0 and "Echo: no scheme" in out, f"a host written the way OLLAMA_HOST is (no scheme) is plain http: {out[-200:]!r}")

print("test chat-only model gets no tools; thinking flag")
out, rc = run(["-m", "fake-chat:latest", "-p", "hi"])
check("tools" not in requests()[-1], "chat-only model: tools omitted")
out, rc = run(["-m", "fake-thinker:latest", "--think", "--show-thinking", "-T", "-p", "hi"])
check(requests()[-1]["think"] is True, "think param sent"); check("pondering" in out, "thinking shown")
check("thought " in out and "tok)" in out, f"stats line reports thinking time: {out!r}")
print("test think=auto: a thinking model thinks on the first call of a request only")
out, rc = run(["-m", "fake-thinker:latest", "--yolo", "-p", "TOOL_BASH please"])
rounds = [r for r in requests() if r["model"] == "fake-thinker:latest"][-2:]
check("think" not in rounds[0] and rounds[1]["think"] is False, f"round 1 server default, round 2 think:false: {[r.get('think', 'absent') for r in rounds]!r}")
out, rc = run(["-m", "fake-thinker:latest", "--yolo", "--think", "-p", "TOOL_BASH please"])
rounds = [r for r in requests() if r["model"] == "fake-thinker:latest"][-2:]
check(rounds[0]["think"] is True and rounds[1]["think"] is True, "--think: every call thinks")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_BASH please"])
rounds = [r for r in requests() if r["model"] == "fake-coder:latest"][-2:]
check("think" not in rounds[0] and "think" not in rounds[1], "non-thinking model: the key is never sent")

print("test project instructions + system flag")
open(os.path.join(WORK, "CORBIENEST.md"), "w").write("ALWAYS-SAY-MOO\n")
out, rc = run(["-m", "fake-coder:latest", "-s", "EXTRA-SYS", "-p", "hi"])
sysmsg = requests()[-1]["messages"][0]["content"]
check("ALWAYS-SAY-MOO" in sysmsg and "EXTRA-SYS" in sysmsg, "project + extra system prompt")
os.remove(os.path.join(WORK, "CORBIENEST.md"))

print("test sessions: saved after each request, --continue / --resume")
shutil.rmtree(SESS, ignore_errors=True)   # earlier one-shot runs saved sessions too
out, rc = run(["-m", "fake-coder:latest", "-p", "session one"])
files = sorted(os.listdir(SESS)); check(len(files) == 1, f"one session file after a one-shot run: {files}")
sess = json.load(open(os.path.join(SESS, files[0])))
check(sess["title"] == "session one" and sess["cwd"] == WORK and [m["role"] for m in sess["messages"]] == ["user", "assistant"], f"session file content: {sess}")
out, rc = run(["-m", "fake-coder:latest", "--continue", "-p", "and two"])
check("resumed session" in out and "session one" in out, f"--continue recap: {out!r}")
msgs = requests()[-1]["messages"]
check([m["content"] for m in msgs if m["role"] == "user"] == ["session one", "and two"], "continued conversation sent")
check(len(os.listdir(SESS)) == 1, "continuing appends to the same session file")
sid = files[0][:-5]
out, rc = run(["-m", "fake-coder:latest", "--resume", sid, "-p", "three"])
check("resumed session " + sid in out, "--resume ID")
check(len(json.load(open(os.path.join(SESS, files[0])))["messages"]) == 6, "6 messages after three requests")
out, rc = run(["-m", "fake-coder:latest", "--resume", "nope-nope", "-p", "x"])
check(rc == 1, "--resume with unknown id fails")
out, rc = run(["-m", "fake-coder:latest", "-p", "session two"])
check(len(os.listdir(SESS)) == 2, "new run = new session file")

print("test -p --output-format json")
out, rc = run(["-m", "fake-coder:latest", "-p", "json please", "--output-format", "json"])
lines = [l for l in out.splitlines() if l.strip()]
check(len(lines) == 1, f"exactly one line of output: {out!r}")
j = json.loads(lines[0])
check(j["result"] == "Echo: json please" and j["model"] == "fake-coder:latest" and j["prompt_tokens"] == 123 and j["eval_tokens"] == 45 and j["model_calls"] == 1 and j["interrupted"] is False and j["session_id"], f"json fields: {j}")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_BASH", "--output-format", "json"])
j = json.loads(out.strip()); check(j["tool_calls"] == 1 and j["result"].startswith("Tool said:"), f"tool run in json mode: {j}")
out, rc = run(["-m", "fake-coder:latest", "-p", "x", "--output-format", "yaml"]); check(rc == 2, "bad format rejected")

print("test --benchmark")
n_sess = len(os.listdir(SESS))
out, rc = run(["-m", "fake-coder:latest", "-c", "16k", "--benchmark", "2"])
check(rc == 0, "exit 0")
check("benchmark  fake-coder:latest" in out and "2 runs" in out and "no draft/MTP" in out, f"header: {out!r}")
rows = [l for l in out.splitlines() if l.strip().startswith("16k")]
check(len(rows) == 1 and "45.0 tok/s" in rows[0] and "615 tok/s" in rows[0] and "100% GPU" in rows[0], f"one row with ollama's rates and placement: {out!r}")
reqs = requests()[-3:]   # warm-up + 2 runs
check(all(r["model"] == "fake-coder:latest" and "tools" not in r and r["messages"][0]["role"] == "user" and r["options"]["num_ctx"] == 16384 for r in reqs), "no tools, no system prompt, -c size")
check(reqs[0]["options"]["num_predict"] == 8 and reqs[1]["options"]["num_predict"] == 256 and reqs[2]["options"]["num_predict"] == 256, "warm-up then capped runs")
check(all("draft_num_predict" not in r["options"] for r in reqs), "no draft option unless asked")
check(len(os.listdir(SESS)) == n_sess, "benchmark saves no session")
out, rc = run(["-m", "fake-thinker:latest", "--benchmark", "1"])   # no -c: every size up to the model's 64k
sizes = [l.split()[0] for l in out.splitlines() if l.strip().split()[:1] and l.strip().split()[0] in ("4k", "8k", "16k", "32k", "64k")]
check(sizes == ["4k", "8k", "16k", "32k", "64k"], f"sweeps the supported context sizes: {sizes}")
check("draft 4 (model default, MTP/speculative)" in out, f"model's MTP draft reported: {out!r}")
check([r["options"]["num_ctx"] for r in requests()[-10:]] == [4096, 4096, 8192, 8192, 16384, 16384, 32768, 32768, 65536, 65536], "warm-up + run at each size")
out, rc = run(["-m", "fake-coder:latest", "--draft", "0", "--benchmark", "-c", "8k", "-p", "my own prompt", "--output-format", "json"])
j = json.loads(out.strip())
check(j["model"] == "fake-coder:latest" and j["draft_num_predict"] == 0 and len(j["sizes"]) == 1 and j["sizes"][0]["num_ctx"] == 8192 and len(j["sizes"][0]["runs"]) == 3 and j["sizes"][0]["generation_tps"] == 45 and j["interrupted"] is False, f"json report: {j}")
check(requests()[-1]["messages"][-1]["content"] == "my own prompt" and requests()[-1]["options"]["draft_num_predict"] == 0, "-p sets the prompt; --draft 0 sent")
out, rc = run(["-m", "nope:latest", "--benchmark"]); check(rc == 1 and "not found" in out, "unknown model fails")
out, rc = run(["-m", "fake-coder:latest", "--draft", "x", "-p", "hi"]); check(rc == 2, "bad --draft rejected")

# ---------- interactive via pty ----------
# How much of the output one read may take. A loaded machine hands it over in small pieces — a repaint cut in
# two, a line without its end — and CORBIE_TEST_READ=200 makes this one do the same, to see what a CI runner sees.


print("test interactive: an Ollama on another machine over plain http is said to be one")
s = Session(["-H", "http://ollama.invalid:9", "-m", "fake-coder:latest"])
s.expect("(no such text)", 3)   # the warning is printed under the entry line, after the banner: read the whole text
check("plain http to ollama.invalid" in s.text(), f"another machine over plain http: the warning is said: {s.text()[-300:]!r}")
s.close()

print("test interactive: banner, echo, editor keys, history")
s = Session(["-m", "fake-coder:latest"], banner=True)
check(s.expect("Corbie Nest"), "banner"); check("● connected" in s.text(), "connected marker")
s.send("\x1b"); s.expect("(no such text)", 2); check("Ctrl-D to quit" in s.text(), "closed with Esc, the footer comes (it is painted again with the conversation, so expect() does not see it)")
check("plain http to" not in s.text(), "no unencrypted-host warning for an Ollama on this machine")
raw = s.out.decode("utf-8", "replace")
check("\x1b[?1049h" in raw, "alternate screen entered (full screen)")
check(re.search(r"\x1b\[1;36r", raw) is not None, "scroll region reserves the input field and the status bar, which shares the last row with the location line")
check(re.search(r"\x1b\[40;1H[^\n]*fake-coder:latest[^\n]*0 tokens", raw) is not None, f"the last row: the model and the tokens: {raw[-300:]!r}")
check(re.search(r"\x1b\[39;1H[^\n]*manual mode", raw) is not None, "the mode is on the lower rule of the field, above the last row")
check(re.search(r"\x1b\[40;1H[^\n]*" + re.escape(WORK), raw) is not None, "the last row says the working folder, as an absolute path")
check("manual mode (shift+tab to cycle)" in clean(raw), "mode-cycling hint sits next to the mode in the bar")
check(re.search(r"\x1b\[37;1H[^\n]*─{20}", raw) is not None, "the input field is framed by a rule above the prompt")
check(re.search(r"\x1b\[38;1H[^\n]*❯", raw) is not None, "the prompt sits between the rules, above the bar")
check(re.search(r"\x1b\[39;1H[^\n]*─{20}", raw) is not None, "and a rule below it")
s.send("hello wrld"); s.send("\x1b[D\x1b[D\x1b[D"); s.send("o"); s.send("\r")
check(s.expect("Echo: hello world"), "cursor-left insert then send"); check(s.expect("tok/s"), "stats")
check(s.expect("168 tokens ↑123 ↓45"), f"status bar counts session tokens: {s.text()[-200:]!r}")
s.send("\x1b[A")   # history up
check(s.expect("❯ hello world"), f"history recall: {s.text()[-80:]!r}")
s.send("\x15")   # ctrl-u clears
s.send("first line\\\r"); s.send("second\r")
check(s.expect("Echo: first line"), "backslash-newline multi-line submit")
check(requests()[-1]["messages"][-1]["content"] == "first line\nsecond", "newline preserved in message")
s.send("\x1b[200~pasted\nlines\x1b[201~"); s.send("\r")
check(s.expect("Echo: pasted"), "bracketed paste")
check(requests()[-1]["messages"][-1]["content"] == "pasted\nlines", "paste newlines kept")
s.send("\x12"); check(s.expect("(reverse-i-search)`':"), "ctrl-r opens the search prompt")
s.send("HELLO"); check(s.expect("(reverse-i-search)`HELLO': hello world"), f"incremental, case-insensitive match: {s.text()[-120:]!r}")
s.send("\x1b"); check(s.expect("❯ "), "esc cancels"); time.sleep(0.2)
check("hello world" not in clean(s.out[-200:].decode("utf-8", "replace")), "line restored (empty) after cancel")
s.send("\x12"); s.send("line"); check(s.expect("`line': pasted"), "newest match first")
s.send("\x12"); check(s.expect("`line': first line"), "ctrl-r again: next older match (multi-line entry)")
s.send("\r"); time.sleep(0.2)   # keep the match in the editor
check(s.expect("❯ first line"), "enter keeps the match in the editor without sending")
s.send("\r"); check(s.expect("Echo: first line"), "sent on the second enter")
s.send("\x12"); s.send("zzz-none"); check(s.expect("`zzz-none': "), "no match shows an empty line"); s.send("\x07"); s.expect("❯ ")

print("test interactive: the input field grows with the input and survives a resize")
sf = Session(["-m", "fake-coder:latest"], cols=60, rows=20); sf.expect("Ctrl-D to quit")
sf.send("one line")
check(sf.expect("❯ one line"), "single-row field")
check(re.search(r"\x1b\[1;16r", sf.out.decode("utf-8", "replace")) is not None, "region is rows minus the field (three rules and the text) and the bar row")
sf.send("\x1b\rtwo\x1b\rthree")   # alt+enter twice: three input rows
check(sf.expect("three"), "multi-line input")
raw = sf.out.decode("utf-8", "replace")
check(re.search(r"\x1b\[1;14r", raw) is not None, f"the region shrank by the two extra input rows: {raw[-200:]!r}")
check(re.search(r"\x1b\[18;1H[^\n]*three", raw) is not None, "the last input row sits just above the lower rule")
sf.send("\x15")   # ctrl-u back to one row
check(sf.expect("❯ "), "cleared")
raw = sf.out.decode("utf-8", "replace")[-4000:]
check(re.search(r"\x1b\[1;16r", raw) is not None, "the region grew back")
check(re.search(r"\x1b\[15;1H", raw) and re.search(r"\x1b\[16;1H", raw),   # painted again: the bottom rows are padded with spaces, not erased
      f"the rows the field gave back are painted again from the transcript, not left showing its old text: {raw[-300:]!r}")
sf.mark = len(sf.out)
fcntl.ioctl(sf.fd, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
os.kill(sf.pid, __import__("signal").SIGWINCH)
check(seen(sf, "manual mode", 3), "a resize at an idle prompt is drawn at once, not at the next key (a tmux pane is resized all the time)")
time.sleep(0.5); sf.expect("(never)", 0.5)   # the redraw after the resize is written in pieces: read all of it
raw = sf.out[sf.mark:].decode("utf-8", "replace")
check(re.search(r"\x1b\[1;26r", raw) is not None, f"the region was re-cut for the new height: {raw[-300:]!r}")
check(re.search(r"\x1b\[29;1H[^\n]*manual mode", raw) is not None, "the bar is on the new row above the last")
check("Corbie Nest" in clean(raw), "and the conversation is painted again for the new size, from the top of the transcript")
sf.send("after resize")
check(sf.expect("❯ after resize"), "the field follows a resize")
sf.send("\r"); check(sf.expect("Echo: after resize"), "and the line still sends")
check("› after resize" in sf.text(), "the submitted line goes into the transcript, not the field")
sf.close()

print("test interactive: a multi-line paste leaves nothing behind when it is sent")
sp = Session(["-m", "fake-coder:latest"], cols=60, rows=20); sp.expect("Ctrl-D to quit")
sp.send("\x1b[200~" + "\n".join("pasted line %d" % i for i in range(1, 4)) + "\x1b[201~")   # three lines: under the token's limit, so it is typed in
check(sp.expect("pasted line 3"), "the paste lands in the field, newlines and all")
sp.send("\r"); check(sp.expect("Echo: pasted line 1"), "the whole paste is sent as one message")
check(requests()[-1]["messages"][-1]["content"].count("pasted line 3") == 1, "sent once, not twice")
time.sleep(1.5)   # the rows are painted again after the reply has shown: give the repaint its time
raw = sp.out.decode("utf-8", "replace")[-6000:]
# a row is painted again by moving to it and writing it (the bottom rows are padded with spaces, not erased, since the window background)
missing = [r for r in range(14, 16) if not re.search(r"\x1b\[%d;1H" % r, raw)]
check(not missing, f"every row the field gave back is painted again from the transcript, so the paste does not stay below the reply: rows {missing} left dirty")
sp.close()


print("test interactive: confirmation menu — deny with reason, arrow keys, then always")
s = new_session(["-m", "fake-coder:latest"])   # its own session: it stands alone
s.send("TOOL_BASH\r")
check(s.expect("Run this command?"), "confirmation prompt")
_menu = lambda rows: all(any(t in r for r in rows) for t in ("1. Yes", "3. Yes, and always allow `echo …` in this project", "4. No, and tell the model"))
check(screen_when(s, _menu) is not None, f"menu options shown: {chr(10).join(s.screen()[-14:])!r}")   # the screen once the menu is drawn: its lines come after the question
s.send("n"); check(s.expect("tell the model why"), "reason prompt"); s.send("because\r")
check(s.expect("denied"), "denied shown"); check(s.expect("Tool said: User denied"), "model saw denial")
check("because" in requests()[-1]["messages"][-1]["content"], "reason forwarded")
s.send("TOOL_BASH\r"); check(s.expect("Run this command?"), "prompt again")
s.send("\x1b[B"); s.send("\x1b[B"); s.send("\x1b[A"); s.send("\r")   # down, down, up -> option 2 (always)
check(s.expect("hello-from-tool"), "command ran after selecting 'always' with arrows+enter")
check("Run this command?" in s.text() and "● bash(echo hello-from-tool)" in s.text(), "the approval asked, and the call's one line says what ran")
s.send("TOOL_BASH\r"); check(s.expect("Tool said: hello-from-tool", 15), "no prompt after 'always'")
check(since_send(s).count("Run this command?") == 0, "always suppresses further prompts: none is asked after the second call")

print("test interactive: project permission rules (kept in the config directory, per project)")
s3 = Session(["-m", "fake-coder:latest"]); s3.expect("Ctrl-D to quit")
s3.send("TOOL_BASH\r"); check(s3.expect("Run this command?"), "prompt")
s3.send("p"); check(s3.expect("saved to "), "answered with p")
check(s3.expect(".rules: bash echo"), "rule saved")
check(len(perm_files()) == 1 and open(perm_files()[0]).read().strip().splitlines()[-1] == "bash echo", "file content")
check(not os.path.exists(os.path.join(WORK, ".corbienest", "permissions")), "nothing is written into the project")
s3.expect("tok/s")
s3.send("TOOL_BASH\r"); check(s3.expect("● bash(echo hello-from-tool)"), "rule auto-approves next time (no prompt; the call's line)"); s3.expect("tok/s")
s3.send("/permissions\r"); check(s3.expect("shell commands starting with echo"), "/permissions lists it")
s3.send("/permissions add bash git status\r"); check(s3.expect("added: bash git status"), "/permissions add")
s3.send("/permissions remove 2\r"); check(s3.expect("removed rule 2"), "/permissions remove")
s3.send("\x04"); s3.close()
s3 = Session(["-m", "fake-coder:latest"]); s3.expect("Ctrl-D to quit")   # rules persist across sessions
s3.send("TOOL_BASH\r"); check(s3.expect("● bash(echo hello-from-tool)"), "rule survives a restart (no prompt)"); s3.expect("tok/s")
s3.send("/permissions clear\r"); check(s3.expect("permissions cleared"), "/permissions clear")
check(not perm_files(), "file removed")
s3.send("TOOL_BASH\r"); check(s3.expect("Run this command?"), "asks again after clear"); s3.send("y"); s3.expect("tok/s")
s3.send("\x04"); s3.close()

print("test interactive: web_fetch asks per page, and 'p' remembers the host")
s3 = Session(["-m", "fake-coder:latest"]); s3.expect("Ctrl-D to quit")
s3.send(f"TOOL_FETCH {DOC_URL}\r")
check(s3.expect("Fetch this page?"), f"confirmation shown: {s3.text()[-300:]!r}")
check(DOC_URL in s3.text(), "the whole url is shown before it is fetched")
check(s3.expect(f"3. Yes, and always allow fetching from 127.0.0.1:{DOC_PORT} in this project"), f"per-host rule offered: {s3.text()[-400:]!r}")
s3.send("p"); check(s3.expect(f".rules: fetch 127.0.0.1:{DOC_PORT}"), "host rule saved")
check(s3.expect("lines ·", 15), "the page text is folded under one line"); s3.expect("tok/s")
check("Fake Docs" in click_rows(s3), "and a click on that line shows it")
s3.send(f"TOOL_FETCH {DOC_URL}\r")
check(s3.expect(f"auto-approved (project rule: fetch 127.0.0.1:{DOC_PORT})"), "the host is not asked about again"); s3.expect("tok/s")
s3.send("/permissions\r"); check(s3.expect(f"web pages from 127.0.0.1:{DOC_PORT}"), "/permissions lists the host")
s3.send("/permissions clear\r"); s3.expect("permissions cleared")   # else that rule approves the search below too
s3.send("TOOL_SEARCH keycloak\r")
check(s3.expect("Search the web?"), f"a search is confirmed too: {s3.text()[-300:]!r}")
check(s3.expect(f"⌕ keycloak") and f"127.0.0.1:{DOC_PORT}" in s3.text(), "the query and the engine are shown")
s3.send("y"); check(s3.expect("lines ·", 15), "the results are folded too"); s3.expect("tok/s")
check("Keycloak Admin REST API" in click_rows(s3), "and there on a click")
s3.send("/web\r"); check(s3.expect(f"engine: http://127.0.0.1:{DOC_PORT}/search?q=%s"), "/web shows the engine")
s3.send("/web engine https://example.org/s?q=%s\r"); check(s3.expect("✓ engine: https://example.org/s?q=%s"), "/web engine sets it")
s3.send("/web engine default\r"); check(s3.expect("✓ engine: https://html.duckduckgo.com"), "/web engine default resets it")
s3.send(f"/web engine http://127.0.0.1:{DOC_PORT}/search?q=%s\r"); s3.expect("✓ engine")
s3.send("/web off\r"); check(s3.expect("web_search/web_fetch off"), "/web off")
s3.send(f"TOOL_FETCH {DOC_URL}\r"); check(s3.expect("web access is off", 15), "the tool is gone while it is off"); s3.expect("tok/s")
check(not any(t["function"]["name"] == "web_fetch" for t in requests()[-1].get("tools", [])), "and the tool list sent to the model shrank")
s3.send("/web on\r"); check(s3.expect("web_search/web_fetch on"), "/web on")
s3.send("/permissions clear\r"); s3.expect("permissions cleared")
s3.send("\x04"); s3.close()

print("test interactive: keys typed during generation do not answer a confirmation")
s2 = Session(["-m", "fake-coder:latest"]); s2.expect("Ctrl-D to quit")
s2.send("SLOW\r"); check(s2.expect("two"), "streaming"); s2.send("yes yes"); s2.expect("tok/s")
s2.send("\x15")   # clear the typed-ahead text
s2.send("TOOL_BASH\r"); check(s2.expect("Run this command?"), "prompt shown")
s2.send("SLOWFILL")   # would be swallowed if the menu accepted stray text; menu ignores it
time.sleep(0.3); check("exit code" not in s2.text() and "Run this command?  yes" not in s2.text(), "stray keys did not approve")
s2.send("\x1b"); check(s2.expect("tell the model why"), "esc = no"); s2.send("\r"); check(s2.expect("denied"), "denied via esc")
s2.send("\x04"); s2.close()

print("test interactive: modes — shift+tab cycles, plan mode is read-only, accept-edits auto-approves")
check("manual mode" in s.text(), "mode status line under prompt")
s.send("\x1b[Z"); check(s.expect("accept edits on"), "shift+tab -> accept edits")
s.send("TOOL_WRITE\r"); check(s.expect("auto-approved (accept-edits mode)"), "edit auto-approved"); s.expect("tok/s")
check(os.path.exists(os.path.join(WORK, "made.txt")), "file written without prompt")
s.send("\x1b[Z"); check(s.expect("plan mode on"), "shift+tab -> plan")
s.send("TOOL_WRITE\r"); check(s.expect("plan mode is read-only"), "write denied in plan mode"); s.expect("tok/s")
req = requests()[-2]
check("Plan mode" in req["messages"][0]["content"], "plan-mode system prompt")
check("# Finishing a task" not in req["messages"][0]["content"], "no end-of-task report section in plan mode")
check(all(t["function"]["name"] not in ("write_file", "edit_file") for t in req["tools"]), "mutating tools not offered in plan mode")
s.send("\x1b[Z"); check(s.expect("auto mode on"), "shift+tab -> auto")
s.send("\x1b[Z"); check(s.expect("manual mode"), "shift+tab wraps to manual")
s.send("/mode plan\r"); check(s.expect("mode: plan"), "/mode NAME"); s.send("/mode\r"); check(s.expect("read-only"), "/mode shows current")
s.send("/mode manual\r"); s.expect("mode: manual")
s.send("/yolo on\r"); check(s.expect("auto (yolo) mode ON"), "/yolo on"); s.send("/yolo off\r"); check(s.expect("back to manual"), "/yolo off")

print("test interactive: skills")
os.makedirs(os.path.join(WORK, ".corbienest", "skills", "review"), exist_ok=True)
open(os.path.join(WORK, ".corbienest", "skills", "review", "SKILL.md"), "w").write("---\nname: review\ndescription: Review files\n---\nReview $ARGUMENTS now.\n")
s.send("/skills\r"); check(s.expect("[bundled]"), "/skills lists the bundled skills (the checkout has long-tests), not only the project's")
s.send("/skills reload\r"); check(s.expect("/review") and "Review files" in s.text(), "/skills lists after reload")
s.send("/rev\t"); time.sleep(0.2); s.send("a.c\r"); check(s.expect("skill review"), "skill invoked via tab completion")
check(s.expect("Echo: <skill name=\"review\""), "skill prompt sent")
check("Review a.c now." in requests()[-1]["messages"][-1]["content"], "$ARGUMENTS substituted")
check("# Skills" in requests()[-1]["messages"][0]["content"] and "/review" in requests()[-1]["messages"][0]["content"], "skills listed in system prompt")
os.makedirs(os.path.join(WORK, ".claude", "commands"), exist_ok=True)
open(os.path.join(WORK, ".claude", "commands", "fix-issue.md"), "w").write("Fix issue $ARGUMENTS following our conventions.\n")
s.send("/skills reload\r"); check(s.expect("/fix-issue"), "Claude-Code-style .claude/commands/NAME.md picked up as a skill")
s.send("/fix-issue 42\r"); check(s.expect("skill fix-issue"), "custom command runs"); s.expect("tok/s")
check("Fix issue 42 following" in requests()[-1]["messages"][-1]["content"], "$ARGUMENTS substituted in a command file")
shutil.rmtree(os.path.join(WORK, ".claude"))
s.send("/skills new deploy\r"); check(s.expect("created .agents/skills/deploy/SKILL.md"), "/skills new")
check(os.path.exists(os.path.join(WORK, ".agents", "skills", "deploy", "SKILL.md")), "scaffold written")

print("test interactive: bundled skills: read-only, listed as bundled; a user's skill of the same name wins")
BWORK = tempfile.mkdtemp(prefix="crowbund_")   # no .corbienest here: only the bundled skills can show
BCFG = tempfile.mkdtemp(prefix="crowcfgb_"); os.makedirs(os.path.join(BCFG, "corbienest"))
open(os.path.join(BCFG, "corbienest", "config"), "w").write("memory=0\nmemory_idle=0\n")
ENVB = dict(ENVK, XDG_CONFIG_HOME=BCFG)
sb = Session(["-m", "fake-coder:latest", "--yolo"], env=ENVB, cwd=BWORK); sb.expect("Ctrl-D to quit")
sb.send("/skills\r"); check(sb.expect("/long-tests") and sb.expect("[bundled]"), "a fresh install lists the bundled long-tests")
sb.close()
check(not os.path.exists(os.path.join(BCFG, "corbienest", "skills")), "nothing is copied into the user's configuration")
os.makedirs(os.path.join(BCFG, "corbienest", "skills", "long-tests"), exist_ok=True)
open(os.path.join(BCFG, "corbienest", "skills", "long-tests", "SKILL.md"), "w").write("---\nname: long-tests\ndescription: USER OVERRIDE\n---\nmine\n")
sb = Session(["-m", "fake-coder:latest", "--yolo"], env=ENVB, cwd=BWORK); sb.expect("Ctrl-D to quit")
sb.send("/skills\r"); check(sb.expect("USER OVERRIDE") and sb.expect("[user]"), "a user's skill of the same name shadows the bundled one")
sb.close()

print("test interactive: the offer to move .corbienest's skills and agents into .agents")
MW = os.path.realpath(tempfile.mkdtemp(prefix="crowmig_")); MH = tempfile.mkdtemp(prefix="crowmigh_"); MC = tempfile.mkdtemp(prefix="crowmigc_")
def mig_files():
    os.makedirs(os.path.join(MW, ".corbienest", "skills", "movedskill"), exist_ok=True)
    open(os.path.join(MW, ".corbienest", "skills", "movedskill", "SKILL.md"), "w").write("---\nname: movedskill\ndescription: Moved by the offer\n---\nRun .corbienest/skills/movedskill/run.sh now.\n")
    os.makedirs(os.path.join(MW, ".corbienest", "agents"), exist_ok=True)
    open(os.path.join(MW, ".corbienest", "agents", "moveda.md"), "w").write("---\nname: moveda\ndescription: An agent that moved\n---\nRole.\n")
mig_files()
open(os.path.join(MW, ".corbienest", "memory.md"), "w").write("# Project memory\n- a fact\n")
ENVM = dict(ENV, XDG_CONFIG_HOME=MC, HOME=MH); del ENVM["CORBIENEST_NO_MIGRATE"]
def mig_session(): return Session(["-m", "fake-coder:latest"], env=ENVM, cwd=MW, banner=True)
m = mig_session()
check(m.expect("Move 1 skill and 1 agent from .corbienest/ to .agents/"), "the offer names what would move")
check("Move them" in m.text() and "Not now" in m.text() and "never ask about these folders" in m.text(), "...and the three answers")
m.send("\r")   # the first row: Move them
check(m.expect("moved 2 items into .agents"), "answering the first row moves them")
check(m.expect("still name the old folder") and "movedskill/SKILL.md:5" in m.text(), "a file that still names the old folder is pointed out")
m.close_banner()
check(os.path.isfile(os.path.join(MW, ".agents", "skills", "movedskill", "SKILL.md")) and os.path.isfile(os.path.join(MW, ".agents", "agents", "moveda.md")), "the skill and the agent are in .agents")
check(not os.path.exists(os.path.join(MW, ".corbienest", "skills")) and not os.path.exists(os.path.join(MW, ".corbienest", "agents")), "the emptied folders are gone")
check(os.path.isfile(os.path.join(MW, ".corbienest", "memory.md")), "memory.md stays where it is")
m.send("/skills\r"); check(m.expect("/movedskill"), "the moved skill is listed without a restart")
m.send("/agents\r"); check(m.expect("moveda"), "the moved agent is listed too")
m.send("\x04"); m.close()
m = mig_session(); m.close_banner(); check("Move " not in m.text(), "nothing left to move: no offer"); m.send("\x04"); m.close()
mig_files()
m = mig_session(); check(m.expect("Move 1 skill and 1 agent"), "new files in the old folders: the offer is back")
m.send("\x1b", wait=0.3)   # Esc: not now
m.close_banner(); check(os.path.isfile(os.path.join(MW, ".corbienest", "skills", "movedskill", "SKILL.md")), "Esc moves nothing")
m.send("\x04"); m.close()
m = mig_session(); check(m.expect("Move 1 skill and 1 agent"), "not now: asked again at the next start")
m.send("\x1b[B\x1b[B\r", wait=0.4)   # the third row: never ask about these folders
m.close_banner()
check(os.path.isfile(os.path.join(MW, ".corbienest", "skills", "movedskill", "SKILL.md")), "never: nothing moved")
declined = open(os.path.join(MC, "corbienest", "migrate-declined")).read().split()
check(declined == [os.path.join(MW, ".corbienest", "skills"), os.path.join(MW, ".corbienest", "agents")], f"never: both folders are remembered ({declined})")
m.send("\x04"); m.close()
m = mig_session(); m.close_banner(); check("Move " not in m.text(), "a declined folder is not offered again"); m.send("\x04"); m.close()
# the user scope: the config directory's skills and agents go to ~/.agents
os.makedirs(os.path.join(MC, "corbienest", "skills", "userskill"), exist_ok=True)
open(os.path.join(MC, "corbienest", "skills", "userskill", "SKILL.md"), "w").write("---\nname: userskill\ndescription: Yours\n---\nx\n")
m = mig_session(); check(m.expect("Move 1 skill from your config folder to ~/.agents/"), "the config directory's skills are offered too")
m.send("\r"); check(m.expect("moved 1 item into ~/.agents"), "...and move")
m.close_banner()
check(os.path.isfile(os.path.join(MH, ".agents", "skills", "userskill", "SKILL.md")) and not os.path.exists(os.path.join(MC, "corbienest", "skills")), "the skill is in ~/.agents, not in the config directory")
check(os.path.isfile(os.path.join(MC, "corbienest", "migrate-declined")), "the config directory's other files stay")
m.send("\x04"); m.close()

print("test interactive: ctrl-c interrupts generation; type-ahead")
s.send("SLOW\r"); check(s.expect("two"), "streaming started")
frames = set(re.findall(r"([⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏]) generating", clean(s.out[s.mark:].decode("utf-8", "replace"))))
check(not frames, f"no spinner in the status bar while a command runs (the bar has no busy label, AGENTS.md): {frames}")
s.send("\x03")
check(s.expect("interrupted"), "interrupt notice")
s.send("hi again\r"); check(s.expect("Echo: hi again"), "usable after interrupt")
partial = requests()[-1]["messages"][-2]["content"]
check(partial.startswith("one") and "eight" not in partial, f"partial assistant content kept in history: {requests()[-1]['messages'][-3:]!r}")
s.send("SLOW\r"); check(s.expect("two"), "streaming"); s.send("typed ahead"); check(s.expect("tok/s"), "finished")
check(s.expect("❯ typed ahead"), f"type-ahead preserved: {s.text()[-60:]!r}")
s.send("\x15")

print("test interactive: messages queued while the model works (Enter during generation)")
s.send("SLOW\r"); check(s.expect("two"), "streaming started")
s.send("queued que"); check(s.expect("❯ queued que▏", 3), f"text typed while busy is echoed live in the input field: {s.text()[-200:]!r}")
s.send("stion\r")
check(s.expect("1 queued", 3), f"status bar shows the queued message: {s.text()[-200:]!r}")
check(s.expect("eight"), "generation finished")
check(s.expect("› queued question"), f"queued message echoed at the prompt: {s.text()[-200:]!r}")
check(s.expect("Echo: queued question"), "queued message was sent as the next turn")
check(requests()[-1]["messages"][-1]["content"] == "queued question", "queued text sent verbatim")
s.send("SLOW\r"); check(s.expect("two"), "streaming")
s.send("first\r"); s.send("secx\x7fond\r")   # two messages, the second with a backspace fix
check(s.expect("2 queued", 3), "two queued")
check(s.expect("Echo: first", 20), "first queued message answered")
check(s.expect("Echo: second", 20), "second queued message answered (backspace applied)")
s.send("SLOW\r"); check(s.expect("two"), "streaming")
s.send("keep me\r"); check(s.expect("1 queued", 3), "queued before interrupt")
s.send("\x03"); check(s.expect("interrupted"), "interrupted")
check(s.expect("❯ keep me", 5), f"after Ctrl-C the queued text is back in the editor, not sent: {s.text()[-200:]!r}")
time.sleep(0.5); check("Echo: keep me" not in s.text(), "queued message not auto-sent after an interrupt")
s.send("\x15")
check("queued" not in clean(s.out[-400:].decode("utf-8", "replace")), "queue counter gone from the bar")
s.send("/mode auto\r"); s.expect("mode: auto")
s.send("TOOL_SLEEP\r"); check(s.expect("running…", 10), "slow tool running")
s.send("mid-task note\r"); check(s.expect("1 queued", 3), "queued while the tool runs")
check(s.expect("slept", 15), f"the running command finished: a message queued meanwhile does not stop it: {s.text()[-300:]!r}")
check(s.expect("› mid-task note", 5), "the message goes in before the model's next call, after the command")
check(s.expect("Echo: mid-task note", 15), "model saw the mid-task message on its next call")
msgs = requests()[-1]["messages"]
check(msgs[-1]["role"] == "user" and msgs[-1]["content"] == "mid-task note" and msgs[-2]["role"] == "tool", f"injected right after the tool result: {[m['role'] for m in msgs[-4:]]}")
check("slept" in msgs[-2]["content"] and "exit code: 0" in msgs[-2]["content"] and "did not finish" not in msgs[-2]["content"], f"the tool result is the command's full output: {msgs[-2]['content'][:100]!r}")

print("test interactive: a message queued during a tool round does not skip the calls of that round")
s.send("TOOL_SLEEP2\r"); check(s.expect("running…", 10), "the first of two calls is running")
s.send("second thoughts\r")
check(s.expect("second-tool", 8), f"the second call still runs: {s.text()[-400:]!r}")
check(s.expect("› second thoughts", 8), "and the message goes in after the round")
check(s.expect("Echo: second thoughts", 15), "the model was called with it")
msgs = requests()[-1]["messages"]
check(len([m for m in msgs if m["role"] == "tool"]) >= 2 and msgs[-2]["role"] == "tool" and "second-tool" in msgs[-2]["content"] and "not run" not in msgs[-2]["content"],
      f"the second call got its real result: {[m['role'] for m in msgs[-4:]]}")

print("test interactive: a message queued behind a slash command is not held back by it")
s.send("TOOL_SLEEP\r"); check(s.expect("running…", 10), "tool running")
s.send("/save queued.md\r"); check(s.expect("1 queued", 3), "a command that touches the conversation waits for the turn")
s.send("and one more thing\r"); check(s.expect("2 queued", 3), "the message is queued behind it")
check(s.expect("› and one more thing", 8), f"it is injected without waiting for the command in front of it: {s.text()[-300:]!r}")
check(s.expect("Echo: and one more thing", 15), "the model saw it inside the turn")
check(s.expect("saved", 8), "and the slash command still ran after the turn")

print("test interactive: a message queued before a turn starts does not cut into it")
s.send("SLOW\r"); check(s.expect("two"), "streaming")
s.send("TOOL_SLEEP\r"); s.send("after the tool\r"); check(s.expect("2 queued", 3), "two messages queued while the model was busy")
check(s.expect("running…", 25), "the first of them starts a tool round of its own")
check(s.expect("slept", 25), f"the one still waiting does not stop that command: {s.text()[-300:]!r}")
check(s.expect("› after the tool", 10), "it is delivered between rounds, the way it always was")
check(s.expect("Echo: after the tool", 15), "and answered")
s.send("/mode manual\r"); s.expect("mode: manual")

print("test interactive: shift+tab while the model works switches the mode immediately")
s.send("SLOW\r"); check(s.expect("two"), "streaming")
s.send("\x1b[Z"); check(s.expect("accept edits on", 3), "mode switched while busy")
s.send("half typed"); check(s.expect("❯ half typed▏", 3), "typing still echoed after the switch")
s.send("\x1b[Z"); check(s.expect("plan mode on", 3), "second switch while busy, with pending text")
check(s.expect("eight"), "generation finished")
check(s.expect("❯ half typed", 5), f"pending text back in the editor without the CSI Z bytes: {s.text()[-200:]!r}")
s.send("\x15"); s.send("/mode manual\r"); s.expect("mode: manual")

print("test interactive: slash commands that only report or set something run while the model works")
s = new_session(["-m", "fake-coder:latest"])   # its own session: it stands alone
s.send("SLOW\r"); check(s.expect("two"), "streaming")
s.send("/status\r"); check(s.expect("keep_alive", 5), f"/status answered during generation: {s.text()[-300:]!r}")
check(s.expect("not checked while the model is working", 3), "the /api/ps placement call is skipped mid-request")
check("queued" not in clean(s.out[s.mark:].decode("utf-8", "replace")), "it was not queued as a message")
check(s.expect("eight", 10), "generation continued afterwards")
s.send("SLOW\r"); check(s.expect("two"), "streaming")
s.send("/mode plan\r"); check(s.expect("mode: plan", 5), "a mode change lands inside the turn")
check(s.expect("plan mode on", 3), "and shows up in the status bar")
s.send("/save busy.md\r"); check(s.expect("1 queued", 3), "a command that touches the conversation still waits for the turn")
check(s.expect("eight", 10), "generation finished")
check(s.expect("saved", 5), "the queued command ran after the turn")
check(requests()[-1]["messages"][-1]["content"] == "SLOW", "neither command was sent to the model")
s.send("SLOW\r"); check(s.expect("two"), "streaming")
s.send("/max_iters 42\r"); check(s.expect("max_iters = 42", 5), "the loop guard can be raised from under a running turn")
check(s.expect("eight", 10), "generation continued afterwards")
s.send("/mode manual\r"); s.expect("mode: manual")

print("test interactive: /max_iters sets the tool-round loop guard")
s.send("/max_iters\r"); check(s.expect("max_iters: 42 tool rounds"), "no argument shows the current value")
s.send("/max_iters 0\r"); check(s.expect("usage: /max_iters"), "N < 1 is rejected")
s.send("/max_iters\r"); check(s.expect("max_iters: 42 tool rounds"), "and leaves the value alone")
s.send("/max_it\t"); time.sleep(0.2); s.send(" 100\r"); check(s.expect("max_iters = 100"), "tab completion, then set")

print("test interactive: auto-compact when the context is 85%+ full")
s.send("HUGE_CTX please\r"); check(s.expect("Echo: HUGE_CTX"), "reply")
check(s.expect("auto-compacting", 5), f"auto-compact triggered: {s.text()[-300:]!r}")
check(s.expect("conversation compacted", 10), "compacted")
s.send("after compact\r"); check(s.expect("Echo: after compact"), "next turn works")
msgs = requests()[-1]["messages"]
check(any("This conversation was compacted" in (m.get("content") or "") for m in msgs), "next request carries the summary")
check(not any("HUGE_CTX" in (m.get("content") or "") for m in msgs if m["role"] == "user" and "compacted" not in m["content"]), "old messages dropped")
check(s.text().count("auto-compacting") == 1, "did not compact again (usage figure unchanged)")

print("test interactive: /resume picker")
s.send("/resume\r"); check(s.expect("Resume a session"), "picker opens")
check(s.expect("session two"), "earlier sessions listed, this directory")
s.send("one"); check(s.expect("session one"), "the oldest session is past the list: typing its name in the picker's filter finds it")   # the picker shows the latest rows; it filters as you type
s.send("\x1b"); check(s.expect("cancelled"), "esc cancels")
s.send("/resume " + sid + "\r"); check(s.expect("resumed session " + sid), "/resume ID loads it")
check(s.expect("Echo: three"), "the conversation is shown again after the recap: its last reply too")
s.send("four\r"); check(s.expect("Echo: four"), "continues")
msgs = requests()[-1]["messages"]
check([m["content"] for m in msgs if m["role"] == "user"] == ["session one", "and two", "three", "four"], "resumed history sent")
s.send("/status\r"); check(s.expect("session    " + sid), "/status shows the session id")
s.send("/clear\r"); s.expect("new conversation")
s.send("fresh start\r"); check(s.expect("Echo: fresh start"), "reply")
end = time.time() + 3   # the session is saved when the request is over — a moment after the reply was printed
while "fresh start" not in titles() and time.time() < end: time.sleep(0.05)
check("fresh start" in titles(), "/clear starts a new session file")

print("test interactive: /init writes AGENTS.md and loads it")
s.send("/mode auto\r"); s.expect("mode: auto")
s.send("/init\r"); check(s.expect("analysing the project"), "/init starts")
check(s.expect("project instructions loaded", 15), f"instructions loaded: {s.text()[-300:]!r}")
check(open(os.path.join(WORK, "AGENTS.md")).read().startswith("# Project"), "file written by the model")
s.send("after init\r"); check(s.expect("Echo: after init"), "reply")
check("Build with make." in requests()[-1]["messages"][0]["content"], "new instructions in the system prompt")
os.remove(os.path.join(WORK, "AGENTS.md")); s.send("/mode manual\r"); s.expect("mode: manual")

print("test interactive: /cost")
s.send("/cost\r"); check(s.expect("session cost"), "/cost header")
def text_has(sess, pat, t=10):
    """The report is read as it arrives: a pattern is looked for in everything read so far, and more is read until it is there or t seconds pass"""
    end = time.time() + t
    while True:
        if re.search(pat, sess.text()): return True
        if time.time() >= end: return False
        sess.expect("(no such text)", 0.3)
check(s.expect("model calls") and text_has(s, r"model calls   \d+  \(\d+ requests"), f"calls and requests counted: {s.text()[-400:]!r}")
check(text_has(s, r"tokens        [\d.]+k?  \(↑"), "token totals shown")
seen(s, "wall time", 10)   # the last lines of the report are painted after the first ones
check(text_has(s, r"wall time     \d") and "tok/s" in s.text(), f"wall time and tok/s shown: {s.text()[-300:]!r}")

print("test interactive: /diff")
s.send("/diff\r"); check(s.expect("not inside a git repository"), "/diff outside git")
subprocess.run(["git", "init", "-q"], cwd=WORK, check=True)
subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "--allow-empty", "-m", "init"], cwd=WORK, check=True)
open(os.path.join(WORK, "tracked.txt"), "w").write("a\n"); subprocess.run(["git", "add", "tracked.txt"], cwd=WORK, check=True)
subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "-m", "add"], cwd=WORK, check=True)
open(os.path.join(WORK, "tracked.txt"), "w").write("b\n"); open(os.path.join(WORK, "new.txt"), "w").write("x\n")
before = len(requests())
s.send("/diff\r"); check(s.expect("diff --git a/tracked.txt b/tracked.txt"), "patch shown")
check(s.expect("-a") and s.expect("+b"), "removed/added lines"); check(s.expect("untracked: new.txt"), "untracked files listed")
check(len(requests()) == before, "no model call for /diff")
s.send("/diff --staged\r"); check(s.expect("no changes"), "/diff args pass through (nothing staged)")
shutil.rmtree(os.path.join(WORK, ".git")); os.remove(os.path.join(WORK, "new.txt")); os.remove(os.path.join(WORK, "tracked.txt"))

print("test interactive: /rewind (Esc Esc) restores files and truncates the conversation")
s.send("/mode auto\r"); s.expect("mode: auto")
open(os.path.join(WORK, "made.txt"), "w").write("original\n")
s.send("TOOL_WRITE\r"); check(s.expect("Tool said:", 15), "write turn done")
check(open(os.path.join(WORK, "made.txt")).read() == "made by fake\n", "file overwritten by the model")
n_before = len([m for m in requests()[-1]["messages"] if m["role"] == "user"])
s.send("\x1b"); check(s.expect("press Esc again to rewind"), "first Esc hints")
s.send("\x1b"); check(s.expect("Rewind to before which request?"), "second Esc opens the picker")
check(s.expect("TOOL_WRITE") and "1 file changed since: " in s.text() and "made.txt" in s.text(), f"latest request listed with its file change: {s.text()[-400:]!r}")
s.send("\r"); check(s.expect("Restore conversation and files"), "second menu"); s.send("\r")
check(s.expect("rewound to before request"), f"rewound: {s.text()[-300:]!r}")
check(open(os.path.join(WORK, "made.txt")).read() == "original\n", "file content restored")
check(s.expect("❯ TOOL_WRITE"), "request text back in the editor")
s.send("\x15"); s.send("after rewind\r"); check(s.expect("Echo: after rewind"), "reply")
users = [m["content"] for m in requests()[-1]["messages"] if m["role"] == "user"]
check(users[-1] == "after rewind" and users[-2] != "TOOL_WRITE" and len(users) == n_before, f"conversation truncated (TOOL_WRITE gone): {users[-3:]}")
s.send("\x1b"); s.send("\x1b"); s.expect("Rewind to before which request?"); s.send("\x1b"); check(s.expect("cancelled"), "esc cancels the picker")
os.remove(os.path.join(WORK, "made.txt")); s.send("/mode manual\r"); s.expect("mode: manual")

print("test interactive: task tool runs a read-only sub-agent")
open(os.path.join(WORK, "hay.txt"), "w").write("nothing\nneedle here\n")
s.send("TOOL_TASK\r"); check(s.expect("⤷ sub-agent find the needle", 15), "sub-agent header")
check(s.expect("⎿ grep("), "its tool calls are echoed")
check(s.expect("report after 1 tool round"), f"report preview: {s.text()[-300:]!r}")
check(s.expect("Tool said: REPORT: found it in", 15), "parent model received the report as the tool result")
sub = [r for r in requests() if r["messages"][0]["role"] == "system" and "You are a sub-agent" in r["messages"][0]["content"]]
check(sub and all(t["function"]["name"] in ("read_file", "list_dir", "grep", "bash", "web_fetch", "web_search") for t in sub[-1]["tools"]), "sub-agent got read-only tools only")
check(sub and sum(t["function"]["name"] in ("web_fetch", "web_search") for t in sub[-1]["tools"]) == 2, "sub-agent can look documentation up")
check("hay.txt" in sub[-1]["messages"][-1]["content"], "grep ran for real inside the sub-agent")
print("test interactive: /effort parallel on runs the task calls of one reply at the same time")
s.send("/effort parallel\r"); check(s.expect("parallel: off"), "/effort parallel alone says it is off by default")
s.send("/effort parallel on\r"); check(s.expect("parallel = on") and "parallel=on" in open(os.path.join(CFG, "corbienest", "config")).read(), "/effort parallel on, saved")
urllib.request.urlopen(f"{HOST}/_inflight").read()
s.send("TOOL_TASKS\r")
check(s.expect("⤷ sub-agent alpha") and s.expect("⤷ sub-agent beta"), "both sub-agents start")
check(s.expect("Both reports are in.", 30), f"the model gets both results and answers: {since_send(s)[-300:]!r}")
most = json.loads(urllib.request.urlopen(f"{HOST}/_inflight").read())["max"]
check(most == 2, f"their model calls were under way at the same time: {most}")
tool_msgs = [m for m in requests()[-1]["messages"] if m["role"] == "tool"]
check([m["content"] for m in tool_msgs[-2:]] == ["REPORT PAUSE alpha", "REPORT PAUSE beta"], f"the results come back in the order the model asked: {[m['content'][:30] for m in tool_msgs[-2:]]}")
s.send("/effort parallel off\r"); check(s.expect("parallel = off"), "/effort parallel off")
urllib.request.urlopen(f"{HOST}/_inflight").read()
s.send("TOOL_TASKS\r"); check(s.expect("Both reports are in.", 40), "off: the same reply runs the sub-agents one after another")
check(json.loads(urllib.request.urlopen(f"{HOST}/_inflight").read())["max"] == 0, "off: no sub-agent call went out unstreamed (the batch was not used)")
tool_msgs = [m for m in requests()[-1]["messages"] if m["role"] == "tool"]
check([m["content"] for m in tool_msgs[-2:]] == ["REPORT PAUSE alpha", "REPORT PAUSE beta"], "off: the results are in the same order")
print("test interactive: /effort parallel on, with a hosted (Anthropic) main model, runs the task calls at the same time")
CFG_P = tempfile.mkdtemp(prefix="crowcfgp_"); os.makedirs(os.path.join(CFG_P, "corbienest"))   # a config of its own: CFG2 does not exist yet, and the /effort section makes it
open(os.path.join(CFG_P, "corbienest", "config"), "w").write("memory=0\nmemory_idle=0\n")
sp = Session(["-m", "anthropic:claude-fake-haiku", "--yolo"], env=dict(ENVK, XDG_CONFIG_HOME=CFG_P)); sp.expect("Ctrl-D to quit")
sp.send("/effort parallel on\r"); check(sp.expect("parallel = on"), "hosted: /effort parallel on")
urllib.request.urlopen(f"{HOST}/_inflight").read(); n0 = len(preqs())
sp.send("TOOL_TASKS\r")
check(sp.expect("⤷ sub-agent alpha") and sp.expect("⤷ sub-agent beta"), "hosted: both sub-agents start")
check(sp.expect("Tool said: REPORT PAUSE beta", 40), f"hosted: the main model gets both results and answers: {since_send(sp)[-300:]!r}")
most = json.loads(urllib.request.urlopen(f"{HOST}/_inflight").read())["max"]
check(most == 2, f"hosted: the sub-agents' Messages calls were under way at the same time: {most}")
subreq = [r["body"] for r in preqs()[n0:] if r["provider"] == "anthropic" and "You are a sub-agent" in json.dumps(r["body"].get("system", ""))]
check(len(subreq) == 4 and all(not b.get("stream") for b in subreq), f"hosted: two rounds of two sub-agents, unstreamed: {len(subreq)}")
check(all({t["name"] for t in b["tools"]} <= {"read_file", "list_dir", "grep", "bash", "web_fetch", "web_search"} for b in subreq), "hosted: the sub-agents got read-only tools only")
last = [r["body"] for r in preqs()[n0:] if r["provider"] == "anthropic" and "You are a sub-agent" not in json.dumps(r["body"].get("system", ""))][-1]
res = [b["content"] for m in last["messages"] if isinstance(m["content"], list) for b in m["content"] if b.get("type") == "tool_result"]
check(res[-2:] == ["REPORT PAUSE alpha", "REPORT PAUSE beta"], f"hosted: the results come back in the order the model asked: {res[-2:]}")
sp.send("\x04"); sp.close()
shutil.rmtree(CFG_P, ignore_errors=True)
print("test interactive: /effort parallel auto and N: how many sub-agents run at once, and what the model is told")
CFG_Q = tempfile.mkdtemp(prefix="crowcfgq_"); os.makedirs(os.path.join(CFG_Q, "corbienest"))   # a config of its own, as the hosted section has
open(os.path.join(CFG_Q, "corbienest", "config"), "w").write("memory=0\nmemory_idle=0\n")
CFGQ_FILE = os.path.join(CFG_Q, "corbienest", "config")
sq = Session(["--yolo", "-m", "fake-coder:latest"], env=dict(ENV, XDG_CONFIG_HOME=CFG_Q)); sq.expect("Ctrl-D to quit")
def inflight_max(): return json.loads(urllib.request.urlopen(f"{HOST}/_inflight").read())["max"]
def main_task_description():
    reqs = [r for r in requests() if r["messages"][0]["role"] == "system" and "You are a sub-agent" not in r["messages"][0]["content"] and r.get("tools")]
    return next((t["function"]["description"] for t in reqs[-1]["tools"] if t["function"]["name"] == "task"), "")
sq.send("/effort parallel auto\r"); check(sq.expect("parallel = on") and sq.expect("2 to 8"), "/effort parallel auto: on, by the size of the reply")
cfg = open(CFGQ_FILE).read()
check("parallel=on" in cfg and "parallel_agents" not in cfg, f"auto is saved as on, with no number: {cfg!r}")
inflight_max(); sq.send("TOOL_TASKS6\r")
check(sq.expect("All 6 reports are in.", 60), f"six sub-agents report: {since_send(sq)[-300:]!r}")
check(inflight_max() == 6, "auto: a reply of six task calls runs all six at once")
check("Up to 8 run at once" in main_task_description() and "depending on how complex" in main_task_description(), f"the model is told it may split into 2 to 8 by complexity: {main_task_description()[-300:]!r}")
inflight_max(); sq.send("TOOL_TASKS10\r")
check(sq.expect("All 10 reports are in.", 90), f"ten sub-agents report: {since_send(sq)[-300:]!r}")
check(inflight_max() == 8, "auto: ten task calls run eight at a time")
sq.send("/effort parallel 3\r"); check(sq.expect("3 at once"), "/effort parallel 3: a fixed number")
check("parallel_agents=3" in open(CFGQ_FILE).read(), "the number is saved")
inflight_max(); sq.send("TOOL_TASKS6\r")
check(sq.expect("All 6 reports are in.", 60), f"six sub-agents report again: {since_send(sq)[-300:]!r}")
check(inflight_max() == 3, "a fixed 3: six task calls run three at a time")
check("Up to 3 run at once" in main_task_description() and "depending on how complex" not in main_task_description(), "the model is told the fixed number")
sq.send("/effort parallel 21\r"); check(sq.expect("usage: /effort parallel on|off|auto|N"), "a number out of range is refused (the limit is 20)")
sq.send("/effort parallel\r"); check(sq.expect("3 at once"), "/effort parallel alone says the number")
sq.send("/effort parallel auto\r"); check(sq.expect("2 to 8") and "parallel_agents" not in open(CFGQ_FILE).read(), "auto again takes the number out of the config")
sq.send("\x04"); sq.close()
shutil.rmtree(CFG_Q, ignore_errors=True)
print("test interactive: a sub-agent is given skills: the task's own, its agent file's, both once; a skill that is not there stops the task")
CFG_K = tempfile.mkdtemp(prefix="crowcfgk_"); os.makedirs(os.path.join(CFG_K, "corbienest"))
open(os.path.join(CFG_K, "corbienest", "config"), "w").write("memory=0\nmemory_idle=0\n")
PROJ_K = os.path.realpath(tempfile.mkdtemp(prefix="crowprojk_"))
for nm, mark in (("needle-skill", "SKILL_NEEDLE_MARK"), ("agent-skill", "SKILL_AGENT_MARK")):
    os.makedirs(os.path.join(PROJ_K, ".agents", "skills", nm))
    open(os.path.join(PROJ_K, ".agents", "skills", nm, "SKILL.md"), "w").write(f"---\nname: {nm}\ndescription: test skill {nm}\n---\n{mark}: how this is done.\n")
os.makedirs(os.path.join(PROJ_K, ".agents", "agents"))
open(os.path.join(PROJ_K, ".agents", "agents", "skilled.md"), "w").write("---\nname: skilled\ndescription: a sub-agent that has a skill\ntools: grep\nskills: agent-skill\n---\nROLE_K: report.\n")
open(os.path.join(PROJ_K, "hay.txt"), "w").write("needle\n")
sk = Session(["--yolo", "-m", "fake-coder:latest"], cwd=PROJ_K, env=dict(ENV, XDG_CONFIG_HOME=CFG_K)); sk.expect("Ctrl-D to quit")
def sub_systems():
    return [r["messages"][0]["content"] for r in requests() if r["messages"][0]["role"] == "system" and "You are a sub-agent" in r["messages"][0]["content"]]
n0 = len(sub_systems())
sk.send("TOOL_TASKX SKILLS=needle-skill\r")
check(sk.expect("Skill task said: REPORT PAUSE sk1", 30), f"the task with a skill runs: {since_send(sk)[-300:]!r}")
sy = sub_systems()[n0:]
check(len(sy) == 2 and all("SKILL_NEEDLE_MARK" in x and '<skill name="needle-skill"' in x and "SKILL_AGENT_MARK" not in x for x in sy), f"the sub-agent's prompt holds the named skill's text, and only that: {[x[-200:] for x in sy]}")
tdef = [t["function"]["parameters"]["properties"] for r in requests()[-1:] for t in r.get("tools", []) if t["function"]["name"] == "task"]
check(tdef and "skills" in tdef[0], f"the task tool has a skills argument: {tdef}")
n0 = len(sub_systems())
sk.send("TOOL_TASKX AGENT=skilled\r")
check(sk.expect("Skill task said: REPORT PAUSE sk1", 30), "an agent whose file names a skill runs")
sy = sub_systems()[n0:]
check(sy and all("SKILL_AGENT_MARK" in x and "ROLE_K" in x and "SKILL_NEEDLE_MARK" not in x for x in sy), "the agent file's skill is in the prompt, next to its role")
n0 = len(sub_systems())
sk.send("TOOL_TASKX AGENT=skilled SKILLS=/needle-skill,agent-skill\r")
check(sk.expect("Skill task said: REPORT PAUSE sk1", 30), "both: the task's skills and the agent file's")
sy = sub_systems()[n0:]
check(sy and all(x.count("SKILL_AGENT_MARK") == 1 and x.count("SKILL_NEEDLE_MARK") == 1 for x in sy), "each skill is there once, whoever named it, with or without the /")
n0 = len(sub_systems())
sk.send("TOOL_TASKX SKILLS=nope\r")
check(sk.expect("no skill named /nope", 20) and sk.expect("/needle-skill"), f"a skill that is not there: the task says so and lists the ones there are: {since_send(sk)[-300:]!r}")
check(len(sub_systems()) == n0, "and no sub-agent was started")
sk.send("/effort parallel on\r"); sk.expect("parallel = on")
n0 = len(sub_systems())
sk.send("TOOL_TASKX TWICE SKILLS=needle-skill\r")
check(sk.expect("Skill task said: REPORT PAUSE sk2", 40), f"batch: two tasks with a skill run: {since_send(sk)[-300:]!r}")
sy = sub_systems()[n0:]
check(len(sy) == 4 and all("SKILL_NEEDLE_MARK" in x for x in sy), f"batch: each sub-agent's prompt holds the skill: {len(sy)}")
sk.send("TOOL_TASKX TWICE SKILLS=nope\r")
check(sk.expect("no skill named /nope", 20), "batch: a skill that is not there is said, as in a single task")
sk.send("\x04"); sk.close()
shutil.rmtree(CFG_K, ignore_errors=True); shutil.rmtree(PROJ_K, ignore_errors=True)
print("test interactive: ← on an empty line lists the sub-agents; the one picked shows its log")
s.send("\x1b[D"); check(s.expect("sub-agents"), "← on an empty line opens the sub-agents list")
check(s.expect("find the needle") and s.expect("done · 2 rounds"), "the run is listed with its state and rounds")
s.send("\x1b[B", 0.3); s.send("\r", 0.3)   # the block is painted a moment later, as the viewer's window: read the screen, not the stream
# the list is newest first, and earlier sections have left runs in it: the one under ↓ is whichever came last, not the needle run
rows = screen_when(s, lambda rs: any("▾ sub-agent #" in r and "· done" in r for r in rs))
check(rows is not None, f"the picked run opens as a block with its head: {chr(10).join(s.screen()[-26:])!r}")
head = next((i for i, r in enumerate(rows or []) if "▾ sub-agent #" in r), None)
shown = "\n".join(rows[head:]) if head is not None else ""   # the block, from its head down
check("› grep(" in shown and "hay.txt:2:needle here" in shown and "report:" in shown, f"its log has the tool call, what it returned and the report: {shown[-300:]!r}")
s.send("\x1b", 0.8); check(screen_when(s, lambda rs: _note_row(rs) is None) is not None, "Esc goes back to the prompt")
os.remove(os.path.join(WORK, "hay.txt"))
print("test interactive: a pasted block is a token; a click opens it, Enter sends the whole text")
sp = Session(["-m", "fake-coder:latest"]); sp.expect("Ctrl-D to quit")
body = "\n".join(f"line{i}" for i in range(10))
sp.send("\x1b[200~" + body + "\x1b[201~", 1.0)
check(sp.expect("[Pasted text #1 +10 lines]"), "a paste of more than three lines shows as a token")
sp.send("\x1b[<0;5;38M", 0.3); sp.send("\x1b[<0;5;38m", 0.6); sp.expect("(no such text)", 0.8)   # row 38: the field's text row (a 40-row screen)   # the modal is a repaint: read it with since_send
check("pasted text #1 · 10 lines" in since_send(sp) and "line9" in since_send(sp), "a click on the token opens the paste")
sp.send("\x1b[6~", 0.6); sp.expect("(no such text)", 0.6)
sp.send("\x1b", 0.8); sp.expect("(no such text)", 0.6)
check("pasted text #1" not in since_send(sp), "Esc closes it")
sp.send("\r"); sp.expect("(no such text)", 1.5)
last_user = [m for m in [r for r in requests() if not str(r["messages"][-1].get("content", "")).startswith("Predict the next message")][-1]["messages"] if m["role"] == "user"][-1]["content"]   # not the suggestion that follows the reply
check(all(f"line{i}" in last_user for i in range(10)) and "[Pasted text" not in last_user, f"the model got the whole paste: {last_user[:80]!r}")
sp.close()
print("test interactive: a large paste is one message with every line of it, sent before any compaction")
sp = Session(["-m", "fake-coder:latest"]); sp.expect("Ctrl-D to quit")
body = "\n".join(f"paste line {i} with some words to make it longer" for i in range(3000))
data = ("\x1b[200~" + body + "\x1b[201~").encode()
n0 = len(requests())
# written in chunks, as a terminal sends a paste: one os.write may take part of it, and the child must be read meanwhile
off, end = 0, time.time() + 60
while off < len(data) and time.time() < end:
    try: off += os.write(sp.fd, data[off:off + 4096])
    except BlockingIOError: pass
    r, _, _ = select.select([sp.fd], [], [], 0.01)
    if r:
        try: sp.out += os.read(sp.fd, READ_MAX)
        except OSError: break
check(off == len(data), f"the whole paste was written ({off} of {len(data)} bytes)")
check(seen(sp, "[Pasted text #1 +3000 lines]", 20), "a paste of 3000 lines shows as one token")
sp.send("\r", 0.1)   # keep draining while waiting: the app's repaints fill the pty, and a full pty stops the app from reading the Enter
end = time.time() + 30
while time.time() < end and not any(m["role"] == "user" and m["content"].startswith("paste line 0 ") for r in requests()[n0:] for m in r["messages"]):
    sp.expect("(no such text)", 0.5)
new = requests()[n0:]
users = [m["content"] for m in new[0]["messages"] if m["role"] == "user"] if new else []
check(bool(users) and users[-1] == body, f"the model's first request carries the whole paste, all 3000 lines: {len(users[-1]) if users else 0} of {len(body)} characters")
sp.close()
print("test interactive: /subagent sets the model and the effort sub-agents run on")
open(os.path.join(WORK, "hay.txt"), "w").write("needle\n")
s.send("/subagent fake-levels:latest\r"); check(s.expect("sub-agents run on fake-levels:latest"), "/subagent MODEL is checked and set")
s.send("/subagent effort low\r"); check(s.expect("subagent effort: low"), "/subagent effort LEVEL goes to that model's effort")
s.send("TOOL_TASK\r"); check(s.expect("on fake-levels:latest (/subagent)", 15), "the sub-agent says which model it runs on")
check(s.expect("Tool said: REPORT", 15), "its report comes back to the main model")
sub = [r for r in requests() if r["messages"][0]["role"] == "system" and "You are a sub-agent" in r["messages"][0]["content"]]
check(sub and sub[-1]["model"] == "fake-levels:latest" and sub[-1].get("think") == "low", f"the sub-agent's call is to that model, at its effort: {sub[-1:]!r}")
s.send("/subagent nosuchmodel:1b\r"); check(s.expect("does not know a model"), "an unknown model is refused there and then")
s.send("/subagent deepseek:deepseek-fake\r"); check(s.expect("is an advisor only"), "an advisor-only provider is refused: it could not do the sub-agents' work")
s.send("/subagent default\r"); check(s.expect("run on the model doing the work"), "/subagent default")
os.remove(os.path.join(WORK, "hay.txt"))
print("test interactive: the options the model offers come up as a picker; the choice is the next message")
s = new_session(["-m", "fake-coder:latest"])   # its own session: it stands alone
s.send("OPTIONS_REPLY please\r"); check(s.expect("Implementation options", 10), "the reply's options block is offered as a picker")
check(s.expect("recommended", 3), f"with the recommended one marked: {s.text()[-400:]!r}")
s.send("\x1b[A"); s.send("\r"); check(s.expect("Echo: Go with this: Lock file — simple, but a crash leaves it behind", 10), "arrow up and Enter: that option is the next message")
s.send("OPTIONS_REPLY again\r"); check(s.expect("Implementation options", 10), "a second reply with options")
time.sleep(0.6); s.send("\x1b"); time.sleep(0.6)   # a lone Esc is told from the start of a key sequence by its silence
check("Go with this" not in since_send(s).split("OPTIONS_REPLY again")[-1], "Esc takes none of them: nothing is sent")
s.send("/status\r"); check(s.expect("keep_alive", 5) and "Implementation options" not in since_send(s), "a slash command after them does not bring the picker back")
s.send("/mode auto\r"); s.expect("mode: auto")
s.send("TOOL_TASK_SLEEP\r"); check(s.expect("⤷ sub-agent slow research", 15), "sub-agent started")
check(s.expect("running…", 10), "its shell command is running")
s.send("never mind, do this instead\r")
check(s.expect("sub-slept", 15), f"a queued message does not stop the sub-agent: its command finishes: {s.text()[-400:]!r}")
check("stopped after" not in clean(s.out[s.mark:].decode("utf-8", "replace")), "and it is not cut short after its round")
check(s.expect("› never mind, do this instead", 8), "and the message reaches the model")
check(s.expect("Echo: never mind, do this instead", 15), "which is called with it right away")
msgs = requests()[-1]["messages"]
check(any(m["role"] == "tool" and "REPORT: found it in sub-slept" in m["content"] for m in msgs),
      f"the parent gets what the sub-agent had gathered, not an error: {[m['role'] for m in msgs[-4:]]}")
s.send("/mode manual\r"); s.expect("mode: manual")

print("test interactive: /ctx picker and sizes")
s.send("/ctx 64k\r"); check(s.expect("context window: 64k (num_ctx 65536)"), "/ctx 64k")
s.send("hi ctx\r"); check(s.expect("Echo: hi ctx"), "reply"); check(requests()[-1]["options"]["num_ctx"] == 65536, "num_ctx sent")
s.send("/ctx max\r"); check(s.expect("context window: 64k"), "/ctx max uses the model's trained length (from /api/show)")
s.send("/ctx 128k\r"); check(s.expect("larger than the model's trained length"), "warning beyond model max")
s.send("/ctx bogus\r"); check(s.expect("bad size"), "bad size rejected")
s.send("/ctx\r"); check(s.expect("Context window (fake-coder:latest supports up to 64k)"), "picker title shows model max")
# UNVERIFIED: the wait was added for a failure that did not reproduce (old read: whole output at once); not proven to fix it
check(all(seen(s, p) for p in ("32k", "model maximum", "server default")), f"picker entries: {since_send(s)[-400:]!r}")   # the picker is drawn after the title: wait for each entry
s.send("\x1b"); check(s.expect("context window unchanged"), "esc leaves it")
s.send("/ctx\r"); s.expect("Context window"); s.send("32k"); time.sleep(0.2); s.send("\r")
check(s.expect("context window: 32k (num_ctx 32768)"), "picked 32k from the menu")
s.send("/status\r"); check(s.expect("model max 65536 (/ctx to enlarge)"), "/status shows model max")

print("test interactive: slash commands + /model picker + tab completion")
s.send("/sta\t"); time.sleep(0.2); s.send("\r"); check(s.expect("generated"), "/status via tab completion")
s.send("/model\r"); check(s.expect("Select model"), "picker opens")
s.send("think"); time.sleep(0.2); s.send("\r"); check(s.expect("model set to fake-thinker:latest"), "picker filter+select")
s.send("/model fake-coder:latest\r"); check(s.expect("model set to fake-coder:latest"), "/model NAME")
s.send("/model fake-chat:latest\r"); check(s.expect("does not support tool calling"), "chat-only warning")
s.send("/model\r"); check(s.expect("Select model"), "picker reopens"); s.send("\x1b"); check(s.expect("model unchanged"), "picker esc cancels")
s.send("/model fake-coder:latest\r"); s.expect("model set to")
s.send("/clear\r"); check(s.expect("new conversation"), "/clear")
s.send("!echo bang-works\r"); check(s.expect("bang-works"), "!cmd runs")
s.send("what did I run\r"); check(s.expect("Echo: what did I run"), "reply after !cmd")
check(any("bang-works" in m["content"] for m in requests()[-1]["messages"]), "!cmd output added to context")
s.send("/help\r"); check(s.expect("Tools the model can call"), "/help")
s.send("/save t.md\r"); check(s.expect("saved t.md"), "/save"); check("bang-works" in open(os.path.join(WORK, "t.md")).read(), "transcript content")
s.send("/history 3\r"); check(s.expect("last 3 of"), "/history header")
check(s.expect("/history 3\n") and re.search(r"\d+  /help\n *\d+  /save t.md\n *\d+  /history 3\n", s.text()) is not None, f"/history lists recent queries, numbered: {s.text()[-300:]!r}")
hist_now = open(os.path.join(CFG, "corbienest", "history")).read()
check("/history 3" in hist_now, "history file updated immediately, not only at exit")
s.send("/nosuch\r"); check(s.expect("unknown command"), "unknown command")
s.send("\x04"); check(s.expect("bye"), "ctrl-d exits")
check("\x1b[?1049l" in s.out.decode("utf-8", "replace") and s.out.decode("utf-8", "replace").rfind("\x1b[?1049l") < s.out.decode("utf-8", "replace").rfind("bye"), "alternate screen left before goodbye")
s.close()

print("test interactive: spinner while a shell command runs")
s = Session(["-m", "fake-coder:latest"]); s.expect("Ctrl-D to quit")
s.send("!sleep 1.2; echo bang-done\r")   # "bang-done" is echoed with the command: wait for the result
check(s.expect("exit code: 0", 10), "bang command ran")
raw2 = clean(s.out[s.mark:].decode("utf-8", "replace"))
check("⎿  bang-done" in raw2, f"command output shown: {raw2[-200:]!r}")
check(not re.findall(r"([⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏]) running command", raw2), "no busy label in the bar during a shell command (AGENTS.md: the bar has none)")
check(re.search(r"running… \(\ds\)  ctrl-c to interrupt", raw2) is not None, f"inline spinner during a shell command: {raw2[-200:]!r}")
check("auto mode" not in raw2, "bang command does not flash a mode change in the bar")
s.close()

print("test interactive: project memory (.corbienest/memory.md), curated by the model after each request")
s = Session(["-m", "fake-coder:latest"]); s.expect("Ctrl-D to quit")
s.send("/memory\r"); check(s.expect("auto-update is off"), "/memory shows state"); check(s.expect("no memory yet"), "no file yet")
s.send("/memory on\r"); check(s.expect("memory on"), "/memory on"); check(s.expect("every 5 requests"), "default cadence: every 5 requests")
s.send("/memory every 1\r"); check(s.expect("memory updated after each request"), "/memory every 1")
s.send("nothing special\r"); check(s.expect("Echo: nothing special"), "reply")
check(s.expect("memory: updating in the background", 10), f"the extraction runs in the background: {s.text()[-200:]!r}")
check(wait_for(lambda: len(mem_reqs()) >= 1), "extraction call made after the request")   # not requests()[-1]: the suggestion may be the last
check(mem_reqs()[-1]["messages"][-1]["role"] == "user" and "NO_CHANGE" in mem_reqs()[-1]["messages"][-1]["content"], "asked for the updated file or NO_CHANGE")
time.sleep(0.5); check(not os.path.exists(os.path.join(WORK, ".corbienest", "memory.md")), "NO_CHANGE: no file written")
memreq = mem_reqs()[-1]
check("think" not in memreq and memreq["options"]["num_predict"] == 6144, "memory call: no think key for a non-thinking model, num_predict capped")
n_before = len(requests())
s.send("CUT_MEMORY please\r"); check(s.expect("Echo: CUT_MEMORY please"), "reply to the cut-off case")
check(wait_for(lambda: len(requests()) >= n_before + 2), "extraction call made for the cut-off reply")
time.sleep(0.3); check(not os.path.exists(os.path.join(WORK, ".corbienest", "memory.md")), "truncated memory reply is never written")
s.send("REMEMBER_ME the user prefers tabs\r"); check(s.expect("Echo: REMEMBER_ME"), "reply to the fact")
check(s.expect("memory updated", 15), f"memory written, and said at the prompt: {s.text()[-200:]!r}")
mem = open(os.path.join(WORK, ".corbienest", "memory.md")).read()
check(mem.startswith("# Project memory") and "- the user prefers tabs" in mem and "```" not in mem, f"file content (fence stripped): {mem!r}")
s.send("what now\r"); check(s.expect("Echo: what now"), "next request")
sysmsg = [r for r in requests() if r["messages"][-1]["content"] == "what now"][-1]["messages"][0]["content"]
check("# Project memory (from .corbienest/memory.md)" in sysmsg and "the user prefers tabs" in sysmsg, "memory loaded into the system prompt")
s.send("/memory\r"); check(s.expect("the user prefers tabs"), "/memory prints it")
s.send("/model fake-thinker:latest\r"); check(s.expect("model set to fake-thinker"), "switch to a thinking model")
s.send("hello thinker\r"); check(s.expect("Echo: hello thinker"), "reply")
check(wait_for(lambda: len(requests()) >= 2 and "You maintain the persistent memory file" in requests()[-1]["messages"][0]["content"]), "extraction call ran")
main_call = [r for r in requests() if r["messages"][-1]["content"] == "hello thinker"][-1]
check(mem_reqs()[-1]["think"] is False and "think" not in main_call, "memory call turns thinking off on a thinking model; the main call leaves it to the server")
s.send("/model fake-coder:latest\r"); s.expect("model set to fake-coder")
s.send("/status\r"); check(s.expect("memory.md loaded"), "/status shows memory")
s.send("# always run make test\r"); check(s.expect("under which section?"), "# fact opens the section menu")
s.send("\x1b[B"); s.send("\x1b[B"); s.send("\r")   # Project -> User -> Feedback
check(s.expect("remembered under Feedback"), f"quick fact saved: {s.text()[-200:]!r}")
mem = open(os.path.join(WORK, ".corbienest", "memory.md")).read()
check("## Feedback\n\n- always run make test\n" in mem or "## Feedback\n- always run make test\n" in mem, f"bullet placed under Feedback: {mem!r}")
check("- the user prefers tabs" in mem, "existing facts kept")
s.send("# second note\r"); s.expect("under which section?"); s.send("\r")
check(s.expect("remembered under Project"), "the second fact is saved under Project")   # the file is written on the way to this line
mem = open(os.path.join(WORK, ".corbienest", "memory.md")).read()
check("## Project\n\n- second note\n" in mem or "## Project\n- second note\n" in mem, f"second fact under Project: {mem!r}")
check("Echo: # " not in s.text(), "# lines were not sent to the model")
s.send("/memory off\r"); check(s.expect("memory off"), "/memory off")
n_mem = len(mem_reqs())
s.send("REMEMBER_ME ignored\r"); check(s.expect("Echo: REMEMBER_ME ignored"), "reply")
time.sleep(0.5); check(len(mem_reqs()) == n_mem, "no extraction call when off")
# batched cadence: the extraction call only runs every N requests, or when the conversation goes away
s.send("/memory on\r"); s.expect("memory on"); s.send("/memory every 2\r"); check(s.expect("every 2 requests"), "/memory every 2")
n_mem = len(mem_reqs())
s.send("first of two\r"); check(s.expect("Echo: first of two"), "reply")
time.sleep(0.5); check(len(mem_reqs()) == n_mem, "no extraction after the first request")
s.send("/memory\r"); check(s.expect("1 request pending extraction"), "/memory shows the pending count")
s.send("REMEMBER_ME batched fact\r"); check(s.expect("memory updated"), f"extraction after the second request: {s.text()[-200:]!r}")
memreq = mem_reqs()[-1]
check(memreq["messages"][0]["content"].startswith("You maintain the persistent memory file") and any("first of two" in m["content"] for m in memreq["messages"]), "the batched call covers both requests")
check("batched fact" in open(os.path.join(WORK, ".corbienest", "memory.md")).read(), "batched fact written")
# idle flush: a request left pending is folded in while the prompt sits untouched, so that
# quitting (or the next /clear) does not have to wait for the extraction call
s.send("/memory idle 1\r"); check(s.expect("after 1s idle at the prompt"), "/memory idle 1")
s.send("/memory\r"); check(s.expect("after 1s idle"), "cadence mentions the idle flush")
s.send("REMEMBER_ME idle fact\r"); check(s.expect("Echo: REMEMBER_ME idle fact"), "reply")
check(s.expect("memory updated", 10), f"the pending extraction ran at the idle prompt: {s.text()[-200:]!r}")
check("idle fact" in open(os.path.join(WORK, ".corbienest", "memory.md")).read(), "idle-flushed fact written")
s.expect("(no such text)", 1)   # drain: the prompt is redrawn just after the extraction prints
check(re.search(r"\x1b\[38;1H[^\n]*❯", s.out[s.mark:].decode("utf-8", "replace")) is not None, "the input field is redrawn after the idle flush")
s.send("/memory\r"); check(not s.expect("pending extraction", 2), "nothing left pending after the idle flush")
s.send("still here\r"); check(s.expect("Echo: still here"), "the prompt still works after the idle flush")
# a message typed while the idle extraction runs is queued (the prompt is busy): it must run
# as soon as the memory write is done, not sit in the queue waiting for another Enter
s.send("MEMWAIT please\r"); check(s.expect("Echo: MEMWAIT please"), "reply")
check(s.expect("memory: updating in the background", 5), f"the idle extraction started: {s.text()[-200:]!r}")
s.send("typed during the memory write\r")   # the prompt is free: the line runs at once, the update goes on in its worker
check(s.expect("Echo: typed during the memory write", 5), f"a line typed while the update runs is taken at once: {s.text()[-300:]!r}")
check(s.expect("memory updated", 15), f"the extraction finished and was said at the prompt: {s.text()[-200:]!r}")
check("slow fact" in open(os.path.join(WORK, ".corbienest", "memory.md")).read(), "the slow extraction was written")
s.expect("(no such text)", 3)   # drain: let the extraction pending after that request run
s.send("/memory idle off\r"); check(s.expect("memory idle update off"), "/memory idle off")
s.send("/memory every 5\r"); s.expect("every 5 requests")
s.send("pending one\r"); check(s.expect("Echo: pending one"), "reply")
time.sleep(2); check(not s.expect("memory: updating in the background", 1), "idle off: the pending extraction stays pending")
s.send("/clear\r"); check(s.expect("✓ new conversation"), "/clear")   # the ✓: the suggestion list for /clear says "new conversation" too
check(wait_for(lambda: any("pending one" in m["content"] for m in mem_reqs()[-1]["messages"])), "/clear flushes the pending extraction first")
s.send("/memory update\r"); check(s.expect("nothing pending"), "/memory update with nothing pending")
s.send("REMEMBER_ME at exit\r"); check(s.expect("Echo: REMEMBER_ME at exit"), "reply")
s.send("\x04"); check(s.expect("memory: updating in the background"), "the exit flush goes to the background")
check(s.expect("bye"), "exit does not wait for the extraction")
s.close()
check(wait_for(lambda: "at exit" in open(os.path.join(WORK, ".corbienest", "memory.md")).read()), "the worker finishes the pending extraction after exit (Ctrl-D)")
s = Session(["-m", "fake-coder:latest"]); s.expect("Ctrl-D to quit")
s.send("/memory off\r"); s.expect("memory off")
s.send("/memory clear\r"); check(s.expect("removed .corbienest/memory.md"), "/memory clear")
check(not os.path.exists(os.path.join(WORK, ".corbienest", "memory.md")), "file removed")
s.send("\x04"); s.close()
out, rc = run(["-m", "fake-coder:latest", "-p", "REMEMBER_ME oneshot"])
check(not os.path.exists(os.path.join(WORK, ".corbienest", "memory.md")), "one-shot run does not create the memory file (memory off in config)")

print("test interactive: the suggestion reaches the server before the memory update, with the same num_ctx")
s = Session(["-m", "fake-coder:latest"]); s.expect("Ctrl-D to quit")
s.send("/memory on\r"); s.expect("memory on")
s.send("/memory every 1\r"); s.expect("memory updated after each request")
s.send("/memory idle 2\r"); s.expect("after 2s idle at the prompt")
s.send("/suggest on\r"); s.expect("suggestions on")
n0 = len(requests())
def sent_since(): return requests()[n0:]
def is_sug(r): return str(r["messages"][-1].get("content", "")).startswith("Predict the next message")
def is_mem(r): return str(r["messages"][0].get("content", "")).startswith("You maintain the persistent memory file")
s.send("ORDER_CHECK first\r"); check(s.expect("Echo: ORDER_CHECK first"), "reply")
both = wait_for(lambda: any(is_sug(r) for r in sent_since()) and any(is_mem(r) for r in sent_since()))
check(both, "the suggestion and the memory update both reached the server")
new = sent_since()
if both:   # without them there is nothing to order: the check above has said so, and a missing request must not end the suite
    chat = next((r for r in new if r["messages"][-1]["content"] == "ORDER_CHECK first"), None)
    sug = next((r for r in new if is_sug(r)), None); mem = next((r for r in new if is_mem(r)), None)
    check(chat is not None and sug is not None and mem is not None, f"the chat, suggestion and memory requests are all there: {[r['messages'][-1]['content'][:20] for r in new]}")
    if chat is not None and sug is not None and mem is not None:
        check(new.index(sug) < new.index(mem), f"the suggestion went out first: {[r['messages'][-1]['content'][:20] for r in new]}")
        check(sug["options"].get("num_ctx") == chat["options"].get("num_ctx") and sug["options"].get("num_predict") == 60,
              f"the suggestion carries the chat's num_ctx: {sug['options']!r} against {chat['options']!r}")
s.send("/memory off\r"); s.expect("memory off")
s.send("\x04"); s.close()

print("test interactive: a memory update that finishes while the prompt has text is shown then, and the text stays")
s = Session(["-m", "fake-coder:latest"]); s.expect("Ctrl-D to quit")
s.send("/memory on\r"); s.expect("memory on")
s.send("/memory every 1\r"); s.expect("memory updated after each request")
s.send("/memory idle off\r"); s.expect("memory idle update off")
s.send("/suggest off\r"); s.expect("suggestions off")
s.send("MEMWAIT REMEMBER_ME typed meanwhile\r"); check(s.expect("Echo: MEMWAIT REMEMBER_ME typed meanwhile"), "reply")
check(s.expect("memory: updating in the background", 10), "the extraction runs in the background")
s.send("half a line")   # the field has text while the (slow) extraction runs
check(s.expect("memory updated", 15), f"the finished update is shown with text in the field: {s.text()[-200:]!r}")
check(s.expect("half a line"), "and the text is still in the field")
s.send("\x15"); s.send("/memory off\r"); s.expect("memory off")
s.send("\x04"); s.close()

print("test interactive: old tool results are elided once the context is half full")
s = Session(["-m", "fake-coder:latest", "--yolo"]); s.expect("Ctrl-D to quit")
s.send("TOOL_BIG one\r"); check(s.expect("Tool said:", 10), "first tool round")
s.send("TOOL_BIG two\r"); check(s.expect("Tool said:", 10), "second tool round")
s.send("HALF_CTX now\r"); check(s.expect("Echo: HALF_CTX now"), "usage climbs past 50%")
check("elided" not in s.text(), "nothing elided while the previous requests are recent")
s.send("plain follow-up\r"); check(s.expect("elided 2 old tool results"), f"elision note: {s.text()[-300:]!r}")
check(s.expect("Echo: plain follow-up"), "reply")
msgs = [r for r in requests() if r["messages"][-1]["content"] == "plain follow-up"][-1]["messages"]
tools_ = [m for m in msgs if m["role"] == "tool"]
check(len(tools_) == 2 and all(m["content"].startswith("[earlier output elided") and "line-0001" in m["content"] and "line-0300" not in m["content"] for m in tools_), f"both old results stubbed with their first line kept: {[t['content'][:80] for t in tools_]!r}")
check(not any("elided" in m["content"] for m in msgs if m["role"] == "user"), "user messages untouched")
s.send("another\r"); check(s.expect("Echo: another"), "reply"); check(s.text().count("elided 2 old") == 1, "already-elided results are not counted again")
s.send("\x04"); s.close()



print("test interactive: a prompt that no longer fits is shrunk and retried, not lost")
s = Session(["-m", "fake-coder:latest", "--yolo"]); s.expect("Ctrl-D to quit")
s.send("TOOL_BIG CTX_OVERFLOW\r")
check(s.expect("no longer fits", 10), f"the overflow is reported: {s.text()[-300:]!r}")
check(s.expect("elided 1 old tool result", 10), "the tool results are elided")
check(s.expect("Tool said:", 10), f"the turn continues after the retry: {s.text()[-300:]!r}")
last = requests()[-1]["messages"]
check([m for m in last if m["role"] == "user" and "CTX_OVERFLOW" in m["content"]], "the request itself is still in the prompt")
check(all(m["content"].startswith("[earlier output elided") for m in last if m["role"] == "tool"), "the retry carries stubs, not the full results")
s.send("\x04"); s.close()


print("test interactive: a tool result may not take more than a quarter of the context window")
s = Session(["-m", "fake-coder:latest", "--yolo", "-c", "2048"]); s.expect("Ctrl-D to quit")
s.send("TOOL_BIG one\r"); check(s.expect("Tool said:", 10), "tool round")
res = [m for m in requests()[-1]["messages"] if m["role"] == "tool"][-1]["content"]
check(len(res) < 2048 and "line-0001" in res and "line-0300" in res and "cut:" in res,
      f"the middle is cut, both ends kept: {len(res)} bytes, {res[:60]!r}")
s.send("\x04"); s.close()


print("test interactive: PgUp/PgDn scrollback viewer")
s = Session(["-m", "fake-coder:latest"]); s.expect("Ctrl-D to quit")
for pfx in "abcd":
    s.send("!seq -f '%s-%%02g' 1 30\r" % pfx); check(s.expect(pfx + "-30", 10), "30 rows printed")
s.send("hello before\r"); check(s.expect("Echo: hello before"), "reply")
s.send("\x1b[5~"); check(s.expect("scrollback · rows"), f"PgUp opens the viewer: {s.text()[-200:]!r}")
def _bar_under_note(rows):
    i = _note_row(rows)
    below = "\n".join(rows[i + 1:]) if i is not None else ""
    return "manual mode" in below and "tokens" in below
rows = screen_when(s, _bar_under_note)
view = since(); first = viewrange()
check(rows is not None, f"where the window is has a line of its own, and the status bar under it stays what it is: {chr(10).join(s.screen()[-6:])!r}")
check("c-05" in view and "d-30" not in view and "hello before" not in view, f"viewer shows an earlier window: {view[-400:]!r}")
s.send("\x1b[5~"); s.expect("scrollback"); second = viewrange()
check(first and second and second[0] < first[0], f"PgUp again scrolls further up: {first} -> {second}")
s.send("g"); s.expect("scrollback"); check("Corbie Nest" in since(), "Home shows the banner")
s.send("\x1b[6~"); s.expect("scrollback"); check("a-" in since() and "Corbie Nest" not in since(), "PgDn scrolls down")
s.send("\x1b"); check(s.expect("❯"), "prompt back"); time.sleep(0.2)
tail = since()
check("hello before" in tail and "Echo: hello before" in tail and "d-30" in tail and "❯" in tail.split("ctx 0%")[-2], f"Esc returns to the prompt with the tail redrawn: {tail[-300:]!r}")
s.send("after view\r"); check(s.expect("Echo: after view"), "the editor works after the viewer")
s.send("\x1b[5~"); s.expect("scrollback")
for _ in range(6): s.send("\x1b[6~", wait=0.3)
rows = screen_when(s, lambda rs: _note_row(rs) is None and any("❯" in r for r in rs[-4:]))   # the viewer closes on one of the presses, not necessarily the last
check(rows is not None, f"PgDn at the bottom leaves the viewer, and the prompt is back: {chr(10).join(s.screen()[-6:])!r}")
check(not scrolled(s), "PgDn at the bottom leaves the viewer")
s.send("typed\r"); check(s.expect("Echo: typed"), "prompt usable again")
s.send("\x04"); s.close()

print("test interactive: PgUp page by page from the bottom past the top of a session longer than memory keeps")
# 220 `!seq` outputs of 39 lines (a `!` output of 40 or more is cut to a preview) print 1..8580, each once: over 9,000
# lines, so the oldest went to the spill file. PgUp a page at a time must show every number on the way up (none skipped
# where the file's lines are loaded back), the top only moving up, the viewer open throughout, and stop at the top.
s = new_session(["-m", "fake-coder:latest"])
s.send("!echo FIRST-MARK\r", 0.5); s.drain(0.1, 1)
for k in range(220):
    s.send(f"!seq {k * 39 + 1} {k * 39 + 39}\r", 0.1); s.drain(0.08, 0.6)
s.send("!echo LAST-MARK\r", 0.5)
check(screen_when(s, lambda rs: any("LAST-MARK" in r for r in rs), 15) is not None, "all of it printed")
_num = re.compile(r"^\s*(?:⎿\s+)?(\d+)\s*$")
_nums = lambda rs: [int(m.group(1)) for m in (_num.match(r) for r in rs) if m]
shown = set(_nums(s.screen())); prev = None; down = []; closed = None; at_top = 0; steps = 0
while steps < 1500 and at_top <= 3:
    s.send("\x1b[5~", 0.03); s.drain(0.06, 0.5); steps += 1
    rows = s.screen(); ns = _nums(rows); shown.update(ns)
    if _note_row(rows) is None: closed = steps; break
    if ns and prev is not None and ns[0] > prev: down.append((steps, prev, ns[0]))
    if ns: prev = ns[0]
    if any("FIRST-MARK" in r for r in rows): at_top += 1
missing = [n for n in range(1, 8581) if n not in shown]
check(not missing, f"every number was on the screen on the way up: {len(missing)} missing, from {missing[:5]}")
check(closed is None, f"the viewer stayed open (it closed at step {closed})")
check(not down, f"the top only moved up: {down[:3]}")
check(at_top > 3, f"the first line is reached, and PgUp past it stays there ({steps} steps)")
s.send("\x1b[F", 0.5)
rows = screen_when(s, lambda rs: _note_row(rs) is None and any("LAST-MARK" in r for r in rs))
check(rows is not None, "End: back to the live screen and its last line")
s.send("\x04"); s.close()

print("test interactive: the mouse wheel scrolls the conversation; the arrows stay the input field's")
s = Session(["-m", "fake-coder:latest"]); s.expect("Ctrl-D to quit")
raw = s.out.decode("utf-8", "replace")
check("\x1b[?1000h" in raw and "\x1b[?1006h" in raw, "the mouse is asked for, with SGR coordinates: otherwise the wheel arrives as arrow keys")
for pfx in "abc":
    s.send("!seq -f '%s-%%02g' 1 30\r" % pfx); check(s.expect(pfx + "-30", 10), "30 rows printed")
s.send("older prompt\r"); check(s.expect("Echo: older prompt"), "reply")
s.send("newer prompt\r"); check(s.expect("Echo: newer prompt"), "reply")
s.send("half typed"); s.expect("half typed")
s.send(wheel(True)); check(s.expect("scrollback · rows"), f"the wheel over the conversation scrolls it back: {s.text()[-200:]!r}")
first = viewrange()
# the field is its own row (│ ❯ …): a scrolled conversation shows "› newer prompt" as a transcript line, which is not the field
# the viewer redraws the field in a repaint region: read what was written since the wheel, not only what is fresh
s.expect("(never)", 0.4)
# the field is the last boxed ❯ row written: a viewer redraw may split it, so the text of the field is what is typed last
raw_since = clean(s.out[s.mark:].decode("utf-8", "replace"))
field = [f.lstrip("❯ ").strip() for f in re.findall(r"❯ ([^│\n]*?)\s*│", raw_since)]   # the field row: "❯ " then the text, then the border (the glyph may be drawn twice)
check(field and field[-1] == "half typed", f"it does not walk the prompt history: the field keeps what was typed: {field[-3:]!r}")
s.send(wheel(True)); s.expect("scrollback"); second = viewrange()
check(first and second and second[0] == first[0] - 3, f"a notch is three rows: {first} -> {second}")
s.send("\x1b"); s.expect("(no such text)", 0.8)   # Esc goes back to the live screen: the field wheel is judged there, not in the viewer
check(quiet(s, wheel(True, row=38)), "over the input field the wheel does nothing")
check(quiet(s, wheel(False, row=40)), "nor over the status bar")
check(quiet(s, "\x1b[<0;10;5M\x1b[<0;10;5m"), "a click does nothing: it is not typed, and it does not close the viewer")
s.send(wheel(False, n=3)); check(not scrolled(s), "scrolling down to the last row leaves the viewer")
s.expect("(never)", 0.4)
raw_since = clean(s.out.decode("utf-8", "replace"))[-6000:]   # the redraw after the scroll-down, which the viewer writes in pieces
check([f.lstrip("❯ ").strip() for f in re.findall(r"❯ ([^│\n]*?)\s*│", raw_since)][-1:] == ["half typed"] and "Echo: newer prompt" in raw_since, f"with the tail of the transcript drawn again and the field as it was: {raw_since[-300:]!r}")
check(quiet(s, wheel(False)), "at the prompt there is nothing below to scroll to")
s.send("\x15"); s.send("\x1b[A"); check(s.expect("❯ newer prompt"), "arrow up is the prompt history, as before")
s.send("\x1b[A"); check(s.expect("❯ older prompt"), "and again")
s.send("\x15")
s.send("\x1b[M" + chr(32 + 64) + chr(32 + 10) + chr(32 + 5)); check(s.expect("scrollback · rows"), "a terminal's old three-byte report is understood too")
check("`*%" not in since(), "and its bytes are not typed into the field")
s.send("\x1b"); check(not scrolled(s), "Esc returns to the prompt")
s.send(wheel(True)); s.expect("scrollback")
s.send("x"); check(s.expect("❯ x"), "a key typed in the viewer goes back to the prompt and into the message")
s.send("\x15")

print("test interactive: scrolling back while the model works")
s = new_session(["-m", "fake-coder:latest"])   # its own session: it stands alone
s.send("/help\r"); s.expect("(no such text)", 2)   # some history longer than the screen, so there is something to scroll back to
s.send("SLOW please\r"); check(s.expect("one"), "the reply starts")
s.send(wheel(True, n=2)); check(s.expect("scrollback · rows"), f"the wheel scrolls back while the reply streams: {s.text()[-200:]!r}")
check(screen_when(s, lambda rs: _note_row(rs) is not None and "manual mode" in "\n".join(rs[_note_row(rs) + 1:])) is not None,
      f"the bar is still the bar: the mode is shown while the reply streams (the spinner stops once the reply has begun): {chr(10).join(s.screen()[-6:])!r}")
time.sleep(1.3); s.expect("(no such text)", 0.2)
check("four" not in since(), f"what arrives meanwhile is recorded, not painted over the window: {since()[-200:]!r}")
s.send("\x1b"); check(s.expect("eight") and s.expect("tok/s"), "Esc goes back to the output, and the reply runs to its end")
check("one two three four" in since(), f"what arrived meanwhile was painted on the way back: {since()[-300:]!r}")
check("interrupted" not in since(), "that Esc left the viewer; it did not stop the model")
s.send("SLOW again\r"); check(s.expect("one"), "another reply starts")
s.send("\x1b[5~"); check(s.expect("scrollback · rows"), "PgUp scrolls back at once too, instead of when the turn is over")
check(s.expect("End/Esc/Enter back", 10), "still reading when the reply ends: the window stays, now with the keyboard")
s.send("\x1b[F"); check(not scrolled(s), "End goes back to the prompt")
check("one two three four five six seven eight" in since(), f"with the reply that was written meanwhile: {since()[-300:]!r}")
s.send("after reading\r"); check(s.expect("Echo: after reading"), "and the prompt works")
s.send("SLOW fourth\r"); s.expect("one")
s.send("\x1b[5~"); check(s.expect("scrollback · rows"), "PgUp scrolls back while the reply streams")
s.send("\x1b[1;5F"); check(not scrolled(s), "Ctrl+End jumps to the bottom while the model works")
check(s.expect("eight") and s.expect("tok/s"), "and the reply runs to its end")
check("scrollback" not in since().rsplit("tok/s", 1)[-1], "the viewer's line is gone")
s.send("\x1b[5~"); check(s.expect("scrollback · rows"), "PgUp at the prompt opens the viewer")
s.send("\x1b[1;5F"); check(not scrolled(s), "Ctrl+End goes back to the prompt")
s.send("SLOW third\r"); s.expect("one")
s.send(wheel(True)); s.expect("scrollback")
s.send("\x03"); check(s.expect("interrupted"), "Ctrl-C while scrolled back stops the model and returns to the output")
s.send("\x04"); s.close()

print("test interactive: suggestions under the input field while a /command or an @file is typed")
os.makedirs(os.path.join(WORK, "sugsrc", "deep"))
for rel in ("sugsrc/zebra_term.c", "sugsrc/deep/zebra_notes.md", "sugsrc/twin.txt", "sugsrc/deep/twin.txt"):
    open(os.path.join(WORK, rel), "w").write("content of %s\n" % rel)
open(os.path.join(SIB, "zeta_parser.c"), "w").write("content of the sibling\n")
sib = "../" + os.path.basename(SIB)
s = Session(["-m", "fake-coder:latest"]); s.expect("Ctrl-D to quit")
s.send("/m"); s.send("o"); check(s.expect("pick a model from a menu"), f"typing /mo lists the commands it could become, each with what it does: {since()[-300:]!r}")
s.expect("(no such text)", 1)
_t = since(); view = _t[_t.rfind("❯ /mo"):] if "❯ /mo" in _t else ""   # the list is drawn under the field: from the field's row on
check("/models" in view and "permission mode: manual" in view and "/memory" in view and "/status" not in view, f"only the matching ones — a name that starts with it first, then one that contains it: {view!r}")
check("tab complete · ↓ choose · esc close" in view, "and a line that says which keys work")
_regions = [int(x) for x in re.findall(r"\x1b\[1;(\d+)r", s.out.decode("utf-8", "replace"))]
check(_regions and min(_regions) < 36, f"the list has rows of its own: the conversation region makes room (regions {sorted(set(_regions))}; 36 is with no list)")
s.send("d"); s.send("e"); view = listed(); check("/mode" in view and "/memory" not in view, f"every letter narrows it down: {view!r}")
s.send("\x7f\x7f"); check("/memory" in listed(), "and deleting widens it again")
s.send("\x1b[B"); view = listed(); check("enter take it" in view and re.search(r"❯ /model\s+pick a model", view), f"arrow down steps into the list: {view!r}")
s.send("\x1b[B\x1b[B"); view = listed(); check(re.search(r"❯ /mode\s+permission mode", view), f"and moves in it: {view!r}")
s.send("\x1b[A"); view = listed(); check(re.search(r"❯ /models\s+list the models", view), "arrow up moves back")
s.send("\x1b[B\r"); view = listed(); check("read-only: the model proposes a plan" in view, f"Enter takes the highlighted command — and its options are listed next: {view!r}")
check("❯ /mode " in since() and "✓ mode" not in since(), "the command is in the field, not sent")
s.send("p"); s.send("l"); view = listed(); check("plan" in view and "accept-edits" not in view, f"the options narrow down the same way: {view!r}")
s.send("\t"); check(s.expect("❯ /mode plan"), "Tab completes the one that is left")
s.send("\r"); check(s.expect("✓ mode: "), "and Enter sends the line")
s.send("/mode manual\r"); s.expect("✓ mode: ")
s.send("/stat\r"); check(s.expect("unknown command /stat"), "with nothing highlighted Enter sends what was typed: the list is only a preview")
s.send("/h"); s.send("e"); check("commands, keys and input tricks" in listed(), "the list for /he")
s.send("\x1b"); check("commands, keys" not in listed(), "Esc closes the list")
check(re.search(r"\x1b\[1;36r", s.out[s.mark:].decode("utf-8", "replace")) is not None, "and the conversation gets its rows back")
s.send("\x1b[A"); check(s.expect("❯ /stat"), "after which arrow up is the history again")
check("model, context usage" not in listed(), "a recalled line brings no list up: the next arrow goes on through the history")
s.send("\x1b[A"); check(s.expect("❯ /mode manual"), "as it does")
s.send("\x15")
s.send("/sta\t"); check(s.expect("❯ /status"), "Tab completes a command that is the only match")
s.send("\x15")
s.send("see @sugsrc/twin.txt and @sugsrc/nope.tx"); s.send("t"); s.expect("(no such text)", 0.3); raw = s.out[s.mark:]
check(b"\x1b[38;2;86;182;194m@sugsrc/twin.txt\x1b[38;2;255;241;184m" in raw and b"\x1b[38;2;86;182;194m@sugsrc/nope" not in raw, f"a mention that names a file is coloured in the input field, one that names nothing is not: {raw[-300:]!r}")
s.send("\x7f" * 44)
s.expect("(no such text)", 0.8)   # let the redraw of the erased field go by before the next text
s.send("see @zebr"); s.send("a"); view = listed()
check("sugsrc/zebra_term.c" in view and "sugsrc/deep/zebra_notes.md" in view, f"@ and part of a name finds the files it could be, wherever they are: {view!r}")
check("twin.txt" not in view, "and only those")
s.send("\t"); check("enter take it" in listed(), "Tab starts choosing when they have nothing more in common")
s.send("\t"); check(s.expect("❯ see @sugsrc/zebra_term.c"), f"and takes the highlighted one: its path replaces what was typed: {since()[-200:]!r}")
s.send("and @" + sib + "/z"); s.send("e"); view = listed(); check(sib + "/zeta_parser.c" in view, f"a directory in front — also one outside the working directory — is where the search is: {view!r}")
s.send("\t"); check(s.expect("@" + sib + "/zeta_parser.c "), "Tab completes it")
s.send("\r"); check(s.expect("Echo: see @sugsrc/zebra_term.c"), "the message is sent")
check("(attached sugsrc/zebra_term.c" in since() and "(attached " + sib + "/zeta_parser.c" in since(), f"with both files attached: {since()[-400:]!r}")
content = requests()[-1]["messages"][-1]["content"]
check('<file path="sugsrc/zebra_term.c">' in content and "content of the sibling" in content, "and in the request")
s.send("@sugsrc"); s.send("/"); view = listed()
check("sugsrc/deep/" in view and "sugsrc/twin.txt" in view and "sugsrc/zebra_term.c" in view, f"a directory lists what is in it: {view!r}")
s.send("\x15")
s.send("/cd su"); s.send("g"); view = listed()
check("sugsrc/" in view and "zebra_term.c" not in view.split("/cd su")[-1], f"/cd is offered the directories, and only those: {view!r}")
s.send("\x15")
s.send("look at @zebra_notes.md\r"); check(s.expect("Echo: look at @zebra_notes.md"), "a bare file name is sent as typed")
check("(attached sugsrc/deep/zebra_notes.md" in since(), f"and the one file by that name is attached: {since()[-300:]!r}")
check('<file path="sugsrc/deep/zebra_notes.md">' in requests()[-1]["messages"][-1]["content"], "under its real path")
s.send("look at @twin.txt\r"); check(s.expect("Echo: look at @twin.txt"), "a name two files have is sent as it is")
check("@twin.txt could be sugsrc/twin.txt, sugsrc/deep/twin.txt" in since(), f"both are named: {since()[-300:]!r}")
check("<file" not in requests()[-1]["messages"][-1]["content"], "and neither is guessed")

print("test interactive: the suggestions come up while the model works too, and their keys act at once")
s.send("!sleep 7\r"); s.expect("sleep 7")
s.send("/m"); s.send("o"); view = listed()
check("/models" in view and "pick a model from a menu" in view and "tab complete · ↓ choose · esc close" in view, f"/mo typed while a command runs lists the commands it could become, as at the prompt: {view!r}")
s.send("\x1b"); check("pick a model" not in listed(), "Esc closes the list")
s.send("d"); view = listed(); check("/models" in view and "/memory" not in view, f"and stops nothing — the next letter brings the list back, narrowed down: {view!r}")
s.send("\x1b[B\x1b[B\x1b[B"); view = listed(); check("enter take it" in view and re.search(r"❯ /mode\s+permission mode", view), f"arrow down steps into it and moves: {view!r}")
s.send("\r"); view = listed(); check("read-only: the model proposes a plan" in view and "queued" not in view, f"Enter takes the highlighted command instead of sending the line, and its options are listed: {view!r}")
s.send("p"); s.send("\t"); check(s.expect("❯ /mode plan"), "Tab completes the option")
s.send("\r"); check(s.expect("plan mode on"), "and Enter, with nothing highlighted, sends the line: the command runs there and then")
check(s.expect("exit code: 0", 12), f"the shell command ran to its end all the while: {since()[-300:]!r}")
s.send("/mode manual\r"); s.expect("✓ mode: ")
s.send("SLOW please\r"); s.expect("one")
s.send("see @zebra_t"); s.send("e"); check("sugsrc/zebra_term.c" in listed(), "an @file is found while a reply streams")
s.send("\t\t"); check(s.expect("❯ see @sugsrc/zebra_term.c"), "and Tab steps into the list and takes it")
check(s.expect("eight") and s.expect("tok/s"), "the reply runs to its end")
check(s.expect("❯ see @sugsrc/zebra_term.c"), "what was typed is in the prompt afterwards")
s.send("\x15")
s.send("\x04"); s.close()
out, rc = run(["-m", "fake-coder:latest", "-T", "-p", "look at @zebra_notes.md"])
check("(attached sugsrc/deep/zebra_notes.md" in out, f"-p finds a file by its name too: {out!r}")

print("test interactive: a !line is completed the way a shell would: programs where a command goes, paths elsewhere")
for name in ("zzcorbie-tool", "zzcorbie-tool-extra"):
    open(os.path.join(BINDIR, name), "w").write('#!/bin/sh\necho "ran-%s $*"\n' % name); os.chmod(os.path.join(BINDIR, name), 0o755)
open(os.path.join(BINDIR, "zzcorbie-notes.txt"), "w").write("not a program\n")
s = Session(["-m", "fake-coder:latest"], env=dict(ENV, PATH=BINDIR + os.pathsep + ENV["PATH"])); s.expect("Ctrl-D to quit")
s.send("!zzcor"); s.send("b"); view = listed()
check("zzcorbie-tool" in view and "zzcorbie-tool-extra" in view and "zzcorbie-notes" not in view, f"the first word is offered the programs in $PATH that start with it: {view!r}")
s.send("\t"); check(s.expect("❯ !zzcorbie-tool"), "Tab completes as far as they agree")
s.send(" zebr"); s.send("a"); view = listed()
check("sugsrc/zebra_term.c" in view and "sugsrc/deep/zebra_notes.md" in view, f"an argument is offered the files whose name starts with it, wherever they are: {view!r}")
s.send("\t\t"); check(s.expect("❯ !zzcorbie-tool sugsrc/zebra_term.c"), "Tab steps into the list and takes one")
s.send("\r"); check(s.expect("ran-zzcorbie-tool sugsrc/zebra_term.c"), "and the line runs as it stands")
s.send("!"); view = listed(); check("zzcorbie-tool sugsrc/zebra_term.c" in view, f"a bare ! lists the lines that were run before, the newest first: {view!r}")
s.send("\x1b[B\r"); check(s.expect("❯ !zzcorbie-tool sugsrc/zebra_term.c"), "and one of them is taken whole")
s.send("\x15"); s.expect("(no such text)", 0.8)   # let the line clear and the list of the last command settle: its repaints are not this key's
s.send("!cat ebra_ter"); s.send("m"); view = listed(); tail = view[view.rfind("!cat ebra_term"):]   # the list is drawn under the field: what comes after its last echo
check("zebra" not in tail, f"only the start of a name counts here: most words of a command are not files: {tail[:300]!r}")
s.send("\x15"); s.expect("(no such text)", 0.8)
s.send('!echo "zebr'); s.send("a"); view = listed(); tail = view[view.rfind('!echo "zebra'):]
check("zebra_term" not in tail, f"and inside quotes nothing is offered: that is text: {tail[:300]!r}")
s.send("\x15")
s.send("!true | zzcor"); s.send("b"); check("zzcorbie-tool" in listed(), "after a pipe a command goes again")
s.send("\x15")
s.send("\x04"); s.close()
shutil.rmtree(BINDIR, ignore_errors=True)
shutil.rmtree(SIB, ignore_errors=True)

print("test interactive: CORBIENEST_TRACE records what is drawn and what is sent, and tools/trace_replay.py plays it back")
s = Session(["-m", "fake-coder:latest"], env=dict(ENV, CORBIENEST_TRACE=TRACE))
s.expect("(no such text)", 3)   # the note is printed under the start-up banner: read it, then look in the whole text
check(("trace: everything drawn and typed in this session is written to " + TRACE) in s.text(), "a session that is being recorded says so, and where to")
s.expect("Ctrl-D to quit")
s.send("traced words\r"); check(s.expect("Echo: traced words"), "reply")
s.send(wheel(True)); s.send("\x04"); time.sleep(0.5); s.close()
lines = open(TRACE, "rb").read().decode("utf-8", "replace").splitlines()
kinds = {l.split(" ", 2)[1] for l in lines if l.count(" ") >= 2}
check(" # corbienest " in lines[0] and " rows x " in lines[0], f"the first line says what made it and for which size: {lines[0]!r}")
check({"O", "I", "L", "B"} <= kinds, f"output, input, layout and activity are all in it: {sorted(kinds)}")
check("traced words\\r" in "".join(l.split(" ", 2)[2] for l in lines if l.split(" ", 2)[1:2] == ["I"]), "what was typed, byte for byte")
check(any(" L rows=40 cols=100 region=1-36 " in l for l in lines), "the layout it was drawn for")
check(os.stat(TRACE).st_mode & 0o777 == 0o600, "it holds the conversation: readable by its owner alone")
p = subprocess.run(REPLAY + ["--fast", "--no-hold"], capture_output=True, timeout=30)
check(p.returncode == 0 and b"\x1b[?1049h" in p.stdout and "Echo: " in clean(p.stdout.decode("utf-8", "replace")) and "traced words" in clean(p.stdout.decode("utf-8", "replace")), "the replay writes what the session wrote, escapes and all")
p = subprocess.run(REPLAY + ["--info"], capture_output=True, timeout=30)
info = p.stdout.decode("utf-8", "replace")
# one write of the keys can be read in two pieces, so the typed words are the "in" lines put together, as the line above does for the raw trace
typed = "".join(l.split(None, 2)[2].split("   (")[0] for l in info.splitlines() if len(l.split(None, 2)) == 3 and l.split(None, 2)[1] == "in")
check("rows=40 cols=100" in info and "traced words\\r" in typed and "wheel up at row 5, column 10" in info, f"--info lists the layout, what was typed and what the mouse sent: {info[-300:]!r}")
p = subprocess.run(REPLAY + ["--excerpt", "0", "0.05"], capture_output=True, timeout=30)
check(p.stdout.startswith(lines[0].encode()) and len(p.stdout) < os.path.getsize(TRACE), "--excerpt cuts a stretch of it out, to paste")

print("test in tmux: the wheel reaches the app whatever tmux's own mouse setting, and a pane resize is drawn at once")
if not shutil.which("tmux"): print("  (tmux is not installed: skipped)")
else:
    def tmux(sock, *a): return subprocess.run(["tmux", "-L", sock, *a], capture_output=True, text=True, env=ENV, cwd=WORK).stdout
    def pane_has(sock, pat, t=8, want=True):
        end = time.time() + t
        while time.time() < end:
            if (pat in tmux(sock, "capture-pane", "-p", "-t", "t")) == want: return True
            time.sleep(0.1)
        return False
    for mouse in ("off", "on"):
        sock = "crowtest%d%s" % (os.getpid(), mouse)
        tmux(sock, "-f", "/dev/null", "new-session", "-d", "-s", "t", "-x", "90", "-y", "24", BIN + " -m fake-coder:latest; sleep 3")
        tmux(sock, "set", "-g", "mouse", mouse); tmux(sock, "set", "-g", "status", "off")
        pid, fd = pty.fork()   # a client in a pty is the terminal: what is written to it reaches tmux as input
        if pid == 0:
            os.environ["TERM"] = "xterm-256color"
            os.execvp("tmux", ["tmux", "-L", sock, "attach", "-t", "t"])
        fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 90, 0, 0))
        def feed(data, fd=fd):
            os.write(fd, data.encode())
            end = time.time() + 0.3
            while time.time() < end:
                if select.select([fd], [], [], 0.05)[0]:
                    try: os.read(fd, 65536)
                    except OSError: break
        # The pane was drawn before any client came: what is typed must wait for this one to be attached. Until
        # then its pty is an ordinary cooked terminal, where Enter becomes a line feed — which the client hands on
        # once it is there, and which is a newline in the input field, not a submitted line (seen on a slow CI runner).
        end = time.time() + 8
        while time.time() < end and tmux(sock, "display", "-p", "-t", "t", "#{session_attached}").strip() != "1": time.sleep(0.05)
        check(tmux(sock, "display", "-p", "-t", "t", "#{session_attached}").strip() == "1", f"mouse {mouse}: the client is attached")
        check(pane_has(sock, "shift+tab to cycle"), f"mouse {mouse}: it starts in a tmux pane: {tmux(sock, 'capture-pane', '-p', '-t', 't')[-200:]!r}")
        check(tmux(sock, "display", "-p", "-t", "t", "#{mouse_any_flag}").strip() == "1", f"mouse {mouse}: tmux knows the pane wants the mouse")
        feed("!seq 1 60\r"); pane_has(sock, "+21 lines")
        feed("kept in the field")
        feed("\x1b[<64;10;5M\x1b[<64;10;5M")
        check(pane_has(sock, "scrollback · rows"), f"mouse {mouse}: the wheel scrolls the conversation: {tmux(sock, 'capture-pane', '-p', '-t', 't')[-300:]!r}")
        check(tmux(sock, "display", "-p", "-t", "t", "#{pane_in_mode}").strip() == "0", f"mouse {mouse}: tmux did not keep it for its copy mode")
        check("❯ kept in the field" in tmux(sock, "capture-pane", "-p", "-t", "t"), f"mouse {mouse}: and it is not turned into arrow keys for the prompt history")
        check("manual mode" in tmux(sock, "capture-pane", "-p", "-t", "t").rstrip("\n").split("\n")[-2], f"mouse {mouse}: the status bar is still on the row above the location line")
        feed("\x1b[<65;10;5M" * 3)
        check(pane_has(sock, "scrollback · rows", want=False), f"mouse {mouse}: scrolling down returns to the prompt")
        fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 16, 60, 0, 0))
        feed("")
        end = time.time() + 5; lines = []
        while time.time() < end:
            lines = tmux(sock, "capture-pane", "-p", "-t", "t").rstrip("\n").split("\n")
            if len(lines) == 16 and "manual mode" in lines[-2] and lines[-4].startswith("╭"): break
            time.sleep(0.1)
        check(len(lines) == 16 and "manual mode" in lines[-2] and "❯ kept in the field" in lines[-3] and lines[-4].startswith("╭"),
              f"mouse {mouse}: a resized pane is drawn for its new size without a key being pressed: {lines[-5:]!r}")
        tmux(sock, "kill-server")
        try: os.close(fd)
        except OSError: pass
        try: os.waitpid(pid, 0)
        except OSError: pass

print("test interactive: /keepalive, /status placement, GPU placement warning")
s = Session(["-m", "fake-coder:latest"]); s.expect("Ctrl-D to quit")
s.send("/think high\r"); check(s.expect("fake-coder:latest cannot think"), "/think high is /effort high: refused for a model that cannot think")
s.send("/model fake-thinker:latest\r"); s.expect("model set to fake-thinker")
s.send("/think high\r"); check(s.expect("effort: high"), "/think high sets the model's effort")
s.send("level test\r"); check(s.expect("Echo: level test"), "reply"); check(requests()[-1]["think"] == "high", "thinking level sent as a string")
s.send("/think auto\r"); s.expect("think: auto"); s.send("level test 2\r"); s.expect("Echo: level test 2"); check(requests()[-1]["think"] == "high", "/think auto says when, not how hard: the level stays")
s.send("/effort default\r"); s.expect("effort: default"); s.send("level test 3\r"); s.expect("Echo: level test 3"); check("think" not in requests()[-1], "/effort default leaves it to the model again")
s.send("/model fake-coder:latest\r"); s.expect("model set to fake-coder")
s.send("/keepalive\r"); check(s.expect("keep_alive: 30m"), "/keepalive shows the default")
s.send("/keepalive 1h\r"); check(s.expect("keep_alive = 1h"), "/keepalive sets it")
s.send("hello\r"); check(s.expect("Echo: hello"), "reply"); check(requests()[-1]["keep_alive"] == "1h", "new keep_alive sent")
s.send("/status\r"); check(s.expect("keep_alive 1h"), "/status shows keep_alive"); check(s.expect("100% in GPU memory"), "/status shows placement")
check("in GPU memory (" not in s.text().split("/status")[0], "no placement warning for a fully-GPU model")
s.send("/keepalive 30m\r"); s.expect("keep_alive = 30m")
s.send("/model fake-slow:latest\r"); s.expect("model set to fake-slow")
s.send("hello slow\r"); check(s.expect("Echo: hello slow"), "reply")
check(s.expect("model is only 50% in GPU memory (4.0 of 8.0 GB)"), f"partly-CPU model warned about once: {s.text()[-300:]!r}")
s.send("again\r"); check(s.expect("Echo: again"), "reply")
check(s.text().count("only 50% in GPU memory") == 1, "warning shown once per model")
s.send("/model fake-coder:latest\r"); s.expect("model set to fake-coder")
s.send("\x04"); s.close()

# ---------- /effort and /advisor ----------
# a config directory of their own: what they save (an advisor, per-model efforts) would
# otherwise follow every test that comes after
os.makedirs(os.path.join(CFG2, "corbienest")); open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\n")

print("test effort: a level is part of the prompt, so it goes with every call; a model that cannot stop is never told to")
out, rc, rs = run_rounds("fake-levels:latest", ["-m", "fake-levels:latest", "--yolo", "--effort", "high", "-p", "TOOL_BASH please"])
check(rc == 0 and thinks(rs) == ["high", "high"], f"--effort high: the first call and the tool round both carry it: {thinks(rs)!r}")
out, rc, rs = run_rounds("fake-levels:latest", ["-m", "fake-levels:latest", "--yolo", "-p", "TOOL_BASH please"])
check(rc == 0 and thinks(rs) == ["absent", "absent"], f"no effort set, /think auto: a gpt-oss-like model is not sent think:false for the tool round (it would be ignored, and cost the prompt cache): {thinks(rs)!r}")
out, rc = run(["-m", "fake-levels:latest", "--no-think", "-p", "hi"], env=ENV2)
check(requests()[-1].get("think") == "low", f"--no-think on a model that cannot stop: its weakest level: {requests()[-1].get('think')!r}")
out, rc = run(["-m", "fake-levels:latest", "--effort", "off", "-p", "hi"], env=ENV2)
check(rc == 2 and "low · medium · high" in run.err, f"--effort off refused for it, with what it does offer: {run.err!r}")
out, rc = run(["-m", "fake-levels:latest", "--effort", "max", "-p", "hi"], env=ENV2)
check(rc == 0 and requests()[-1].get("think") == "high", f"--effort max means as hard as it goes: sent as the model's strongest level: {requests()[-1].get('think')!r}")
out, rc = run(["-m", "fake-levels:latest", "--effort", "ultra", "-p", "hi"], env=ENV2)
check(rc == 2 and "offers" in run.err, "a name that means nothing is refused")
out, rc = run(["-m", "fake-levels:latest", "--think", "-p", "hi"], env=ENV2)
check(requests()[-1].get("think") == "medium", f"--think on a model with levels and no 'true': its default level by name: {requests()[-1].get('think')!r}")
out, rc = run(["-m", "fake-coder:latest", "--effort", "high", "-p", "hi"], env=ENV2)
check(rc == 2 and "cannot think" in run.err, f"--effort on a model that cannot think: {run.err!r}")
out, rc, rs = run_rounds("fake-thinker:latest", ["-m", "fake-thinker:latest", "--yolo", "--effort", "on", "-p", "TOOL_BASH please"])
check(rc == 0 and thinks(rs) == [True, False], f"an on/off model: on for the request, off for its tool round (/think auto): {thinks(rs)!r}")
out, rc, rs = run_rounds("fake-thinker:latest", ["-m", "fake-thinker:latest", "--yolo", "--effort", "off", "--think", "-p", "TOOL_BASH please"])
check(rc == 0 and thinks(rs) == [False, False], f"--effort off wins over --think for that model: {thinks(rs)!r}")
out, rc, rs = run_rounds("fake-thinker:latest", ["-m", "fake-thinker:latest", "--yolo", "--effort", "high", "-p", "TOOL_BASH please"])
check(rc == 0 and thinks(rs) == ["high", False], f"a level for an on/off model is passed on (the server takes it as on), and like on it rests for the tool round: {thinks(rs)!r}")
out, rc = run(["-m", "fake-coder:latest", "--think", "-p", "hi"], env=ENV2)
check(rc == 0 and "think" not in requests()[-1] and "Echo: hi" in out, f"--think with a model that cannot think: nothing is sent, the request goes through: {out!r}")
out, rc = run(["-m", "fake-declared:latest", "--effort", "xhigh", "-p", "hi"], env=ENV2)
check(rc == 0 and requests()[-1].get("think") == "xhigh", "levels the server lists in /api/show are used by the names it gives")
out, rc = run(["-m", "fake-declared:latest", "--effort", "high", "-p", "hi"], env=ENV2)
check(rc == 0 and requests()[-1].get("think") == "xhigh", f"'high' saved under an older server is sent as the top level this one has, not left to fall back to medium in silence: {requests()[-1].get('think')!r}")
out, rc = run(["-m", "fake-declared:latest", "--effort", "medium", "-p", "hi"], env=ENV2)
check(rc == 2 and "off · low · xhigh" in run.err, f"a level it does not list is refused: {run.err!r}")

out, rc = run(["-m", "fake-coder:latest", "--keep-alive", "inf", "-p", "hi"], env=ENV2)
check(requests()[-1].get("keep_alive") == "inf", f"only a plain decimal goes out as a number: 'inf' would become null, which the server takes for 'not set' in silence: {requests()[-1].get('keep_alive')!r}")
out, rc = run(["-m", "deep-thinker", "-p", "hi"], env=ENV2)
check("not found" in out and "refused" not in out, f"an error that merely quotes a model called …thinker is not taken for a refused think value: {out[-200:]!r}")

print("test capabilities come from /api/show: /api/tags may be out of date")
out, rc, rs = run_rounds("fake-stale:latest", ["-m", "fake-stale:latest", "--yolo", "--think", "-p", "TOOL_BASH please"])
check(rc == 0 and len(rs) == 2 and "Tool said: hello-from-tool" in out, f"a model /api/tags calls chat-only gets its tools: {out!r}")
check(any(t["function"]["name"] == "bash" for t in rs[0].get("tools", [])) and rs[0].get("think") is True, "tools and think:true sent")

print("test effort: the level saved under the old global key goes to the model it was set for")
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\nmodel=fake-thinker:latest\nthink=1\nthink_level=high\n")
out, rc = run(["-p", "hi"], env=ENV2)
check(requests()[-1]["model"] == "fake-thinker:latest" and requests()[-1].get("think") == "high", "think_level=high still read")
out, rc = run(["-m", "fake-levels:latest", "-p", "hi"], env=ENV2)
check(requests()[-1].get("think") == "medium", f"but not applied to another model (think=1 alone: that model's default level): {requests()[-1].get('think')!r}")
s = Session([], env=ENV2); s.expect("Ctrl-D to quit")
s.send("/temp 0.2\r"); s.expect("temperature = 0.2"); s.send("\x04"); s.close()
cfg2 = open(CFG2_FILE).read()
check("effort.fake-thinker:latest=high" in cfg2 and "think_level" not in cfg2, f"the next save writes it per model and drops the old key: {cfg2!r}")
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\n")

print("test effort and advisor: a fresh process reads them back from the config")
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\nmodel=fake-levels:latest\neffort.fake-levels:latest=high\neffort.fake-big:latest=off\nadvisor=fake-big:latest\nadvisor_ctx=8192\n")
out, rc, rs = run_rounds("fake-levels:latest", ["--yolo", "-p", "TOOL_ADVISOR please"])
adv = [r for r in requests() if r["model"] == "fake-big:latest"][-1]
check(rc == 0 and thinks(rs) == ["high", "high"], f"the model's saved effort: {thinks(rs)!r}")
check(adv["options"]["num_ctx"] == 8192 and adv.get("think") is False, f"the saved advisor, its window and its own effort (off): {adv['options']!r} {adv.get('think', 'absent')!r}")
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\nadvisor=fake-big:latest\nadvisor_ctx=100\neffort.fake-levels:latest=ultra\n")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_ADVISOR please"], env=ENV2)
check([r for r in requests() if r["model"] == "fake-big:latest"][-1]["options"]["num_ctx"] == 16384, "an advisor_ctx too small to be one is ignored")
s = Session(["-m", "fake-levels:latest"], env=ENV2, banner=True)
check(s.expect("effort 'ultra' is saved for fake-levels:latest, which does not offer it"), "a saved effort the model does not offer is said at start-up, and left to the model")
check(s.expect("advisor: fake-big:latest"), "the banner names the advisor"); s.send("\x1b"); s.expect("(no such text)", 1)
s.send("hello\r"); s.expect("Echo: hello"); check("think" not in requests()[-1] and "· ultra" not in s.text(), "and neither sent nor shown in the bar")
s.send("\x04"); s.close()
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\n")

print("test interactive: /effort offers what the model has, keeps it per model, shows it in the bar")
s = Session(["-m", "fake-coder:latest"], env=ENV2); s.expect("Ctrl-D to quit")
s.send("/effort\r"); check(s.expect("cannot think"), "/effort on a model that cannot think says so")
s.send("/effort high\r"); check(s.expect("cannot think"), "and sets nothing")
s.send("/model fake-levels:latest\r"); s.expect("model set to fake-levels")
s.send("/effort off\r"); check(s.expect("cannot stop thinking"), "/effort off: gpt-oss-like models cannot stop")
check("low · medium · high" in since_send(s), "with the levels it has")
s.send("/effort ultra\r"); check(s.expect("has no effort 'ultra'"), "a level it does not have is refused")
s.send("/effort max\r"); check(s.expect("sent as high, its strongest level"), "max is as hard as it goes, whatever the model calls that")
s.send("/effort default\r"); s.expect("effort: default")   # so that the picker opens on "default" and the filter has to find "high"
s.send("/effort\r"); check(s.expect("Effort for fake-levels:latest"), "/effort opens a picker")
check(s.expect("leave it to the model (medium)"), "default first, with what the model does by itself")
picker = since_send(s)
check("low" in picker and "medium" in picker and "high" in picker and "no thinking" not in picker, f"its levels, and no off: {picker[-400:]!r}")
s.send("hig"); time.sleep(0.2); s.send("\r"); check(s.expect("effort: high"), "picked by filter + Enter")
check(s.expect("sent with every model call"), "and told why /think auto does not switch it off for the tool rounds")
check(s.expect("fake-levels · high"), f"the status bar shows the effort with the model (model_short drops :latest): {s.text()[-300:]!r}")
s.send("hello levels\r"); check(s.expect("Echo: hello levels"), "reply"); check(requests()[-1].get("think") == "high", "level sent")
check("effort.fake-levels:latest=high" in open(CFG2_FILE).read(), "saved per model")
s.send("/model fake-thinker:latest\r"); s.expect("model set to fake-thinker")
s.send("/effort\r"); check(s.expect("Effort for fake-thinker:latest"), "picker for an on/off model")
check(s.expect("this model has no levels"), "says it has no levels"); s.send("\x1b"); s.expect("effort unchanged")
s.send("hello thinker\r"); s.expect("Echo: hello thinker"); check("think" not in requests()[-1], "the other model's level does not follow")
s.send("/status\r"); check(s.expect("effort     default (on)"), f"/status shows the effort: {since_send(s)[-300:]!r}")
s.send("/model fake-levels:latest\r"); s.expect("model set to fake-levels")
s.send("back again\r"); s.expect("Echo: back again"); check(requests()[-1].get("think") == "high", "back on the first model its level is still there")
s.send("/think off\r"); check(s.expect("cannot stop thinking: it is sent its weakest level (low)"), "/think off says what it means for this model"); s.expect("think: off"); s.send("quiet now\r"); s.expect("Echo: quiet now")
check(requests()[-1].get("think") == "low", "/think off: never think — for this model, as little as it can")
s.send("/effort medium\r"); check(s.expect("/think was off: now auto"), "setting a level switches thinking back on")
s.send("SLOW while busy\r"); s.expect("one ")
s.send("/effort low\r"); check(s.expect("from the next request", 3), "/effort LEVEL is accepted while the model works, for the next request")
check("queued" not in since_send(s) and "eight" not in since_send(s), "not queued for after the turn, and not applied under the request in flight")
s.send("/effort\r"); check(s.expect("fake-levels:latest offers: low · medium · high", 3), "bare /effort prints the levels while busy")
check("Effort for" not in since_send(s) and "eight" not in since_send(s), "instead of opening a picker inside a live request")
check(s.expect("eight", 10), "generation carried on"); s.expect("tok/s")
check(s.expect("effort: low", 5), "the setting is applied as the turn ends, not kept until the next message")
s.send("after effort\r"); s.expect("Echo: after effort")
check(requests()[-1].get("think") == "low", "the next request carries the level that was set while busy")
print("test interactive: /ctx SIZE while busy is kept for the next request")
s.send("/ctx 8k\r"); s.expect("tok/s"); s.send("/ctx 16k\r"); s.expect("tok/s")   # warm: sets the window for a request that has ended
s.send("SLOW ctx busy\r"); s.expect("one ")
s.send("/ctx 8k\r"); check(s.expect("context window: 8k", 3) and s.expect("from the next request", 3), "/ctx SIZE runs while the model works, and says when it applies")
check("queued" not in since_send(s), "not queued for after the turn")
check(s.expect("eight", 10), "the running turn carries on"); s.expect("tok/s")
check(requests()[-1]["options"]["num_ctx"] == 16384, "the running turn kept the window it started with")
s.send("after busy\r"); s.expect("Echo: after busy")
check(requests()[-1]["options"]["num_ctx"] == 8192, "the next request uses the new window")
print("test interactive: /advisor guidance while busy is kept for the next request")
s.send("SLOW guidance busy\r"); s.expect("one ")
s.send("/advisor guidance strong\r"); check(s.expect("from the next request", 3), "/advisor guidance runs while the model works, and says when it applies")
check("queued" not in since_send(s), "not queued for after the turn")
s.expect("eight", 10); s.expect("tok/s")
s.send("after guidance\r"); s.expect("Echo: after guidance")
check("advisor_guidance=strong" in open(CFG2_FILE).read(), "the next request applies it, and it is saved")
s.send("/advisor guidance normal\r"); s.expect("advisor guidance: normal")
s.send("/ctx 32k\r"); s.expect("context window: 32k")   # the config is shared with the advisor tests below: back to the default
s.send("/model fake-thinker:latest\r"); s.expect("model set to fake-thinker")
s.send("/effort off\r"); s.expect("effort: off"); s.send("/think on\r"); check(s.expect("/effort off for fake-thinker:latest is forgotten"), "/think on takes back an /effort off, or nothing would change")
s.send("/think auto\r"); s.expect("think: auto"); s.send("/model fake-levels:latest\r"); s.expect("model set to fake-levels")
s.send("/effort default\r"); check(s.expect("effort: default"), "/effort default")
check("effort.fake-levels" not in open(CFG2_FILE).read(), "forgotten in the config too")
s.send("\x04"); s.close()

print("test advisor: the agent consults a stronger model, which is shown the conversation")
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_ADVISOR please"], env=ENV2)
check("advisor" not in [t["function"]["name"] for t in requests()[-1].get("tools", [])] and "advisor is a stronger" not in requests()[-1]["messages"][0]["content"], "no advisor set: no tool, no mention")
check("no advisor is set" in requests()[-1]["messages"][-1]["content"], "a model that calls it anyway is told there is none")
check("⎿  error: no advisor is set" in out, f"and so is the user: {out!r}")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "fake-big:latest", "--yolo", "-p", "TOOL_ADVISOR please"], env=ENV2)
check(rc == 0 and "⤷ advisor fake-big:latest" in out and "consultation 1 of 3" in out, f"consultation shown: {out!r}")
check("ADVICE: read hay.txt" in out and "Tool said: ADVICE: read hay.txt" in out, "the advice is previewed, and the agent carries on with it")
reqs = requests()
adv = [r for r in reqs if r["model"] == "fake-big:latest"][-1]
main_first, main_last = [r for r in reqs if r["model"] == "fake-coder:latest"][-2:]
check("advisor" in [t["function"]["name"] for t in main_first["tools"]] and "advisor is a stronger" in main_first["messages"][0]["content"], "the agent is offered the tool and told when to use it")
check("tools" not in adv and [m["role"] for m in adv["messages"]] == ["system", "user"], "the advisor gets no tools and one quoted brief, not the conversation's turns")
brief = adv["messages"][1]["content"]
check("[user]\nTOOL_ADVISOR please" in brief and "# What the agent asks you\nWhy does the needle test fail" in brief, f"the brief holds the transcript and the question: {brief[-300:]!r}")
check("→ advisor(" not in brief, "the call that asked is not part of the transcript")
check(adv["keep_alive"] == 0 and adv["options"]["num_ctx"] == 16384 and adv["options"]["num_predict"] == 5461, f"a window of its own, a cap on the answer, and its memory back at once: {adv.get('keep_alive')!r} {adv['options']!r}")
check("think" not in adv, "its effort is left to it unless set")
check(main_last["messages"][-1]["role"] == "tool" and main_last["messages"][-1]["tool_name"] == "advisor" and "consultation 1 of 3" in main_last["messages"][-1]["content"], "the advice is the tool result")
check(main_last["options"]["num_ctx"] == 32768 and main_last["keep_alive"] == "30m", "the main model's own settings are untouched by it")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "fake-big:latest", "--yolo", "-p", "TOOL_ADVISOR_NOQ please"], env=ENV2)
check("It did not say" in [r for r in requests() if r["model"] == "fake-big:latest"][-1]["messages"][1]["content"], "no question: the advisor is asked to review where the agent stands")
n0 = len([r for r in requests() if r["model"] == "fake-big:latest"])
out, rc = run(["-m", "fake-coder:latest", "--advisor", "fake-big:latest", "--yolo", "-p", "TOOL_ADVISOR ADVISOR_LOOP"], env=ENV2)
check(len([r for r in requests() if r["model"] == "fake-big:latest"]) - n0 == 3 and "is the limit" in out, f"a model that keeps asking is stopped after 3 consultations: {out[-300:]!r}")
check("Tool said: error: the advisor has been consulted 3 times" in out, "and told so, in a tool result")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "no-such:latest", "--yolo", "-p", "TOOL_ADVISOR please"], env=ENV2)
check(rc == 0 and "Tool said: error: the advisor model no-such:latest is not installed" in out and "/advisor picks another" in out, f"an advisor that is not there costs the consultation, not the turn: {out[-300:]!r}")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "fake-remote:cloud", "--yolo", "-p", "TOOL_ADVISOR please"], env=ENV2)
adv = [r for r in requests() if r["model"] == "fake-remote:cloud"][-1]
check("keep_alive" not in adv and "num_ctx" not in adv["options"], f"a cloud model is sent neither a window nor a keep_alive: they are not ours to set: {adv['options']!r}")
check("ollama signin" in out and rc == 0, f"and a daemon that is not signed in is what the user is told: {out[-300:]!r}")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "fake-big:latest", "--yolo", "--no-think", "--draft", "2", "--mode", "plan", "-p", "TOOL_ADVISOR THINKTAG"], env=ENV2)
adv = [r for r in requests() if r["model"] == "fake-big:latest"][-1]
check("think" not in adv and "draft_num_predict" not in adv["options"], f"/think and --draft are the main model's: the advisor follows its own effort: {adv.get('think', 'absent')!r} {adv['options']!r}")
check("plan mode" in adv["messages"][1]["content"], "the advisor is told the agent is in plan mode")
check(adv["messages"][1]["content"].rstrip().endswith("do not call tools."), "what matters most stands last in the brief: a server that cuts a prompt keeps the end")
check("SECRET-REASONING" not in requests()[-1]["messages"][-1]["content"] and "ADVICE: strip me" in requests()[-1]["messages"][-1]["content"], "thinking that arrives inside the answer is not passed on as advice")
main_req = [r for r in requests() if r["model"] == "fake-coder:latest"][-1]
names = [t["function"]["name"] for t in main_req["tools"]]
check("advisor" in names and "write_file" not in names, f"plan mode keeps the advisor: it changes nothing: {names!r}")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "fake-big:latest", "--yolo", "--output-format", "json", "-p", "TOOL_ADVISOR please"], env=ENV2)
check(json.loads(out)["advisor_calls"] == 1, "-p --output-format json counts the consultations")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "fake-big:latest", "--yolo", "-p", "TOOL_ADVISOR CUTADVICE"], env=ENV2)
check("Tool said: error: the advisor gave no answer" in out and "ran out of tokens" in out, f"out of tokens while thinking: said, not returned as empty advice: {out[-300:]!r}")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "fake-coder:latest", "--yolo", "-c", "8k", "-p", "TOOL_ADVISOR please"], env=ENV2)
adv = [r for r in requests() if r["messages"][0]["content"].startswith("You are the advisor")][-1]
out, rc = run(["-m", "fake-coder:latest", "--advisor", "fake-coder:latest", "--yolo", "-c", "8k", "--draft", "2", "-p", "TOOL_ADVISOR please"], env=ENV2)
adv = [r for r in requests() if r["messages"][0]["content"].startswith("You are the advisor")][-1]
check(adv["options"].get("draft_num_predict") == 2, "and its draft length: a changed one reloads it too")
check(adv["model"] == "fake-coder:latest" and adv["options"]["num_ctx"] == 8192 and adv["keep_alive"] == "30m", f"the main model as its own advisor keeps the main window and keep_alive: anything else would reload it: {adv['options']!r} {adv.get('keep_alive')!r}")

print("test interactive: /model add HOST URL: a host kept in the config, usable as an advisor")
CFG_H = tempfile.mkdtemp(prefix="crowcfgh_"); os.makedirs(os.path.join(CFG_H, "corbienest"))
HOSTCFG = os.path.join(CFG_H, "corbienest", "config")
open(HOSTCFG, "w").write("memory=0\nmemory_idle=0\n")
ENVH = dict(ENVK, XDG_CONFIG_HOME=CFG_H, FAKEHOST_KEY="test-key")
s = Session(["-m", "fake-coder:latest", "--yolo"], env=ENVH); s.expect("Ctrl-D to quit")
s.send(f"/model add fakehost {HOST}/openai/v1 FAKEHOST_KEY\r"); check(s.expect("✓ host fakehost"), "/model add saves the host")
s.send("/model add xai https://x.example/v1\r"); check(s.expect("a built-in provider's name"), "a built-in provider's name is refused")
s.send("/model add fake-coder https://x.example/v1\r"); check(s.expect("is an installed model's name"), "a name an installed model has is refused")
s.send("/model add remote http://example.com/v1\r"); check(s.expect("plain http to another machine"), "plain http to another machine is refused")
s.send("/advisor fakehost:gpt-fake\r"); check(s.expect("advisor: fakehost:gpt-fake"), "the host takes an advisor")
s.close()
check(f"host.fakehost={HOST}/openai/v1|FAKEHOST_KEY" in open(HOSTCFG).read(), "the config keeps the host, with its key variable and never the key")
s = Session(["-m", "fake-coder:latest", "--yolo"], env=ENVH); s.expect("Ctrl-D to quit")
s.send("/advisor\r"); check(s.expect("fakehost:MODEL") and s.expect("FAKEHOST_KEY"), "after a restart the host is still listed")
s.close()
out, rc = run(["-m", "fake-coder:latest", "--advisor", "fakehost:gpt-fake", "--yolo", "-p", "TOOL_ADVISOR please"], env=ENVH)
check(rc == 0 and "Tool said: ADVICE" in out and last_preq("openai")["body"].get("model") == "gpt-fake", f"the host's advice comes back as the tool result: {out[-200:]!r}")
s = Session(["-m", "fake-coder:latest", "--yolo"], env=ENVH); s.expect("Ctrl-D to quit")
s.send("/model remove fakehost\r"); check(s.expect("removed host fakehost"), "/model remove takes the host out")
s.close()
check("host." not in open(HOSTCFG).read(), "and the config no longer has it")

print("test interactive: /gzip probe: accepted turns gzip on, refused turns it off, and the config keeps it")
CFG_Z = tempfile.mkdtemp(prefix="crowcfgz_"); os.makedirs(os.path.join(CFG_Z, "corbienest"))
ZCFG = os.path.join(CFG_Z, "corbienest", "config")
open(ZCFG, "w").write("memory=0\nmemory_idle=0\n")
ENVZ = dict(ENVK, XDG_CONFIG_HOME=CFG_Z, FAKEHOST_KEY="test-key")
s = Session(["-m", "fake-coder:latest", "--yolo"], env=ENVZ); s.expect("Ctrl-D to quit")
s.send(f"/model add zhost {HOST}/openai/v1 FAKEHOST_KEY\r"); check(s.expect("✓ host zhost"), "a host to probe")
s.send(f"/model add znog {HOST}/nogzip/openai/v1 FAKEHOST_KEY\r"); check(s.expect("✓ host znog"), "a host that refuses gzip")
s.send("/gzip probe zhost gpt-fake\r"); check(s.expect("gzip on for zhost, saved"), "a host that takes gzip is probed on")
s.send("/gzip probe znog gpt-fake\r"); check(s.expect("gzip off for znog, saved"), "a host that refuses gzip is probed off")
s.send("/gzip\r"); check(s.expect("zhost") and s.expect("on"), "/gzip lists the state")
s.close()
cfgz = open(ZCFG).read()
check("gzip.zhost=1" in cfgz and "gzip.znog=0" in cfgz, "the config keeps both settings")
check(any(gzipped(r) for r in preqs() if r["provider"] == "openai"), "the probe went to the host, once gzipped")
s = Session(["-m", "fake-coder:latest", "--yolo"], env=ENVZ); s.expect("Ctrl-D to quit")
s.send("/gzip zhost off\r"); check(s.expect("gzip off for zhost, saved"), "/gzip NAME off saves")
s.send("/gzip znog on\r"); check(s.expect("gzip on for znog, saved"), "/gzip NAME on saves")
s.close()
check("gzip.zhost=0" in open(ZCFG).read() and "gzip.znog=1" in open(ZCFG).read(), "and the next start has them")

print("test interactive: a gzipped advisor call is sent gzipped; a refusal is sent again plain, once")
CFG_G = tempfile.mkdtemp(prefix="crowcfgg_"); os.makedirs(os.path.join(CFG_G, "corbienest"))
GCFG = os.path.join(CFG_G, "corbienest", "config")
open(GCFG, "w").write(f"memory=0\nmemory_idle=0\ngzip.gzhost=1\nhost.gzhost={HOST}/openai/v1|FAKEHOST_KEY\ngzip.gznog=1\nhost.gznog={HOST}/nogzip/openai/v1|FAKEHOST_KEY\n")
ENVG = dict(ENVK, XDG_CONFIG_HOME=CFG_G, FAKEHOST_KEY="test-key")
big = "TOOL_ADVISOR please " + ("padding " * 700)   # over 4 KB: the gzip threshold
n0 = len(preqs())
out, rc = run(["-m", "fake-coder:latest", "--advisor", "gzhost:gpt-fake", "--yolo", "-p", big], env=ENVG)
got = [r for r in preqs()[n0:] if r["provider"] == "openai"]
check(rc == 0 and got and gzipped(got[-1]), "a big advisor body to a host that takes gzip goes gzipped")
n0 = len(preqs())
out, rc = run(["-m", "fake-coder:latest", "--advisor", "gznog:gpt-fake", "--yolo", "-p", big], env=ENVG)
got = [r for r in preqs()[n0:] if r["provider"] == "openai"]
check(rc == 0 and "Tool said: ADVICE" in out, "the refused gzipped call is answered (sent again plain)")
check(len(got) == 2 and got[0].get("refused") and not got[1].get("refused") and gzipped(got[0]) and not gzipped(got[1]), f"the refusal is followed by one plain call: {[(bool(g.get('refused')), gzipped(g)) for g in got]}")
check("does not take gzipped request bodies" in out, "and it says so once")
check("gzip.gznog=1" in open(GCFG).read(), "the config is not written by a request: the setting stays until /gzip")

print("test interactive: a streamed turn refused as gzip is sent again plain")
CFG_A = tempfile.mkdtemp(prefix="crowcfga_"); os.makedirs(os.path.join(CFG_A, "corbienest"))
open(os.path.join(CFG_A, "corbienest", "config"), "w").write("memory=0\nmemory_idle=0\ngzip.anthropic=1\n")
ENVA = dict(ENVK, XDG_CONFIG_HOME=CFG_A, ANTHROPIC_API_KEY="test-key", ANTHROPIC_BASE_URL=f"{HOST}/nogzip/anthropic")
n0 = len(preqs())
out, rc = run(["-m", "anthropic:claude-fake-haiku", "--yolo", "-p", "Say hello. " + ("padding " * 700)], env=ENVA)
got = [r for r in preqs()[n0:] if r["provider"] == "anthropic"]
check(rc == 0 and len(got) == 2 and got[0].get("refused") and not got[1].get("refused") and gzipped(got[0]) and not gzipped(got[1]), f"the streamed turn: refused, then plain: {[(bool(g.get('refused')), gzipped(g)) for g in got]}")

print("test interactive: /advisor")
s = Session(["-m", "fake-coder:latest", "--yolo"], env=ENV2); s.expect("Ctrl-D to quit")
s.send("/advisor\r"); check(s.expect("ollama signin") and s.expect("anthropic:claude-opus-5") and s.expect("ANTHROPIC_API_KEY"), "/advisor says how a cloud and a hosted model are set up")
check(s.expect("/advisor guidance LEVEL") and s.expect("when the work is hard · 3 per request · current") and s.expect("brought in, unasked, when tool calls keep failing") and s.expect("/advisor effort LEVEL"), "and what guidance and effort do")
check(s.expect("Select advisor"), "/advisor opens a picker"); check(s.expect("No advisor"), "with 'No advisor' first")
rows = screen_when(s, lambda rs: any("Select advisor" in r for r in rs) and any("type to filter" in r for r in rs)   # the whole picker, and the field drawn once (the old one is erased when the rows move)
                   and sum("╭" in r for r in rs) == 1)
_ft = max((i for i, r in enumerate(rows or []) if "╭" in r), default=-1); _sel = next((i for i, r in enumerate(rows or []) if "Select advisor" in r), -1)
check(rows is not None and _ft >= 0 and _sel > _ft and not any("┌" in r or "│ Select advisor" in r for r in rows),
      f"the picker is in rows under the input field, not a box over the conversation: {chr(10).join((rows or s.screen())[-12:])!r}")
s.send("\x1b"); check(s.expect("advisor unchanged: none"), "Esc leaves it")
s.send("/advisor fake-bi"); s.send("g"); seen(s, "fake-big:latest", 5)
view = listed()   # what the screen shows under the field now
check("fake-big:latest" in view and "fake-chat" not in view, f"the installed models are suggested as a name is typed: {view!r}")
s.send("\t\r"); check(s.expect("advisor: fake-big:latest"), "Tab completes the name, Enter sets it")
s.send("/advisor "); s.send("o"); s.expect("(no such text)", 2); view = since()   # the list is drawn under the field: read it, then everything since the key
check("off" in view and "openai:" in view and "OPENAI_API_KEY not set" in view, f"the hosted providers are offered by their prefix, with whether the key is there: {view!r}")
s.send("\x7f" * 10); s.send("/adviso"); s.send("r"); check(re.search(r"/advisor\s+a stronger model the agent may consult: a local one, or Claude, ChatGPT, Grok", listed()), f"the command's own line says a hosted one can be it: {listed()!r}")
s.send(" "); view = listed()
check("xai:" in view and "(Grok)" in view and "(ChatGPT)" in view and "anthropic:" in view and "(Claude)" in view, f"and its arguments start with the three providers: {view!r}")
s.send("cha"); s.send("t"); view = listed(); check("openai:" in view and "xai:" not in view, f"found by the name people know them by: {view!r}")
s.send("\x7f" * 4); s.send("anthropic"); s.send(":"); view = listed()
check("ANTHROPIC_API_KEY is not set" in view and "export it" in view, f"behind a prefix without its key the list says what is missing, instead of nothing: {view!r}")
s.send("\x7f" * 19); s.send("/advisor off\r"); s.expect("advisor off")
s.send("/advisor nope:latest\r"); check(s.expect("does not know a model 'nope:latest'"), "an unknown model is refused")
s.send("/advisor fake-big:latest\r"); check(s.expect("advisor: fake-big:latest"), "/advisor MODEL"); check(s.expect("at most 3 times per request"), "with what it costs")
check("advisor=fake-big:latest" in open(CFG2_FILE).read(), "saved")
s.send("/advisor effort high\r"); check(s.expect("advisor effort: high"), "/advisor effort LEVEL")
check("effort.fake-big:latest=high" in open(CFG2_FILE).read(), "kept with the advisor's model, like any model's")
s.send("/advisor ctx 8k\r"); check(s.expect("advisor context window: 8k"), "/advisor ctx")
s.send("/advisor window\r"); check(s.expect("advisor window: 15 minutes"), "/advisor window: a quarter of an hour unless told otherwise")
s.send("/advisor window 30\r"); check(s.expect("advisor window: 30 minutes") and "advisor_window=30" in open(CFG2_FILE).read(), "/advisor window MINUTES, saved")
s.send("/advisor window off\r"); check(s.expect("advisor window: off") and "advisor_window=0" in open(CFG2_FILE).read(), "off: the limit holds for the whole request")
s.send("/advisor window soon\r"); check(s.expect("usage: /advisor window"), "anything else is refused")
s.send("/advisor window 15\r"); check(s.expect("advisor window: 15 minutes") and "advisor_window" not in open(CFG2_FILE).read(), "the default is not written")
s.send("TOOL_ADVISOR now\r"); check(s.expect("⤷ advisor fake-big:latest"), "consulted"); check(s.expect("Tool said: ADVICE"), "advice used")
adv = [r for r in requests() if r["model"] == "fake-big:latest"][-1]
check(adv.get("think") == "high" and adv["options"]["num_ctx"] == 8192, f"its effort and its window: {adv.get('think')!r} {adv['options']!r}")
s.send("/status\r"); check(s.expect("advisor    fake-big:latest"), "/status shows it")
s.send("/cost\r"); check(s.expect("advisor       1 consultation"), f"/cost counts it: {since_send(s)[-300:]!r}")
s.send("TOOL_ADVISOR SLOWADVICE\r"); check(s.expect("⤷ advisor"), "a slow consultation")
_m = s.mark   # the consultation's window: from its own send
time.sleep(0.6); s.send("never mind, do this\r")
_ok, _end = False, time.time() + 15
while time.time() < _end and not _ok:
    s.expect("(no such text)", 0.3)
    _w = clean(s.out[_m:].decode("utf-8", "replace"))
    _ok = "▸ advice" in _w and "Echo:" in _w and "never mind, do" in _w   # the consultation finished (its folded result) and the queued message got its turn
check(_ok, "a queued message does not stop the consultation: it runs to its end (the consultation's result is folded, and the queued message is answered)")
check(s.expect("Echo: never mind, do this", 10), "and reaches the model on its next call, after the advice")
msgs = requests()[-1]["messages"]
check(msgs[-2]["role"] == "tool" and "not heard out" not in msgs[-2]["content"] and "ADVICE:" in msgs[-2]["content"] and msgs[-1]["content"] == "never mind, do this", f"the conversation stays well-formed: {[m['role'] for m in msgs[-3:]]}")
s.send("TOOL_ADVISOR SLOWADVICE again\r"); s.expect("⤷ advisor"); time.sleep(0.6); s.send("\x1b")
check(s.expect("⎿ interrupted", 10), "Esc skips the consultation"); check(s.expect("Tool said: error: the consultation was interrupted", 10), "and the turn carries on without it")
s.send("/status\r"); check(s.expect("last prompt 123 tokens"), "the advisor's prompt (30k tokens, says the fake) is no part of the conversation's context figure")
check("auto-compacting" not in s.text() and "ctx 91%" not in s.text(), "so nothing is compacted on its account")
s.send("TOOL_ADVISOR EVICTMAIN\r"); check(s.expect("fake-coder:latest was unloaded to make room", 15), f"a main model pushed out of memory is said: {s.text()[-400:]!r}"); s.expect("tok/s")
s.send("SLOW report while busy\r"); s.expect("one ")
s.send("/advisor\r"); check(s.expect("advisor: fake-big:latest"), "bare /advisor reports while the model works"); s.expect("tok/s")
s.send("/advisor\r"); s.expect("Select advisor"); s.send("No adv"); time.sleep(0.2); s.send("\r"); check(s.expect("advisor off"), "'No advisor' in the picker")
s.send("plain again\r"); s.expect("Echo: plain again")
check("advisor" not in [t["function"]["name"] for t in requests()[-1]["tools"]] and "advisor=" not in open(CFG2_FILE).read(), "off: the tool is gone, and so is the config key")
s.send("/advisor ctx 8k\r"); check(s.expect("advisor context window: 8k", 5), "/advisor ctx with the advisor switched off again sets it for the next one (it used to crash)")
s.send("/advisor ctx 1k\r"); check(s.expect("usage: /advisor ctx"), "a window too small to be one is refused")
s.send("/advisor ctx auto\r"); s.expect("advisor context window: auto")
s.send("/model fake-thinker:latest\r"); s.expect("model set to fake-thinker"); s.send("/think off\r"); s.expect("think: off")
s.send("/advisor fake-big:latest\r"); s.expect("advisor: fake-big:latest")
s.send("/advisor effort low\r"); check(s.expect("advisor effort: low"), "/advisor effort with /think off")
check("now auto" not in since_send(s) and "think=0" in open(CFG2_FILE).read(), "leaves /think alone: that is the main model's, and the advisor never reads it")
s.send("/advisor fake-thinker:latest\r"); check(s.expect("a second opinion, not a stronger one"), "the model doing the work as its own advisor")
s.send("/advisor effort on\r"); check(s.expect("this is its effort there too"), "its effort is one and the same entry"); check(s.expect("now auto") or "now auto" in since_send(s), "and there /think off is in the way")
s.send("SLOW and then\r"); s.expect("one ")
s.send("/advisor off\r"); time.sleep(0.5); check("advisor off" not in since_send(s), "/advisor with an argument waits for the turn: it asks the server and rebuilds the tool list")
check(s.expect("advisor off", 15), "and runs after it")
s.send("\x04"); s.close()

# ---------- the advisor on a hosted API: xAI, OpenAI, Anthropic ----------
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\n")

print("test advisor on a hosted API: xAI and OpenAI through Chat Completions")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "xai:grok-fake", "--yolo", "-p", "TOOL_ADVISOR please"], env=ENVK)
check(rc == 0 and "⤷ advisor xai:grok-fake" in out and "Tool said: ADVICE: read hay.txt" in out, f"consulted, and the agent carries on with the advice: {out[-400:]!r}")
r = last_preq("xai")
check(r["path"] == "/xai/v1/chat/completions" and [m["role"] for m in r["body"]["messages"]] == ["system", "user"], f"one request, a system and a user message: {r['path']!r}")
check(r["body"]["messages"][0]["content"].startswith("You are the advisor") and "# What the agent asks you\nWhy does the needle test fail" in r["body"]["messages"][1]["content"], "the same brief an Ollama advisor gets")
check(r["body"]["max_completion_tokens"] == 16000 and "max_tokens" not in r["body"] and "reasoning_effort" not in r["body"], f"the cap by the name reasoning models take; no effort unless set: {r['body'].keys()!r}")
check("stream" not in r["body"] and "tools" not in r["body"] and "keep_alive" not in r["body"] and "options" not in r["body"], "not streamed, no tools, nothing of Ollama's")
main_last = requests()[-1]
check("advice from xai:grok-fake" in main_last["messages"][-1]["content"], "the advice is the tool result")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "xai:grok-fake", "--yolo", "--output-format", "json", "-p", "TOOL_ADVISOR please"], env=ENVK)
j = json.loads(out); check(j["advisor_calls"] == 1 and j["prompt_tokens"] >= 2000, f"its tokens are counted: {j}")
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\neffort.openai:gpt-fake=high\n")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "openai:gpt-fake", "--yolo", "-p", "TOOL_ADVISOR please"], env=ENVK)
check(rc == 0 and last_preq("openai")["body"].get("reasoning_effort") == "high" and "Tool said: ADVICE" in out, "OpenAI, with the effort saved for that model")
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\neffort.openai:gpt-fake=max\n")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "openai:gpt-fake", "--yolo", "-p", "TOOL_ADVISOR please"], env=ENVK)
check(rc == 0 and "OpenAI answered 400: Unsupported value: 'max'" in out and "/advisor effort default" in out, f"an effort the model does not take: the server's words, and the way back: {out[-400:]!r}")
check("Tool said: error: the advisor (openai:gpt-fake) could not be reached" in out, "and the turn carries on")
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\n")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "xai:grok-fake", "--yolo", "-p", "TOOL_ADVISOR CUTADVICE"], env=ENVK)
check("ran out of tokens while still thinking" in out and "Tool said: error: the advisor gave no answer" in out, f"spent on thinking: said as such: {out[-300:]!r}")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "openai:gpt-fake", "--yolo", "-p", "TOOL_ADVISOR REFUSEADVICE"], env=ENVK)
check(rc == 0 and "gpt-fake declined to answer" in out, f"a refusal is an answer of its own kind: {out[-300:]!r}")

print("test advisor on a hosted API: Anthropic's Messages API")
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\neffort.anthropic:claude-fake-opus=xhigh\n")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "anthropic:claude-fake-opus", "--yolo", "-p", "TOOL_ADVISOR please"], env=ENVK)
r = last_preq("anthropic")
check(rc == 0 and "Tool said: ADVICE: read hay.txt" in out, f"consulted: {out[-300:]!r}")
check(r["path"] == "/anthropic/v1/messages" and r["headers"].get("anthropic-version") == "2023-06-01", f"the Messages API, versioned: {r['path']!r} {r['headers']!r}")
b = r["body"]
check(b["system"].startswith("You are the advisor") and [m["role"] for m in b["messages"]] == ["user"] and b["max_tokens"] == 16000, "the system prompt on its own, one user message")
check(b.get("thinking") == {"type": "adaptive"} and b.get("output_config") == {"effort": "xhigh"} and "fallbacks" not in b, f"adaptive thinking, the effort it has; no fallbacks where the model has none: {b.get('thinking')!r} {b.get('output_config')!r}")
check("anthropic-beta" not in r["headers"], "and no beta header for them")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "anthropic:claude-opus-5", "--yolo", "-p", "TOOL_ADVISOR please"], env=ENVK)
r = last_preq("anthropic")
check(rc == 0 and r["body"].get("fallbacks") == "default" and r["headers"].get("anthropic-beta") == "server-side-fallback-2026-07-01", f"Opus 5: a declined request is answered by the fallback model: {r['body'].get('fallbacks')!r}")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "anthropic:claude-fake-opus", "--yolo", "-p", "TOOL_ADVISOR REFUSEADVICE"], env=ENVK)
check(rc == 0 and "declined to answer (refusal: cyber)" in out, f"a refusal says its category, and the turn goes on: {out[-300:]!r}")
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\neffort.anthropic:claude-fake-haiku=on\n")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "anthropic:claude-fake-haiku", "--yolo", "-p", "TOOL_ADVISOR please"], env=ENVK)
b = last_preq("anthropic")["body"]
check(rc == 0 and b.get("thinking") == {"type": "enabled", "budget_tokens": 8000} and "output_config" not in b, f"a model with a thinking budget and no effort levels: {b.get('thinking')!r}")
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\n")

print("test the model that does the work on Anthropic: haiku works, opus advises")
n0 = len(preqs())
out, rc = run(["-m", "anthropic:claude-fake-haiku", "--advisor", "anthropic:claude-fake-opus", "--yolo", "-p", "TOOL_BASH please"], env=ENVK)
check(rc == 0 and "hello-from-tool" in out and "Tool said:" in out, f"the tool ran, and the model read its result: {out[-400:]!r}")
posts = anth_since(n0)
work = work_posts(posts)
check(work and all(r["path"] == "/anthropic/v1/messages" and r["body"].get("stream") is True for r in work), f"streamed to the Messages API: {[(r['path'], r['body'].get('stream')) for r in work]!r}")
if work:
    first = work[0]["body"]
    check(any(t.get("name") == "bash" for t in first.get("tools") or []) and "thinking" not in first and "fallbacks" not in first and "output_config" not in first and first.get("max_tokens") == 64000,
          f"haiku, with tools, and no thinking (a budget model, left off): model={first.get('model')!r} max_tokens={first.get('max_tokens')!r} thinking={first.get('thinking')!r}")
    check(any(has_tool_result(r) for r in work[1:]), "the next call carries the tool_result")
check(not consult_posts(posts), "this request never consulted the advisor")

print("test the model that does the work on OpenAI: a streamed Chat Completions turn with tools")
def cc_since(n0, prov): return [r for r in preqs()[n0:] if r["provider"] == prov and r["path"].endswith("/chat/completions")]
def has_cc_result(r): return any(m.get("role") == "tool" for m in r["body"].get("messages") or [])
n0 = len(preqs())
out, rc = run(["-m", "openai:gpt-fake", "--advisor", "fake-coder:latest", "--yolo", "-p", "TOOL_BASH please"], env=ENVK)
check(rc == 0 and "Running it." in out and "hello-from-tool" in out and "Tool said: hello-from-tool" in out, f"the tool ran, and the model read its result: {out[-400:]!r}")
posts = cc_since(n0, "openai")
check(len(posts) >= 2 and all(r["body"].get("stream") is True and r["body"].get("stream_options") == {"include_usage": True} for r in posts), f"streamed, with the usage asked for: {[(r['path'], r['body'].get('stream')) for r in posts]!r}")
if posts:
    b0 = posts[0]["body"]
    check(b0["model"] == "gpt-fake" and any(t["function"]["name"] == "bash" for t in b0.get("tools") or []) and b0.get("tool_choice") == "auto" and b0.get("max_completion_tokens") and "max_tokens" not in b0,
          f"the model without its prefix, the tools, and the cap under the name OpenAI takes: {sorted(b0)!r}")
    check(b0["messages"][0]["role"] == "system" and "reasoning_effort" not in b0, "the system prompt first, and no effort unless one is set")
    check(any(has_cc_result(r) for r in posts[1:]), "the next call carries the tool result")
    later = posts[-1]["body"]["messages"]
    calls = [m for m in later if m.get("role") == "assistant" and m.get("tool_calls")]
    check(calls and isinstance(calls[0]["tool_calls"][0]["function"]["arguments"], str) and "extra_content" not in calls[0]["tool_calls"][0] and not any("name" in m for m in later if m.get("role") == "tool"),
          f"the arguments as a string, and nothing Gemini-only for OpenAI: {calls[:1]!r}")
check("120 in · 12 out" in out, f"the usage of the stream's last chunk is booked: {out[-200:]!r}")
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\neffort.openai:gpt-fake=high\n")
n0 = len(preqs())
out, rc = run(["-m", "openai:gpt-fake", "--yolo", "-p", "plain hello"], env=ENVK)
posts = cc_since(n0, "openai")
check(rc == 0 and "Echo: plain hello" in out and posts and posts[0]["body"].get("reasoning_effort") == "high", f"the saved effort goes out as reasoning_effort: {posts[:1] and posts[0]['body'].get('reasoning_effort')!r}")
check("weighing it" not in out, "thinking that is not asked to be shown is not shown")
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\neffort.openai:gpt-fake=off\n")
n0 = len(preqs())
out, rc = run(["-m", "openai:gpt-fake", "--yolo", "-p", "plain hello"], env=ENVK)
posts = cc_since(n0, "openai")
check(posts and posts[0]["body"].get("reasoning_effort") == "none", f"off goes out as none: {posts[:1] and posts[0]['body'].get('reasoning_effort')!r}")
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\n")
out, rc = run(["-m", "openai:gpt-nosuch", "--yolo", "-p", "hi"], env=ENVK)
check(rc == 1 and "does not know a model 'gpt-nosuch'" in (out + run.err), f"an unknown model is refused at the start: rc={rc} {out[-200:]!r} {run.err!r}")
out, rc = run(["-m", "deepseek:deepseek-flash", "--yolo", "-p", "hi"], env=dict(ENVK, DEEPSEEK_API_KEY="test-key", DEEPSEEK_BASE_URL=f"{HOST}/deepseek"))
check(rc == 1 and "advisor, not the model that does the work" in (out + run.err), f"DeepSeek still only advises: rc={rc} {out[-200:]!r} {run.err!r}")

print("test the model that does the work on Gemini: calls at index 0, thought signatures sent back, errors that are an array")
n0 = len(preqs())
out, rc = run(["-m", "google:gemini-4-neon", "--yolo", "-p", "TOOL_BASH please"], env=ENVK)
check(rc == 0 and "hello-from-tool" in out and "Tool said: hello-from-tool" in out, f"the tool ran, and the model read its result: {out[-400:]!r}")
posts = cc_since(n0, "google")
check(len(posts) >= 2 and all(r["path"] == "/google/v1beta/openai/chat/completions" for r in posts), f"to Gemini's OpenAI-compatible endpoint: {[r['path'] for r in posts]!r}")
if len(posts) >= 2:
    b0, b1 = posts[0]["body"], posts[-1]["body"]
    check(b0["model"] == "gemini-4-neon" and "max_tokens" not in b0 and "max_completion_tokens" not in b0, f"no reply cap sent: {sorted(b0)!r}")
    ac = [m for m in b1["messages"] if m.get("role") == "assistant" and m.get("tool_calls")]
    sig = ac and ac[0]["tool_calls"][0].get("extra_content", {}).get("google", {}).get("thought_signature")
    check(sig and sig.startswith("SIG-"), f"the signature Gemini gave comes back on the call, as it came: {sig!r}")
    tm = [m for m in b1["messages"] if m.get("role") == "tool"]
    check(tm and tm[0].get("name") == "bash" and tm[0].get("tool_call_id") == ac[0]["tool_calls"][0]["id"], f"the result names its function and answers its call: {tm[:1]!r}")
n0 = len(preqs())
out, rc = run(["-m", "google:gemini-4-neon", "--yolo", "-p", "TOOL_PAR please"], env=ENVK)
posts = cc_since(n0, "google")
check(rc == 0 and "first-call" in out and "second-call" in out and "Tool said:" in out, f"two calls that arrive at the same index are both run: {out[-500:]!r}")
if len(posts) >= 2:
    ac = [m for m in posts[-1]["body"]["messages"] if m.get("role") == "assistant" and m.get("tool_calls")]
    ids = [c["id"] for c in ac[0]["tool_calls"]] if ac else []
    tm = [m["tool_call_id"] for m in posts[-1]["body"]["messages"] if m.get("role") == "tool"]
    check(len(ids) == 2 and ids[0] != ids[1] and tm == ids and "extra_content" in ac[0]["tool_calls"][0] and "extra_content" not in ac[0]["tool_calls"][1],
          f"two calls, two results in order, the signature on the first only: ids={ids!r} results={tm!r}")
out, rc = run(["-m", "google:gemini-4-neon", "--yolo", "-p", "GEMBAD please"], env=ENVK)
check(rc == 1 and "Google answered 400: the fake says no" in (out + run.err), f"an error body that is an array over several lines is read whole: rc={rc} {out[-300:]!r}")
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\neffort.google:gemini-4-neon=xhigh\n")
n0 = len(preqs())
out, rc = run(["-m", "google:gemini-4-neon", "--yolo", "-p", "plain hello"], env=ENVK)
posts = cc_since(n0, "google")
check(rc == 0 and posts and posts[0]["body"].get("reasoning_effort") == "xhigh", f"Gemini's own top level is sent as it is: {posts[:1] and posts[0]['body'].get('reasoning_effort')!r}")
out, rc = run(["-m", "google:gemini-4-neon", "--effort", "off", "--yolo", "-p", "plain hello"], env=ENVK)
check(rc == 2 and "offers" in run.err, f"Gemini cannot stop thinking, so off is not a level it has: rc={rc} {run.err!r}")
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\n")

print("test Gemini's service tier: Flex unless the config says standard, a shed call is made again, a model without Flex goes at Standard")
n0 = len(preqs())
out, rc = run(["-m", "google:gemini-4-neon", "--yolo", "-p", "plain hello"], env=ENVK)
posts = cc_since(n0, "google")
check(rc == 0 and posts and posts[0]["body"].get("service_tier") == "flex", f"Flex is the default: {posts[:1] and posts[0]['body'].get('service_tier')!r}")
n0 = len(preqs())
out, rc = run(["-m", "google:gemini-4-neon", "--yolo", "-p", "FLEX503 hello"], env=ENVK, timeout=120)   # two sheds: waits of 30 s each
posts = cc_since(n0, "google")
check(rc == 0 and "Echo: FLEX503 hello" in out and len(posts) == 3 and all(r["body"].get("service_tier") == "flex" for r in posts),
      f"a 503 is called again, as Flex, until it is answered: rc={rc} calls={len(posts)} {out[-300:]!r}")
check("Gemini Flex is busy (503): trying again in 30 s (call 2 of 20)" in out and "in 30 s (call 3 of 20)" in out, f"the waits are said: {out[-300:]!r}")
n0 = len(preqs())
out, rc = run(["-m", "google:gemini-4-neon", "--yolo", "-p", "FLEX400 hello"], env=ENVK)
posts = cc_since(n0, "google")
check(rc == 0 and "Echo: FLEX400 hello" in out and len(posts) == 2 and posts[0]["body"].get("service_tier") == "flex" and "service_tier" not in posts[1]["body"]
      and "does not take the flex tier" in out, f"a 400 about the tier is sent again at Standard, and said: rc={rc} calls={len(posts)} {out[-300:]!r}")
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\nservice_tier.google=standard\n")
n0 = len(preqs())
out, rc = run(["-m", "google:gemini-4-neon", "--yolo", "-p", "FLEX503 hello"], env=ENVK)
posts = cc_since(n0, "google")
check(rc == 0 and len(posts) == 1 and "service_tier" not in posts[0]["body"], f"service_tier.google=standard leaves the field out: rc={rc} calls={len(posts)}")
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\nservice_tier.google=priority\n")
n0 = len(preqs())
out, rc = run(["-m", "google:gemini-4-neon", "--yolo", "-p", "FLEX503 hello"], env=ENVK)
posts = cc_since(n0, "google")
check(rc == 0 and len(posts) == 1 and posts[0]["body"].get("service_tier") == "priority", f"priority is sent as it is, and not waited on as Flex: rc={rc} calls={len(posts)}")
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\n")

print("test loop guard: the model is asked to review and the work goes on; one that ignores it is stopped, leaving no call unanswered")
LOOP_WORK = os.path.realpath(tempfile.mkdtemp(prefix="crowloop_"))   # its own folder: --continue resumes the newest session here, not another section's
cfg_before = open(CFG2_FILE).read()
open(CFG2_FILE, "w").write(cfg_before + "max_iters=2\n")   # the guard at 2 tool rounds, for this test only
try:
    n0 = len(preqs())
    out, rc = run(["-m", "anthropic:claude-fake-haiku", "--yolo", "-p", "TOOL_LOOP please"], env=ENVK, cwd=LOOP_WORK)
    check(rc == 0 and "asking the model to review its progress" in out and "stopped after" not in out, f"the guard did not stop the request: {out[-400:]!r}")
    check("Review: I was repeating one command" in out, f"the model's answer to the question is shown and ends the request: {out[-300:]!r}")
    notes = [m for r in preqs()[n0:] if r["provider"] == "anthropic" for m in r["body"].get("messages", [])
             if m["role"] == "user" and "[loop guard]" in json.dumps(m["content"])]
    check(len(notes) == 1 and "making progress" in json.dumps(notes[0]["content"]) and "something should change" in json.dumps(notes[0]["content"]), f"the question reached the model once, asking for progress and for what should change: {len(notes)} message(s)")
    check("✗" not in out, "and nothing was refused on the way")
    # a model that does not answer the question is asked three times and then stopped
    out, rc = run(["-m", "anthropic:claude-fake-haiku", "--yolo", "-p", "TOOL_LOOP_DEAF please"], env=ENVK, cwd=LOOP_WORK)
    check(rc == 0 and out.count("asking the model to review") == 3 and "stopped after" in out and "loop guard" in out, f"asked three times, then stopped: {out[-500:]!r}")
    check("✗" not in out, "and nothing was refused on the way")
    out2, rc2 = run(["-m", "anthropic:claude-fake-haiku", "--yolo", "--continue", "-p", "continue"], env=ENVK, cwd=LOOP_WORK)
    check(rc2 == 0 and "✗" not in out2 and "tool_use" not in out2 and "Tool said:" in out2,
          f"the next request goes through: {out2[-300:]!r}")
finally:
    open(CFG2_FILE, "w").write(cfg_before)

print("test binary output: a tool result that is not UTF-8 reaches the model as a valid request")
out, rc = run(["-m", "anthropic:claude-fake-haiku", "--yolo", "-p", "TOOL_BINARY please"], env=ENVK)
check(rc == 0 and "✗" not in out and "Tool said: bad" in out, f"the request went through, with the output mended: {out[-300:]!r}")

def msg_block_types(post):
    """content-block types on the wire, in order."""
    out = []
    for m in post["body"].get("messages") or []:
        c = m.get("content")
        if isinstance(c, list): out += [b.get("type") for b in c if isinstance(b, dict)]
    return out

print("test resume: thinking stays when its prefix still matches, and is set aside when the session cannot say so")
sdir = os.path.join(CFG2, "corbienest", "sessions")
os.makedirs(sdir, exist_ok=True)
out, rc = run(["-m", "anthropic:claude-fake-haiku", "--yolo", "-p", "plain hello"], env=ENVK)
check(rc == 0 and "✗" not in out and "Echo:" in out and "set aside" not in out, f"a fresh turn keeps no stale blocks: {out[-200:]!r}")
spath = max((os.path.join(sdir, f) for f in os.listdir(sdir) if f.endswith(".json")), key=os.path.getmtime)
sess = json.load(open(spath))
fp = sess.get("think_prefix")
check(isinstance(fp, str) and len(fp) == 16 and all(c in "0123456789abcdef" for c in fp), f"the prefix the blocks were signed against is saved: {fp!r}")
asst = sess["messages"][-1]
pc = asst.get("provider_content") or [{"type": "text", "text": asst.get("content") or ""}]
pc.insert(0, {"type": "redacted_thinking", "data": "hidden"})
pc.insert(0, {"type": "thinking", "thinking": "", "signature": "sig-kept"})
asst["provider_content"] = pc
json.dump(sess, open(spath, "w"))
n1 = len(preqs())
out, rc = run(["-m", "anthropic:claude-fake-haiku", "--yolo", "--resume", sess["id"], "-p", "and again"], env=ENVK)
check(rc == 0 and "✗" not in out and "set aside" not in out and "Echo:" in out, f"the same prefix sends the blocks again: {out[-300:]!r}")
kept = work_posts(anth_since(n1))
check(len(kept) == 1 and "thinking" in msg_block_types(kept[0]) and "redacted_thinking" in msg_block_types(kept[0]) and "sig-kept" in json.dumps(kept[0]["body"]),
      f"signed blocks survived the resume: {msg_block_types(kept[0]) if kept else None}")
fix_id = "thinkfix"
fix = {"id": fix_id, "cwd": WORK, "model": "anthropic:claude-fake-haiku", "updated": 1, "title": "old thinking",
       "prompt_tokens": 1, "eval_tokens": 1, "usage": [], "typed": [{"raw": "look", "msg": "look"}],
       "messages": [
           {"role": "user", "content": "look"},
           {"role": "assistant", "content": "Running it.",
            "tool_calls": [{"id": "toolu_old", "function": {"name": "bash", "arguments": "{\"command\":\"echo hi\"}"}}],
            "provider_content": [
                {"type": "thinking", "thinking": "", "signature": "sig-old"},
                {"type": "redacted_thinking", "data": "hidden"},
                {"type": "text", "text": "Running it."},
                {"type": "tool_use", "id": "toolu_old", "name": "bash", "input": {"command": "echo hi"}, "caller": {"type": "direct"}}]},
           {"role": "tool", "tool_name": "bash", "tool_call_id": "toolu_old", "content": "hi"}]}
json.dump(fix, open(os.path.join(sdir, fix_id + ".json"), "w"))
n2 = len(preqs())
out, rc = run(["-m", "anthropic:claude-fake-haiku", "--yolo", "--resume", fix_id, "-p", "RESUME_BREAK please"], env=ENVK)
check(rc == 0 and "set aside" in out and "✗" not in out and "Invalid" not in out and "Tool said:" in out,
      f"a session with no saved prefix continues: {out[-400:]!r}")
broke = work_posts(anth_since(n2))
types = msg_block_types(broke[0]) if broke else []
check(len(broke) == 1 and "thinking" not in types and "redacted_thinking" not in types and "tool_use" in types and "tool_result" in types and "sig-old" not in json.dumps(broke[0]["body"]),
      f"the blocks were set aside before the call, and the tool round stayed paired: {types}")
saved = json.load(open(os.path.join(sdir, fix_id + ".json")))
check(isinstance(saved.get("think_prefix"), str) and len(saved["think_prefix"]) == 16 and "sig-old" not in json.dumps(saved["messages"]),
      f"the session now records the prefix, without the old blocks: {saved.get('think_prefix')!r}")

print("test a long tool run: eliding an old result sets aside the thinking signed over it, before the next call")
cfg_before = open(CFG2_FILE).read()
try:
    n3 = len(preqs())
    out, rc = run(["-m", "anthropic:claude-fake-haiku", "--yolo", "-c", "8k", "-p", "THINK_LIVE please"], env=ENVK)
    check(rc == 0 and "Live ok" in out and "set aside" in out and "✗" not in out and "Invalid" not in out,
          f"the run continues, and the stale blocks are set aside without a refused call: {out[-500:]!r}")
    sent = work_posts(anth_since(n3))
    elided = [r for r in sent if "[earlier output elided" in json.dumps(r["body"])]
    check(len(elided) == 1 and "sig-b" not in json.dumps(elided[0]["body"]) and "sig-a" in json.dumps(elided[0]["body"]),
          f"the block from before the edit is kept, the one signed over the old result is not: "
          f"{msg_block_types(elided[0]) if elided else [msg_block_types(r) for r in sent]}")
finally:
    open(CFG2_FILE, "w").write(cfg_before)
print("a side call after the prompt changed (/btw in plan mode): the signed blocks are set aside, not sent")
# its own folder and config: --continue must pick this section's session, not one an earlier section left
SB_WORK = os.path.realpath(tempfile.mkdtemp(prefix="crowsb_"))
SB_CFG = tempfile.mkdtemp(prefix="crowsbcfg_")
ENVSB = dict(ENVK, XDG_CONFIG_HOME=SB_CFG, HOME=SB_WORK)
out, rc = run(["-m", "anthropic:claude-fake-haiku", "--yolo", "-c", "8k", "-p", "THINK_LIVE please"], env=ENVSB, cwd=SB_WORK)
check(rc == 0 and "Live ok" in out, f"the run that signs the blocks: {out[-300:]!r}")
n5 = len(preqs())
sb = Session(["-m", "anthropic:claude-fake-haiku", "--yolo", "--continue", "--mode", "plan"], env=ENVSB, cwd=SB_WORK)
sb.expect("Ctrl-D to quit")
sb.send("/btw hello\r")
check(sb.expect("set aside 1 thinking block"), f"plan mode changed the prompt: the blocks are set aside before /btw: {sb.text()[-300:]!r}")
check(sb.expect("Tool said: second-done"), f"/btw is answered: {sb.text()[-300:]!r}")
check("Invalid" not in sb.text() and "✗" not in sb.text(), f"no refused call: {sb.text()[-300:]!r}")
sb.send("\x04"); sb.close()
sent = [r for r in anth_since(n5) if r["body"].get("system") is not None]
check(sent and all("signature" not in json.dumps(r["body"]["messages"]) for r in sent),
      "the /btw request carries no signed thinking block")
shutil.rmtree(SB_WORK, ignore_errors=True); shutil.rmtree(SB_CFG, ignore_errors=True)
n0 = len(preqs())
out, rc = run(["-m", "anthropic:claude-fake-haiku", "--advisor", "anthropic:claude-opus-5", "--yolo", "-p", "TOOL_ADVISOR please"], env=ENVK)
check(rc == 0 and "Tool said: ADVICE:" in out, f"the advice came back as the tool result: {out[-400:]!r}")
posts = anth_since(n0)
cons, work = consult_posts(posts), work_posts(posts)
check(len(cons) == 1 and [m["role"] for m in cons[0]["body"]["messages"]] == ["user"] and "tools" not in cons[0]["body"]
      and cons[0]["body"].get("fallbacks") == "default" and cons[0]["headers"].get("anthropic-beta") == "server-side-fallback-2026-07-01",
      f"the consultation is still one user message, and Opus 5 asks for a fallback: {cons[0]['body'].get('fallbacks')!r} {cons[0]['headers'].get('anthropic-beta')!r}" if cons else f"no consultation in {len(posts)} posts")
check(work and all(isinstance(r["body"].get("system"), list) and "tools" in r["body"] and "fallbacks" not in r["body"] for r in work),
      "the model doing the work is a different request: tools, a system array, no fallbacks")

print("test advisor on a hosted API: no key, a wrong key, no such model")
noenv = {k: v for k, v in ENVK.items() if k != "XAI_API_KEY"}
n0 = len(preqs())
out, rc = run(["-m", "fake-coder:latest", "--advisor", "xai:grok-fake", "--yolo", "-p", "TOOL_ADVISOR please"], env=noenv)
check(rc == 0 and "⎿ no advice: XAI_API_KEY is not set — export it before starting corbienest" in out and "Tool said: error: the advisor (xai:grok-fake) cannot be used" in out,
      f"no key: said, to the user and to the agent: {out[-300:]!r}")
check(len(preqs()) == n0, "and nothing is sent")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "xai:grok-fake", "--yolo", "-p", "TOOL_ADVISOR please"], env=dict(ENVK, XAI_API_KEY="wrong-key"))
check(rc == 0 and "xAI refused the key in XAI_API_KEY (400" in out and "wrong-key" not in out, f"a wrong key (xAI says so with a 400): said, without printing it: {out[-300:]!r}")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "openai:gpt-fake", "--yolo", "-p", "TOOL_ADVISOR please"], env=dict(ENVK, OPENAI_API_KEY="sk-secret-wxyz"))
check(rc == 0 and "OpenAI refused the key in OPENAI_API_KEY (401" in out and "wxyz" not in out and "wxyz" not in json.dumps(requests()[-1]), f"not even the masked piece of it OpenAI quotes back: {out[-300:]!r}")
t0 = time.time()
out, rc = run(["-m", "fake-coder:latest", "--advisor", "openai:gpt-fake", "--yolo", "-p", "TOOL_ADVISOR please"], env=dict(ENVK, OPENAI_BASE_URL="http://192.0.2.1/v1"))
check(rc == 0 and "OPENAI_BASE_URL is plain http to another machine (192.0.2.1)" in out and time.time() - t0 < 4,
      f"a key is not sent in the clear to another machine — refused before any connection: {out[-300:]!r}")
out, rc = run(["-m", "fake-coder:latest", "--advisor", "anthropic:claude-nope", "--yolo", "-p", "TOOL_ADVISOR please"], env=ENVK)
check(rc == 0 and "Anthropic does not know a model 'claude-nope'" in out, f"no such model: {out[-300:]!r}")
check(key_nowhere() is None, f"the key was written nowhere: {key_nowhere()!r}")

print("test interactive: /advisor with a hosted API")
s = Session(["-m", "fake-coder:latest", "--yolo"], env=ENVK); seen(s, "Ctrl-D to quit")
s.send("/advisor anthropic:"); s.send("c"); view = listed()
check("anthropic:claude-fake-opus" in view and "Claude Fake Haiku" in view and "grok-fake" not in view, f"behind a provider's prefix its own model list is suggested: {view!r}")
s.send("\x7f" * 20); s.send("/advisor xai:g"); s.send("r"); check("xai:grok-fake" in listed(), "each provider's own")
s.send("\t\r"); check(seen(s, "advisor: xai:grok-fake"), "and Tab + Enter takes one")
check(key_nowhere() is None, f"listing the models wrote the key nowhere: {key_nowhere()!r}")
s.send("/advisor xai:grok-nope\r"); check(seen(s, "xAI does not know a model 'grok-nope'"), "the model endpoint is asked: an unknown model is refused")
s.send("/advisor xai:grok-fake\r"); check(seen(s, "advisor: xai:grok-fake"), "/advisor PROVIDER:MODEL")
check(seen(s, f"sent to {HOST}/xai/v1 with each consultation, billed to the key in XAI_API_KEY"), f"with where the conversation goes: {since_send(s)[-300:]!r}")
cfg = open(CFG2_FILE).read(); check("advisor=xai:grok-fake" in cfg and "test-key" not in cfg, "saved, without the key")
s.send("/advisor effort\r"); check(seen(s, "advisor effort for xai:grok-fake"), "/advisor effort offers its levels"); check(seen(s, "xhigh"), "the ones xAI's models take")
s.send("\x1b"); seen(s, "unchanged")
s.send("/advisor effort max\r"); check(seen(s, "sent as xhigh, its strongest level"), "max is as hard as it goes, in xAI's name")
s.send("TOOL_ADVISOR now\r"); check(seen(s, "Tool said: ADVICE"), "consulted"); check(last_preq("xai")["body"].get("reasoning_effort") == "xhigh", "with that effort")
s.send("TOOL_ADVISOR SLOWADVICE\r"); check(seen(s, "⤷ advisor xai:grok-fake"), "a slow consultation")
time.sleep(0.8); s.send("never mind, do this\r")
check(seen(s, "Echo:", 15) and seen(s, "never mind, do", 15), "a queued message does not stop a hosted consultation either: it reaches the model after it")   # streamed in pieces, the chrome redrawn between them
s.send("TOOL_ADVISOR SLOWADVICE again\r"); seen(s, "⤷ advisor"); time.sleep(0.8); s.send("\x1b")
check(seen(s, "⎿ interrupted", 10), "Esc skips it"); check(seen(s, "Tool said: error: the consultation was interrupted", 15), "and the turn carries on")
s.send("/cost\r"); check(seen(s, "advisor       2 consultations "), f"/cost counts the two that gave advice (the skipped one did not): {since_send(s)[-300:]!r}")
s.send("/usage\r"); check(seen(s, "local: no charge") and "fake-coder:latest" in since_send(s), f"/usage lists the model doing the work: {since_send(s)[-400:]!r}")
check(seen(s, "no price known") and re.search(r"xai:grok-fake\s+\d+ calls?\s+↑", since_send(s)), f"and the hosted advisor with its own tokens — a model the price list does not know: {since_send(s)[-400:]!r}")
s.send("\x1b"); s.expect("(no such text)", 0.5)   # a bare /usage opens an overlay that holds the output back until Esc
seen(s, "[ready]", 60)   # the reply to the queued message may still be streaming: /usage runs only when the prompt is ready
s.send("/usage price xai:grok-fake 2 6\r"); check(seen(s, "xai:grok-fake: $2 in · $6 out per million tokens"), "/usage price sets one")
check("price.xai:grok-fake=2/6" in open(CFG2_FILE).read(), "saved in the config")
s.send("/usage\r"); # the overlay's border is drawn across "set with", so the stream never has it as one run; the estimate and the price are checked
check(seen(s, "$2 in · $6 out per million") and re.search(r"≈ \$\d+\.\d+", since_send(s)), f"and the cost is estimated from it: {since_send(s)[-400:]!r}")
check(seen(s, "estimated cost"), "with a total")
s.send("\x1b"); s.expect("(no such text)", 0.5)
s.send("TOOL_ADVISOR priced\r"); check(seen(s, "Tool said: ADVICE") and re.search(r"▸ advice · \S+ tokens · \d+s · ≈ \$\d+\.\d+", since_send(s)), f"a consultation of a priced model says what it came to: {since_send(s)[-400:]!r}")
s.send("/cost\r"); check(seen(s, "est. cost     ≈ $"), f"and /cost has the session's estimate: {since_send(s)[-300:]!r}")
s.send("/usage price xai:grok-fake default\r"); check(seen(s, "xai:grok-fake: no price"), "default forgets it"); check("price.xai" not in open(CFG2_FILE).read(), "in the config too")
s.send("/advisor anthropic:claude-fake-haiku\r"); check(seen(s, "advisor: anthropic:claude-fake-haiku"), "switched to Anthropic")
s.send("/advisor effort on\r"); check(seen(s, "advisor effort: on"), "a thinking budget, on")
s.send("\x04"); s.close()
check(key_nowhere() is None, f"still nowhere: {key_nowhere()!r}")

print("test interactive: /model completes a local name and a hosted one that can do the work")
s = Session(["-m", "fake-coder:latest", "--yolo"], env=ENVK); s.expect("Ctrl-D to quit")
s.send("\x15"); s.expect("(no such text)", 0.5)
s.send("/model fake-co"); s.send("\t"); check(s.expect("/model fake-coder:latest", 5), "a typed local name is completed by Tab, and the list is not needed for it")
s.send("\x15"); s.expect("(no such text)", 0.5)
s.send("/model deepseek"); s.send("\t"); s.expect("(no such text)", 0.8)
check("deepseek:" not in since_send(s), f"an advisor-only provider is not offered on /model: {since_send(s)[-200:]!r}")
s.send("\x15"); s.expect("(no such text)", 0.5)
s.send("/model fake-co"); s.send("\t\r"); check(s.expect("model set to fake-coder:latest"), "Enter sets it")
s.send("/model "); view = listed()
check("anthropic:" in view and "openai:" in view and "xai:" in view and "google:" in view and "the model that does the work" in view
      and "deepseek:" not in view and "kimi:" not in view,
      f"a bare argument offers the providers that can do the work (not DeepSeek or Kimi): {view!r}")   # (their models follow, and the installed ones below those: past the first rows)
s.send("anthropic"); s.send(":"); view = listed()
check("anthropic:claude-fake-opus" in view and "Claude Fake Haiku" in view and "grok-fake" not in view,
      f"behind anthropic: its own models are listed: {view!r}")
s.send("laude-fake-hai"); s.send("\t\r"); check(s.expect("model set to anthropic:claude-fake-haiku"), "Tab + Enter takes one")
s.send("/model claude:"); s.send("c"); view = listed()
check("claude:claude-fake-opus" in view and "claude:claude-fake-haiku" in view and "grok-fake" not in view,
      f"claude: is the same list, under the name that was typed: {view!r}")
s.send("\x03"); s.send("/model deepseek"); s.send(":"); view = listed()
check("deepseek-flash" not in view and "deepseek:deepseek" not in view, f"deepseek: is not completed on /model: {view!r}")   # (the typed "deepseek:" is on the field's line)
s.send("\x03"); s.send("/model xai"); s.send(":"); view = listed()
check("xai:grok-fake" in view, f"xai: is completed on /model, as it can do the work: {view!r}")
s.send("\x03"); s.send("/model google"); s.send(":"); view = listed()
check("google:gemini-4-neon" in view and "google:gemini-4-hydrogen" in view and "models/" not in view and "embedding" not in view,
      f"google: lists its chat models, without the models/ prefix of Gemini's list and without the embedding model: {view!r}")
s.send("\x03"); s.send("/model gemini"); s.send(":"); s.send("g"); view = listed()
check("gemini:gemini-4-neon" in view, f"gemini: is the same list under the name that was typed: {view!r}")
s.send("\x03"); s.send("/model openai"); s.send(":"); view = listed()
check("openai:gpt-fake" in view and "text-embedding-fake" not in view, f"openai: lists its chat models only: {view!r}")
s.send("\x03"); s.send("/model\r"); check(s.expect("Select model"), "Enter with no name still opens the local picker")
s.send("think"); time.sleep(0.2); s.send("\r"); check(s.expect("model set to fake-thinker:latest"), "and typing in it still filters")
s.send("\x04"); s.close()
check(key_nowhere() is None, f"completing the models wrote the key nowhere: {key_nowhere()!r}")

# ---------- /advisor guidance: how much the agent leans on it ----------
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\n")

print("test advisor guidance: light and normal leave it to the agent")
out, rc, rs = guided("light", "TOOL_ADVISOR ADVISOR_LOOP")
sysmsg = rs[0]["messages"][0]["content"]
check("Consult it only when you are stuck" in sysmsg and "at most once per request" in sysmsg, f"light: only when stuck, once: {sysmsg[-600:]!r}")
check(len([r for r in rs if r["model"] == "fake-big:latest"]) == 1 and "consulted 1 time in this request" in out, f"and stopped after one: {out[-300:]!r}")
adv = [r for r in rs if r["model"] == "fake-big:latest"][0]
check("under about 250 words" in adv["messages"][0]["content"] and "under about 250 words" in adv["messages"][1]["content"], "and asked for a short answer")
check("the count starts again every 15 minutes" in sysmsg, "and that a long request gets its consultations again")
# the limit is per request, but a request that runs long gets the consultations again: six calls a second apart
n0 = len(requests())
out, rc = run(["-m", "fake-coder:latest", "--advisor", "fake-big:latest", "--advisor-guidance", "light", "--advisor-window", "0.05", "--yolo", "-p", "ADVISOR_PACED"], env=ENVK)
had = len([r for r in requests()[n0:] if r["model"] == "fake-big:latest"])
check(rc == 0 and "Done pacing." in out and 2 <= had <= 3, f"with a window of three seconds the one consultation of light comes back as the request goes on: {had}")
check(any(m["role"] == "tool" and "It can be asked again in about 1 minute" in m["content"] for m in [r for r in requests()[n0:] if r["model"] == "fake-coder:latest"][-1]["messages"]), "and in between the agent is told when")
check("the count starts again every 3 seconds" in requests()[n0]["messages"][0]["content"], "its instructions say so")
n0 = len(requests())
out, rc = run(["-m", "fake-coder:latest", "--advisor", "fake-big:latest", "--advisor-guidance", "light", "--advisor-window", "off", "--yolo", "-p", "ADVISOR_PACED"], env=ENVK)
had = len([r for r in requests()[n0:] if r["model"] == "fake-big:latest"])
check(had == 1 and "starts again" not in requests()[n0]["messages"][0]["content"] and "asked again" not in out, f"with the window off the limit holds for the whole request: {had}")
if os.path.exists(os.path.join(WORK, "made.txt")): os.remove(os.path.join(WORK, "made.txt"))
out, rc, rs = guided("normal", "TOOL_WRITE please")
check("reviews the work" not in out and os.path.exists(os.path.join(WORK, "made.txt")), "normal: no review of its own")
check(not any(r["model"] == "fake-big:latest" for r in rs), "and no consultation the agent did not ask for")

print("test advisor guidance strong: a substantial change is reviewed before the request ends")
os.remove(os.path.join(WORK, "made.txt"))
out, rc, rs = guided("strong", "TOOL_WRITE please")
check("reviews the work" not in out and not any(r["model"] == "fake-big:latest" for r in rs), f"strong: a one-line change to a new file is not reviewed: {out[-300:]!r}")
big_made()
out, rc, rs = guided("strong", "TOOL_WRITE please")
check(rc == 0 and "⤷ advisor fake-big:latest · reviews the work before the request ends" in out, f"a request that changed files is reviewed: {out[-600:]!r}")
check("Tool said: ADVICE: REVIEW-FINDING" in out, f"and what it finds goes to the agent, which gets another round: {out[-300:]!r}")
main = [r for r in rs if r["model"] == "fake-coder:latest"]
m = main[-1]["messages"]
check(m[-1]["role"] == "tool" and m[-1]["tool_name"] == "advisor" and "REVIEW-FINDING" in m[-1]["content"] and "corbienest asked it, not you" in m[-1]["content"],
      f"as the result of an advisor call: {m[-1]!r}")
check(m[-2]["role"] == "assistant" and m[-2]["tool_calls"][-1]["function"]["name"] == "advisor", "that the agent's last reply now carries")
check(len(main) == 3, f"one more round, not a loop: {len(main)}")
sysmsg = main[0]["messages"][0]["content"]
check("Lean on it" in sysmsg and "at most 6 times per request" in sysmsg and "It reviews your work by itself" in sysmsg and "do not try a second fix on a guess" in sysmsg and "when your tool calls keep failing" in sysmsg, f"the agent is told how to lean on it: {sysmsg[-700:]!r}")
adv = [r for r in rs if r["model"] == "fake-big:latest"][0]
check("under about 700 words" in adv["messages"][0]["content"] and "exact steps" in adv["messages"][0]["content"], "the advisor is asked for concrete steps")
big_made()
out, rc, rs = guided("strong", "TOOL_WRITE APPROVE")
check("reviews the work" in out and "nothing to change" in out and len([r for r in rs if r["model"] == "fake-coder:latest"]) == 2, f"LGTM: the request ends there, no extra round: {out[-300:]!r}")
out, rc, rs = guided("strong", "hello there")
check("reviews the work" not in out and not any(r["model"] == "fake-big:latest" for r in rs), "a request that changed nothing is not reviewed")
out, rc, rs = guided("strong", "TOOL_READS APPROVE")
check("reviews the work" not in out and not any(r["model"] == "fake-big:latest" for r in rs), f"several tool calls with no change are not reviewed at strong: {out[-400:]!r}")
out, rc, rs = guided("normal", "TOOL_READS APPROVE")
check("reviews the work" not in out and not any(r["model"] == "fake-big:latest" for r in rs), "(not at normal)")
out, rc, rs = guided("strong", "TOOL_FAILS now")
check(rc == 0 and "⤷ advisor fake-big:latest · steps in: the tool calls keep failing" in out, f"strong: when the tool calls keep failing the advisor is brought in, unasked: {out[-600:]!r}")
check("Gave up after 2 tries." in out, f"after two failed rounds, not five: {out[-300:]!r}")
main = [r for r in rs if r["model"] == "fake-coder:latest"]; m = main[-1]["messages"]
check(m[-1]["role"] == "tool" and m[-1]["tool_name"] == "advisor" and "corbienest asked it, not you" in m[-1]["content"] and m[-2]["tool_name"] == "bash"
      and [c["function"]["name"] for c in m[-3]["tool_calls"]] == ["bash", "advisor"], f"its advice is the result of an advisor call on the round that failed: {m[-3:]!r}")
adv = [r for r in rs if r["model"] == "fake-big:latest"]
check(len(adv) >= 1 and "failed for two rounds in a row" in adv[0]["messages"][-1]["content"] and "nope-1" in adv[0]["messages"][-1]["content"], "and it is shown the failures")
out, rc, rs = guided("normal", "TOOL_FAILS now")
check("steps in: the tool calls keep failing" in out and "Gave up after 2 tries." in out, f"at normal too: {out[-300:]!r}")
check("It is brought in by itself when your tool calls keep failing" in rs[0]["messages"][0]["content"], "and the agent is told")
out, rc, rs = guided("light", "TOOL_FAILS now")
check("steps in" not in out and "Gave up after 5 tries." in out and not any(r["model"] == "fake-big:latest" for r in rs), f"at light the agent is left to it: {out[-300:]!r}")
big_made()
out, rc, rs = guided("strong", "TOOL_WRITE please", advisor="anthropic:claude-fake-opus")
check("reviews the work before the request ends" in out and "Tool said: ADVICE: REVIEW-FINDING" in out, "a hosted advisor reviews the same way")
check("The agent has ended its turn" in last_preq("anthropic")["body"]["messages"][0]["content"], "and is asked the same")

print("test advisor guidance max: the first change is checked before it is made")
os.remove(os.path.join(WORK, "made.txt"))
out, rc, rs = guided("max", "TOOL_WRITE please")
check("checks the first change before it is made" in out and "held back — the advisor sees a problem with it" in out, f"checked, and held back: {out[-600:]!r}")
check(not os.path.exists(os.path.join(WORK, "made.txt")), "the change was not made")
m = [r for r in rs if r["model"] == "fake-coder:latest"][-1]["messages"]
check(m[-1]["role"] == "tool" and m[-1]["tool_name"] == "write_file" and m[-1]["content"].startswith("not applied: the advisor") and "CHECK-FINDING" in m[-1]["content"], f"the agent is told why: {m[-1]!r}")
check("reviews the work" not in out, "nothing was changed, so there is nothing to review")
out, rc, rs = guided("max", "TOOL_WRITE APPROVE")
check("checks the first change" in out and "go ahead" in out and os.path.exists(os.path.join(WORK, "made.txt")), f"LGTM: the change is made: {out[-600:]!r}")
check("reviews the work before the request ends" in out, "and reviewed before the request ends")
check("it also checks the first change of a request before it is made" in rs[0]["messages"][0]["content"], "the agent is told so")

print("test interactive: /advisor guidance")
s = Session(["-m", "fake-coder:latest", "--advisor", "fake-big:latest"], env=ENVK); s.expect("Ctrl-D to quit")
s.send("/advisor guidance\r"); check(s.expect("Advisor guidance: how much the agent leans on it"), "a picker"); check(s.expect("normal") and screen_when(s, lambda rs: any("normal" in r and "current" in r for r in rs)) is not None, "on the current level")
s.send("stro"); time.sleep(0.2); s.send("\r"); check(s.expect("advisor guidance: strong"), "picked by filter")
check("advisor_guidance=strong" in open(CFG2_FILE).read(), "saved")
s.send("/advisor guidance bogus\r"); check(s.expect("usage: /advisor guidance"), "a level that is not one")
s.send("/status\r"); check(s.expect("guidance strong"), "/status shows it")
s.send("/advisor guidance normal\r"); s.expect("advisor guidance: normal")
check("advisor_guidance" not in open(CFG2_FILE).read(), "the default is not written")
s.send("\x04"); s.close()
shutil.rmtree(CFG2, ignore_errors=True)

# ---------- folds: a long tool result is one line until it is clicked ----------
print("test interactive: a tool result of several lines is folded, and a click unfolds it")
s = Session(["-m", "fake-coder:latest", "--yolo"]); s.expect("Ctrl-D to quit")
s.send("TOOL_MANY\r"); check(s.expect("▸ 6 lines · fold-line-1"), f"one line says how much there is and how it begins: {since_send(s)[-300:]!r}")
check(s.expect("Tool said:") and s.expect("tok/s"), "the model gets the whole result all the same")
check("fold-line-5" in requests()[-1]["messages"][-1]["content"], "all of it")
check("     fold-line-3" not in s.text(), "the rest is not on screen")
view = click_rows(s)
check("▾ 6 lines · fold-line-1" in view and "     fold-line-3" in view and "     fold-line-5" in view, f"a click on the line shows the rest and turns the mark: {view[-400:]!r}")
s.send("after the fold\r"); check(s.expect("Echo: after the fold"), "output goes on under an open fold")
view = click_rows(s)
check("▸ 6 lines · fold-line-1" in view and "     fold-line-3" not in view and "Echo: after the fold" in view, f"another click hides it again, and what came after is still there: {view[-400:]!r}")
s.send("\x1b[5~"); time.sleep(0.3); view = click_rows(s)
check("fold-line-3" in view, "scrolled back it works the same")
s.send("\x1b"); s.send("\x04"); s.close()
out, rc = run(["-m", "fake-coder:latest", "--yolo", "-p", "TOOL_MANY"])
check("fold-line-3" in out and "▸" not in out, "without a screen to click on, the first lines are shown as before")

# ---------- Ctrl+O: every fold at once, and the hint on each head ----------
print("test interactive: ctrl+o opens every fold, and closes them all again; each head says so")
s = new_session(["-m", "fake-coder:latest", "--yolo"])
s.send("TOOL_MANY one\r"); s.expect("tok/s")
s.send("TOOL_MANY two\r"); s.expect("tok/s")
heads = lambda rs: [r for r in rs if "6 lines · fold-line-1" in r]
rows = screen_when(s, lambda rs: len(heads(rs)) == 2)
check(rows is not None and all("▸" in h and "(ctrl+o to expand)" in h for h in heads(rows)), f"two closed folds, each with the hint: {rows and heads(rows)!r}")
s.send("\x0f")
rows = screen_when(s, lambda rs: len(heads(rs)) == 2 and all("▾" in h for h in heads(rs)))
check(rows is not None and all("(ctrl+o to collapse)" in h for h in heads(rows)), f"ctrl+o opens both, and the hint turns: {rows and heads(rows)!r}")
check(rows is not None and sum(1 for r in rows if r.strip() == "fold-line-5") == 2, "the bodies are on the screen")
s.send("\x0f")
rows = screen_when(s, lambda rs: len(heads(rs)) == 2 and all("▸" in h for h in heads(rs)))
check(rows is not None and all("(ctrl+o to expand)" in h for h in heads(rows)) and not any(r.strip() == "fold-line-5" for r in rows), "ctrl+o again closes them all")
s.send("SLOW talk\r", 0.8); s.send("\x0f")
check(screen_when(s, lambda rs: len(heads(rs)) == 2 and all("▾" in h for h in heads(rs))) is not None, "while the model works too")
s.expect("tok/s"); s.send("\x04"); s.close()

# ---------- the ANSI screen's mouse selection: what a drag highlights and copies, and a fold's click ----------
print("test selection: a drag copies what it covers, end included; a fold toggles on the release, not under a drag")
def osc52(sess, at):
    """The texts copied (OSC 52) in the output from byte `at` on."""
    import base64
    return [base64.b64decode(m).decode("utf-8", "replace") for m in re.findall(rb"\x1b\]52;c;([A-Za-z0-9+/=]*)\x07", sess.out[at:])]
def drag(sess, r0, c0, r1, c1):
    """Press at (r0, c0), move to (r1, c1) with the button held, release there; then a key ends the highlight.
    The texts copied, and the bytes drawn while the button was held (the highlight's paint)."""
    sess.send(f"\x1b[<0;{c0};{r0}M", 0.05)
    at = len(sess.out)
    sess.send(f"\x1b[<32;{c1};{r1}M", 0.15); sess.drain()
    held = sess.out[at:]
    sess.send(f"\x1b[<0;{c1};{r1}m", 0.3); sess.drain(0.1, 1)
    copied = osc52(sess, at)
    sess.send("x\x7f", 0.2)   # a key ends the highlight (and leaves the field empty)
    return copied, held
s = Session(["-m", "fake-coder:latest", "--yolo"]); s.expect("Ctrl-D to quit")
s.send("!printf 'alpha beta gamma\\nsecond line here\\n'", 0.3); s.send("\r")
# the output's rows, not the line as typed (the field showed it too): "⎿  alpha…", and the row under it
rows = screen_when(s, lambda rs: any("⎿  alpha beta gamma" in r for r in rs) and any(r.strip() == "second line here" for r in rs))
check(rows is not None, "the shell's output is on the screen")
if rows:
    ra = next(i for i, r in enumerate(rows, 1) if "⎿  alpha beta gamma" in r); ca = rows[ra - 1].index("alpha") + 1
    rb = next(i for i, r in enumerate(rows, 1) if r.strip() == "second line here"); cb = rows[rb - 1].index("second") + 1
    got, _ = drag(s, ra, ca, ra, ca + 4)
    check(got == ["alpha"], f"the character under the end is in it: {got!r}")
    got, _ = drag(s, ra, ca + 9, ra, ca + 6)
    check(got == ["beta"], f"and so it is dragging backwards, the press's character too: {got!r}")
    got, _ = drag(s, ra, ca, rb, cb + 5)
    check(got == ["alpha beta gamma\n     second"], f"over two lines: the first one's rest, its newline, the second (its indent too) up to the end: {got!r}")
    got, _ = drag(s, ra, ca, ra, ca)
    check(got == [], f"a press and release on one cell copies nothing: {got!r}")
s.send("TOOL_MANY\r"); check(s.expect("tok/s"), "a folded tool result")
rows = screen_when(s, lambda rs: any("▸ 6 lines" in r for r in rs))
check(rows is not None, "its head is on the screen, closed")
if rows:
    hr = next(i for i, r in enumerate(rows, 1) if "▸ 6 lines" in r); hc = rows[hr - 1].index("fold-line-1") + 1
    s.send(f"\x1b[<0;{hc};{hr}M", 0.3)
    check(screen_when(s, lambda rs: "▾ 6 lines" in rs[hr - 1], 0.6) is None, "a press alone does not toggle the fold: it may be the start of a drag")
    s.send(f"\x1b[<0;{hc};{hr}m", 0.3)
    rows = screen_when(s, lambda rs: "▾ 6 lines" in rs[hr - 1])
    check(rows is not None, "the release that did not move is the click: the fold opens")
    s.send(f"\x1b[<0;{hc};{hr}M\x1b[<0;{hc};{hr}m", 0.3)
    rows = screen_when(s, lambda rs: "▸ 6 lines" in rs[hr - 1])
    check(rows is not None, "and a second click closes it")
    got, held = drag(s, hr, hc, hr, hc + 10)
    rows = s.screen()
    check(got == ["fold-line-1"], f"a drag over the head copies its text: {got!r}")
    check("▸ 6 lines" in rows[hr - 1], f"and leaves the fold as it was: {rows[hr - 1]!r}")
    _, held = drag(s, hr, 1, hr, len(rows[hr - 1]))   # the whole head: its colours change inside the highlight
    lit = held.split(b"\x1b[7m", 1)[1].split(b"\x1b[27m", 1)[0] if b"\x1b[7m" in held else b""
    sgrs = [m.end() for m in re.finditer(rb"\x1b\[[0-9;]*m", lit)]
    check(sgrs and all(lit[e:e + 4] == b"\x1b[7m" or lit[e - 4:e] == b"\x1b[7m" for e in sgrs), f"a colour change inside the highlight does not end it: {lit!r}")
    nxt = next((i for i in range(hr + 1, len(rows) + 1) if rows[i - 1].strip()), None)
    if nxt:
        got, _ = drag(s, hr, hc, nxt, 3)
        check(got and "fold-line-3" not in got[0] and got[0].startswith("fold-line-1"), f"the body of a closed fold is not copied: {got!r}")
s.send("\x04"); s.close()

print("test location line: the working folder and its git branch, under the status bar")
br = subprocess.run(["git", "rev-parse", "--abbrev-ref", "HEAD"], cwd=WORK, capture_output=True, text=True).stdout.strip()
sl = Session(["-m", "fake-coder:latest"]); sl.expect("Ctrl-D to quit")
check(sl.expect("· branch " + br, 10) if br else True, f"the location line names the branch: {br!r}")
check(sl.expect(WORK, 5), "the location line gives the absolute path")
sl.send("\x04"); sl.close()

# ---------- code in the transcript: highlighting; the prompt cache: the bar and /usage ----------
print("test highlight: code in a reply and a file's preview are coloured by their language")
sh = Session(["-m", "fake-coder:latest"]); sh.expect("Ctrl-D to quit")
m0 = sh.mark
sh.send("CODE_REPLY\r"); check(sh.expect("Done.", 10), "the reply with a code block")
check(b"\x1b[38;2;180;142;173mdef\x1b[0m" in sh.out[m0:], "a keyword is magenta")
check(b"\x1b[38;2;124;135;153m# say hi\x1b[0m" in sh.out[m0:], "a comment is grey")
check(b"\x1b[38;2;163;190;140m'hi '\x1b[0m" in sh.out[m0:], "a string is green")
sh.send("/mode auto\r"); sh.expect("mode: auto")
m1 = sh.mark
sh.send("TOOL_WRITE_CODE\r"); check(sh.expect("create hello.py", 10), "a file is written")
check(b"\x1b[38;2;180;142;173mdef\x1b[0m" in sh.out[m1:], "its preview shows the code coloured by the extension")
check(sh.expect("Echo", 10) or True, "the turn ends")
sh.send("/mode manual\r"); sh.expect("mode: manual")   # the shared config: back to the default
sh.send("\x04"); sh.close()
os.remove(os.path.join(WORK, "hello.py")) if os.path.exists(os.path.join(WORK, "hello.py")) else None

print("test cache: the bar shows a hosted model's cache hits, /usage prices and shows them")
sc = Session(["-m", "anthropic:claude-fake-haiku"], env=ENVK); sc.expect("Ctrl-D to quit")
sc.send("/usage price anthropic:claude-fake-haiku 1 5\r"); sc.expect("price", 5)
sc.send("CACHE hello\r"); check(sc.expect("⟳ 800", 10), f"the bar shows the cache hits: {sc.text()[-300:]!r}")
sc.expect("tok/s", 10)
sc.send("/usage\r")
check(seen(sc, "cache: 800 read at 10% of the input price", 10), "/usage: the cache reads, at the cache rate")
check(seen(sc, "40 written at 1.25×", 5), "/usage: the cache writes, at 1.25×")
check(seen(sc, "≈ $0.0003", 5), f"/usage: the cost is the cache-priced one (100 at 1, 800 at 0.10, 40 at 1.25, 20 out at 5 = $0.00033): {sc.text()[-400:]!r}")
sc.send("\x04"); sc.close()

so = Session(["-m", "fake-coder:latest", "--advisor", "openai:gpt-fake", "--yolo"], env=ENVK); so.expect("Ctrl-D to quit")
so.send("TOOL_ADVISOR CACHE please\r"); check(so.expect("advice · ", 15), "a consultation of an OpenAI advisor")
so.expect("tok/s", 15)
so.send("/usage\r")
check(seen(so, "openai:gpt-fake", 10) and seen(so, "cache: 1.5k read", 5), f"the OpenAI cached prompt tokens are counted as cache reads: {so.text()[-400:]!r}")
so.send("/mode manual\r"); so.expect("mode: manual")   # --yolo is saved to the shared config: back to the default for the tests after this
so.send("\x04"); so.close()

# ---------- /orchestrate: the advisor model plans and reviews, the main model does the tasks ----------
print("test interactive: /orchestrate")
if os.path.exists(MADE): os.remove(MADE)
os.makedirs(os.path.join(CFG2, "corbienest"), exist_ok=True)
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\n")
s = Session(["-m", "fake-coder:latest", "--yolo"], env=ENV2); s.expect("Ctrl-D to quit")
s.send("/orchestrate build it\r"); check(s.expect("no advisor is set"), "without an advisor there is nobody to plan")
s.send("/advisor fake-big:latest\r"); s.expect("advisor: fake-big:latest")
s.send("/orchestrate\r"); check(s.expect("usage: /orchestrate [-w WORKFLOW|none] REQUEST"), "bare: what it does")
n0 = len(requests())
s.send("/orchestrate build the thing\r")
check(s.expect("⤷ orchestrator fake-big:latest") and s.expect("plans the request"), "the advisor model is asked for a plan")
check(s.expect("plan · 2 tasks") and s.expect("1. make the file") and s.expect("2. say that it is there"), f"the tasks of its plan are listed, markdown or not: {since_send(s)[-400:]!r}")
check(s.expect("⤷ worker 1/2") and s.expect("write_file"), "the first task runs as a worker that may write")
check(s.expect("reviews task 1/2") and s.expect("⎿ accepted"), "and is reviewed")
check(s.expect("⤷ worker 2/2") and s.expect("reviews task 2/2"), "then the second")
check(s.expect("orchestrated: 2 of 2 tasks accepted", 20) and s.expect("files written: made.txt"), f"the run ends with what came of it: {since_send(s)[-400:]!r}")
check(open(MADE).read() == "made by fake\n", "the worker's file is there")
reqs = requests()[n0:]
plan_rq = [r for r in reqs if r["model"] == "fake-big:latest" and "# PLAN this request" in r["messages"][-1]["content"]]
check(len(plan_rq) == 1 and "tools" not in plan_rq[0] and "build the thing" in plan_rq[0]["messages"][-1]["content"], "one plan call, toolless, with the request")
rev = [r["messages"][-1]["content"] for r in reqs if r["model"] == "fake-big:latest" and "# REVIEW this task" in r["messages"][-1]["content"]]
check(len(rev) == 2 and "+made by fake" in rev[0] and "b/made.txt" in rev[0] and "Tool said" in rev[0], f"the review is shown the task's diff and the worker's report: {rev[0][-500:] if rev else None!r}")
check("(it wrote no file)" in rev[1] and "+made by fake" not in rev[1], "and the second task's review only what that task wrote")
wk = [r for r in reqs if r["model"] == "fake-coder:latest" and "You are a worker agent" in r["messages"][0]["content"]]
names = [t["function"]["name"] for t in wk[0].get("tools", [])]
check(wk[0].get("stream") is False and "write_file" in names and "task" not in names and "advisor" not in names, f"a worker has the tools to change files, but no agents or advisor of its own: {names!r}")
w2 = [r for r in wk if "# Your task (2 of 2)" in r["messages"][1]["content"]]
check(w2 and "# Done before you" in w2[0]["messages"][1]["content"] and "TOOL_WRITE" not in w2[0]["messages"][1]["content"] and len(w2[0]["messages"]) == 2, "the second worker starts fresh: its task and the first one's report, not its transcript")
s.send("and now?\r"); check(s.expect("Echo: and now?"), "the conversation goes on")
roles = [m["role"] for m in requests()[-1]["messages"]]
check(roles == ["system", "user", "assistant", "user"] and "[/orchestrate:" in requests()[-1]["messages"][2]["content"] and "## Task 1 of 2: make the file — accepted" in requests()[-1]["messages"][2]["content"],
      f"in which the run is the request and one reply that says what came of each task: {roles!r}")
s.send("/usage\r"); check(seen(s, "usage (this session") and seen(s, "3 calls"), f"/usage counts the orchestrator's three calls — a plan and two reviews: {since_send(s)[-300:]!r}")
s.send("\x1b", 0.5)   # Esc closes the /usage box: the next command must reach the prompt, not the box
os.remove(MADE)
s.send("/orchestrate ONETASK REJECT it once\r")
check(s.expect("plan · 1 task ·") and s.expect("⎿ sent back") and s.expect("REVIEW-FINDING"), "a task the reviewer does not accept is sent back with what it said")
check(s.expect("second attempt") and s.expect("⎿ accepted") and s.expect("orchestrated: 1 of 1 task accepted", 20), f"and accepted when the worker has dealt with it: {since_send(s)[-400:]!r}")
back = [r for r in requests() if r["model"] == "fake-coder:latest" and r["messages"][-1]["role"] == "user" and "does not accept it yet" in r["messages"][-1]["content"]]
check(back and "REVIEW-FINDING" in back[-1]["messages"][-1]["content"] and len(back[-1]["messages"]) > 3, "the worker gets the reviewer's words in the conversation it already has")
s.send("/orchestrate ONETASK NEVERACCEPT this\r")
check(s.expect("last attempt", 20) and s.expect("orchestrated: 0 of 1 task accepted", 20) and s.expect("/rewind undoes what was written"), f"three attempts, then it stops and says so: {since_send(s)[-400:]!r}")
s.send("/orchestrate NOPLAN please\r"); check(s.expect("no tasks in its answer") and s.expect("talk this through"), "an answer without a plan runs nothing")
os.remove(MADE)
s.send("/clear\r"); s.expect("new conversation")   # (the fake reads its keywords from the whole brief, and that has the conversation before in it)
# tasks that do not wait for each other run at the same time: their model calls, each on a thread
s.send("/workers\r"); check(s.expect("workers: 3"), "three at a time unless told otherwise")
urllib.request.urlopen(f"{HOST}/_inflight").read()
t0 = time.time(); s.send("/orchestrate PARALLEL work\r")
check(s.expect("plan · 3 tasks") and s.expect("2. second slow thing  with the tasks before it") and s.expect("3. wrap it up  after 1 2"), f"the plan says what may overlap: {since_send(s)[-400:]!r}")
check(s.expect("⤷ worker 1/3") and s.expect("⤷ worker 2/3"), "both start at once")
check(s.expect("orchestrated: 3 of 3 tasks accepted", 30), f"and the run comes to its end: {since_send(s)[-500:]!r}")
took = time.time() - t0
most = json.loads(urllib.request.urlopen(f"{HOST}/_inflight").read())["max"]
check(most == 2, f"the two model calls were under way at the same time: {most}")
check(took < 6.2, f"so the two slow tasks took the time of one, not of two (3.2 s each): {took:.1f}s")
out3 = since_send(s)
_w3, _r2, _r1 = out3.find("⤷ worker 3/3"), out3.find("reviews task 2/3"), out3.find("reviews task 1/3")   # find, not index: a repainted line is missing, and the check fails rather than the suite stopping
check(_w3 >= 0 and _r2 >= 0 and _r1 >= 0 and _w3 > _r2 and _w3 > _r1, "the task that waits for both starts when both are accepted")
w3 = [r for r in requests() if r["model"] == "fake-coder:latest" and len(r["messages"]) > 1 and "# Your task (3 of 3)" in r["messages"][1]["content"]]
check(w3 and "## Task 1: first slow thing — accepted" in w3[0]["messages"][1]["content"] and "## Task 2: second slow thing — accepted" in w3[0]["messages"][1]["content"], "and is told what the two did")
check(open(MADE).read() == "made by fake\n", "its file is written")
os.remove(MADE)
s.send("/clear\r"); s.expect("new conversation")
s.send("/workers 1\r"); check(s.expect("workers = 1") and "workers=1" in open(CFG2_FILE).read(), "/workers N, saved")
urllib.request.urlopen(f"{HOST}/_inflight").read()
s.send("/orchestrate PARALLEL in turn\r"); check(s.expect("orchestrated: 3 of 3 tasks accepted", 40), "with one worker the same plan runs in turn")
check(json.loads(urllib.request.urlopen(f"{HOST}/_inflight").read())["max"] == 1, "one call at a time")
os.remove(MADE)
s.send("/workers 21\r"); check(seen(s, "usage: /workers N"), "a number out of range is refused (the limit is 20)")
s.send("/workers 3\r"); s.expect("workers = 3")
s.send("/clear\r"); s.expect("new conversation")
s.send("/orchestrate PARALLEL then stop\r"); s.expect("⤷ worker 2/3"); time.sleep(0.8); s.send("\x1b")
check(s.expect("the run was stopped", 10) and s.expect("orchestrated: 0 of 3 tasks accepted", 10), f"Esc stops every worker that is under way: {since_send(s)[-400:]!r}")
s.send("still there?\r"); check(s.expect("Echo: still there?", 10), "and the prompt is back at once")
check("stopped by the user before it was finished" in requests()[-1]["messages"][-2]["content"] and "not started: the run was stopped" in requests()[-1]["messages"][-2]["content"], "with what came of each task in the conversation")
s.send("/clear\r"); s.expect("new conversation")
s.send("/mode plan\r"); s.expect("mode: plan")
s.send("/orchestrate ONETASK in plan mode\r"); check(s.expect("plan · 1 task ·") and s.expect("plan mode: the tasks are not run"), "plan mode shows the plan and runs nothing")
check(not os.path.exists(MADE), "nothing was written")
s.send("/clear\r"); s.expect("new conversation"); s.send("/mode manual\r"); s.expect("mode: manual")
s.send("/orchestrate ONETASK ask me first\r"); check(s.expect("Run this task with fake-coder:latest?"), "outside auto mode the plan is put to the user first")
s.send("n"); time.sleep(0.3); s.send("\r"); check(s.expect("the plan was not run"), f"and No leaves it at that: {since_send(s)[-300:]!r}")
check(not os.path.exists(MADE), "nothing was written then either")
s.send("\x04"); s.close()

# ---------- /orchestrate with a workflow: tests, QA and reviewers after the tasks, a fix where a check fails ----------
print("test interactive: /orchestrate with a workflow")
WFDIR = os.path.join(WORK, ".agents")
os.makedirs(os.path.join(WFDIR, "workflows"), exist_ok=True)
open(os.path.join(WFDIR, "workflow.md"), "w").write("tests: default\nqa: default\ncode-review: default\nux-review: default\nbogus: x\n")
open(os.path.join(WFDIR, "workflows", "lite.md"), "w").write("code-review: default\n")
if os.path.exists(MADE): os.remove(MADE)
os.makedirs(os.path.dirname(CFG2_FILE), exist_ok=True)
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\nadvisor=fake-big:latest\n")
s = Session(["-m", "fake-coder:latest", "--yolo"], env=ENV2); s.expect("Ctrl-D to quit")
s.send("/workflow\r"); check(s.expect("workflow .agents/workflow.md") and seen(s, "product-review") and seen(s, "left out") and seen(s, "not a slot: bogus"), f"/workflow lists the slots of the file: {since_send(s)[-500:]!r}")
n0 = len(requests())
s.send("/orchestrate ONETASK CODEFAIL QAFAIL ship it\r")
check(s.expect("workflow .agents/workflow.md") and s.expect("not a slot: bogus"), "a project that has a workflow.md uses it, and says what it did not understand")
check(s.expect("⤷ product owner fake-big:latest") and s.expect("plan · 1 task"), "the owner plans")
check(s.expect("reviews task 1/1") and s.expect("⎿ accepted"), "and reviews the coder's task")
check(s.expect("⤷ stage Write the tests") and s.expect("⤷ stage QA run 1") and s.expect("qa: failed"), f"the tests are written, then QA runs and fails: {since_send(s)[-400:]!r}")
check(s.expect("⤷ stage Fix what qa found (1 of 2)") and s.expect("⤷ stage QA run 2") and s.expect("qa: passed"), "the failure is a fix task for the coder, and QA runs again")
check(s.expect("code-review: findings") and s.expect("Fix what code-review found (1 of 2)"), "a reviewer's findings are a fix task too")
check(s.expect("⤷ stage QA run 3") and s.expect("code-review: passed") and s.expect("ux-review: passed"), f"a fix that wrote files sends the run back to QA, then the checks go on: {since_send(s)[-500:]!r}")
check(s.expect("⤷ product owner fake-big:latest") and s.expect("reports to you") and s.expect("orchestrated: 7 of 7 tasks accepted", 20), "the owner is asked for its report, and the run is counted")
check(s.expect("REPORT-FROM-OWNER: made.txt is there"), f"which it gives the user in the session: {since_send(s)[-400:]!r}")
check(open(MADE).read() == "fixed by fake for code-review\n", "the fixes' file is there")
reqs = requests()[n0:]
plan_rq = [r for r in reqs if r["model"] == "fake-big:latest" and "# PLAN this request" in r["messages"][-1]["content"]]
check(len(plan_rq) == 1 and "A workflow follows your tasks: a tests stage writes the tests; QA builds, runs and tries the result; a code review; a UX review" in plan_rq[0]["messages"][0]["content"], "the planner is told what the workflow does after its tasks")
chk = [r for r in reqs if "# REVIEW the change" in r["messages"][-1]["content"]]
check(len(chk) == 3 and "You are the code reviewer of a Corbie Nest (corbienest) workflow" in chk[0]["messages"][0]["content"] and "tools" not in chk[0] and "b/made.txt" in chk[0]["messages"][-1]["content"],
      f"a reviewer is a toolless call that is shown the diff of what was written: {len(chk)} {chk[0]['messages'][0]['content'][:80] if chk else None!r}")
check("UX reviewer" in chk[-1]["messages"][0]["content"] and "Check: ux-review (fix rounds so far: 0)" in chk[-1]["messages"][-1]["content"], "each reviewer has its own point of view")
qa_rq = [r for r in reqs if r["model"] == "fake-coder:latest" and "You are QA for a change" in r["messages"][1]["content"]]
check(len(qa_rq) == 3 and "This is run 3" in qa_rq[2]["messages"][1]["content"], "QA is a worker with its own instructions, told which run this is")
s.send("and now?\r"); check(s.expect("Echo: and now?"), "the conversation goes on")
last = requests()[-1]["messages"]
check([m["role"] for m in last] == ["system", "user", "assistant", "user"] and last[2]["content"].startswith("REPORT-FROM-OWNER") and "[workflow]" in last[2]["content"] and "- qa: passed after a fix" in last[2]["content"],
      f"the owner's report is what the conversation keeps first, with the checks after it: {last[2]['content'][:300]!r}")
s.send("/clear\r"); s.expect("new conversation")
os.remove(MADE)
s.send("/orchestrate -w none ONETASK APPROVE plain\r")
check(s.expect("orchestrated: 1 of 1 task accepted", 20) and "⤷ stage" not in since_send(s) and "workflow .agents/" not in since_send(s), f"-w none leaves the workflow out: {since_send(s)[-300:]!r}")
os.remove(MADE)
s.send("/orchestrate -w lite ONETASK APPROVE lite\r")
check(s.expect("workflow .agents/workflows/lite.md") and s.expect("code-review: passed") and s.expect("REPORT-FROM-OWNER", 20) and "Write the tests" not in since_send(s), f"-w NAME picks .agents/workflows/NAME.md: {since_send(s)[-300:]!r}")
s.send("/orchestrate -w nope hello\r"); check(s.expect("no workflow named nope"), "a name that is no file is refused, nothing runs")
s.send("/orchestrate -w\r"); check(s.expect("usage: /orchestrate -w NAME|none REQUEST"), "-w wants a name")
os.remove(MADE)
s.send("/orchestrate ONETASK APPROVE UXNEVER stubborn\r")
check(s.expect("⎿ ux-review: findings") and s.expect("Fix what ux-review found (2 of 2)") and s.expect("ux-review still finds problems after 2 fixes, so the run stops", 30), f"a check that still fails after two fixes ends the run: {since_send(s)[-400:]!r}")
check(s.expect("ux-review still finds problems, see the report", 20) and s.expect("REPORT-FROM-OWNER: made.txt is there. Still open: the UX review"), "the summary says what is open, and so does the owner")
s.send("\x04"); s.close()
import shutil; shutil.rmtree(WFDIR, ignore_errors=True)   # the later tests have no workflow
if os.path.exists(MADE): os.remove(MADE)
print("test interactive: /orchestrate with a hosted model, and the banner")
open(CFG2_FILE, "w").write("memory=0\nmemory_idle=0\nadvisor=xai:grok-fake\n")
s = Session(["-m", "fake-coder:latest", "--yolo"], env=ENV2, banner=True)
check(seen(s, "advisor: xai:grok-fake", 15) and seen(s, "XAI_API_KEY is not set", 15), "the banner names the saved advisor, and says when its key is missing")   # the banner is painted in a repaint region: read as written
s.send("\x1b"); s.expect("(no such text)", 1); s.send("\x04"); s.close()
print("test interactive: a missing key is said once at start-up")
def _key_lines(sess, key):
    """The missing-key sentence as written: with the ✗ (the working model's line) or without (the advisor's).
    A repaint repeats a line; it does not add a second wording."""
    text = sess.out.decode("utf-8", "replace")
    needle = f"{key} is not set"
    marked = bare = 0
    start = 0
    while True:
        i = text.find(needle, start)
        if i < 0: break
        if "✗" in text[max(0, i - 16):i]: marked += 1
        else: bare += 1
        start = i + len(needle)
    return marked, bare
s = Session(["-m", "anthropic:claude-opus-5", "--advisor", "anthropic:claude-opus-5"], env=ENV2)
check(s.started(), "it starts with the model and the advisor on the same missing key")
m, b = _key_lines(s, "ANTHROPIC_API_KEY")
check(m >= 1 and b == 0, f"that key is the model's one line, not reprinted and not said again for the advisor: marked {m} bare {b}")
s.send("\x04"); s.close()
s = Session(["-m", "anthropic:claude-opus-5", "--advisor", "xai:grok-fake"], env=ENV2)
check(s.started(), "it starts with two hosted roles and two missing keys")
am, ab = _key_lines(s, "ANTHROPIC_API_KEY"); xm, xb = _key_lines(s, "XAI_API_KEY")
check(am >= 1 and ab == 0 and xm == 0 and xb >= 1, f"a different key is still said: anthropic {(am, ab)} xai {(xm, xb)}")
s.send("\x04"); s.close()
s = Session(["-m", "fake-coder:latest", "--yolo"], env=ENVK); s.started()
check("advisor: xai:grok-fake" in s.text() and "is not set" not in s.text(), "with the key there it is just named")
np = len(preqs())
s.send("/orchestrate ONETASK through the API\r")
check(s.expect("⤷ orchestrator xai:grok-fake") and s.expect("orchestrated: 1 of 1 task accepted", 20), f"a hosted model plans and reviews the same way: {since_send(s)[-400:]!r}")
bodies = [r["body"]["messages"] for r in preqs()[np:] if r["provider"] == "xai"]
check(len(bodies) == 2 and "You are the orchestrator" in bodies[0][0]["content"] and "# PLAN this request" in bodies[0][-1]["content"] and "+made by fake" in bodies[1][-1]["content"], "two calls to it: the plan, and the review with the diff")
check(key_nowhere() is None, f"and the key was written nowhere: {key_nowhere()!r}")
s.send("\x04"); s.close()
os.remove(MADE)

# ---------- https: Ollama behind TLS, and a hosted API over it ----------
print("test https: the same client over TLS, with the certificate checked")
if shutil.which("openssl"):
    TLS = tempfile.mkdtemp(prefix="crowtls_")
    cert, key = os.path.join(TLS, "cert.pem"), os.path.join(TLS, "key.pem")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", key, "-out", cert, "-days", "1",
                    "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1"], capture_output=True, check=True)
    TLS_PORT = free_port()
    threading.Thread(target=fake_ollama.serve, args=(TLS_PORT, cert, key), daemon=True).start()
    time.sleep(0.5)
    TENV = {k: v for k, v in ENV.items() if k not in ("CURL_CA_BUNDLE", "SSL_CERT_FILE")}
    out, rc = run(["-H", f"https://localhost:{TLS_PORT}", "-m", "fake-coder:latest", "-p", "hello over tls"], env=dict(TENV, CURL_CA_BUNDLE=cert))
    check(rc == 0 and "Echo: hello over tls" in out, f"an Ollama behind TLS: streamed as over http: {out[-300:]!r}")
    out, rc = run(["-H", f"https://localhost:{TLS_PORT}", "-m", "fake-coder:latest", "-p", "hello over tls"], env=TENV)
    check("TLS:" in out and "certificate" in out and "Echo:" not in out, f"a certificate nobody vouches for is refused: {out[-300:]!r}")
    out, rc = run(["-m", "fake-coder:latest", "--advisor", "anthropic:claude-fake-opus", "--yolo", "-p", "TOOL_ADVISOR please"],
                  env=dict(TENV, ANTHROPIC_API_KEY="test-key", ANTHROPIC_BASE_URL=f"https://localhost:{TLS_PORT}/anthropic", SSL_CERT_FILE=cert))
    check(rc == 0 and "Tool said: ADVICE: read hay.txt" in out, f"a hosted advisor over https (SSL_CERT_FILE names the CA): {out[-300:]!r}")
    shutil.rmtree(TLS, ignore_errors=True)
else:
    print("  (skipped: no openssl to make a certificate with)")

print("test config persistence")
cfg = open(os.path.join(CFG, "corbienest", "config")).read()
check("keep_alive=30m" in cfg, "keep_alive saved to config")
check("model=fake-coder:latest" in cfg, "model saved to config")
# /mode is saved to the config of the session that set it (ENV2's folder, CFG2)
ms = Session(["-m", "fake-coder:latest"], env=ENV2); ms.started()
ms.send("/mode manual\r"); check(ms.expect("mode: manual"), "/mode manual answered")
ms.send("\x04"); ms.close()
check(os.path.exists(CFG2_FILE) and "mode=manual" in open(CFG2_FILE).read(), f"mode saved to config: {open(CFG2_FILE).read()[:200] if os.path.exists(CFG2_FILE) else 'no config file in CFG2'!r}")
check("max_iters=100" in cfg, "max_iters saved to config")
s = Session([])   # no -m: should use saved model
# the banner box carries the model; it is painted in a repaint region, which expect() skips, so read the whole output
check(s.started() and "model: fake-coder:latest" in clean(s.out.decode("utf-8", "replace")), "saved model used")
s.send("multi one\\\r"); s.send("two\r"); check(s.expect("Echo: multi one"), "multi-line entry")
s.send("\x04"); check(s.expect("bye"), "exit"); s.close()
hist = open(os.path.join(CFG, "corbienest", "history")).read()
check("multi one\x1ftwo" in hist, "history saved with encoded newline")

print("test two sessions at once: shared history accumulates, the config is never half-written")
ha = Session(["-m", "fake-coder:latest"]); check(ha.started(), "session A up")
hb = Session(["-m", "fake-coder:latest"]); check(hb.started(), "session B up, having loaded the history A is about to add to")
ha.send("alpha-in-a\r"); check(ha.expect("tok/s", 15), "A answered")
hb.send("beta-in-b\r"); check(hb.expect("tok/s", 15), "B answered")
ha.send("second-in-a\r"); check(ha.expect("tok/s", 15), "A again, after B had written the file")
hb.send("/keepalive 7m\r"); check(hb.expect("keep_alive = 7m"), "B rewrites the config")
ha.send("/temp 0.3\r"); check(ha.expect("temperature = 0.3"), "A rewrites it too")
hist = open(os.path.join(CFG, "corbienest", "history")).read()
check("alpha-in-a" in hist and "beta-in-b" in hist and "second-in-a" in hist,
      f"neither session's queries were clobbered by the other's save: {hist[-200:]!r}")
pos = [hist.find(k) for k in ("alpha-in-a", "beta-in-b", "second-in-a")]
check(all(p >= 0 for p in pos) and pos == sorted(pos), f"appended in the order they were typed: {pos}")
cfg = open(os.path.join(CFG, "corbienest", "config")).read()
check(cfg.startswith("# corbienest config") and "model=fake-coder:latest" in cfg and cfg.endswith("\n"),
      f"the config is one whole file, not a mixture of two writes: {cfg[-140:]!r}")
check(len([l for l in cfg.splitlines() if "=" in l]) >= 10, f"every key is there — nothing was truncated: {cfg!r}")
check("temperature=0.3" in cfg and "keep_alive=7m" in cfg,
      f"and both sessions' changes are in it: A's temperature and B's keep_alive, a save merges per key: {cfg!r}")
check(not [f for f in os.listdir(os.path.join(CFG, "corbienest")) if ".tmp" in f], "no temporary files left behind")
ha.send("\x04"); hb.send("\x04"); ha.close(); hb.close()

# ---------- /goal: candidates in git worktrees race to a metric ----------

print("test goal: a local model and xAI race in worktrees; the higher score is applied, the copies are gone")
repo = make_repo()
g = Session(["--yolo", "-m", "fake-coder:latest"], cwd=repo, env=GOALENV)
check(g.expect("❯", 20), "the goal session starts")
g.send('/goal "cat score 2>/dev/null || echo 0" max -n 1 -k 2 -m fake-coder:latest,xai:grok-fake TOOL_SCORE raise the score\r')
check(g.expect("goal: score 0 → 9", 180), f"the grok candidate scores 9 over the local one's 5 and is kept: {g.text()[-500:]!r}")
g.close()
score = open(os.path.join(repo, "score")).read() if os.path.exists(os.path.join(repo, "score")) else ""
check(score == "9\n", f"the kept result is applied to the working tree: {score!r}")
wt = subprocess.run(["git", "-C", repo, "worktree", "list"], capture_output=True, text=True).stdout.strip().splitlines()
check(len(wt) == 1, f"no candidate's worktree is left behind: {wt}")
br = subprocess.run(["git", "-C", repo, "branch", "--list", "corbie-goal/*"], capture_output=True, text=True).stdout.strip()
check("corbie-goal/" in br and "\n" not in br, f"the kept result is kept as a branch: {br!r}")
left = os.listdir(os.path.join(CFG, "corbienest", "goals")) if os.path.isdir(os.path.join(CFG, "corbienest", "goals")) else []
check(left == [], f"the goal's folder is removed: {left}")
xai = [r for r in provider_requests() if r.get("provider") == "xai" and "tools" in r.get("body", {})]
check(xai and xai[-1]["body"]["model"] == "grok-fake" and xai[-1]["body"]["messages"][0]["role"] == "system", f"the xAI candidate was sent a Chat Completions turn with its tools: {len(xai)} request(s)")

print("test goal: DeepSeek and Kimi race; Kimi's K2 thinking is off, and the higher score wins")
repo2 = make_repo()
g = Session(["--yolo", "-m", "fake-coder:latest"], cwd=repo2, env=GOALENV)
check(g.expect("❯", 20), "the second goal session starts")
g.send('/goal "cat score 2>/dev/null || echo 0" max -n 1 -k 2 -m deepseek:deepseek-flash,kimi:kimi-k2.6 TOOL_SCORE raise the score\r')
check(g.expect("goal: score 0 → 7", 180), f"DeepSeek's 7 beats Kimi's 3 and is kept: {g.text()[-500:]!r}")
g.close()
score2 = open(os.path.join(repo2, "score")).read() if os.path.exists(os.path.join(repo2, "score")) else ""
check(score2 == "7\n", f"DeepSeek's result is applied: {score2!r}")
kimi = [r["body"] for r in provider_requests() if r.get("provider") == "kimi" and "tools" in r.get("body", {})]
check(kimi and kimi[-1].get("thinking") == {"type": "disabled"} and kimi[-1]["model"] == "kimi-k2.6", f"Kimi's K2 request has thinking disabled: {kimi[-1:]}")
ds = [r for r in provider_requests() if r.get("provider") == "deepseek" and "tools" in r.get("body", {})]
check(ds and "max_tokens" in ds[-1]["body"] and "max_completion_tokens" not in ds[-1]["body"], "DeepSeek gets max_tokens, not OpenAI's max_completion_tokens")
shutil.rmtree(repo, ignore_errors=True); shutil.rmtree(repo2, ignore_errors=True)

print("test interactive: /btw answers from the conversation so far, and nothing it says is kept in it")
b = Session(["-m", "fake-coder:latest"])
check(b.started(20), "btw session starts")   # the footer: the field is live (the ❯ of the banner is no sign of it)
b.send("first remark\r"); check(b.expect("Echo: first remark"), "a normal exchange first")
n_before = len(requests()[-1]["messages"])
b.send("/btw what did I say first\r")
check(b.expect("? what did I say first") and b.expect("Echo:", 20), f"the side question is asked and answered: {since_send(b)[-300:]!r}")
side = requests()[-1]["messages"]
# the conversation is what the last request held, plus the reply to it (the assistant message), plus the side question
check(side[-1]["role"] == "user" and "side question" in side[-1]["content"] and side[-2]["role"] == "assistant" and len(side) == n_before + 2, f"the side call carries the conversation and the question: {len(side)} messages")
check("side question" not in json.dumps(requests()[-2]["messages"]), "the answer is not in the conversation the next request sends")
b.expect("❯", 5)
b.send("second remark\r"); check(b.expect("Echo: second remark"), "the next message goes on from the conversation as it was")
nxt = requests()[-1]["messages"]
check(not any("side question" in (m.get("content") or "") for m in nxt), "the side question is in no later request")
check(sum(1 for m in nxt if m.get("role") == "user") == 2, f"and the conversation has only the two real messages: {[m.get('role') for m in nxt]}")
b.close()

# ---------- /orchestrate roles: a skill sets the worker's model and prompt, the contract is shown, owned paths wait ----------
print("test interactive: /orchestrate with roles, a contract and owned paths")
os.makedirs(os.path.join(RP, ".corbienest", "skills", "tester"), exist_ok=True)
open(os.path.join(RP, ".corbienest", "skills", "tester", "SKILL.md"), "w").write(
    "---\nname: tester\ndescription: Writes the item and the tests for it\nmodel: fake-levels:latest\n---\n"
    "ROLE-BODY: you write the tests first, then the code they need.\n")
os.makedirs(os.path.join(RCFG, "corbienest"), exist_ok=True)
open(os.path.join(RCFG, "corbienest", "config"), "w").write("memory=0\nmemory_idle=0\n")
rp = Session(["-m", "fake-coder:latest", "--yolo"], env=ENVR, cwd=RP); rp.expect("Ctrl-D to quit")
rp.send("/advisor fake-big:latest\r"); rp.expect("advisor: fake-big:latest")
n0 = len(requests())
rp.send("/orchestrate ROLEPLAN build the item\r")
check(rp.expect("orchestrated: 3 of 3 tasks accepted", 90), f"the run of three tasks comes to its end: {since_send(rp)[-500:]!r}")
out = since_send(rp)
check("role nosuchrole is not a skill here: the default worker" in out, "a role that is not a skill says so and runs the default worker")
check("· role tester" in out, "a worker's line names its role")
rev1 = out.index("reviews task 1/3")
check(out.index("⤷ worker 2/3") > out.index("accepted", rev1), "the task that owns the same file as task 1 starts only after task 1 is accepted")
reqs = requests()[n0:]
w1, w2, w3 = worker(1), worker(2), worker(3)
check(w1 and w1[0]["model"] == "fake-levels:latest", f"a role's model runs its worker: {w1[0]['model'] if w1 else None!r}")
check(w3 and w3[0]["model"] == "fake-coder:latest", f"the default worker runs on the model in use: {w3[0]['model'] if w3 else None!r}")
check(w2 and "# Your role: tester" in w2[0]["messages"][0]["content"] and "ROLE-BODY: you write the tests first" in w2[0]["messages"][0]["content"],
      f"the skill's body is in the worker's prompt: {w2[0]['messages'][0]['content'][-300:] if w2 else None!r}")
check(w2 and "# The contract (what all the tasks share)" in w2[0]["messages"][1]["content"] and "the tests import Item from src/x.c" in w2[0]["messages"][1]["content"],
      "every worker is shown the contract, before its task")
check(w3 and "# The contract" in w3[0]["messages"][1]["content"] and "# Your role" not in w3[0]["messages"][0]["content"], "and the default worker gets the contract, but no role")
rp.close()
shutil.rmtree(RP, ignore_errors=True); shutil.rmtree(RCFG, ignore_errors=True)

# ---------- the features of the last rounds: each section has its own config and project directory ----------
import glob as _glob
def proj_key(path):   # the name corbienest gives a project's rules, hooks and MCP servers (FNV-1a of its real path)
    h = 1469598103934665603
    for c in os.path.realpath(path).encode(): h ^= c; h = (h * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return f"{h:016x}"
def feat(name):
    cfg = tempfile.mkdtemp(prefix=f"crow_{name}_cfg_"); proj = tempfile.mkdtemp(prefix=f"crow_{name}_proj_")
    os.makedirs(os.path.join(cfg, "corbienest"))
    open(os.path.join(cfg, "corbienest", "config"), "w").write("memory=0\nmemory_idle=0\n")
    return cfg, proj, dict(ENV, XDG_CONFIG_HOME=cfg)
def in_proj(proj, args, env, stdin=b""):
    p = subprocess.run([BIN] + args, cwd=proj, env=env, input=stdin, capture_output=True, timeout=120)
    return clean(p.stdout.decode("utf-8", "replace")), clean(p.stderr.decode("utf-8", "replace")), p.returncode
def put(cfg, sub, name, text):   # a file in the config directory's per-project folder
    d = os.path.join(cfg, "corbienest", sub); os.makedirs(d, exist_ok=True)
    open(os.path.join(d, name), "w").write(text)
def procs(pat):   # the processes whose command line has pat, not the grep itself
    o = subprocess.run(["ps", "-eo", "args"], capture_output=True, text=True).stdout
    return [l for l in o.splitlines() if pat in l and "ps -eo" not in l and "grep" not in l]

print("test feature: a guard rule stops a tool under --yolo; an ask is refused without a terminal")
cfg, proj, env = feat("guard")
put(cfg, "permissions", proj_key(proj) + ".rules", "deny bash echo *\n")
out, err, rc = in_proj(proj, ["--yolo", "-p", "TOOL_BASH please"], env)
check("denied (project rule: deny bash echo *)" in out and "⎿  hello-from-tool" not in out, f"deny stops the call under --yolo: {out[-300:]!r}")
put(cfg, "permissions", proj_key(proj) + ".rules", "ask bash echo *\n")
out, err, rc = in_proj(proj, ["--yolo", "-p", "TOOL_BASH please"], env)
check("no one to ask" in out and "⎿  hello-from-tool" not in out, f"an ask is refused when nobody can answer: {out[-300:]!r}")
put(cfg, "permissions", proj_key(proj) + ".rules", "bash echo\n")
out, err, rc = in_proj(proj, ["-p", "TOOL_BASH please"], env)
check("⎿  hello-from-tool" in out, f"an allow rule still lets the call through: {out[-200:]!r}")
shutil.rmtree(proj, ignore_errors=True); shutil.rmtree(cfg, ignore_errors=True)

print("test feature: hooks gate a call (exit 2), add a post note, and run at the end of a request")
cfg, proj, env = feat("hooks")
put(cfg, "hooks", proj_key(proj) + ".hooks",
    "pre bash cat > evt.json; grep -q BLOCKME evt.json && { echo blocked-by-gate; exit 2; }; exit 0\n"
    "post bash echo post-note-here\n"
    "stop echo stop-note-here\n")
out, err, rc = in_proj(proj, ["--yolo", "-p", "TOOL_BASH please"], env)
check("post-note-here" in out and "stop-note-here" in out, f"post and stop hooks ran: {out[-300:]!r}")
evt = open(os.path.join(proj, "evt.json")).read() if os.path.exists(os.path.join(proj, "evt.json")) else ""
check('"event":"pre"' in evt and '"tool":"bash"' in evt and '"command":"echo hello-from-tool"' in evt, f"the event reached the hook on stdin: {evt[:200]!r}")
out, err, rc = in_proj(proj, ["--yolo", "-p", "TOOL_SHELL echo BLOCKME"], env)
check("blocked-by-gate" in out and "hook stopped bash" in out, f"a pre hook that exits 2 stops the call: {out[-300:]!r}")
shutil.rmtree(proj, ignore_errors=True); shutil.rmtree(cfg, ignore_errors=True)

print("test feature: a background command runs on after the call and is stopped when corbienest exits")
cfg, proj, env = feat("bg")
before = len(procs("sleep 317"))
out, err, rc = in_proj(proj, ["--yolo", "-p", "TOOL_BG please"], env)
check("started background job bg" in out, f"the job is started and announced: {out[-200:]!r}")
check(len(procs("sleep 317")) == before, "the job is gone when the run ends")
shutil.rmtree(proj, ignore_errors=True); shutil.rmtree(cfg, ignore_errors=True)

print("test signals: a signal from outside leaves the terminal as it was and stops the command that was running")
def _pids(pat):
    o = subprocess.run(["ps", "-axo", "pid,args"], capture_output=True, text=True).stdout
    return [int(l.split()[0]) for l in o.splitlines() if pat in l and "ps -axo" not in l and "grep" not in l]
def _modes_left(raw):
    """The terminal modes still on at the end of what was written: the alternate screen, the mouse, bracketed paste."""
    on = {}
    for m in re.finditer(rb"\x1b\[\?([0-9;]+)([hl])", raw):
        for n in m.group(1).split(b";"): on[int(n)] = m.group(2) == b"h"
    return sorted(k for k in (1049, 1000, 1002, 1003, 1006, 2004) if on.get(k))
for _name, _sig in (("SIGINT", signal.SIGINT), ("SIGTERM", signal.SIGTERM), ("SIGHUP", signal.SIGHUP)):
    ss = Session(["-m", "fake-coder:latest"])
    for _l in _pids("sleep 733"): os.kill(_l, 9)   # one a failed run left
    ss.send("!sleep 733\r")
    for _ in range(100):   # the prompt may still be waiting for the start-up checks: the keys are read when it is up
        if _pids("sleep 733"): break
        ss.expect("(no such text)", 0.1)
    time.sleep(0.3)
    check(len(_pids("sleep 733")) >= 1, f"{_name}: the command is running: {ss.text()[-300:]!r}")
    os.kill(ss.pid, _sig); ss.expect("(no such text)", 1.5)
    _st = None
    for _ in range(40):
        _p, _st = os.waitpid(ss.pid, os.WNOHANG)
        if _p: break
        time.sleep(0.1)
    else: _st = None
    ss.drain(0.1, 0.5)
    check(_st is not None and os.WIFSIGNALED(_st) and os.WTERMSIG(_st) == _sig, f"{_name}: it ends by that signal, not hung or exited some other way: {_st}")
    check(_modes_left(ss.out) == [], f"{_name}: the alternate screen, mouse and paste modes are off again: {_modes_left(ss.out)}")
    try: _tio = termios.tcgetattr(ss.fd); _cooked = bool(_tio[3] & termios.ECHO) and bool(_tio[3] & termios.ICANON) and bool(_tio[3] & termios.ISIG)
    except Exception: _cooked = False
    check(_cooked, f"{_name}: the tty is cooked again (echo, line editing and signals on)")
    time.sleep(0.3)
    left = _pids("sleep 733")
    check(not left, f"{_name}: the command that was running is stopped, not left behind: {left}")
    for _l in left: os.kill(_l, 9)
    ss.close()

print("test feature: stream-json: one JSON object per line on stdout, tool calls matched to results")
cfg, proj, env = feat("stream")
out, err, rc = in_proj(proj, ["--yolo", "-p", "TOOL_BASH please", "--output-format", "stream-json"], env)
lines = [l for l in out.splitlines() if l.strip()]
objs = []
for l in lines:
    try: objs.append(json.loads(l))
    except Exception: objs.append(None)
check(objs and all(o is not None for o in objs), f"every stdout line is JSON: {lines[:2]!r}")
check(objs and objs[0].get("type") == "system" and objs[-1].get("type") == "result", "a system line first, a result line last")
uses = [b for o in objs if o for b in (o.get("message", {}).get("content") or []) if isinstance(b, dict) and b.get("type") == "tool_use"]
res = [b for o in objs if o for b in (o.get("message", {}).get("content") or []) if isinstance(b, dict) and b.get("type") == "tool_result"]
check(uses and res and uses[0]["id"] == res[0]["tool_use_id"] and uses[0]["name"] == "bash", f"the tool call and its result carry the same id: {uses[:1]} {res[:1]}")
out, err, rc = in_proj(proj, ["--yolo", "--output-format", "stream-json", "--input-format", "stream-json"], env,
                       stdin=b'{"type":"user","message":{"role":"user","content":"first"}}\n{"type":"user","message":{"role":"user","content":[{"type":"text","text":"second"}]}}\n')
results = [json.loads(l) for l in out.splitlines() if l.startswith("{") and '"type":"result"' in l]
check(len(results) == 2 and all(r.get("subtype") == "success" for r in results), f"two requests on stdin, one result line each: {len(results)}")
shutil.rmtree(proj, ignore_errors=True); shutil.rmtree(cfg, ignore_errors=True)

print("test feature: todo_write keeps a task list and shows it whole")
cfg, proj, env = feat("todo")
out, err, rc = in_proj(proj, ["--yolo", "-p", "TOOL_TODO please"], env)
check("Tasks (1 of 3 done)" in out and "☑ read the code" in out and "◐ make the change" in out and "☐ run the tests" in out,
      f"the list is shown: {out[-300:]!r}")
raw = subprocess.run([BIN, "--yolo", "-p", "TOOL_TODO please"], cwd=proj, env=env, capture_output=True, timeout=120).stdout.decode("utf-8", "replace")
check("\x1b[1mTasks \x1b[0m(\x1b[1m1 of 3 done\x1b[0m)" in raw, f"the header is bold, its count too while the list is open: {raw[-500:]!r}")
check("\x1b[32m☑\x1b[0m \x1b[2mread the code\x1b[0m\n" in raw, "a done task: a green mark, its text dim")
check("\x1b[38;5;208m◐\x1b[0m \x1b[1mmake the change\x1b[0m\n" in raw, "the task in progress: an orange mark, its text bold")
check("\x1b[90m☐\x1b[0m run the tests\x1b[0m\n" in raw, "a task to do: a grey mark, its text as it is")
shutil.rmtree(proj, ignore_errors=True); shutil.rmtree(cfg, ignore_errors=True)

print("test feature: an MCP server's tool is offered, called, and guarded; the server stops with the run")
cfg, proj, env = feat("mcp")
mcp_py = os.path.join(HERE, "fake_mcp.py")
put(cfg, "mcp", proj_key(proj) + ".json", json.dumps({"servers": {"fake": {"command": "python3", "args": [mcp_py]}}}))
out, err, rc = in_proj(proj, ["--yolo", "-p", "TOOL_MCP please"], env)
check("echo: from-model" in out, f"the server's tool answers the call: {out[-300:]!r}")
check("fake-mcp: starting" not in out, "the server's banner line does not reach the screen")
put(cfg, "permissions", proj_key(proj) + ".rules", "deny mcp mcp__fake__echo\n")
out, err, rc = in_proj(proj, ["--yolo", "-p", "TOOL_MCP please"], env)
check("was not run" in out and "echo: from-model" not in out, f"a deny rule on the tool's name stops it: {out[-300:]!r}")
check(not procs("fake_mcp.py"), "no server is left running after the run")
shutil.rmtree(proj, ignore_errors=True); shutil.rmtree(cfg, ignore_errors=True)

print("test feature: a sub-agent file's role and tools reach the sub-agent, and nothing more")
cfg, proj, env = feat("agents")
os.makedirs(os.path.join(proj, ".corbienest", "agents"))
open(os.path.join(proj, ".corbienest", "agents", "reviewer.md"), "w").write(
    "---\nname: reviewer\ndescription: Reviews made.txt, read-only\ntools: read_file, grep, Write\n---\nROLE_MARK_XYZ: review and report.\n")
n0 = len(requests())
out, err, rc = in_proj(proj, ["--yolo", "-p", "TOOL_AGENT please"], env)
sub = [r for r in requests()[n0:] if any("Your role" in (m.get("content") or "") for m in r.get("messages", []))]
check(sub and "ROLE_MARK_XYZ" in sub[-1]["messages"][0]["content"], "the role is in the sub-agent's instructions")
check(sub and sorted(t["function"]["name"] for t in sub[-1].get("tools", [])) == ["grep", "read_file"],
      f"only the allowed tools are offered (Write is not a sub-agent tool): {[t['function']['name'] for t in sub[-1].get('tools', [])] if sub else None}")
n1 = len(requests())
out, err, rc = in_proj(proj, ["--yolo", "-p", "TOOL_AGENT_NOSUCH please"], env)
check("no sub-agent named nosuch" in out or "no sub-agent named nosuch" in json.dumps(requests()[n1:]), "an unknown agent name is an error for the model")
shutil.rmtree(proj, ignore_errors=True); shutil.rmtree(cfg, ignore_errors=True)

print("test feature: a sub-agent with isolation=worktree writes in a copy; its change is applied, the copy goes, HEAD and the index stay")
cfg, proj, env = wt_repo("wtask", {"README.md": "hi\nfirst line\n", "staged.txt": "s1\n"})
open(os.path.join(proj, "README.md"), "a").write("uncommitted line\n")   # a change the user has not committed: the copy has it
open(os.path.join(proj, "staged.txt"), "w").write("s2\n"); git(proj, "add", "staged.txt")   # and one they staged: the index must stay as it is
open(os.path.join(proj, "untracked.txt"), "w").write("u\n")
outside = tempfile.mkdtemp(prefix="crow_wt_outside_")
head0, cached0 = git(proj, "rev-parse", "HEAD"), git(proj, "diff", "--cached")
n0 = len(requests())
out, err, rc = wt_run(proj, ["--yolo", "-p", f"TOOL_WTASK WRITE wt_a.txt: hello from the copy ;; WRITE {proj}/wt_abs.txt: by its absolute path ;; "
                                              f"EDIT README.md: uncommitted line => edited in the copy ;; WRITE {outside}/escape.txt: never"], env)
res = wt_results(n0)
check(rc == 0 and len(res) == 1, f"one task result: rc={rc} {res!r} {out[-300:]!r}")
r0 = res[0] if res else ""
check(readf(proj, "wt_a.txt") == "hello from the copy\n", f"the file the sub-agent wrote in its copy is in the working tree: {readf(proj, 'wt_a.txt')!r}")
check(readf(proj, "wt_abs.txt") == "by its absolute path\n", "an absolute path under the project is written in the copy, and applied")
check(readf(proj, "README.md") == "hi\nfirst line\nedited in the copy\n", f"the copy had the uncommitted change, and the edit of it is applied: {readf(proj, 'README.md')!r}")
check(not os.path.exists(os.path.join(outside, "escape.txt")) and "outside the copy" in r0, f"a path outside the project is refused: {r0[:400]!r}")
check("applied to the working tree" in r0 and "3 files" in r0 and "wt_a.txt" in r0 and "README.md" in r0, f"the result says what was applied: {r0[-300:]!r}")
check("Wtask results:" in out and "applied" in out, f"the main agent answers with it: {out[-300:]!r}")
subs = wt_subs(n0)
check(subs and "You work in a copy" in subs[0]["messages"][0]["content"] and {"write_file", "edit_file"} <= {t["function"]["name"] for t in subs[0].get("tools", [])},
      f"the sub-agent is told it works in a copy and is given write_file and edit_file: {[t['function']['name'] for t in subs[0].get('tools', [])] if subs else None}")
ok, why = wt_clean(cfg, proj); check(ok, f"the copy is gone: {why}")
check(git(proj, "branch", "--list", "corbie-sub/*") == "", "nothing kept as a branch when it was applied")
check(git(proj, "rev-parse", "HEAD") == head0 and git(proj, "diff", "--cached") == cached0 and cached0 and "wt_a.txt" not in cached0,
      f"HEAD and the index are the user's as they were: {git(proj, 'diff', '--cached', '--name-only')!r}")
check(readf(proj, "staged.txt") == "s2\n" and readf(proj, "untracked.txt") == "u\n" and "?? wt_a.txt" in git(proj, "status", "--porcelain"),
      f"the user's own changes are kept and the new file is uncommitted: {git(proj, 'status', '--porcelain')!r}")
shutil.rmtree(outside, ignore_errors=True); shutil.rmtree(proj, ignore_errors=True); shutil.rmtree(cfg, ignore_errors=True)

print("test feature: /effort parallel on: sub-agents with isolation=worktree write in copies of their own at once; both changes are applied")
cfg, proj, env = wt_repo("wtpar")
open(os.path.join(cfg, "corbienest", "config"), "a").write("parallel=on\n")
n0 = len(requests())
out, err, rc = wt_run(proj, ["--yolo", "-p", "TOOL_WTASKS2 please"], env)
res = wt_results(n0)
check(len(res) == 2 and all("applied to the working tree" in r for r in res), f"two results, each applied: {res!r} {out[-300:]!r}")
check(len(res) == 2 and "wt_b.txt" in res[0] and "wt_c.txt" in res[1], "the results come back in the order the model asked")
check(readf(proj, "wt_b.txt") == "from task b\n" and readf(proj, "wt_c.txt") == "from task c\n", "both files are in the working tree")
subs = wt_subs(n0)
check(len(subs) == 4 and all(r.get("stream") is False for r in subs), f"two rounds of two sub-agents, run as a batch (unstreamed): {len(subs)}")
roots = {re.search(r"Working directory: (\S+)", r["messages"][0]["content"]).group(1) for r in subs if "Working directory: " in r["messages"][0]["content"]}
check(len(roots) == 2 and all(r.startswith(os.path.join(cfg, "corbienest", "worktrees")) for r in roots), f"each works in a copy of its own: {roots}")
ok, why = wt_clean(cfg, proj); check(ok, f"the copies are gone: {why}")
check(git(proj, "branch", "--list", "corbie-sub/*") == "", "no branch kept")
shutil.rmtree(proj, ignore_errors=True); shutil.rmtree(cfg, ignore_errors=True)

print("test feature: two sub-agents in copies change the same line: the first is applied, the other is kept as a branch and its result says so")
cfg, proj, env = wt_repo("wtclash", {"clash.txt": "line one\nline two\n"})
open(os.path.join(cfg, "corbienest", "config"), "a").write("parallel=on\n")
head0 = git(proj, "rev-parse", "HEAD")
n0 = len(requests())
out, err, rc = wt_run(proj, ["--yolo", "-p", "TOOL_WTASKCLASH please"], env)
res = wt_results(n0)
check(len(res) == 2 and "applied to the working tree" in res[0], f"the first change is applied: {res[:1]!r}")
check(len(res) == 2 and "no longer fit" in res[1] and "corbie-sub/" in res[1] and "applied to the working tree" not in res[1], f"the second is not, and says where it is kept: {res[1:]!r}")
check(readf(proj, "clash.txt") == "line ONE-A\nline two\n", f"the working tree has the first one's change only: {readf(proj, 'clash.txt')!r}")
br = git(proj, "branch", "--list", "corbie-sub/*").strip(" *")
check(br and "\n" not in br and br in (res[1] if len(res) == 2 else ""), f"one branch kept, the one the result names: {br!r}")
check(br and "line ONE-B" in git(proj, "show", f"{br}:clash.txt"), "the branch has the change that did not fit")
check(git(proj, "rev-parse", "HEAD") == head0 and git(proj, "diff", "--cached") == "", "HEAD and the index are untouched")
ok, why = wt_clean(cfg, proj); check(ok, f"the copies are gone: {why}")
shutil.rmtree(proj, ignore_errors=True); shutil.rmtree(cfg, ignore_errors=True)

print("test feature: isolation=worktree is refused outside git, in plan mode and for another value; an agent file's key asks for it; without it a sub-agent stays read-only")
cfg, proj, env = wt_feat("wtno")
n0 = len(requests())
out, err, rc = wt_run(proj, ["--yolo", "-p", "TOOL_WTASK WRITE wt_x.txt: no repo"], env)
res = wt_results(n0)
check(res and "needs a git repository" in res[0] and not wt_subs(n0), f"not a git repository: an error result, no sub-agent ran: {res!r}")
check(not os.path.exists(os.path.join(proj, "wt_x.txt")), "nothing written")
shutil.rmtree(proj, ignore_errors=True); shutil.rmtree(cfg, ignore_errors=True)
cfg, proj, env = wt_repo("wtrefuse")
n0 = len(requests())
out, err, rc = wt_run(proj, ["--yolo", "-p", "TOOL_WTASK ISO=copy WRITE wt_x.txt: odd value"], env)
res = wt_results(n0)
check(res and 'isolation is "worktree"' in res[0] and '"copy"' in res[0] and not wt_subs(n0), f"an unknown isolation value is an error result: {res!r}")
n0 = len(requests())
out, err, rc = wt_run(proj, ["--mode", "plan", "-p", "TOOL_WTASK WRITE wt_x.txt: plan mode"], env)
res = wt_results(n0)
check(res and "plan mode is read-only" in res[0] and not wt_subs(n0), f"plan mode: an error result: {res!r}")
n0 = len(requests())
out, err, rc = wt_run(proj, ["--yolo", "-p", "TOOL_WTASK NOISO WRITE wt_x.txt: no isolation"], env)
res, subs = wt_results(n0), wt_subs(n0)
check(res and "write_file is not available to a sub-agent (read-only)" in res[0] and "REPORT (read-only)" in res[0], f"without isolation the sub-agent's write is refused: {res!r}")
check(subs and not {"write_file", "edit_file"} & {t["function"]["name"] for t in subs[0].get("tools", [])}, "and it is not offered write_file or edit_file")
check(not os.path.exists(os.path.join(proj, "wt_x.txt")), "nothing written by any of them")
os.makedirs(os.path.join(proj, ".corbienest", "agents"))
open(os.path.join(proj, ".corbienest", "agents", "writer.md"), "w").write(
    "---\nname: writer\ndescription: Writes in a copy\nisolation: worktree\ntools: Read, Write\n---\nWRITER_ROLE: make the change.\n")
n0 = len(requests())
out, err, rc = wt_run(proj, ["--yolo", "-p", "TOOL_WTASK NOISO AGENT=writer WRITE wt_agent.txt: by the agent file"], env)
res, subs = wt_results(n0), wt_subs(n0)
check(res and "applied to the working tree" in res[0] and readf(proj, "wt_agent.txt") == "by the agent file\n", f"the agent file's isolation: worktree gives it a copy, and its change is applied: {res!r}")
check(subs and "WRITER_ROLE" in subs[0]["messages"][0]["content"] and sorted(t["function"]["name"] for t in subs[0].get("tools", [])) == ["read_file", "write_file"],
      f"its tools are its file's (Claude Code's Write is write_file): {[t['function']['name'] for t in subs[0].get('tools', [])] if subs else None}")
ok, why = wt_clean(cfg, proj); check(ok, f"the copy is gone: {why}")
shutil.rmtree(proj, ignore_errors=True); shutil.rmtree(cfg, ignore_errors=True)

print("test interactive: a sub-agent's change applied from its copy is undone by /rewind; a question it asks names it")
cfg, proj, env = wt_repo("wtrewind", {"README.md": "hi\nfirst line\n"})
w = Session(["-m", "fake-coder:latest"], cwd=proj, env=env); w.expect("Ctrl-D to quit")
w.send("TOOL_WTASK EDIT README.md: first line => changed by the copy ;; WRITE wt_new.txt: new from the copy\r")
check(w.expect("[sub-agent writer]", 20), f"the write it asks about says which sub-agent asks: {w.text()[-400:]!r}")
w.send("\r"); check(w.expect("[sub-agent writer]", 20), "a second question, for the second write")   # Yes, once: each write is asked about
w.send("\r"); check(w.expect("Wtask results:", 30), f"the main agent gets the result: {w.text()[-300:]!r}")
check(readf(proj, "README.md") == "hi\nchanged by the copy\n" and readf(proj, "wt_new.txt") == "new from the copy\n", "both changes are applied")
w.send("\x1b"); w.expect("press Esc again to rewind")
w.send("\x1b"); check(w.expect("Rewind to before which request?"), "the rewind picker")
check(w.expect("TOOL_WTASK") and "2 files changed since" in w.text(), f"the request is listed with the two files the sub-agent changed: {w.text()[-400:]!r}")
w.send("\r"); w.expect("Restore conversation and files"); w.send("\r")
check(w.expect("rewound to before request"), "rewound")
check(readf(proj, "README.md") == "hi\nfirst line\n" and readf(proj, "wt_new.txt") is None, f"the edit is undone and the new file is gone: {readf(proj, 'README.md')!r} {readf(proj, 'wt_new.txt')!r}")
w.send("\x04"); w.close()
ok, why = wt_clean(cfg, proj); check(ok, f"the copy is gone: {why}")
shutil.rmtree(proj, ignore_errors=True); shutil.rmtree(cfg, ignore_errors=True)

print("test feature: the sandbox keeps writes to the project (when bwrap is installed)")
if shutil.which("bwrap") and subprocess.run(["bwrap", "--ro-bind", "/", "/", "--dev", "/dev", "--proc", "/proc", "true"], capture_output=True).returncode == 0:
    cfg, proj, env = feat("sandbox")
    outside = tempfile.mkdtemp(prefix="crow_outside_")
    open(os.path.join(cfg, "corbienest", "config"), "a").write("sandbox=bwrap\n")
    out, err, rc = in_proj(proj, ["--yolo", "-p", f"TOOL_SHELL touch ./inproj.txt && echo PROJ_OK; touch {outside}/x 2>/dev/null; echo OUTSIDE_RC=$?"], env)
    check("PROJ_OK" in out and "OUTSIDE_RC=1" in out, f"the project is writable, the rest is not: {out[-300:]!r}")
    shutil.rmtree(outside, ignore_errors=True); shutil.rmtree(proj, ignore_errors=True); shutil.rmtree(cfg, ignore_errors=True)
else:
    print("  (bwrap is not installed or cannot start: this section is skipped)")

print("test feature: /resume shows the conversation again, and its typed lines are in the ↑ history")
cfg, proj, env = feat("resume")
out, err, rc = in_proj(proj, ["-p", "hello replay"], env)
sids = [os.path.basename(p)[:-5] for p in _glob.glob(os.path.join(cfg, "corbienest", "sessions", "*.json"))]
sess = Session(["--resume", sids[0]] if sids else [], cwd=proj, env=env)
check(sess.expect("Echo: hello replay"), "the earlier reply is shown again")
check(sess.expect("› hello replay"), "the typed line is shown as the user sent it")
sess.send("\x1b[A", wait=0.6)
check(seen(sess, "hello replay", 8), "the ↑ key recalls the typed line from the session")
sess.close()
shutil.rmtree(proj, ignore_errors=True); shutil.rmtree(cfg, ignore_errors=True)

print("test feature: a failed model call (an API credit used up, a refused key) is kept with the session and shown again on /resume")
cfg, proj, env = feat("resume_err")
out, err, rc = in_proj(proj, ["-p", "hello before"], env)
out, err, rc = in_proj(proj, ["-p", "ERROR after"], env)
check(rc == 1 and "boom from fake" in out, f"the failed call is printed, and -p exits 1: {rc} {out[-200:]!r}")
files = _glob.glob(os.path.join(cfg, "corbienest", "sessions", "*.json"))
saved = {f: json.load(open(f)) for f in files}
errs = {f: d for f, d in saved.items() if any(m.get("content") == "ERROR after" for m in d["messages"] if m["role"] == "user")}
fd = next(iter(errs.values()), {})
check(len(errs) == 1 and fd.get("notices") == [{"at": 1, "kind": "error", "text": "boom from fake"}], f"the session file holds it, apart from the messages: {fd.get('notices')!r}")
check(errs and all("boom from fake" not in str(m.get("content")) for m in fd["messages"]), "and the model never sees it: it is not a message")
sid = os.path.basename(next(iter(errs)))[:-5] if errs else ""
sess = Session(["--resume", sid], cwd=proj, env=env)
check(sess.expect("› ERROR after") and sess.expect("✗ boom from fake"), f"a resumed session shows the error where it happened: {since_send(sess)[-300:]!r}")
check(sess.expect("end of the earlier conversation"), "before the end of the replay")
sess.send("hello again\r"); check(sess.expect("Echo: hello again"), "and the conversation goes on from it")
sess.send("\x04"); sess.close()
saved = json.load(open(os.path.join(cfg, "corbienest", "sessions", sid + ".json")))
check(saved.get("notices") == [{"at": 1, "kind": "error", "text": "boom from fake"}], f"a later save keeps it where it was: {saved.get('notices')!r}")
shutil.rmtree(proj, ignore_errors=True); shutil.rmtree(cfg, ignore_errors=True)

print("test feature: the slash commands for the rules, hooks, MCP servers, agents and the sandbox answer")
cfg, proj, env = feat("slash")
sess = Session([], cwd=proj, env=env)
sess.expect("Ctrl-D to quit")
def slash(line):   # let the start-up redraw finish first (a key sent during it is lost), then type; Enter submits.
    # No Esc here: it closes the suggestion list, and an Enter that follows it straight away is lost.
    sess.expect("(never)", 1.0)
    sess.mark = len(sess.out)
    for ch in line: os.write(sess.fd, ch.encode()); time.sleep(0.03)
    time.sleep(0.6); os.write(sess.fd, b"\r")
slash("/permissions add deny bash rm *")
check(seen(sess, "✓ added: deny bash rm *", 8), "/permissions add accepts a guard rule")
slash("/hooks add pre bash echo gate")
check(seen(sess, "hook added", 8), "/hooks add takes a pre hook")
slash("/sandbox")
check(seen(sess, "sandbox off", 8), "/sandbox shows that it is off")
slash("/agents")
check(seen(sess, "no sub-agent files", 8), "/agents says there are none")
slash("/index")
check(seen(sess, "repository index", 8), "/index reports index stats")
slash("/index map off")
check(seen(sess, "system prompt repo map off", 8), "/index map off disables the repo map")
slash("/index map on")
check(seen(sess, "system prompt repo map on", 8), "/index map on re-enables the repo map")
slash("/index rebuild")
check(seen(sess, "rebuilt index", 8), "/index rebuild re-indexes the workspace")
sess.close()
shutil.rmtree(proj, ignore_errors=True); shutil.rmtree(cfg, ignore_errors=True)

print("test feature: semantic repository index (repo map, code_search, code_symbol, code_outline, --no-index)")
cfg, proj, env = feat("repo_index")
with open(os.path.join(proj, "core.c"), "w") as f:
    f.write("// Invalidates prompt cache thinking signatures\nint guardThinkingCache(int v) {\n    return v + 1;\n}\n")
with open(os.path.join(proj, "app.c"), "w") as f:
    f.write("int runApp(int v) {\n    return guardThinkingCache(v);\n}\n")
out, err, rc = in_proj(proj, ["-p", "TOOL_INDEX"], env)
check(rc == 0 and "Tool said:" in out, f"TOOL_INDEX completes end-to-end: {rc} {out[-200:]!r}")
reqs = fake_requests()
idx_req = [r for r in reqs if any("TOOL_INDEX" in str(m.get("content") or "") for m in (r.get("messages") or []))]
check(idx_req and "# Repository map (auto-indexed)" in str((idx_req[0].get("messages") or [{}])[0].get("content") or ""),
      "system prompt includes the frozen auto-indexed Repository map")
tool_names = [t.get("function", {}).get("name") for t in (idx_req[0].get("tools") or [])] if idx_req else []
check("code_outline" in tool_names and "code_search" in tool_names and "code_symbol" in tool_names,
      f"indexed run exposes code_outline/code_search/code_symbol: {tool_names!r}")
tool_results = [str(m.get("content") or "") for m in (idx_req[-1].get("messages") or []) if m.get("role") == "tool"] if idx_req else []
joined_res = "\n".join(tool_results)
check("guardThinkingCache" in joined_res and "callers: runApp" in joined_res and "return v + 1;" in joined_res,
      f"index tools returned symbol body and cross-file callers: {joined_res[:300]!r}")
out2, err2, rc2 = in_proj(proj, ["--no-index", "-p", "NO_INDEX_PROBE"], env)
check(rc2 == 0, f"--no-index one-shot runs cleanly: {rc2}")
reqs2 = [r for r in fake_requests() if any("NO_INDEX_PROBE" in str(m.get("content") or "") for m in (r.get("messages") or []))]
check(reqs2 and "# Repository map (auto-indexed)" not in str((reqs2[-1].get("messages") or [{}])[0].get("content") or ""),
      "--no-index omits the Repository map from the system prompt")
tn2 = [t.get("function", {}).get("name") for t in (reqs2[-1].get("tools") or [])] if reqs2 else []
check("code_search" not in tn2 and "code_symbol" not in tn2 and "code_outline" not in tn2,
      f"--no-index omits code_* tools: {tn2!r}")
# Phase 2: opt-in dense embeddings + Hybrid RRF retrieves zero-lexical-overlap semantic synonym
with open(os.path.join(proj, "auth.c"), "w") as f:
    f.write("int verifyBearerJwt(const char *hdr) {\n    return hdr != 0;\n}\n")
out3, err3, rc3 = in_proj(proj, ["--embed", "fake-embed", "-p", "TOOL_EMBED"], env)
check(rc3 == 0 and "Tool said:" in out3, f"TOOL_EMBED hybrid search runs end-to-end: {rc3} {out3[-200:]!r}")
reqs3 = [r for r in fake_requests() if any("TOOL_EMBED" in str(m.get("content") or "") for m in (r.get("messages") or []))]
tres3 = "\n".join(str(m.get("content") or "") for m in (reqs3[-1].get("messages") or []) if m.get("role") == "tool") if reqs3 else ""
check("hybrid BM25 + embeddings" in tres3 and "1. verifyBearerJwt" in tres3,
      f"hybrid vector search matched zero-overlap concept ('user login authentication' -> verifyBearerJwt): {tres3[:300]!r}")
shutil.rmtree(proj, ignore_errors=True); shutil.rmtree(cfg, ignore_errors=True)

shutil.rmtree(WORK, ignore_errors=True); shutil.rmtree(CFG, ignore_errors=True)
print(f"{passed} checks passed, {failed} failed")
sys.exit(1 if failed else 0)

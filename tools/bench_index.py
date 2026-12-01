#!/usr/bin/env python3
"""Manual A/B benchmark measuring token & turn savings of Semantic Repository Intelligence.

NOT part of `make test` or `make test-integration`: this script invokes a real LLM
(by default `anthropic:claude-haiku-5` with `--effort low`, which uses ANTHROPIC_API_KEY
and incurs small API costs) and must be run manually.

Examples:
    # Default: unbiased generic suite (perf, build, deps, tests, architecture, security) on any repo
    python3 tools/bench_index.py --model qwen3.8:latest --effort medium --trace

    # Run against ANY external repository using the same unbiased generic suite
    python3 tools/bench_index.py --repo /path/to/other-repo --model qwen3.8:latest --effort medium

    # Run CorbieNest-specific symbol-tracing suite (with expected-symbol accuracy checks)
    python3 tools/bench_index.py --suite corbienest --model anthropic:claude-haiku-5 --effort low

    # Strip AGENTS.md / CLAUDE.md to simulate an unfamiliar repo with no hand-written docs
    python3 tools/bench_index.py --no-agents-md

    # Run custom ad-hoc prompt(s) or a JSON task file against any repo
    python3 tools/bench_index.py --repo /path/to/other-repo --prompt "Trace authentication from request to DB"
    python3 tools/bench_index.py --repo /path/to/other-repo --tasks-file my_tasks.json

    # Include Phase 2 hybrid embeddings as a 3rd arm
    python3 tools/bench_index.py --embed nomic-embed-text
"""

import argparse
import collections
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

CORBIENEST_TASKS = [
    {
        "id": 1,
        "name": "thinking-cache-guard",
        "prompt": (
            "Trace how CorbieNest prevents invalid thinking-block signatures when context shrinks "
            "or old tool results are elided. Name the exact functions, files, line numbers, and call order."
        ),
        "expect": ["shrink_context", "elide_old_tool_results", "guard_thinking", "drop_edited_thinking"],
    },
    {
        "id": 2,
        "name": "gemini-flex-tier",
        "prompt": (
            "Explain how Gemini's Flex service tier is chosen, sent on API requests, retried on 503/429, "
            "and downgraded to Standard on a 400 refusal. Cite exact functions and file:line locations."
        ),
        "expect": ["provider_service_tier", "flex_refused", "retry_delay_s"],
    },
    {
        "id": 3,
        "name": "permission-precedence",
        "prompt": (
            "How do project permission rules (allow, ask, deny) resolve precedence, and how are file paths "
            "normalized before matching? Cite exact functions and file:line locations."
        ),
        "expect": ["perm_verdict", "perm_rule_verdict", "perm_path_norm"],
    },
    {
        "id": 4,
        "name": "add-config-option",
        "prompt": (
            "List every function and file that must be updated to add a new persisted boolean config option "
            "with a /config display toggle and a --no-X CLI flag. Cite exact functions and file:line locations."
        ),
        "expect": ["config_load", "config_text", "cmd_config", "tool_output_hidden"],
    },
    {
        "id": 5,
        "name": "notcurses-fold-click",
        "prompt": (
            "Trace what happens when a user left-clicks a folded tool result in the notcurses UI, from mouse "
            "event handling to toggling the fold and guarding against stale scrollback rows. Cite exact functions and file:line."
        ),
        "expect": ["nc_mouse", "term_fold_toggle", "term_sb_epoch"],
    },
]

# Unbiased, repo-agnostic default suite covering broad engineering queries (perf, build, deps, tests,
# architecture, error/security) so benchmarks work identically on any codebase without overfitting.
GENERIC_TASKS = [
    {
        "id": 1,
        "name": "performance-analysis",
        "prompt": (
            "Perform a concise performance analysis of this repository. Focus on the top 3-5 concrete "
            "bottlenecks in the hottest execution paths (repeated I/O, quadratic loops, excessive allocations, "
            "blocking calls, or contention) and suggest targeted optimizations. Cite exact files, symbols, and line numbers."
        ),
        "expect": [],
    },
    {
        "id": 2,
        "name": "build-analysis",
        "prompt": (
            "Concisely analyze the build, configuration, and packaging setup of this repository: build system, "
            "key targets, compiler/bundler flags, optional features, and any reproducibility or hygiene issues. "
            "Cite exact build files and line numbers."
        ),
        "expect": [],
    },
    {
        "id": 3,
        "name": "dependency-audit",
        "prompt": (
            "Concisely audit the external and vendored dependencies in this repository based on repository files "
            "(no web search). List where each dependency is declared or pinned, whether versions are locked or "
            "floating, and flag any outdated, unpinned, duplicated, or risky dependencies with exact file:line citations."
        ),
        "expect": [],
    },
    {
        "id": 4,
        "name": "test-coverage",
        "prompt": (
            "Concisely analyze the test suite and test coverage of this repository: how tests are organized and run, "
            "which modules are well tested, and the top 3-5 biggest coverage gaps or untested error paths. "
            "Cite exact test and source files."
        ),
        "expect": [],
    },
    {
        "id": 5,
        "name": "architecture-flow",
        "prompt": (
            "Concisely trace the main entry point, core abstractions, and primary cross-module execution flow of this "
            "repository from startup to request/command completion. Cite exact files, symbols, and line numbers."
        ),
        "expect": [],
    },
    {
        "id": 6,
        "name": "error-and-security",
        "prompt": (
            "Concisely audit error handling, input validation, and resource/security boundaries along the main "
            "execution paths of this repository. Highlight the top 3-5 key guards or gaps with exact file:line citations."
        ),
        "expect": [],
    },
]

DEFAULT_TASKS = GENERIC_TASKS


def is_corbienest_repo(repo_dir):
    return (
        os.path.isfile(os.path.join(repo_dir, "src", "provider.c"))
        and os.path.isfile(os.path.join(repo_dir, "src", "repo_index.c"))
    )


def load_tasks_file(path):
    with open(path, encoding="utf-8") as f:
        raw = json.load(f)
    if not isinstance(raw, list) or not raw:
        raise ValueError("tasks file must contain a non-empty JSON array")
    tasks = []
    for i, item in enumerate(raw, 1):
        if not isinstance(item, dict) or not item.get("prompt"):
            raise ValueError(f"task #{i} must be an object with a non-empty 'prompt'")
        tasks.append({
            "id": int(item.get("id", i)),
            "name": str(item.get("name") or f"task-{i}"),
            "prompt": str(item["prompt"]),
            "expect": [str(x) for x in (item.get("expect") or [])],
        })
    return tasks


def prepare_workdir(repo_dir, strip_agents_md):
    """Return (workdir, cleanup_dir). When strip_agents_md is set, copies source files without AGENTS.md."""
    if not strip_agents_md:
        return repo_dir, None
    tmp = tempfile.mkdtemp(prefix="corbie_bench_repo_")
    skip_dirs = {
        ".git", ".corbienest", "build", "vendor", "__pycache__", "node_modules",
        ".venv", "venv", "target", "dist", ".next", ".tox", ".pytest_cache", ".mypy_cache",
    }
    skip_files = {"AGENTS.md", "CLAUDE.md", "CORBIENEST.md", "DOCUMENTATION.md", "GEMINI.md", ".cursorrules"}
    for root, dirs, files in os.walk(repo_dir):
        dirs[:] = [d for d in dirs if d not in skip_dirs and not os.path.islink(os.path.join(root, d))]
        rel = os.path.relpath(root, repo_dir)
        dst_dir = tmp if rel == "." else os.path.join(tmp, rel)
        os.makedirs(dst_dir, exist_ok=True)
        for fn in files:
            if rel == "." and fn in skip_files:
                continue
            src = os.path.join(root, fn)
            if os.path.isfile(src) and not os.path.islink(src):
                shutil.copy2(src, os.path.join(dst_dir, fn))
    return tmp, tmp


def _parse_session_file(path):
    try:
        data = json.load(open(path, encoding="utf-8"))
    except Exception:
        return None
    cr = sum(int(u.get("cr", 0)) for u in (data.get("usage") or []))
    cw = sum(int(u.get("cw", 0)) for u in (data.get("usage") or []))
    calls = sum(int(u.get("calls", 0)) for u in (data.get("usage") or []))
    if cr == 0:
        cr = int(data.get("cache_read", 0))
    tools = collections.Counter()
    trace = []
    for m in data.get("messages") or []:
        tcs = m.get("tool_calls") or []
        if not tcs:
            continue
        turn_calls = []
        for tc in tcs:
            f = tc.get("function") or {}
            fn = f.get("name")
            if not fn:
                continue
            tools[fn] += 1
            raw_args = f.get("arguments")
            if isinstance(raw_args, str):
                try:
                    raw_args = json.loads(raw_args)
                except Exception:
                    raw_args = {}
            a = raw_args if isinstance(raw_args, dict) else {}
            brief = a.get("name") or a.get("query") or a.get("pattern") or a.get("path") or a.get("command") or ""
            brief = str(brief).replace("\n", " ")
            if len(brief) > 48:
                brief = brief[:45] + "..."
            turn_calls.append(f"{fn}({brief})" if brief else f"{fn}()")
        if turn_calls:
            trace.append(turn_calls)
    return {
        "cr": cr,
        "cw": cw,
        "prompt_tokens": int(data.get("prompt_tokens", 0)),
        "eval_tokens": int(data.get("eval_tokens", 0)),
        "model_calls": calls or len(trace),
        "tool_calls": sum(tools.values()),
        "tools": dict(tools),
        "trace": trace,
    }


def read_session_details(cfg_home, session_id):
    """Extract cache_read/cache_write, tool-call histogram, and per-turn tool trace from the saved session JSON."""
    if not session_id:
        return 0, 0, {}, []
    path = os.path.join(cfg_home, "corbienest", "sessions", f"{session_id}.json")
    info = _parse_session_file(path) if os.path.isfile(path) else None
    if not info:
        return 0, 0, {}, []
    return info["cr"], info["cw"], info["tools"], info["trace"]


def read_latest_session_partial(cfg_home):
    """Read partial progress saved before a timeout from the isolated session directory."""
    sdir = os.path.join(cfg_home, "corbienest", "sessions")
    if not os.path.isdir(sdir):
        return None
    files = [os.path.join(sdir, f) for f in os.listdir(sdir) if f.endswith(".json")]
    if not files:
        return None
    latest = max(files, key=os.path.getmtime)
    return _parse_session_file(latest)


def run_one(bin_path, workdir, model, effort, prompt, expect, extra_args, timeout_s):
    """Run one isolated `-p` invocation in read-only plan mode and collect metrics."""
    cfg = tempfile.mkdtemp(prefix="corbie_bench_cfg_")
    try:
        os.makedirs(os.path.join(cfg, "corbienest"), exist_ok=True)
        # Keep memory off and no pre-existing config drift
        with open(os.path.join(cfg, "corbienest", "config"), "w", encoding="utf-8") as f:
            f.write("memory=0\nmemory_idle=0\nsuggest=0\n")
        env = dict(os.environ, XDG_CONFIG_HOME=cfg, CORBIENEST_NO_MIGRATE="1")
        cmd = [
            bin_path,
            "--model", model,
            "--mode", "plan",
            "--no-memory",
            "--no-web",
            "--output-format", "json",
        ]
        if effort:
            cmd += ["--effort", effort]
        cmd += list(extra_args) + ["-p", prompt]
        t0 = time.monotonic()
        try:
            p = subprocess.run(cmd, cwd=workdir, env=env, capture_output=True, text=True, timeout=timeout_s)
        except subprocess.TimeoutExpired:
            dt = time.monotonic() - t0
            partial = read_latest_session_partial(cfg)
            msg = f"timed out after {timeout_s}s (increase with --timeout)"
            res = {
                "error": True,
                "rc": 124,
                "stderr": msg,
                "duration_s": round(dt, 2),
            }
            if partial:
                res["stderr"] = (
                    f"timed out after {timeout_s}s "
                    f"(before timeout: prompt={partial['prompt_tokens']:,} calls={partial['model_calls']} "
                    f"tools={partial['tool_calls']} [{fmt_tools(partial['tools'])}])"
                )
                res["partial"] = partial
                res["trace"] = partial["trace"]
            return res
        dt = time.monotonic() - t0
        out = p.stdout.strip()
        if p.returncode != 0 or not out:
            return {
                "error": True,
                "rc": p.returncode,
                "stderr": (p.stderr or out)[-400:],
                "duration_s": dt,
            }
        # Last JSON line on stdout
        j = json.loads(out.splitlines()[-1])
        cr, cw, tool_hist, trace = read_session_details(cfg, j.get("session_id", ""))
        prompt_tok = int(j.get("prompt_tokens", 0))
        eval_tok = int(j.get("eval_tokens", 0))
        uncached = max(0, prompt_tok - cr - cw)
        # Effective billable-equivalent input tokens (Anthropic: 1x uncached, 0.1x cache read, 1.25x cache write)
        eff_in = int(round(uncached + 0.10 * cr + 1.25 * cw))
        result_txt = j.get("result") or ""
        hits = sum(1 for kw in expect if kw in result_txt)
        return {
            "error": bool(j.get("error")),
            "prompt_tokens": prompt_tok,
            "cache_read": cr,
            "cache_write": cw,
            "eff_input_tokens": eff_in,
            "eval_tokens": eval_tok,
            "total_tokens": prompt_tok + eval_tok,
            "model_calls": int(j.get("model_calls", 0)),
            "tool_calls": int(j.get("tool_calls", 0)),
            "tools": tool_hist,
            "trace": trace,
            "duration_s": round(dt, 2),
            "hits": hits,
            "expect_n": len(expect),
            "result_len": len(result_txt),
        }
    finally:
        shutil.rmtree(cfg, ignore_errors=True)


def fmt_pct(base, cur):
    if base <= 0:
        return "n/a"
    delta = (cur - base) / base * 100.0
    return f"{delta:+.1f}%"


def fmt_tools(hist):
    if not hist:
        return "-"
    return " ".join(f"{k}:{v}" for k, v in sorted(hist.items(), key=lambda kv: (-kv[1], kv[0])))


def fmt_acc(hits, expect_n):
    if expect_n <= 0:
        return "n/a"
    return f"{hits}/{expect_n}"


def main():
    default_bin = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "corbie")
    ap = argparse.ArgumentParser(description="Manual A/B token benchmark for CorbieNest Semantic Repository Intelligence.")
    ap.add_argument("--bin", default=default_bin, help="Path to corbie binary (default: <corbienest>/corbie)")
    ap.add_argument("--repo", default=".", help="Target repository directory to benchmark against (default: .)")
    ap.add_argument("--model", default="anthropic:claude-haiku-5", help="Model to benchmark (default: anthropic:claude-haiku-5)")
    ap.add_argument("--effort", default="low", help="Reasoning effort level (default: low; pass '' to omit)")
    ap.add_argument("--embed", default="", help="Optional Phase 2 embedding model to add a 3rd hybrid arm")
    ap.add_argument("--no-agents-md", action="store_true", help="Benchmark in a clean copy without AGENTS.md / CLAUDE.md / DOCUMENTATION.md")
    ap.add_argument("--suite", choices=("generic", "corbienest", "all"), default="generic",
                    help="Task suite: generic (default, repo-agnostic: perf/build/deps/tests/arch/security), "
                         "corbienest (5 CorbieNest symbol-tracing tasks), or all")
    ap.add_argument("--tasks", default="", help="Comma-separated task IDs to run (default: all in suite)")
    ap.add_argument("--tasks-file", default="", help="JSON file of custom tasks: [{\"name\", \"prompt\", \"expect\": [...]}]")
    ap.add_argument("--prompt", action="append", default=[], help="Ad-hoc prompt to benchmark against --repo (repeatable)")
    ap.add_argument("--expect", default="", help="Comma-separated expected symbols for --prompt accuracy check (optional)")
    ap.add_argument("--generic", action="store_true", help="Alias for --suite generic (the default)")
    ap.add_argument("--trace", action="store_true", help="Print per-turn tool calls for each arm")
    ap.add_argument("--timeout", type=int, default=300, help="Per-run timeout in seconds (default: 300)")
    ap.add_argument("--json", dest="json_out", default="", help="Optional path to save full JSON results")
    args = ap.parse_args()

    bin_path = os.path.abspath(args.bin)
    if not os.path.isfile(bin_path):
        print(f"error: binary not found at {bin_path} (run `make` first)", file=sys.stderr)
        return 2

    repo_path = os.path.abspath(args.repo)
    if not os.path.isdir(repo_path):
        print(f"error: repo directory not found: {repo_path}", file=sys.stderr)
        return 2

    if args.model.startswith(("anthropic:", "claude:")) and not os.environ.get("ANTHROPIC_API_KEY"):
        print("error: ANTHROPIC_API_KEY is not set in the environment", file=sys.stderr)
        return 2

    if args.prompt:
        exp = [x.strip() for x in args.expect.split(",") if x.strip()]
        task_source = "custom(--prompt)"
        all_tasks = [
            {"id": i, "name": f"custom-{i}", "prompt": p, "expect": exp}
            for i, p in enumerate(args.prompt, 1)
        ]
    elif args.tasks_file:
        try:
            all_tasks = load_tasks_file(args.tasks_file)
        except Exception as e:
            print(f"error: failed to load --tasks-file {args.tasks_file}: {e}", file=sys.stderr)
            return 2
        task_source = f"file({args.tasks_file})"
    else:
        suite = "generic" if args.generic else args.suite
        if suite in ("corbienest", "all") and not is_corbienest_repo(repo_path):
            print(f"error: --suite {suite} requires the CorbieNest repo (use --suite generic for {repo_path})", file=sys.stderr)
            return 2
        if suite == "corbienest":
            all_tasks = CORBIENEST_TASKS
            task_source = "corbienest"
        elif suite == "all":
            all_tasks = [dict(t, id=i) for i, t in enumerate(GENERIC_TASKS + CORBIENEST_TASKS, 1)]
            task_source = "all(generic+corbienest)"
        else:
            all_tasks = GENERIC_TASKS
            task_source = "generic"

    want = None
    if args.tasks:
        want = {int(x.strip()) for x in args.tasks.split(",") if x.strip()}
    tasks = [t for t in all_tasks if want is None or t["id"] in want]
    if not tasks:
        print("error: no matching tasks selected", file=sys.stderr)
        return 2

    arms = [
        ("no-index", ["--no-index"]),
        ("indexed", []),
    ]
    if args.embed:
        arms.append(("hybrid", ["--embed", args.embed]))

    workdir, cleanup = prepare_workdir(repo_path, args.no_agents_md)
    try:
        print(f"Benchmark: model={args.model} effort={args.effort or 'default'} "
              f"repo={repo_path} agents_md={'stripped' if args.no_agents_md else 'kept'}")
        print(f"Arms: {', '.join(a[0] for a in arms)} | Tasks: {len(tasks)} ({task_source})\n")

        results = []
        totals = {name: collections.Counter() for name, _ in arms}

        for t in tasks:
            print(f"=== Task {t['id']}: {t['name']} ===", flush=True)
            row = {"id": t["id"], "name": t["name"], "arms": {}}
            for arm_name, extra in arms:
                r = run_one(bin_path, workdir, args.model, args.effort, t["prompt"], t["expect"], extra, args.timeout)
                row["arms"][arm_name] = r
                if r.get("error"):
                    print(f"  {arm_name:<9} ERROR (rc={r.get('rc')}): {r.get('stderr', '')}", flush=True)
                    if args.trace and r.get("trace"):
                        for ti, tcalls in enumerate(r["trace"], 1):
                            print(f"            T{ti}: {', '.join(tcalls)}", flush=True)
                    continue
                for k in ("prompt_tokens", "eff_input_tokens", "eval_tokens", "total_tokens", "model_calls", "tool_calls", "hits", "expect_n"):
                    totals[arm_name][k] += r[k]
                totals[arm_name]["ok"] += 1
                totals[arm_name]["duration_ms"] += int(r["duration_s"] * 1000)
                tool_note = fmt_tools(r["tools"])
                hist_sum = sum(r["tools"].values())
                if r["tool_calls"] > hist_sum:
                    tool_note += f" (compacted: +{r['tool_calls'] - hist_sum} earlier)"
                print(
                    f"  {arm_name:<9} prompt={r['prompt_tokens']:>7,} (eff={r['eff_input_tokens']:>6,}) "
                    f"out={r['eval_tokens']:>5,} calls={r['model_calls']:>2} tools={r['tool_calls']:>2} "
                    f"acc={fmt_acc(r['hits'], r['expect_n']):>4} {r['duration_s']:>5.1f}s  [{tool_note}]",
                    flush=True,
                )
                if args.trace and r.get("trace"):
                    for ti, tcalls in enumerate(r["trace"], 1):
                        print(f"            T{ti}: {', '.join(tcalls)}", flush=True)
            base = row["arms"].get("no-index", {})
            idxr = row["arms"].get("indexed", {})
            if not base.get("error") and not idxr.get("error"):
                print(
                    f"  delta     prompt={fmt_pct(base['prompt_tokens'], idxr['prompt_tokens'])} "
                    f"eff_in={fmt_pct(base['eff_input_tokens'], idxr['eff_input_tokens'])} "
                    f"total={fmt_pct(base['total_tokens'], idxr['total_tokens'])} "
                    f"calls={fmt_pct(base['model_calls'], idxr['model_calls'])} "
                    f"tools={fmt_pct(base['tool_calls'], idxr['tool_calls'])}"
                )
            print()
            results.append(row)

        print("=== Summary (Aggregate Across Completed Tasks) ===")
        hdr = f"{'arm':<10} {'ok':>5} {'prompt_tok':>11} {'eff_in_tok':>11} {'eval_tok':>9} {'total_tok':>11} {'calls':>6} {'tools':>6} {'acc':>7} {'time':>7}"
        print(hdr)
        print("-" * len(hdr))
        for arm_name, _ in arms:
            c = totals[arm_name]
            ok_str = f"{c['ok']}/{len(tasks)}"
            acc_str = fmt_acc(c["hits"], c["expect_n"])
            print(
                f"{arm_name:<10} {ok_str:>5} {c['prompt_tokens']:>11,} {c['eff_input_tokens']:>11,} {c['eval_tokens']:>9,} "
                f"{c['total_tokens']:>11,} {c['model_calls']:>6} {c['tool_calls']:>6} "
                f"{acc_str:>7} {c['duration_ms']/1000.0:>6.1f}s"
            )
        for arm_name, _ in arms[1:]:
            pb = collections.Counter()
            pc = collections.Counter()
            paired = 0
            for row in results:
                rb = row["arms"].get("no-index", {})
                rc = row["arms"].get(arm_name, {})
                if not rb.get("error") and not rc.get("error"):
                    paired += 1
                    for k in ("prompt_tokens", "eff_input_tokens", "eval_tokens", "total_tokens", "model_calls", "tool_calls"):
                        pb[k] += rb[k]
                        pc[k] += rc[k]
            pair_str = f"{paired}/{len(tasks)}"
            print(
                f"vs base    {pair_str:>5} {fmt_pct(pb['prompt_tokens'], pc['prompt_tokens']):>11} "
                f"{fmt_pct(pb['eff_input_tokens'], pc['eff_input_tokens']):>11} "
                f"{fmt_pct(pb['eval_tokens'], pc['eval_tokens']):>9} "
                f"{fmt_pct(pb['total_tokens'], pc['total_tokens']):>11} "
                f"{fmt_pct(pb['model_calls'], pc['model_calls']):>6} "
                f"{fmt_pct(pb['tool_calls'], pc['tool_calls']):>6}   ({arm_name}, paired)"
            )

        if args.json_out:
            with open(args.json_out, "w", encoding="utf-8") as f:
                json.dump({
                    "model": args.model,
                    "effort": args.effort,
                    "repo": repo_path,
                    "task_source": task_source,
                    "no_agents_md": args.no_agents_md,
                    "results": results,
                }, f, indent=2)
            print(f"\nSaved raw results to {args.json_out}")
        return 0
    finally:
        if cleanup:
            shutil.rmtree(cleanup, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())

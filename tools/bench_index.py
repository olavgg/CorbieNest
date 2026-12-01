#!/usr/bin/env python3
"""Manual A/B benchmark measuring token & turn savings of Semantic Repository Intelligence.

NOT part of `make test` or `make test-integration`: this script invokes a real LLM
(by default `anthropic:claude-haiku-5` with `--effort low`, which uses ANTHROPIC_API_KEY
and incurs small API costs) and must be run manually.

Examples:
    # Default: anthropic:claude-haiku-5, --effort low, Phase 1 (BM25+graph) vs --no-index
    python3 tools/bench_index.py

    # Also test without AGENTS.md (simulates an unfamiliar repo with no hand-written map)
    python3 tools/bench_index.py --no-agents-md

    # Include Phase 2 hybrid embeddings as a 3rd arm
    python3 tools/bench_index.py --embed nomic-embed-text

    # Run a single task or use a different model
    python3 tools/bench_index.py --tasks 1,2 --model anthropic:claude-haiku-5 --effort low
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

DEFAULT_TASKS = [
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


def prepare_workdir(repo_dir, strip_agents_md):
    """Return (workdir, cleanup_dir). When strip_agents_md is set, copies source files without AGENTS.md."""
    if not strip_agents_md:
        return repo_dir, None
    tmp = tempfile.mkdtemp(prefix="corbie_bench_repo_")
    skip_dirs = {".git", ".corbienest", "build", "vendor", "__pycache__", "node_modules"}
    skip_files = {"AGENTS.md", "CLAUDE.md", "CORBIENEST.md", "DOCUMENTATION.md"}
    for root, dirs, files in os.walk(repo_dir):
        dirs[:] = [d for d in dirs if d not in skip_dirs]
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


def read_session_details(cfg_home, session_id):
    """Extract cache_read/cache_write and tool-call histogram from the saved session JSON."""
    if not session_id:
        return 0, 0, {}
    path = os.path.join(cfg_home, "corbienest", "sessions", f"{session_id}.json")
    if not os.path.isfile(path):
        return 0, 0, {}
    try:
        data = json.load(open(path, encoding="utf-8"))
    except Exception:
        return 0, 0, {}
    cr = sum(int(u.get("cr", 0)) for u in (data.get("usage") or []))
    cw = sum(int(u.get("cw", 0)) for u in (data.get("usage") or []))
    if cr == 0:
        cr = int(data.get("cache_read", 0))
    tools = collections.Counter()
    for m in data.get("messages") or []:
        for tc in m.get("tool_calls") or []:
            fn = (tc.get("function") or {}).get("name")
            if fn:
                tools[fn] += 1
    return cr, cw, dict(tools)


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
            return {
                "error": True,
                "rc": 124,
                "stderr": f"timed out after {timeout_s}s (increase with --timeout)",
                "duration_s": round(dt, 2),
            }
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
        cr, cw, tool_hist = read_session_details(cfg, j.get("session_id", ""))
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


def main():
    ap = argparse.ArgumentParser(description="Manual A/B token benchmark for CorbieNest Semantic Repository Intelligence.")
    ap.add_argument("--bin", default="./corbie", help="Path to corbie binary (default: ./corbie)")
    ap.add_argument("--repo", default=".", help="Repository directory to benchmark against (default: .)")
    ap.add_argument("--model", default="anthropic:claude-haiku-5", help="Model to benchmark (default: anthropic:claude-haiku-5)")
    ap.add_argument("--effort", default="low", help="Reasoning effort level (default: low; pass '' to omit)")
    ap.add_argument("--embed", default="", help="Optional Phase 2 embedding model to add a 3rd hybrid arm")
    ap.add_argument("--no-agents-md", action="store_true", help="Benchmark in a clean copy without AGENTS.md / DOCUMENTATION.md")
    ap.add_argument("--tasks", default="", help="Comma-separated task IDs to run (default: all 1..5)")
    ap.add_argument("--timeout", type=int, default=300, help="Per-run timeout in seconds (default: 300)")
    ap.add_argument("--json", dest="json_out", default="", help="Optional path to save full JSON results")
    args = ap.parse_args()

    bin_path = os.path.abspath(args.bin)
    if not os.path.isfile(bin_path):
        print(f"error: binary not found at {bin_path} (run `make` first)", file=sys.stderr)
        return 2

    if args.model.startswith(("anthropic:", "claude:")) and not os.environ.get("ANTHROPIC_API_KEY"):
        print("error: ANTHROPIC_API_KEY is not set in the environment", file=sys.stderr)
        return 2

    want = None
    if args.tasks:
        want = {int(x.strip()) for x in args.tasks.split(",") if x.strip()}
    tasks = [t for t in DEFAULT_TASKS if want is None or t["id"] in want]
    if not tasks:
        print("error: no matching tasks selected", file=sys.stderr)
        return 2

    arms = [
        ("no-index", ["--no-index"]),
        ("indexed", []),
    ]
    if args.embed:
        arms.append(("hybrid", ["--embed", args.embed]))

    workdir, cleanup = prepare_workdir(os.path.abspath(args.repo), args.no_agents_md)
    try:
        print(f"Benchmark: model={args.model} effort={args.effort or 'default'} "
              f"repo={workdir} agents_md={'stripped' if args.no_agents_md else 'kept'}")
        print(f"Arms: {', '.join(a[0] for a in arms)} | Tasks: {len(tasks)}\n")

        results = []
        totals = {name: collections.Counter() for name, _ in arms}

        for t in tasks:
            print(f"=== Task {t['id']}: {t['name']} ===")
            row = {"id": t["id"], "name": t["name"], "arms": {}}
            for arm_name, extra in arms:
                r = run_one(bin_path, workdir, args.model, args.effort, t["prompt"], t["expect"], extra, args.timeout)
                row["arms"][arm_name] = r
                if r.get("error"):
                    print(f"  {arm_name:<9} ERROR (rc={r.get('rc')}): {r.get('stderr', '')}")
                    continue
                for k in ("prompt_tokens", "eff_input_tokens", "eval_tokens", "total_tokens", "model_calls", "tool_calls", "hits", "expect_n"):
                    totals[arm_name][k] += r[k]
                totals[arm_name]["duration_ms"] += int(r["duration_s"] * 1000)
                print(
                    f"  {arm_name:<9} prompt={r['prompt_tokens']:>7,} (eff={r['eff_input_tokens']:>6,}) "
                    f"out={r['eval_tokens']:>5,} calls={r['model_calls']:>2} tools={r['tool_calls']:>2} "
                    f"acc={r['hits']}/{r['expect_n']} {r['duration_s']:>5.1f}s  [{fmt_tools(r['tools'])}]"
                )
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
        hdr = f"{'arm':<10} {'prompt_tok':>11} {'eff_in_tok':>11} {'eval_tok':>9} {'total_tok':>11} {'calls':>6} {'tools':>6} {'acc':>7} {'time':>7}"
        print(hdr)
        print("-" * len(hdr))
        for arm_name, _ in arms:
            c = totals[arm_name]
            print(
                f"{arm_name:<10} {c['prompt_tokens']:>11,} {c['eff_input_tokens']:>11,} {c['eval_tokens']:>9,} "
                f"{c['total_tokens']:>11,} {c['model_calls']:>6} {c['tool_calls']:>6} "
                f"{c['hits']:>3}/{c['expect_n']:<3} {c['duration_ms']/1000.0:>6.1f}s"
            )
        b = totals["no-index"]
        for arm_name, _ in arms[1:]:
            c = totals[arm_name]
            print(
                f"vs base    {fmt_pct(b['prompt_tokens'], c['prompt_tokens']):>11} "
                f"{fmt_pct(b['eff_input_tokens'], c['eff_input_tokens']):>11} "
                f"{fmt_pct(b['eval_tokens'], c['eval_tokens']):>9} "
                f"{fmt_pct(b['total_tokens'], c['total_tokens']):>11} "
                f"{fmt_pct(b['model_calls'], c['model_calls']):>6} "
                f"{fmt_pct(b['tool_calls'], c['tool_calls']):>6}   ({arm_name})"
            )

        if args.json_out:
            with open(args.json_out, "w", encoding="utf-8") as f:
                json.dump({"model": args.model, "effort": args.effort, "no_agents_md": args.no_agents_md, "results": results}, f, indent=2)
            print(f"\nSaved raw results to {args.json_out}")
        return 0
    finally:
        if cleanup:
            shutil.rmtree(cleanup, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())

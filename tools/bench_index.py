#!/usr/bin/env python3
"""Manual A/B benchmark measuring token & turn savings of Semantic Repository Intelligence.

NOT part of `make test` or `make test-integration`: this script invokes a real LLM
(by default `anthropic:claude-haiku-5` with `--effort low`, which uses ANTHROPIC_API_KEY
and incurs small API costs) and must be run manually.

Examples:
    # Default: unbiased generic suite (perf, build, deps, tests, architecture, security) on any repo
    python3 tools/bench_index.py --model qwen3.8:latest --effort medium --trace

    # Run with Antigravity CLI (agy) and model hydrogen (toggles the codeindex plugin)
    python3 tools/bench_index.py --agent agy --model hydrogen --trace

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
import random
import re
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.request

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
            "Without running builds, tests, or benchmarks, perform a static performance review of the main "
            "source directory (excluding tests and vendored code). Identify the top 3 concrete bottlenecks "
            "(e.g. repeated I/O, quadratic loops, or avoidable allocations) and suggest targeted fixes. "
            "Cite exact files, symbols, and line numbers."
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
            "Without running builds or tests, concisely audit error handling, input validation, and "
            "resource/security boundaries in the main source directory (excluding tests and vendored code). "
            "Highlight the top 3 key guards or gaps with exact file:line citations."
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


def run_one(bin_path, workdir, model, effort, ctx, prompt, expect, extra_args, timeout_s):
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
        if ctx:
            cmd += ["--ctx", ctx]
        cmd += list(extra_args) + ["-p", prompt]
        t0 = time.monotonic()
        try:
            p = subprocess.run(cmd, cwd=workdir, env=env, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=timeout_s)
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
            "result_text": result_txt,
        }
    finally:
        shutil.rmtree(cfg, ignore_errors=True)


def _format_agy_tool_call(tc):
    """Normalize an Antigravity tool call dict into (tool_name, brief_arg)."""
    fn_obj = tc.get("function") or {}
    name = tc.get("name") or tc.get("tool_name") or fn_obj.get("name") or ""
    args = (
        tc.get("args")
        or tc.get("arguments")
        or tc.get("input")
        or tc.get("tool_input")
        or tc.get("parameters")
        or tc.get("arguments_json")
        or fn_obj.get("arguments")
        or {}
    )
    if isinstance(args, str):
        try:
            args = json.loads(args)
        except Exception:
            args = {}
    if not isinstance(args, dict):
        args = {}
    # Unwrap lazy MCP wrapper call_mcp_tool -> actual tool name (e.g. code_symbol)
    if name == "call_mcp_tool":
        tname = str(args.get("ToolName") or args.get("tool_name") or "").strip('"')
        inner = args.get("Arguments") or args.get("arguments")
        if isinstance(inner, str):
            try:
                inner = json.loads(inner)
            except Exception:
                inner = {}
        if tname:
            name = tname
            if isinstance(inner, dict):
                args = inner
    brief = ""
    for k in ("name", "query", "pattern", "Path", "path", "CommandLine", "command", "subpath"):
        if args.get(k):
            brief = str(args[k]).strip('"').replace("\n", " ")
            break
    if len(brief) > 48:
        brief = brief[:45] + "..."
    return name, brief


def _parse_agy_transcript(transcript_path):
    """Extract exact per-turn tokens, model calls, tool histogram, and trace from an agy transcript.jsonl."""
    if not transcript_path or not os.path.isfile(transcript_path):
        return None
    prompt_tok = 0
    cache_read = 0
    eval_tok = 0
    model_calls = 0
    tools = collections.Counter()
    trace = []
    try:
        with open(transcript_path, encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if not line:
                    continue
                try:
                    ev = json.loads(line)
                except Exception:
                    continue
                if ev.get("type") != "PLANNER_RESPONSE" and ev.get("source") != "MODEL":
                    continue
                if "input_tokens" in ev or "output_tokens" in ev:
                    model_calls += 1
                    prompt_tok += int(ev.get("input_tokens") or 0)
                    cache_read += int(ev.get("cache_read_tokens") or 0)
                    eval_tok += int(ev.get("output_tokens") or 0) + int(ev.get("thinking_tokens") or 0)
                tcs = ev.get("tool_calls") or []
                if tcs:
                    turn = []
                    for tc in tcs:
                        fn, brief = _format_agy_tool_call(tc)
                        if not fn:
                            continue
                        tools[fn] += 1
                        turn.append(f"{fn}({brief})" if brief else f"{fn}()")
                    if turn:
                        trace.append(turn)
    except Exception:
        return None
    return {
        "prompt_tokens": prompt_tok,
        "cache_read": cache_read,
        "eval_tokens": eval_tok,
        "model_calls": model_calls,
        "tool_calls": sum(tools.values()),
        "tools": dict(tools),
        "trace": trace,
    }


def parse_agy_output(raw_stdout):
    """Parse agy --output-format stream-json (or json) stdout into metrics."""
    conv_id = ""
    result_txt = ""
    is_error = False
    usage = {}
    num_turns = 0
    step_prompt = 0
    step_cr = 0
    step_eval = 0
    step_calls = 0
    tools = collections.Counter()
    trace = []
    seen_step_tools = set()

    for line in (raw_stdout or "").splitlines():
        line = line.strip()
        if not line or not line.startswith("{"):
            continue
        try:
            ev = json.loads(line)
        except Exception:
            continue
        if not isinstance(ev, dict):
            continue

        # Handle nested event envelopes ({"event": "result", "result": {...}}) and flat objects
        payload = ev
        etype = ev.get("event") or ev.get("type") or ""
        if etype and isinstance(ev.get(etype), dict):
            payload = ev[etype]

        cid = payload.get("conversation_id") or ev.get("conversation_id") or payload.get("session_id")
        if cid:
            conv_id = str(cid)

        # Tool calls in stream events
        tcs = payload.get("tool_calls") or ev.get("tool_calls") or []
        if not tcs and isinstance(payload.get("tool_info"), dict):
            tcs = [payload["tool_info"]]
        if tcs:
            sidx = payload.get("step_index", ev.get("step_index", len(trace)))
            turn = []
            for idx_tc, tc in enumerate(tcs):
                key = (sidx, idx_tc, tc.get("id") or tc.get("name"))
                if key in seen_step_tools:
                    continue
                seen_step_tools.add(key)
                fn, brief = _format_agy_tool_call(tc)
                if not fn:
                    continue
                tools[fn] += 1
                turn.append(f"{fn}({brief})" if brief else f"{fn}()")
            if turn:
                trace.append(turn)

        # Per-step token metrics if present
        if etype in ("step_update", "PLANNER_RESPONSE") and ("input_tokens" in payload or "output_tokens" in payload):
            step_calls += 1
            step_prompt += int(payload.get("input_tokens") or 0)
            step_cr += int(payload.get("cache_read_tokens") or 0)
            step_eval += int(payload.get("output_tokens") or 0) + int(payload.get("thinking_tokens") or 0)

        # Final result envelope
        if etype == "result" or "response" in payload or "usage" in payload or "status" in payload:
            u = payload.get("usage") or ev.get("usage")
            if isinstance(u, dict) and u:
                usage = u
            nt = payload.get("num_turns") or ev.get("num_turns") or payload.get("model_calls")
            if nt:
                num_turns = int(nt)
            txt = payload.get("response") or payload.get("result") or payload.get("output")
            if isinstance(txt, str) and txt:
                result_txt = txt
            st = str(payload.get("status") or ev.get("status") or "").upper()
            if st in ("ERROR", "FAILED", "CANCELLED") or payload.get("is_error") or ev.get("error"):
                is_error = True

    prompt_tok = int(usage.get("input_tokens") or usage.get("prompt_tokens") or step_prompt)
    cr = int(usage.get("cache_read_tokens") or usage.get("cache_read_input_tokens") or step_cr)
    cw = int(usage.get("cache_creation_input_tokens") or usage.get("cache_write_tokens") or 0)
    eval_tok = int(usage.get("output_tokens") or usage.get("eval_tokens") or 0) + int(usage.get("thinking_tokens") or 0)
    if eval_tok == 0:
        eval_tok = step_eval
    model_calls = num_turns or step_calls or len(trace)
    return {
        "conversation_id": conv_id,
        "result": result_txt,
        "error": is_error,
        "prompt_tokens": prompt_tok,
        "cache_read": cr,
        "cache_write": cw,
        "eval_tokens": eval_tok,
        "model_calls": model_calls,
        "tool_calls": sum(tools.values()),
        "tools": dict(tools),
        "trace": trace,
    }


def agy_plugin_state(agy_bin, plugin_name):
    """Return True/False if plugin is installed, or None if not found."""
    p = subprocess.run([agy_bin, "plugin", "list", "--json"], capture_output=True, text=True)
    if p.returncode != 0:
        return None
    try:
        items = json.loads(p.stdout)
    except Exception:
        return None
    for item in items:
        if isinstance(item, dict) and item.get("name") == plugin_name:
            return bool(item.get("enabled", True))
    return None


def agy_set_plugin(agy_bin, plugin_name, enabled):
    sub = "enable" if enabled else "disable"
    p = subprocess.run([agy_bin, "plugin", sub, plugin_name], capture_output=True, text=True)
    if p.returncode != 0:
        raise RuntimeError(f"{agy_bin} plugin {sub} {plugin_name} failed: {(p.stderr or p.stdout).strip()}")


def run_one_agy(agy_bin, plugin_name, workdir, model, effort, prompt, expect, enable_plugin, timeout_s, agy_data_dir):
    """Run one isolated agy -p invocation in plan mode with the codeindex plugin toggled."""
    agy_set_plugin(agy_bin, plugin_name, enable_plugin)
    cmd = [
        agy_bin,
        "--model", model,
        "--mode", "plan",
        "--dangerously-skip-permissions",
        "--output-format", "stream-json",
        "--print-timeout", f"{timeout_s}s",
    ]
    if effort:
        cmd += ["--effort", effort]
    cmd += ["-p", prompt]
    t0 = time.monotonic()
    try:
        p = subprocess.run(cmd, cwd=workdir, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=timeout_s + 15)
    except subprocess.TimeoutExpired as e:
        dt = time.monotonic() - t0
        partial = parse_agy_output(e.stdout.decode("utf-8", "replace") if isinstance(e.stdout, bytes) else (e.stdout or ""))
        res = {
            "error": True,
            "rc": 124,
            "stderr": f"timed out after {timeout_s}s (increase with --timeout)",
            "duration_s": round(dt, 2),
        }
        if partial["model_calls"] or partial["tool_calls"] or partial["prompt_tokens"]:
            res["stderr"] = (
                f"timed out after {timeout_s}s "
                f"(before timeout: prompt={partial['prompt_tokens']:,} calls={partial['model_calls']} "
                f"tools={partial['tool_calls']} [{fmt_tools(partial['tools'])}])"
            )
            res["trace"] = partial["trace"]
        return res

    dt = time.monotonic() - t0
    out = p.stdout.strip()
    if p.returncode != 0 or not out:
        return {
            "error": True,
            "rc": p.returncode,
            "stderr": (p.stderr or out)[-400:],
            "duration_s": round(dt, 2),
        }

    m = parse_agy_output(out)
    # Optionally enrich from agy's transcript.jsonl if user pointed --agy-data-dir / $AGY_DATA_DIR
    data_dir = agy_data_dir or os.environ.get("AGY_DATA_DIR", "")
    if data_dir and m["conversation_id"]:
        tpath = os.path.join(data_dir, "brain", m["conversation_id"], ".system_generated", "logs", "transcript.jsonl")
        tr = _parse_agy_transcript(tpath)
        if tr:
            if m["prompt_tokens"] == 0:
                m["prompt_tokens"] = tr["prompt_tokens"]
            if m["cache_read"] == 0:
                m["cache_read"] = tr["cache_read"]
            if m["eval_tokens"] == 0:
                m["eval_tokens"] = tr["eval_tokens"]
            if m["model_calls"] == 0:
                m["model_calls"] = tr["model_calls"]
            if m["tool_calls"] == 0 and tr["tool_calls"] > 0:
                m["tool_calls"] = tr["tool_calls"]
                m["tools"] = tr["tools"]
                m["trace"] = tr["trace"]

    prompt_tok = m["prompt_tokens"]
    cr = m["cache_read"]
    cw = m["cache_write"]
    eval_tok = m["eval_tokens"]
    uncached = max(0, prompt_tok - cr - cw)
    eff_in = int(round(uncached + 0.10 * cr + 1.25 * cw))
    result_txt = m["result"] or ""
    hits = sum(1 for kw in expect if kw in result_txt)
    return {
        "error": m["error"],
        "prompt_tokens": prompt_tok,
        "cache_read": cr,
        "cache_write": cw,
        "eff_input_tokens": eff_in,
        "eval_tokens": eval_tok,
        "total_tokens": prompt_tok + eval_tok,
        "model_calls": m["model_calls"],
        "tool_calls": m["tool_calls"],
        "tools": m["tools"],
        "trace": m["trace"],
        "conversation_id": m["conversation_id"],
        "duration_s": round(dt, 2),
        "hits": hits,
        "expect_n": len(expect),
        "result_len": len(result_txt),
        "result_text": result_txt,
    }


_CITE_EXTS = (
    "c|h|cc|cpp|cxx|hpp|hh|hxx|java|kt|kts|cs|swift|py|pyi|js|jsx|ts|tsx|mjs|cjs|"
    "go|rs|sh|bash|zsh|mk|md|json|toml|xml|gradle|yml|yaml|txt|properties|sql"
)
_RE_PATH_LINE = re.compile(
    rf"(?<![A-Za-z0-9_.-])(?P<path>/?(?:[A-Za-z0-9_.-]+/)*(?:[A-Za-z0-9_.-]+\.(?:{_CITE_EXTS})|Makefile|GNUmakefile|CMakeLists\.txt|Dockerfile|meson\.build))"
    rf"(?:(?::|#)[Ll]?(?P<line>\d+)(?:-\s*[Ll]?(?P<end>\d+))?|\s+\(?(?:lines?|L)\s*(?P<line2>\d+)(?:[-–]\s*[Ll]?(?P<end2>\d+))?\)?)"
)
_RE_FILE_MENTION = re.compile(
    rf"(?<![A-Za-z0-9_.-])(?P<path>/?(?:[A-Za-z0-9_.-]+/)+(?:[A-Za-z0-9_.-]+\.(?:{_CITE_EXTS})|Makefile|CMakeLists\.txt|meson\.build))"
)
_RE_BACKTICK_IDENT = re.compile(r"`([A-Za-z_][A-Za-z0-9_]{3,63})(?:\(\))?`")
_SKIP_WALK_DIRS = {
    ".git", ".hg", ".svn", ".gradle", ".idea", "node_modules", ".venv", "venv",
    "__pycache__", "build", "target", "dist", ".claude", ".corbienest", ".worktrees",
}


def build_repo_file_index(repo_dir):
    """Map relative paths and unique basenames in repo_dir for fast citation verification."""
    abs_root = os.path.abspath(repo_dir)
    rel_set = set()
    by_base = collections.defaultdict(list)
    for root, dirs, files in os.walk(abs_root):
        dirs[:] = [d for d in dirs if d not in _SKIP_WALK_DIRS]
        for fn in files:
            full = os.path.join(root, fn)
            rel = os.path.relpath(full, abs_root).replace(os.sep, "/")
            rel_set.add(rel)
            by_base[fn].append(rel)
    return {"root": abs_root, "rels": rel_set, "by_base": by_base, "lines": {}}


def _is_vendored_copy(rel):
    parts = rel.split("/")
    return any(p in ("vendor", "csrc", "third_party", "thirdparty") for p in parts[:-1])


def _resolve_repo_rel(ridx, raw_path, known_rels=None):
    p = raw_path.strip().strip("`'\"()[]")
    if p.startswith("./"):
        p = p[2:]
    root_pref = ridx["root"].rstrip("/") + "/"
    if p.startswith(root_pref):
        p = p[len(root_pref):]
    if p in ridx["rels"]:
        return p
    # Handle abbreviated ellipsis paths (e.g. `datahub-api/.../services/ResourceService.java`)
    if "/.../" in p:
        left, right = p.split("/.../", 1)
        ehits = [c for c in ridx["rels"] if c.startswith(left.rstrip("/") + "/") and c.endswith("/" + right.lstrip("/"))]
        if len(ehits) == 1:
            return ehits[0]
    # Suffix match (handles both relative suffixes like `src/query.c` and temp-workdir absolute paths)
    base = os.path.basename(p)
    cands = ridx["by_base"].get(base, [])
    if len(cands) == 1:
        return cands[0]
    suffix_hits = [c for c in cands if c.endswith("/" + p) or c == p or p.endswith("/" + c)]
    if len(suffix_hits) == 1:
        return suffix_hits[0]
    # If bare basename (no '/') matches a full path already explicitly cited in the same answer, use it
    if "/" not in p and known_rels:
        khits = [c for c in cands if c in known_rels]
        if len(khits) == 1:
            return khits[0]
    # Otherwise, if exactly one candidate is non-vendored (e.g. src/volumes.c vs client/rust-sys/csrc/src/volumes.c)
    if "/" not in p and cands:
        primary = [c for c in cands if not _is_vendored_copy(c)]
        if len(primary) == 1:
            return primary[0]
    return None


def _get_file_lines(ridx, rel):
    if rel not in ridx["lines"]:
        full = os.path.join(ridx["root"], rel)
        try:
            with open(full, "r", encoding="utf-8", errors="replace") as f:
                ridx["lines"][rel] = f.read().splitlines()
        except Exception:
            ridx["lines"][rel] = []
    return ridx["lines"][rel]


def verify_citations(ridx, answer_text):
    """Deterministically verify path:line citations, nearby backticked symbols, and real file coverage."""
    if not answer_text:
        return {
            "citations_total": 0,
            "citations_verified": 0,
            "files_cited": 0,
            "files_verified": 0,
            "precision_pct": None,
            "bad_citations": [],
        }
    total_cites = 0
    ok_cites = 0
    bad = []
    seen_cites = set()
    files_cited = set()
    files_verified = set()

    # Pre-collect explicitly qualified paths in the answer so bare basenames (e.g. `volumes.c:4723`
    # after mentioning `src/volumes.c`) disambiguate cleanly against vendored mirrors.
    known_rels = set()
    for ans_line in answer_text.splitlines():
        cl = re.sub(r"https?://\S+", "", ans_line).replace("file://", "")
        for fm in _RE_FILE_MENTION.finditer(cl):
            r = _resolve_repo_rel(ridx, fm.group("path"))
            if r:
                known_rels.add(r)
        for pm in _RE_PATH_LINE.finditer(cl):
            if "/" in pm.group("path"):
                r = _resolve_repo_rel(ridx, pm.group("path"))
                if r:
                    known_rels.add(r)

    for ans_line in answer_text.splitlines():
        clean_line = re.sub(r"https?://\S+", "", ans_line).replace("file://", "")
        for m in _RE_PATH_LINE.finditer(clean_line):
            raw_p = m.group("path")
            ln = int(m.group("line") or m.group("line2"))
            end_s = m.group("end") or m.group("end2")
            end_ln = max(ln, int(end_s)) if end_s else ln
            key = (raw_p, ln)
            if key in seen_cites:
                continue
            seen_cites.add(key)
            total_cites += 1
            files_cited.add(raw_p)
            rel = _resolve_repo_rel(ridx, raw_p, known_rels)
            if not rel:
                bad.append(f"{raw_p}:{ln} (missing file)")
                continue
            files_verified.add(rel)
            lines = _get_file_lines(ridx, rel)
            if ln < 1 or ln > len(lines):
                bad.append(f"{rel}:{ln} (out of range, max {len(lines)})")
                continue
            # If nearby text (±80 chars) names backticked symbols beside this citation, verify at least one appears near ln
            ctx_slice = clean_line[max(0, m.start() - 80):min(len(clean_line), m.end() + 80)]
            nearby_syms = [
                sm.group(1) for sm in _RE_BACKTICK_IDENT.finditer(ctx_slice)
                if sm.group(1) not in ("true", "false", "null", "NULL", "void", "return", "TODO", "FIXME")
            ]
            if nearby_syms:
                lo = max(0, ln - 16)
                hi = min(len(lines), min(end_ln, ln + 200) + 15)
                window = "\n".join(lines[lo:hi])
                if not any(sym in window for sym in nearby_syms):
                    bad.append(f"{rel}:{ln} (symbol mismatch near line)")
                    continue
            ok_cites += 1

        for fm in _RE_FILE_MENTION.finditer(clean_line):
            raw_p = fm.group("path")
            files_cited.add(raw_p)
            rel = _resolve_repo_rel(ridx, raw_p)
            if rel:
                files_verified.add(rel)

    prec = round(100.0 * ok_cites / total_cites, 1) if total_cites > 0 else None
    return {
        "citations_total": total_cites,
        "citations_verified": ok_cites,
        "files_cited": len(files_cited),
        "files_verified": len(files_verified),
        "precision_pct": prec,
        "bad_citations": bad[:5],
    }


def run_blind_judge(judge_model, task_prompt, ans_base, verify_base, ans_idx, verify_idx,
                    judge_agent="ollama", agy_bin="agy"):
    """Blind randomized A/B LLM-as-judge via Ollama /api/chat or agy CLI (returns dict or None)."""
    if not judge_model:
        return None
    swap = random.choice([False, True])
    if swap:
        a_txt, a_ver, b_txt, b_ver = ans_idx, verify_idx, ans_base, verify_base
        map_arm = {"A": "indexed", "B": "no-index", "tie": "tie"}
    else:
        a_txt, a_ver, b_txt, b_ver = ans_base, verify_base, ans_idx, verify_idx
        map_arm = {"A": "no-index", "B": "indexed", "tie": "tie"}

    def _vsum(v):
        if v["citations_total"] == 0:
            return f"0 path:line citations ({v['files_verified']} verified files)"
        return f"{v['citations_verified']}/{v['citations_total']} path:line citations verified ({v['precision_pct']}%) across {v['files_verified']} real files"

    judge_prompt = (
        "You are an impartial code-review judge comparing two blind answers (Answer A vs Answer B) to the same repository analysis task.\n"
        "Do NOT call any tools or read any files — judge strictly from the two provided answers and the automated verification stats.\n"
        "Score each answer 1-5 on accuracy, factual grounding, completeness, and concrete actionability, then pick a winner ('A', 'B', or 'tie').\n"
        "Respond ONLY with valid JSON: {\"winner\": \"A\"|\"B\"|\"tie\", \"score_A\": 1-5, \"score_B\": 1-5, \"reason\": \"one concise sentence\"}.\n\n"
        f"## Task\n{task_prompt}\n\n"
        f"## Automated disk verification\n- Answer A: {_vsum(a_ver)}\n- Answer B: {_vsum(b_ver)}\n\n"
        f"## Answer A\n{(a_txt or '')[:12000]}\n\n"
        f"## Answer B\n{(b_txt or '')[:12000]}\n"
    )
    try:
        if judge_agent == "agy":
            cmd = [
                agy_bin,
                "--model", judge_model,
                "--mode", "plan",
                "--dangerously-skip-permissions",
                "--output-format", "json",
                "--print-timeout", "120s",
                "-p", judge_prompt,
            ]
            p = subprocess.run(cmd, cwd=tempfile.gettempdir(), stdin=subprocess.DEVNULL,
                               capture_output=True, text=True, timeout=135)
            if p.returncode != 0 or not p.stdout.strip():
                return {"error": (p.stderr or p.stdout or f"rc={p.returncode}").strip()[-200:]}
            content = parse_agy_output(p.stdout)["result"]
        else:
            host = os.environ.get("OLLAMA_HOST", "http://127.0.0.1:11434").rstrip("/")
            if not host.startswith(("http://", "https://")):
                host = "http://" + host
            body = json.dumps({
                "model": judge_model,
                "stream": False,
                "format": "json",
                "messages": [{"role": "user", "content": judge_prompt}],
            }).encode("utf-8")
            req = urllib.request.Request(f"{host}/api/chat", data=body, headers={"Content-Type": "application/json"})
            with urllib.request.urlopen(req, timeout=180) as resp:
                data = json.loads(resp.read().decode("utf-8", "replace"))
            content = (data.get("message") or {}).get("content") or ""
        m = re.search(r"\{.*\}", content, re.S)
        if not m:
            return {"error": f"non-JSON judge output: {content[:120]}"}
        j = json.loads(m.group(0))
        w = map_arm.get(str(j.get("winner", "tie")).strip(), "tie")
        sa = int(j.get("score_A", 0))
        sb = int(j.get("score_B", 0))
        return {
            "winner": w,
            "score_no_index": sb if swap else sa,
            "score_indexed": sa if swap else sb,
            "reason": str(j.get("reason", "")).strip()[:200],
        }
    except Exception as e:
        return {"error": str(e)}


def fmt_pct(base, cur):
    if base <= 0:
        return "n/a"
    delta = (cur - base) / base * 100.0
    return f"{delta:+.1f}%"


def fmt_tools(hist):
    if not hist:
        return "-"
    return " ".join(f"{k}:{v}" for k, v in sorted(hist.items(), key=lambda kv: (-kv[1], kv[0])))


def fmt_acc(hits, expect_n, cite_ok=0, cite_tot=0, files_ok=0):
    if expect_n > 0:
        base = f"{hits}/{expect_n}"
        if cite_tot > 0:
            return f"{base}({int(round(100.0 * cite_ok / cite_tot))}%)"
        return base
    if cite_tot > 0:
        pct = int(round(100.0 * cite_ok / cite_tot))
        return f"{pct}%/{files_ok}f"
    if files_ok > 0:
        return f"0c/{files_ok}f"
    return "0%"


def main():
    default_bin = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "corbie")
    ap = argparse.ArgumentParser(description="Manual A/B token benchmark for Semantic Repository Intelligence (corbie or agy).")
    ap.add_argument("--agent", choices=("corbie", "agy"), default="corbie",
                    help="Coding agent to benchmark: corbie (default) or agy (Antigravity CLI with codeindex plugin)")
    ap.add_argument("--bin", default=default_bin, help="Path to corbie binary (default: <corbienest>/corbie)")
    ap.add_argument("--agy-bin", default="agy", help="Path or command name for Antigravity CLI when --agent agy (default: agy)")
    ap.add_argument("--plugin-name", default="codeindex", help="Antigravity plugin name to toggle when --agent agy (default: codeindex)")
    ap.add_argument("--agy-data-dir", default="", help="Optional Antigravity data dir (containing brain/<id>/.../transcript.jsonl) for extra tool traces")
    ap.add_argument("--repo", default=".", help="Target repository directory to benchmark against (default: .)")
    ap.add_argument("--model", default="", help="Model to benchmark (default: anthropic:claude-haiku-5 for corbie, hydrogen for agy)")
    ap.add_argument("--effort", default=None, help="Reasoning effort level (default: low for corbie, omitted for agy; pass '' to omit)")
    ap.add_argument("--ctx", default="", help="Optional context window size passed to corbie via --ctx (e.g. 64k, 128k, 256k)")
    ap.add_argument("--embed", default="", help="Optional Phase 2 embedding model to add a 3rd hybrid arm (corbie only)")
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
    ap.add_argument("--judge-model", default="", help="Optional model for blind randomized A/B quality judging (Ollama or agy)")
    ap.add_argument("--judge-agent", choices=("auto", "ollama", "agy"), default="auto",
                    help="Backend for --judge-model (auto: agy when --agent agy, else ollama)")
    ap.add_argument("--save-outputs", default="", help="Optional directory to save each arm's full markdown answer")
    ap.add_argument("--timeout", type=int, default=300, help="Per-run timeout in seconds (default: 300)")
    ap.add_argument("--json", dest="json_out", default="", help="Optional path to save full JSON results")
    args = ap.parse_args()

    if not args.model:
        args.model = "hydrogen" if args.agent == "agy" else "anthropic:claude-haiku-5"
    if args.effort is None:
        args.effort = "" if args.agent == "agy" else "low"

    bin_path = os.path.abspath(args.bin)
    agy_bin = args.agy_bin
    orig_plugin_enabled = None
    if args.agent == "corbie":
        if not os.path.isfile(bin_path):
            print(f"error: binary not found at {bin_path} (run `make` first)", file=sys.stderr)
            return 2
        if args.model.startswith(("anthropic:", "claude:")) and not os.environ.get("ANTHROPIC_API_KEY"):
            print("error: ANTHROPIC_API_KEY is not set in the environment", file=sys.stderr)
            return 2
    else:
        if not (os.path.isfile(agy_bin) or shutil.which(agy_bin)):
            print(f"error: agy binary not found: {agy_bin}", file=sys.stderr)
            return 2
        orig_plugin_enabled = agy_plugin_state(agy_bin, args.plugin_name)
        if orig_plugin_enabled is None:
            print(f"error: Antigravity plugin '{args.plugin_name}' is not installed (run `agy plugin install ./plugins/codeindex`)", file=sys.stderr)
            return 2
        if args.embed:
            print("warning: --embed is ignored with --agent agy", file=sys.stderr)

    repo_path = os.path.abspath(args.repo)
    if not os.path.isdir(repo_path):
        print(f"error: repo directory not found: {repo_path}", file=sys.stderr)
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

    if args.agent == "agy":
        arms = [
            ("no-index", False),
            ("indexed", True),
        ]
    else:
        arms = [
            ("no-index", ["--no-index"]),
            ("indexed", []),
        ]
        if args.embed:
            arms.append(("hybrid", ["--embed", args.embed]))

    workdir, cleanup = prepare_workdir(repo_path, args.no_agents_md)
    repo_fidx = build_repo_file_index(workdir)
    if args.save_outputs:
        os.makedirs(args.save_outputs, exist_ok=True)
    try:
        print(f"Benchmark: agent={args.agent} model={args.model} effort={args.effort or 'default'} "
              f"repo={repo_path} agents_md={'stripped' if args.no_agents_md else 'kept'}"
              + (f" judge={args.judge_model}" if args.judge_model else ""))
        print(f"Arms: {', '.join(a[0] for a in arms)} | Tasks: {len(tasks)} ({task_source})\n")

        results = []
        totals = {name: collections.Counter() for name, _ in arms}
        judge_wins = collections.Counter()
        judge_scores = collections.Counter()
        judge_n = 0

        for t in tasks:
            print(f"=== Task {t['id']}: {t['name']} ===", flush=True)
            row = {"id": t["id"], "name": t["name"], "arms": {}}
            for arm_name, extra in arms:
                if args.agent == "agy":
                    r = run_one_agy(agy_bin, args.plugin_name, workdir, args.model, args.effort,
                                    t["prompt"], t["expect"], extra, args.timeout, args.agy_data_dir)
                else:
                    r = run_one(bin_path, workdir, args.model, args.effort, args.ctx, t["prompt"], t["expect"], extra, args.timeout)
                if not r.get("error"):
                    r["verify"] = verify_citations(repo_fidx, r.get("result_text", ""))
                    if args.save_outputs:
                        op = os.path.join(args.save_outputs, f"task{t['id']}_{t['name']}_{arm_name}.md")
                        with open(op, "w", encoding="utf-8") as of:
                            of.write(r.get("result_text", ""))
                row["arms"][arm_name] = r
                if r.get("error"):
                    print(f"  {arm_name:<9} ERROR (rc={r.get('rc')}): {r.get('stderr', '')}", flush=True)
                    if args.trace and r.get("trace"):
                        for ti, tcalls in enumerate(r["trace"], 1):
                            print(f"            T{ti}: {', '.join(tcalls)}", flush=True)
                    continue
                v = r["verify"]
                for k in ("prompt_tokens", "eff_input_tokens", "eval_tokens", "total_tokens", "model_calls", "tool_calls", "hits", "expect_n"):
                    totals[arm_name][k] += r[k]
                totals[arm_name]["citations_verified"] += v["citations_verified"]
                totals[arm_name]["citations_total"] += v["citations_total"]
                totals[arm_name]["files_verified"] += v["files_verified"]
                totals[arm_name]["ok"] += 1
                totals[arm_name]["duration_ms"] += int(r["duration_s"] * 1000)
                tool_note = fmt_tools(r["tools"])
                hist_sum = sum(r["tools"].values())
                if r["tool_calls"] > hist_sum:
                    tool_note += f" (compacted: +{r['tool_calls'] - hist_sum} earlier)"
                acc_s = fmt_acc(r["hits"], r["expect_n"], v["citations_verified"], v["citations_total"], v["files_verified"])
                print(
                    f"  {arm_name:<9} prompt={r['prompt_tokens']:>7,} (eff={r['eff_input_tokens']:>6,}) "
                    f"out={r['eval_tokens']:>5,} calls={r['model_calls']:>2} tools={r['tool_calls']:>2} "
                    f"acc={acc_s:>8} {r['duration_s']:>5.1f}s  [{tool_note}]",
                    flush=True,
                )
                if args.trace and v["bad_citations"]:
                    print(f"            unverified: {', '.join(v['bad_citations'])}", flush=True)
                if args.trace and r.get("trace"):
                    for ti, tcalls in enumerate(r["trace"], 1):
                        print(f"            T{ti}: {', '.join(tcalls)}", flush=True)
            base = row["arms"].get("no-index", {})
            idxr = row["arms"].get("indexed", {})
            if not base.get("error") and not idxr.get("error"):
                bv, iv = base["verify"], idxr["verify"]
                print(
                    f"  delta     prompt={fmt_pct(base['prompt_tokens'], idxr['prompt_tokens'])} "
                    f"eff_in={fmt_pct(base['eff_input_tokens'], idxr['eff_input_tokens'])} "
                    f"total={fmt_pct(base['total_tokens'], idxr['total_tokens'])} "
                    f"calls={fmt_pct(base['model_calls'], idxr['model_calls'])} "
                    f"tools={fmt_pct(base['tool_calls'], idxr['tool_calls'])} "
                    f"cites={bv['citations_verified']}/{bv['citations_total']}->{iv['citations_verified']}/{iv['citations_total']}"
                )
                if args.judge_model:
                    j_agent = args.judge_agent if args.judge_agent != "auto" else ("agy" if args.agent == "agy" else "ollama")
                    jr = run_blind_judge(args.judge_model, t["prompt"],
                                         base.get("result_text", ""), bv,
                                         idxr.get("result_text", ""), iv,
                                         judge_agent=j_agent, agy_bin=agy_bin)
                    if jr:
                        row["judge"] = jr
                        if jr.get("error"):
                            print(f"  judge     ERROR: {jr['error']}")
                        else:
                            judge_n += 1
                            judge_wins[jr["winner"]] += 1
                            judge_scores["no-index"] += jr["score_no_index"]
                            judge_scores["indexed"] += jr["score_indexed"]
                            print(
                                f"  judge     winner={jr['winner']} "
                                f"(no-index={jr['score_no_index']}/5, indexed={jr['score_indexed']}/5) — {jr['reason']}"
                            )
            print()
            results.append(row)

        print("=== Summary (Aggregate Across Completed Tasks) ===")
        hdr = f"{'arm':<10} {'ok':>5} {'prompt_tok':>11} {'eff_in_tok':>11} {'eval_tok':>9} {'total_tok':>11} {'calls':>6} {'tools':>6} {'acc':>10} {'time':>7}"
        print(hdr)
        print("-" * len(hdr))
        for arm_name, _ in arms:
            c = totals[arm_name]
            ok_str = f"{c['ok']}/{len(tasks)}"
            acc_str = fmt_acc(c["hits"], c["expect_n"], c["citations_verified"], c["citations_total"], c["files_verified"])
            print(
                f"{arm_name:<10} {ok_str:>5} {c['prompt_tokens']:>11,} {c['eff_input_tokens']:>11,} {c['eval_tokens']:>9,} "
                f"{c['total_tokens']:>11,} {c['model_calls']:>6} {c['tool_calls']:>6} "
                f"{acc_str:>10} {c['duration_ms']/1000.0:>6.1f}s"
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
                    pb["c_ok"] += rb["verify"]["citations_verified"]
                    pb["c_tot"] += rb["verify"]["citations_total"]
                    pc["c_ok"] += rc["verify"]["citations_verified"]
                    pc["c_tot"] += rc["verify"]["citations_total"]
            pair_str = f"{paired}/{len(tasks)}"
            bp = (100.0 * pb["c_ok"] / pb["c_tot"]) if pb["c_tot"] else 0.0
            cp = (100.0 * pc["c_ok"] / pc["c_tot"]) if pc["c_tot"] else 0.0
            acc_delta = f"{cp - bp:+.1f}pp" if (pb["c_tot"] and pc["c_tot"]) else "n/a"
            print(
                f"vs base    {pair_str:>5} {fmt_pct(pb['prompt_tokens'], pc['prompt_tokens']):>11} "
                f"{fmt_pct(pb['eff_input_tokens'], pc['eff_input_tokens']):>11} "
                f"{fmt_pct(pb['eval_tokens'], pc['eval_tokens']):>9} "
                f"{fmt_pct(pb['total_tokens'], pc['total_tokens']):>11} "
                f"{fmt_pct(pb['model_calls'], pc['model_calls']):>6} "
                f"{fmt_pct(pb['tool_calls'], pc['tool_calls']):>6} "
                f"{acc_delta:>10}   ({arm_name}, paired)"
            )
        if judge_n > 0:
            print(
                f"\nBlind judge ({args.judge_model}, {judge_n} tasks): "
                f"wins indexed={judge_wins['indexed']} no-index={judge_wins['no-index']} tie={judge_wins['tie']} | "
                f"avg score indexed={judge_scores['indexed']/judge_n:.2f}/5 vs no-index={judge_scores['no-index']/judge_n:.2f}/5"
            )

        if args.json_out:
            # Strip full result_text from JSON unless saved, or keep concise snippet
            with open(args.json_out, "w", encoding="utf-8") as f:
                json.dump({
                    "agent": args.agent,
                    "model": args.model,
                    "effort": args.effort,
                    "repo": repo_path,
                    "task_source": task_source,
                    "no_agents_md": args.no_agents_md,
                    "judge_model": args.judge_model,
                    "results": results,
                }, f, indent=2)
            print(f"\nSaved raw results to {args.json_out}")
        return 0
    finally:
        if args.agent == "agy" and orig_plugin_enabled is not None:
            try:
                agy_set_plugin(agy_bin, args.plugin_name, orig_plugin_enabled)
            except Exception as e:
                print(f"warning: failed to restore plugin '{args.plugin_name}': {e}", file=sys.stderr)
        if cleanup:
            shutil.rmtree(cleanup, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())

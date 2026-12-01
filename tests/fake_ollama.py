"""A tiny fake Ollama server for integration tests.

Serves /api/version, /api/tags, /api/show and a scripted /api/chat. The chat handler is
deterministic: it looks at the last message and replies with canned streaming
NDJSON, including tool calls, so the whole agent loop can be exercised without
a real model. It also stands in for the hosted APIs, under /xai/v1, /openai/v1
(Chat Completions) and /anthropic/v1 (Messages), with the key "test-key": a
consultation is one user string, and a Messages request with tools (or any other
shape) is the model that does the work, scripted the same way and streamed as SSE
when asked. Run standalone: python3 fake_ollama.py PORT [MODEL ...]  (each MODEL is also listed, as a plain
7B model with tools: the screenshot skill uses it to name the model its picture shows)
"""
import gzip, json, re, ssl, sys, threading, time
from http.server import BaseHTTPRequestHandler, HTTPServer, ThreadingHTTPServer

MODELS = [
    {"name": "fake-coder:latest", "model": "fake-coder:latest", "size": 1, "digest": "x",
     "details": {"parameter_size": "7B"}, "capabilities": ["completion", "tools"]},
    {"name": "fake-chat:latest", "model": "fake-chat:latest", "size": 1, "digest": "y",
     "details": {"parameter_size": "3B"}, "capabilities": ["completion"]},
    {"name": "fake-thinker:latest", "model": "fake-thinker:latest", "size": 1, "digest": "z",
     "details": {"parameter_size": "9B"}, "capabilities": ["completion", "tools", "thinking"]},
    {"name": "fake-slow:latest", "model": "fake-slow:latest", "size": 1, "digest": "w",
     "details": {"parameter_size": "30B"}, "capabilities": ["completion", "tools"]},   # /api/ps says: half in GPU memory
    {"name": "fake-levels:latest", "model": "fake-levels:latest", "size": 1, "digest": "v",
     "details": {"parameter_size": "20B", "family": "gptoss"}, "capabilities": ["completion", "tools", "thinking"]},   # thinks in levels, like gpt-oss
    {"name": "fake-big:latest", "model": "fake-big:latest", "size": 1, "digest": "u",
     "details": {"parameter_size": "120B", "family": "fakebig"}, "capabilities": ["completion", "tools", "thinking"]},   # the expensive one: /advisor
    {"name": "fake-stale:latest", "model": "fake-stale:latest", "size": 1, "digest": "t",
     "details": {"parameter_size": "32B", "family": "fakestale"}, "capabilities": ["completion"]},   # /api/tags is out of date: /api/show knows better
    {"name": "fake-declared:latest", "model": "fake-declared:latest", "size": 1, "digest": "s",
     "details": {"parameter_size": "27B", "family": "fakedeclared"}, "capabilities": ["completion", "tools", "thinking"]},   # a newer server: /api/show lists its levels
]
# what /api/show reports when it differs from the (stale) manifest that /api/tags serves
SHOW_CAPS = {"fake-stale:latest": ["completion", "tools", "thinking"]}
# thinking.values/default in /api/show (Ollama >= 0.34.3): the levels a model has, in its own names
SHOW_THINKING = {"fake-declared:latest": {"values": [False, "low", "xhigh"], "default": "low"}}
LEGACY_LEVELS = ("low", "medium", "high", "max")
# a cloud model: /api/show knows it, /api/tags does not list it, and /api/chat wants `ollama signin`
CLOUD = {"fake-remote:cloud": {"details": {"parameter_size": "671B", "family": "fakecloud"}, "capabilities": ["completion", "tools", "thinking"]}}
EVICTED = set()   # models an advisor call pushed out of memory: gone from /api/ps until their next chat

REQUEST_LOG = []
INFLIGHT = {"now": 0, "max": 0}   # unstreamed chat calls under way (the workers of /orchestrate), and the most there were at once
INFLIGHT_LOCK = threading.Lock()
FLEX_SEEN = {}   # calls per message that asked Flex (FLEX503 sheds the first two)
PROVIDER_LOG = []   # requests to the hosted APIs: path, headers (keys left out) and body

# the hosted APIs: the models each one knows, and what Anthropic's model endpoint says of them
PROVIDER_KEY = "test-key"
ADAPTIVE = {"thinking": {"supported": True, "types": {"enabled": {"supported": False}, "adaptive": {"supported": True}}},
            "effort": dict({"supported": True}, **{l: {"supported": True} for l in ("low", "medium", "high", "xhigh", "max")})}
BUDGET = {"thinking": {"supported": True, "types": {"enabled": {"supported": True}, "adaptive": {"supported": False}}}, "effort": {"supported": False}}
SCORES = {"grok": 9, "deepseek": 7, "kimi": 3}   # what TOOL_SCORE writes, by the model's name (5 otherwise)
PROVIDER_MODELS = {
    "xai": {"grok-fake": {}},
    "openai": {"gpt-fake": {}, "text-embedding-fake": {}},   # takes reasoning_effort up to high, like the gpt-5 family; the embedding model is in its list, as the real one's are
    "google": {"gemini-4-neon": {}, "gemini-4-hydrogen": {}, "gemini-embedding-2": {}},   # Gemini's OpenAI-compatible endpoint: its list says "models/ID"
    "deepseek": {"deepseek-flash": {}, "deepseek-v4-pro": {}},   # the DeepSeek API, OpenAI-compatible at the root
    "kimi": {"kimi-k2.6": {}, "kimi-k3": {}},                    # the Kimi API, OpenAI-compatible under /v1
    "anthropic": {"claude-fake-opus": {"max_input_tokens": 1_000_000, "max_tokens": 128_000, "capabilities": ADAPTIVE},
                  "claude-opus-5": {"max_input_tokens": 1_000_000, "max_tokens": 128_000, "capabilities": ADAPTIVE},   # has refusal fallbacks
                  "claude-fake-haiku": {"max_input_tokens": 200_000, "max_tokens": 64_000, "capabilities": BUDGET}},
}
EFFORTS = {"xai": ("none", "low", "medium", "high", "xhigh"), "openai": ("none", "minimal", "low", "medium", "high"),
           "google": ("minimal", "low", "medium", "high", "xhigh")}   # Gemini 3 and 4 cannot stop thinking: no "none"
GEMINI_SKIP = "skip_thought_signature_validator"
GEMINI_SIGS = set()   # the signatures this fake has issued: a Gemini 4 call is refused without one of them (or the skip value)

def advisor_text(brief):
    """What the fake advisor says, whichever way it is reached. A review (before the request
    ends) and a check (of the first change) find something unless the request says APPROVE."""
    if "# PLAN this request" in brief:   # /orchestrate: the plan, in the markdown a real model wraps it in
        if "NOPLAN" in brief: return "I would rather talk this through first."
        if "ROLEPLAN" in brief:   # a contract; two tasks that own the same file (they wait for each other); a role nobody has
            return ("CONTRACT: the tests import Item from src/x.c\n\n"
                    "TASK 1: write the item\nROLE: tester\nOWNS: src/x.c\nAFTER: none\nTOOL_WRITE the file made.txt.\nDONE WHEN: made.txt exists\n\n"
                    "TASK 2: test the item\nROLE: tester\nOWNS: src/x.c\nAFTER: none\nJust reply.\nDONE WHEN: you replied\n\n"
                    "TASK 3: write the notes\nROLE: nosuchrole\nOWNS: docs/\nAFTER: none\nJust reply.\nDONE WHEN: you replied\n")
        if "PARALLEL" in brief:   # two tasks that may overlap (each a slow answer), and one that waits for both
            return ("TASK 1: first slow thing\nAFTER: none\nSLOW one\n\nTASK 2: second slow thing\nAFTER: none\nSLOW two\n\n"
                    "TASK 3: wrap it up\nAFTER: 1, 2\nTOOL_WRITE the file made.txt.\n")
        one = "TASK 1: make the file\nTOOL_WRITE the file made.txt.\nDONE WHEN: made.txt exists"
        if "ONETASK" in brief: return one
        return "Here is the plan.\n\n## " + one + "\n\n## **TASK 2:** say that it is there\nJust reply.\nDONE WHEN: you replied\n"
    if "# REVIEW the change" in brief:   # a reviewer of a workflow: CODEFAIL finds something once, UXNEVER always, otherwise LGTM
        check = brief.split("Check: ", 1)[1].split(" ", 1)[0] if "Check: " in brief else ""
        rounds = brief.split("fix rounds so far: ", 1)[1].split(")", 1)[0] if "fix rounds so far: " in brief else "0"
        if (check == "code-review" and "CODEFAIL" in brief and rounds == "0") or (check == "ux-review" and "UXNEVER" in brief):
            return "1. made.txt: say who made it (%s)." % check
        return "LGTM"
    if "# REPORT to the user" in brief:   # the product owner's report
        return "REPORT-FROM-OWNER: made.txt is there." + (" Still open: the UX review." if "still failing" in brief else " The checks passed.")
    if "# REVIEW this task" in brief:    # ... and the review of a task: sent back once for REJECT, always for NEVERACCEPT
        if "NEVERACCEPT" in brief or ("REJECT" in brief and "(attempt 1 of" in brief): return "REVIEW-FINDING the file should say who made it; check that."
        return "LGTM"
    if "The agent has ended its turn" in brief:
        return "LGTM" if "APPROVE" in brief else "ADVICE: REVIEW-FINDING the test for the empty field is missing; add it."
    if "about to make the first change" in brief:
        return "LGTM" if "APPROVE" in brief else "ADVICE: CHECK-FINDING write to the other file instead."
    asked = brief.split("# What the agent asks you\n", 1)[-1].strip().splitlines()[0][:80]
    return "ADVICE: read hay.txt before you edit anything.\nYou asked: " + asked

def _advisor_shape(req):
    """A consultation: no tools, exactly one user message, and its content a string.
    Anything else is the model that does the work, on the Messages API."""
    if req.get("tools"): return False
    msgs = req.get("messages") or []
    if [m.get("role") for m in msgs] != ["user"]: return False
    return isinstance(msgs[0].get("content"), str)

def _flat(content):
    if isinstance(content, str): return content
    if not isinstance(content, list): return ""
    parts = []
    for b in content:
        if not isinstance(b, dict): continue
        if b.get("type") == "text": parts.append(b.get("text") or "")
        elif b.get("type") == "tool_result": parts.append(b.get("content") or "")
    return "\n".join(parts)

def _typed(m):
    """The text the user typed in a message, or None (an assistant turn, or only tool results)."""
    if m.get("role") != "user": return None
    c = m.get("content")
    if isinstance(c, str): return c
    if isinstance(c, list):
        t = [b.get("text") or "" for b in c if isinstance(b, dict) and b.get("type") == "text"]
        return "\n".join(t) if t else None
    return None

def _tool_results(req):
    out = []
    for m in req.get("messages") or []:
        c = m.get("content")
        if isinstance(c, list):
            out += [b.get("content") or "" for b in c if isinstance(b, dict) and b.get("type") == "tool_result"]
    return out

SIG_SYSTEM = {}   # a thinking signature -> the system prompt of the request it was issued in (as the real API binds it)

def _system_key(req):
    return json.dumps(req.get("system"), sort_keys=True)

def _sig_system_changed(msgs, sys_key):
    """A thinking block replayed under a system prompt other than the one it was signed with."""
    for m in msgs or []:
        c = m.get("content")
        for b in (c if isinstance(c, list) else []):
            if isinstance(b, dict) and b.get("type") == "thinking" and b.get("signature") in SIG_SYSTEM:
                if SIG_SYSTEM[b["signature"]] != sys_key: return True
    return False

def _has_thinking(msgs):
    """A thinking or redacted_thinking block anywhere in the turn. The real API refuses one whose signature is for another prefix."""
    for m in msgs or []:
        c = m.get("content")
        if not isinstance(c, list): continue
        if any(isinstance(b, dict) and b.get("type") in ("thinking", "redacted_thinking") for b in c): return True
    return False

def _stale_thinking(msgs):
    """A thinking block after a tool result this client has rewritten. The signature was for the original text."""
    edited = False
    for m in msgs or []:
        c = m.get("content")
        if not isinstance(c, list): continue
        if edited and any(isinstance(b, dict) and b.get("type") in ("thinking", "redacted_thinking") for b in c):
            return True
        for b in c:
            if isinstance(b, dict) and b.get("type") == "tool_result" and isinstance(b.get("content"), str) and b["content"].startswith("[earlier output elided"):
                edited = True
    return False

def _pause_subagent(req):
    """A sub-agent of a /effort parallel batch on the Messages API: its system prompt says so, and its task starts "PAUSE name: ..." """
    system = req.get("system")
    sys_text = system if isinstance(system, str) else _flat(system)
    if "You are a sub-agent" not in sys_text: return None
    for m in req.get("messages") or []:
        t = _typed(m)
        if t and t.startswith("PAUSE"): return t.split(":")[0][:40]
    return None

def _turn_blocks(req):
    """The same keywords as script(), as Messages content blocks. A tool_result is answered
    before the keyword that produced the call is seen again, or the model never stops."""
    sub = _pause_subagent(req)
    if sub:   # one grep round, then a report that names the task, as the local script does
        if _tool_results(req): return [{"type": "text", "text": "REPORT " + sub}], "end_turn"
        return [{"type": "tool_use", "id": "toolu_sub_" + sub.split()[-1], "name": "grep", "input": {"pattern": "needle", "path": "."}}], "tool_use"
    typed = [t for t in (_typed(m) for m in (req.get("messages") or [])) if t is not None]   # what the user typed (a merged turn's text only)
    real = [t for t in typed if not t.startswith("[loop guard]")]   # the loop guard's own notes are not what the user asked
    if real and "TOOL_LOOP" in real[-1]:  # the user's own message asks for it: a call every time, until the loop guard stops it
        if typed[-1].startswith("[loop guard]") and "TOOL_LOOP_DEAF" not in real[-1]:
            # the guard asked for a review: answer it, and the request ends (TOOL_LOOP_DEAF ignores the question and goes on)
            return [{"type": "text", "text": "Review: I was repeating one command, so I am changing my approach and finishing."}], "end_turn"
        return [{"type": "tool_use", "id": "toolu_loop", "name": "bash", "input": {"command": "echo looping"}}], "tool_use"
    results = _tool_results(req)
    if typed and "THINK_LIVE" in typed[-1]:   # a long tool run: each reply carries a signed thinking block, until the result is elided
        if not results:
            return [{"type": "thinking", "thinking": "", "signature": "sig-a"},
                    {"type": "tool_use", "id": "toolu_live1", "name": "bash", "input": {"command": "printf '%8000s' x"}}], "tool_use"
        if len(results) == 1:
            return [{"type": "thinking", "thinking": "", "signature": "sig-b"},
                    {"type": "tool_use", "id": "toolu_live2", "name": "bash", "input": {"command": "printf 'second-done\\n'"}}], "tool_use"
        return [{"type": "text", "text": "Live ok"}], "end_turn"
    if typed and "TOOL_BINARY" in typed[-1] and not results:   # a command whose output is not UTF-8 (a binary file, a cut)
        return [{"type": "tool_use", "id": "toolu_bin", "name": "bash", "input": {"command": "printf 'bad \\377 byte'"}}], "tool_use"
    if typed and "TOOL_TASKS" in typed[-1] and not results:   # two task calls in one reply: /effort parallel on runs them at the same time
        return [{"type": "tool_use", "id": "toolu_task_a", "name": "task", "input": {"description": "alpha", "prompt": "PAUSE alpha: find the needle"}},
                {"type": "tool_use", "id": "toolu_task_b", "name": "task", "input": {"description": "beta", "prompt": "PAUSE beta: find the needle"}}], "tool_use"
    if results:
        line = results[-1].strip().splitlines()[0][:60] if results[-1].strip() else ""
        return [{"type": "text", "text": "Tool said: " + line}], "end_turn"
    text = "\n".join(_flat(m.get("content")) for m in (req.get("messages") or []))
    system = req.get("system")
    sys_text = system if isinstance(system, str) else _flat(system)
    if "TOOL_ADVISOR" in text:
        return [{"type": "tool_use", "id": "toolu_adv", "name": "advisor",
                 "input": {"question": "Why does the needle test fail, and where should I look first?"}}], "tool_use"
    if "TOOL_BASH" in text:
        return [{"type": "text", "text": "Running it."},
                {"type": "tool_use", "id": "toolu_bash", "name": "bash", "input": {"command": "echo hello-from-tool"}}], "tool_use"
    if "TOOL_WRITE" in text:
        return [{"type": "tool_use", "id": "toolu_write", "name": "write_file",
                 "input": {"path": "made.txt", "content": "made by fake\n"}}], "tool_use"
    if "persistent memory file" in sys_text:
        return [{"type": "text", "text": "NO_CHANGE"}], "end_turn"
    first = ""
    for m in reversed(req.get("messages") or []):
        t = _flat(m.get("content")).strip()
        if t:
            first = t.splitlines()[0]
            break
    return [{"type": "text", "text": "Echo: " + first}], "end_turn"

def _cache_usage(req):
    """CACHE in the conversation: the prompt was partly served from the provider's cache (Anthropic's fields)."""
    if "CACHE" not in json.dumps(req.get("messages") or []): return {}
    return {"cache_read_input_tokens": 800, "cache_creation_input_tokens": 40}

def _turn_events(model, blocks, stop, usage=None):
    events = [("message_start", {"type": "message_start", "message": {"id": "msg_fake", "type": "message", "role": "assistant",
               "content": [], "model": model, "stop_reason": None, "usage": dict({"input_tokens": 100, "output_tokens": 1}, **(usage or {}))}})]
    for i, b in enumerate(blocks):
        if b["type"] == "tool_use":
            start = {"type": "tool_use", "id": b["id"], "name": b["name"], "input": {}}
            events.append(("content_block_start", {"type": "content_block_start", "index": i, "content_block": start}))
            events.append(("content_block_delta", {"type": "content_block_delta", "index": i,
                           "delta": {"type": "input_json_delta", "partial_json": json.dumps(b["input"])}}))
        elif b["type"] == "thinking":
            events.append(("content_block_start", {"type": "content_block_start", "index": i,
                           "content_block": {"type": "thinking", "thinking": "", "signature": ""}}))
            if b.get("thinking"):
                events.append(("content_block_delta", {"type": "content_block_delta", "index": i,
                               "delta": {"type": "thinking_delta", "thinking": b["thinking"]}}))
            if b.get("signature"):
                events.append(("content_block_delta", {"type": "content_block_delta", "index": i,
                               "delta": {"type": "signature_delta", "signature": b["signature"]}}))
        elif b["type"] == "redacted_thinking":
            events.append(("content_block_start", {"type": "content_block_start", "index": i,
                           "content_block": {"type": "redacted_thinking", "data": b.get("data") or ""}}))
        else:
            events.append(("content_block_start", {"type": "content_block_start", "index": i, "content_block": {"type": "text", "text": ""}}))
            events.append(("content_block_delta", {"type": "content_block_delta", "index": i, "delta": {"type": "text_delta", "text": b.get("text") or ""}}))
        events.append(("content_block_stop", {"type": "content_block_stop", "index": i}))
    events.append(("message_delta", {"type": "message_delta", "delta": {"stop_reason": stop, "stop_sequence": None}, "usage": {"output_tokens": 20}}))
    events.append(("message_stop", {"type": "message_stop"}))
    return events

def chunk(model, content=None, tool_calls=None, thinking=None, done=False, prompt_tokens=123, done_reason=None):
    msg = {"role": "assistant", "content": content or ""}
    if thinking: msg["thinking"] = thinking
    if tool_calls: msg["tool_calls"] = tool_calls
    d = {"model": model, "created_at": "now", "message": msg, "done": done}
    if done:
        d.update({"done_reason": done_reason or "stop", "total_duration": 1_500_000_000, "eval_duration": 1_000_000_000,
                  "prompt_eval_duration": 200_000_000, "prompt_eval_count": prompt_tokens, "eval_count": 45})
    return json.dumps(d) + "\n"

def wt_ops(prompt):
    """The file operations a sub-agent's task lists: "WRITE path: text" and "EDIT path: old => new", separated by " ;; "."""
    return re.findall(r"\b(WRITE|EDIT) (\S+): (.*?)(?= ;; |\n|$)", prompt or "")

def script(model, messages, req):
    """Yield NDJSON chunks for the given conversation."""
    last = messages[-1]
    user_msgs = [m for m in messages if m["role"] == "user"]
    text = user_msgs[-1]["content"] if user_msgs else ""
    if messages and messages[0]["role"] == "system" and "You maintain the persistent memory file" in messages[0]["content"]:
        # end-of-request memory extraction: only "REMEMBER_ME <fact>" is worth saving
        facts = [m["content"].split("REMEMBER_ME", 1)[1].strip() for m in messages if m["role"] == "user" and "REMEMBER_ME" in m["content"]]
        if any("CUT_MEMORY" in m["content"] for m in messages if m["role"] == "user"):
            # generation hit num_predict: a truncated file must never be written
            yield chunk(model, "# Project memory\n\n## User\n- half a fac")
            yield chunk(model, done=True, done_reason="length")
            return
        if any("MEMWAIT" in m["content"] for m in messages if m["role"] == "user"):
            # a slow extraction: lets a test type (and so queue) a message while memory is written
            for w in ["# Project memory\n\n", "## User\n", "- slow fact\n\n", "## Feedback\n\n", "## Project\n\n", "## Reference\n"]:
                yield chunk(model, w); time.sleep(0.5)
            yield chunk(model, done=True)
            return
        if facts:
            yield chunk(model, "```markdown\n# Project memory\n\n## User\n- " + facts[-1] + "\n\n## Feedback\n\n## Project\n\n## Reference\n```")
        else:
            yield chunk(model, "NO_CHANGE")
        yield chunk(model, done=True)
        return
    if messages[0]["role"] == "system" and ("You are the advisor" in messages[0]["content"] or "You are the orchestrator" in messages[0]["content"] or "of a Corbie Nest (corbienest) workflow" in messages[0]["content"]):
        # the advisor: one toolless call that is shown the conversation. Keywords sit in the
        # transcript it is handed (the user's request is quoted in it).
        brief = messages[-1]["content"]
        if req.get("think"): yield chunk(model, thinking="weighing it up... ")
        if "EVICTMAIN" in brief: EVICTED.add("fake-coder:latest")   # loading this one took the main model's place
        if "THINKTAG" in brief:
            # a model whose thinking the server does not split off: it arrives inside the answer
            yield chunk(model, "<think>SECRET-REASONING about the needle</think>\n\nADVICE: strip me")
            yield chunk(model, done=True)
            return
        if "CUTADVICE" in brief:
            yield chunk(model, done=True, done_reason="length")   # still thinking when num_predict ran out
            return
        if "SLOWADVICE" in brief:
            for w in ["ADVICE: ", "take ", "it ", "slowly, ", "one ", "step ", "at ", "a ", "time."]:
                yield chunk(model, w); time.sleep(0.5)
            yield chunk(model, done=True)
            return
        if "SLOWCHECK" in brief and "# REVIEW the change" in brief: time.sleep(8)   # a workflow's reviewer that takes its time: a test presses Esc meanwhile
        yield chunk(model, advisor_text(brief))
        # a prompt of 30k tokens: were it taken for the conversation's, a 32k window would look 91% full
        yield chunk(model, done=True, prompt_tokens=30_000)
        return
    if messages[0]["role"] == "system" and "You are a sub-agent" in messages[0]["content"] and wt_ops(messages[1]["content"]):
        # a sub-agent whose task lists file operations ("WRITE path: text ;; EDIT path: old => new"): one call per
        # operation, in order, then a report of what each call said. Whether it may write is not the fake's business:
        # one in a copy (isolation=worktree, "You work in a copy") is offered write_file/edit_file, another is refused.
        ops = wt_ops(messages[1]["content"])
        results = [m["content"] for m in messages if m["role"] == "tool"]
        if len(results) >= len(ops):
            copy = "in a copy" if "You work in a copy" in messages[0]["content"] else "read-only"
            yield chunk(model, "REPORT (%s): " % copy + " | ".join((r.strip().splitlines() or [""])[0][:120] for r in results))
        else:
            kind, path, arg = ops[len(results)]
            if kind == "WRITE": call = {"name": "write_file", "arguments": {"path": path, "content": arg + "\n"}}
            else:
                old, _, new = arg.partition(" => ")
                call = {"name": "edit_file", "arguments": {"path": path, "old_string": old, "new_string": new}}
            yield chunk(model, tool_calls=[{"function": call}])
        yield chunk(model, done=True)
        return
    if messages[0]["role"] == "system" and "You are a sub-agent" in messages[0]["content"]:
        # sub-agent: one grep round, then a report — or, for a SLEEP task, one slow command,
        # so a test can type a message while the sub-agent is in the middle of a round
        if "PAUSE" in messages[1]["content"]:   # a sub-agent of a /effort parallel batch: its report names its task ("PAUSE alpha: ..." -> "REPORT PAUSE alpha")
            if last["role"] == "tool":
                yield chunk(model, "REPORT " + messages[1]["content"].split(":")[0][:40])
                yield chunk(model, done=True)
                return
            yield chunk(model, tool_calls=[{"function": {"name": "grep", "arguments": {"pattern": "needle", "path": "."}}}])
            yield chunk(model, done=True)
            return
        if "SLEEP" in messages[1]["content"] and last["role"] != "tool":
            yield chunk(model, tool_calls=[{"function": {"name": "bash", "arguments": {"command": "sleep 2; echo sub-slept"}}}])
            yield chunk(model, done=True)
            return
        if last["role"] == "tool":
            yield chunk(model, "REPORT: found it in " + last["content"].strip().splitlines()[0][:40])
            yield chunk(model, done=True)
            return
        yield chunk(model, tool_calls=[{"function": {"name": "grep", "arguments": {"pattern": "needle", "path": "."}}}])
        yield chunk(model, done=True)
        return
    m_wt = re.search(r"TOOL_WTASK(S2|CLASH)?\b", text)
    if m_wt:
        # task calls with isolation=worktree: sub-agents that write, each in a copy of the project (a git worktree).
        # TOOL_WTASK <ops>: one task whose prompt is the operations in the message (see wt_ops); NOISO: no isolation
        # argument, ISO=x: that value instead, AGENT=name: a sub-agent file. TOOL_WTASKS2: two tasks on different
        # files (wt_b.txt, wt_c.txt). TOOL_WTASKCLASH: two tasks that change the same line of clash.txt differently.
        if last["role"] == "tool":
            res = [m["content"] for m in messages[messages.index(user_msgs[-1]):] if m["role"] == "tool"]
            yield chunk(model, "Wtask results: " + " || ".join(r.strip().replace("\n", " ") for r in res))
        else:
            if m_wt.group(1) == "S2": prompts = [("writer b", "WRITE wt_b.txt: from task b"), ("writer c", "WRITE wt_c.txt: from task c")]
            elif m_wt.group(1) == "CLASH": prompts = [("clash a", "EDIT clash.txt: line one => line ONE-A"), ("clash b", "EDIT clash.txt: line one => line ONE-B")]
            else:
                k = min([i for i in (text.find("WRITE "), text.find("EDIT ")) if i >= 0] or [len(text)])
                prompts = [("writer", text[k:].strip())]
            iso = re.search(r"\bISO=(\S*)", text)
            agent = re.search(r"\bAGENT=(\S+)", text)
            calls = []
            for desc, prompt in prompts:
                args = {"description": desc, "prompt": prompt}
                if iso: args["isolation"] = iso.group(1)
                elif "NOISO" not in text: args["isolation"] = "worktree"
                if agent: args["agent"] = agent.group(1)
                calls.append({"function": {"name": "task", "arguments": args}})
            yield chunk(model, tool_calls=calls)
        yield chunk(model, done=True)
        return
    if "ADVISOR_PACED" in text:
        # a long job: the agent asks the advisor again every second, six times, whatever it is told
        results = [m for m in messages if m["role"] == "tool"]
        if len(results) >= 6: yield chunk(model, "Done pacing.")
        else:
            if results: time.sleep(1.0)
            yield chunk(model, tool_calls=[{"function": {"name": "advisor", "arguments": {"question": "and now?"}}}])
        yield chunk(model, done=True)
        return
    if last["role"] == "tool" and "ADVISOR_LOOP" in text and not last["content"].startswith("error: the advisor has been consulted"):
        # a model that cannot stop asking: the client has to be the one to say "enough"
        yield chunk(model, tool_calls=[{"function": {"name": "advisor", "arguments": {"question": "and now?"}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_FAILS" in text:
        # a command that fails every time: the agent goes on trying — until the advisor has been heard, or five tries
        results = [m["content"] for m in messages if m["role"] == "tool"]
        if any("ADVICE" in r for r in results) or len(results) >= 5:
            yield chunk(model, "Gave up after %d tries." % len([r for r in results if "exit code" in r]))
        else:
            yield chunk(model, tool_calls=[{"function": {"name": "bash", "arguments": {"command": "echo nope-%d; exit 3" % len(results)}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_LOOK" in text:   # read_file, grep, list_dir, then an answer (the file is look.txt in the working directory)
        n = len([m for m in messages if m["role"] == "tool"])
        if n == 0: yield chunk(model, tool_calls=[{"function": {"name": "read_file", "arguments": {"path": "look.txt"}}}])
        elif n == 1: yield chunk(model, tool_calls=[{"function": {"name": "grep", "arguments": {"pattern": "needle-in-file", "path": "look.txt"}}}])
        elif n == 2: yield chunk(model, tool_calls=[{"function": {"name": "list_dir", "arguments": {"path": "."}}}])
        else: yield chunk(model, "Looked.")
        yield chunk(model, done=True)
        return
    if "TOOL_EDIT" in text:   # edit_file on look.txt (see the show_edit test), then an answer
        if last["role"] == "tool": yield chunk(model, "Edited.")
        else: yield chunk(model, tool_calls=[{"function": {"name": "edit_file", "arguments": {"path": "look.txt", "old_string": "first line", "new_string": "second-marker line"}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_READS" in text:
        # a request that only looks: four tool calls, no file written
        results = [m for m in messages if m["role"] == "tool"]
        if len(results) >= 4 or any(m.get("tool_name") == "advisor" for m in results): yield chunk(model, "Looked at it %d times." % len(results))
        else: yield chunk(model, tool_calls=[{"function": {"name": "list_dir", "arguments": {"path": "."}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_TASKX" in text:   # task calls that name skills (SKILLS=a,b) and/or an agent (AGENT=name); TWICE: two of them in one reply, for a batch
        if last["role"] == "tool": yield chunk(model, "Skill task said: " + last["content"].strip()[:200].replace("\n", " "))
        else:
            ms, ma = re.search(r"SKILLS=(\S+)", text), re.search(r"AGENT=(\S+)", text)
            calls = []
            for k in range(2 if "TWICE" in text else 1):
                args = {"description": "skilled%d" % (k + 1), "prompt": "PAUSE sk%d: find the needle" % (k + 1)}
                if ms: args["skills"] = ms.group(1)
                if ma: args["agent"] = ma.group(1)
                calls.append({"function": {"name": "task", "arguments": args}})
            yield chunk(model, tool_calls=calls)
        yield chunk(model, done=True)
        return
    mn = re.search(r"TOOL_TASKS(\d+)", text)
    if mn:   # TOOL_TASKS6: that many task calls in one reply ("PAUSE t1: ..." to "PAUSE t6: ..."), for the number of sub-agents that run at once (/_inflight)
        if last["role"] == "tool": yield chunk(model, "All %s reports are in." % mn.group(1))
        else:
            yield chunk(model, tool_calls=[{"function": {"name": "task", "arguments": {"description": "t%d" % k, "prompt": "PAUSE t%d: find the needle" % k}}}
                                           for k in range(1, int(mn.group(1)) + 1)])
        yield chunk(model, done=True)
        return
    if "TOOL_TASKS" in text:   # two task calls in one reply: /effort parallel on runs them at the same time
        if last["role"] == "tool": yield chunk(model, "Both reports are in.")
        else:
            yield chunk(model, tool_calls=[
                {"function": {"name": "task", "arguments": {"description": "alpha", "prompt": "PAUSE alpha: find the needle"}}},
                {"function": {"name": "task", "arguments": {"description": "beta", "prompt": "PAUSE beta: find the needle"}}}])
        yield chunk(model, done=True)
        return
    if last["role"] == "tool":
        # after a tool result: summarise it
        yield chunk(model, "Tool said: ")
        yield chunk(model, last["content"].strip().splitlines()[0][:60])
        yield chunk(model, done=True)
        return
    if "EMPTY_ONCE" in text or "EMPTY_ALWAYS" in text:
        # tokens generated, but the server delivers neither text nor a tool call (Ollama's
        # parser dropping a malformed call looks like this). EMPTY_ONCE answers on the retry.
        seen = sum(1 for r in REQUEST_LOG
                   if any("EMPTY_" in (m.get("content") or "") for m in r.get("messages", []) if m["role"] == "user"))
        if "EMPTY_ALWAYS" in text or seen == 1:
            yield chunk(model, done=True)
            return
        yield chunk(model, "Echo: " + text.split("\n")[0])
        yield chunk(model, done=True)
        return
    if "TOOL_ADVISOR_NOQ" in text:
        yield chunk(model, tool_calls=[{"function": {"name": "advisor", "arguments": {}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_ADVISOR" in text:
        yield chunk(model, tool_calls=[{"function": {"name": "advisor", "arguments": {"question": "Why does the needle test fail, and where should I look first?"}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_SHELL" in text:   # a bash call of the rest of the message (the sandbox checks)
        cmd = text.split("TOOL_SHELL", 1)[1].strip().split("\n")[0]
        yield chunk(model, tool_calls=[{"function": {"name": "bash", "arguments": {"command": cmd}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_AGENT_CC" in text:   # the Claude Code file cc.md (Read, Grep; model: sonnet)
        yield chunk(model, tool_calls=[{"function": {"name": "task", "arguments": {"description": "cc review", "agent": "cc", "prompt": "Look at made.txt."}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_AGENT_NOSUCH" in text:   # an agent that is not defined
        yield chunk(model, tool_calls=[{"function": {"name": "task", "arguments": {"description": "nobody", "agent": "nosuch", "prompt": "Anything."}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_AGENT" in text:   # task with agent=reviewer (a sub-agent file of the test project)
        yield chunk(model, tool_calls=[{"function": {"name": "task", "arguments": {"description": "review the file", "agent": "reviewer", "prompt": "Review made.txt for bugs."}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_TASK_SLEEP" in text:
        yield chunk(model, tool_calls=[{"function": {"name": "task", "arguments": {"description": "slow research", "prompt": "SLEEP, then report."}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_TASK" in text:
        yield chunk(model, tool_calls=[{"function": {"name": "task", "arguments": {"description": "find the needle", "prompt": "Search for needle and report where it is."}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_SEARCH" in text:
        q = text.split("TOOL_SEARCH", 1)[1].strip() or "keycloak admin rest api"
        yield chunk(model, tool_calls=[{"function": {"name": "web_search", "arguments": {"query": q, "max_results": 3}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_FETCH" in text:
        # the test puts the URL of its own little docs server in the prompt
        m = re.search(r"https?://\S+", text)
        yield chunk(model, tool_calls=[{"function": {"name": "web_fetch", "arguments": {"url": m.group(0) if m else "no-url"}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_BIG" in text:
        # a tool round with a big result (300 numbered lines), for the elision test
        yield chunk(model, tool_calls=[{"function": {"name": "bash", "arguments": {"command": "seq -f 'line-%04g' 1 300"}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_MANY" in text:   # a result of several lines: folded in the transcript
        yield chunk(model, tool_calls=[{"function": {"name": "bash", "arguments": {"command": "printf 'fold-line-%s\\n' 1 2 3 4 5"}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_SCORE" in text:   # a /goal candidate: writes the score file, then reports
        if last["role"] == "tool":
            yield chunk(model, "Tool said: " + str(last["content"]).strip().splitlines()[0][:60])
        else:
            yield chunk(model, tool_calls=[{"function": {"name": "write_file", "arguments": {"path": "score", "content": "5\n"}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_EMBED" in text:
        yield chunk(model, tool_calls=[
            {"function": {"name": "code_search", "arguments": {"query": "user login authentication"}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_INDEX" in text:
        yield chunk(model, tool_calls=[
            {"function": {"name": "code_search", "arguments": {"query": "prompt cache thinking"}}},
            {"function": {"name": "code_symbol", "arguments": {"name": "guardThinkingCache"}}},
            {"function": {"name": "code_outline", "arguments": {"path": "core.c"}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_BASH" in text:
        yield chunk(model, "Running it.")
        yield chunk(model, tool_calls=[{"function": {"name": "bash", "arguments": {"command": "echo hello-from-tool"}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_SLEEP2" in text:
        # two calls in one round, the first slow: a message can arrive before the second starts
        yield chunk(model, tool_calls=[{"function": {"name": "bash", "arguments": {"command": "sleep 2; echo slept-one"}}},
                                       {"function": {"name": "bash", "arguments": {"command": "echo second-tool"}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_SLEEP" in text:
        # a slow tool: lets tests type while a command runs
        yield chunk(model, tool_calls=[{"function": {"name": "bash", "arguments": {"command": "sleep 1.5; echo slept"}}}])
        yield chunk(model, done=True)
        return
    if "create an AGENTS.md file" in text:
        # /init: pretend to have explored, then write the file
        yield chunk(model, tool_calls=[{"function": {"name": "write_file", "arguments": {"path": "AGENTS.md", "content": "# Project\nBuild with make.\n"}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_WRITE_CODE" in text:   # a file whose extension names its language: the preview shows the code coloured
        yield chunk(model, tool_calls=[{"function": {"name": "write_file", "arguments": {"path": "hello.py", "content": "def greet(name):  # say hi\n    return 'hi ' + name\n"}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_MCP_FAIL" in text:   # the MCP test server's shout tool, which answers isError
        yield chunk(model, tool_calls=[{"function": {"name": "mcp__fake__shout", "arguments": {}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_MCP" in text:   # a call of the MCP test server's echo tool (tests/fake_mcp.py)
        yield chunk(model, tool_calls=[{"function": {"name": "mcp__fake__echo", "arguments": {"message": "from-model"}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_BG" in text:   # a background command, which has to end with corbienest (sleep 317 is the marker)
        yield chunk(model, tool_calls=[{"function": {"name": "bash", "arguments": {"command": "sleep 317", "run_in_background": True}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_TODO" in text:   # a task list: one task done, one in progress, one to do
        yield chunk(model, tool_calls=[{"function": {"name": "todo_write", "arguments": {"todos": [
            {"content": "read the code", "status": "completed"}, {"content": "make the change", "status": "in_progress"},
            {"content": "run the tests", "status": "pending"}]}}}])
        yield chunk(model, done=True)
        return
    if "You are QA for a change" in text:   # a workflow's QA worker: QAFAIL makes its first run fail
        yield chunk(model, "Ran the build and the tests.\n" + ("VERDICT: FAIL the empty input crashes" if "QAFAIL" in text and "This is run" not in text else "VERDICT: PASS"))
        yield chunk(model, done=True)
        return
    if "Write the tests for the change" in text:
        yield chunk(model, "Wrote the tests.")
        yield chunk(model, done=True)
        return
    if "A check of the workflow" in text:   # a fix: it writes a file, so QA has to run again
        who = re.search(r"check of the workflow — (\S+) —", text)
        yield chunk(model, tool_calls=[{"function": {"name": "write_file", "arguments": {"path": "made.txt", "content": "fixed by fake for " + (who.group(1) if who else "a check") + "\n"}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_WRITE" in text:
        yield chunk(model, tool_calls=[{"function": {"name": "write_file", "arguments": {"path": "made.txt", "content": "made by fake\n"}}}])
        yield chunk(model, done=True)
        return
    if "TOOL_XML" in text:
        # leaked native syntax; corbienest must recover it
        yield chunk(model, "<tool_call>\n<function=list_dir>\n<parameter=path>\n.\n</parameter>\n</function>\n</tool_call>")
        yield chunk(model, done=True)
        return
    if "OPTIONS_REPLY" in text:   # two implementation options; the second is recommended
        yield chunk(model, "Two ways to do it.\n```options\n- Lock file — simple, but a crash leaves it behind\n- [recommended] Advisory lock — survives a crash, needs flock\n```")
        yield chunk(model, done=True)
        return
    if "CODE_REPLY" in text:   # a reply with a code block: its language is named on the fence
        yield chunk(model, "Here is the code:\n```python\ndef greet(name):  # say hi\n    return 'hi ' + name\n```\nDone.")
        yield chunk(model, done=True)
        return
    if "SLOW" in text:
        for w in ["one ", "two ", "three ", "four ", "five ", "six ", "seven ", "eight "]:
            yield chunk(model, w); time.sleep(0.4)
        yield chunk(model, done=True)
        return
    if "ERROR" in text:
        yield "ERR"
        return
    if "HALF_CTX" in text:
        # report a prompt using ~60% of the default 32k window: triggers tool-result elision, not compaction
        yield chunk(model, "Echo: " + text.split("\n")[0])
        yield chunk(model, done=True, prompt_tokens=20_000)
        return
    if "HUGE_TOOL" in text:
        # a tool round that also reports a (nearly) full context window: auto-compact fires
        # in the middle of the turn, between the tool result and the next model call
        yield chunk(model, tool_calls=[{"function": {"name": "bash", "arguments": {"command": "echo hello-from-tool"}}}])
        yield chunk(model, done=True, prompt_tokens=999_999)
        return
    if "HUGE_CTX" in text:
        # report a prompt that (nearly) fills the context window: triggers auto-compact
        yield chunk(model, "Echo: HUGE_CTX")
        yield chunk(model, done=True, prompt_tokens=999_999)
        return
    if req.get("think"):
        yield chunk(model, thinking="pondering... ")
    yield chunk(model, "Echo: ")
    yield chunk(model, text.split("\n")[0])
    if "**" in text: yield chunk(model, " **bold**")
    yield chunk(model, done=True)

class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass
    def _json(self, code, obj):
        b = json.dumps(obj).encode()
        try:
            self.send_response(code); self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(b))); self.end_headers(); self.wfile.write(b)
        except (BrokenPipeError, ConnectionResetError):
            pass   # the client gave up waiting (Esc, a queued message)
    def _provider(self):
        path = self.path.replace("/nogzip", "", 1)   # /nogzip/ is a host that refuses gzipped bodies: the same API otherwise
        m = (re.match(r"^/(xai|openai|anthropic|kimi)/v1(/.*)$", path) or re.match(r"^/(deepseek)(/chat/completions)$", path)
             or re.match(r"^/(google)/v1beta/openai(/.*)$", path))
        return (m.group(1), m.group(2)) if m else (None, None)
    def _provider_auth(self, prov):
        """None if the request may go on, else the error already sent"""
        if prov == "anthropic":
            if self.headers.get("x-api-key") != PROVIDER_KEY:
                return self._json(401, {"type": "error", "error": {"type": "authentication_error", "message": "invalid x-api-key"}}) or "sent"
            if self.headers.get("anthropic-version") != "2023-06-01":
                return self._json(400, {"type": "error", "error": {"type": "invalid_request_error", "message": "anthropic-version header is required"}}) or "sent"
        elif self.headers.get("Authorization") != "Bearer " + PROVIDER_KEY:
            # what the real ones answer: xAI a 400, OpenAI a 401 that quotes a masked piece of the key
            if prov == "xai": return self._json(400, {"code": "Client specified an invalid argument", "error": "Incorrect API key provided. You can obtain an API key from https://console.x.ai."}) or "sent"
            k = self.headers.get("Authorization", "")[7:]
            return self._json(401, {"error": {"message": f"Incorrect API key provided: {k[:3]}********{k[-4:]}. You can find your API key at https://platform.openai.com/account/api-keys.",
                                              "type": "invalid_request_error", "code": "invalid_api_key"}}) or "sent"
        return None
    def _provider_get(self, prov, rest):
        if self._provider_auth(prov): return
        if rest.split("?")[0] == "/models":   # the list: what /advisor's suggestions are made of
            return self._json(200, {"data": [dict({"id": ("models/" + k) if prov == "google" else k, "object": "model"}, **({"display_name": k.replace("-", " ").title()} if prov == "anthropic" else {}))
                                             for k in PROVIDER_MODELS[prov]], "has_more": False})
        mid = rest[len("/models/"):] if rest.startswith("/models/") else None
        entry = PROVIDER_MODELS[prov].get(mid) if mid else None
        if entry is None:
            if prov == "anthropic": return self._json(404, {"type": "error", "error": {"type": "not_found_error", "message": f"model: {mid}"}})
            if prov == "xai": return self._json(404, {"code": "Some resource has not been found", "error": f"The model {mid} does not exist or your team does not have access to it."})
            return self._json(404, {"error": {"message": f"The model '{mid}' does not exist", "type": "invalid_request_error", "code": "model_not_found"}})
        return self._json(200, dict({"id": mid, "object": "model", "type": "model", "owned_by": prov}, **entry))
    def _provider_post(self, prov, rest, req):
        hdrs = {k.lower(): v for k, v in self.headers.items() if k.lower() not in ("authorization", "x-api-key")}
        PROVIDER_LOG.append({"provider": prov, "path": self.path, "headers": hdrs, "body": req})
        if self._provider_auth(prov): return
        model = req.get("model", "")
        if rest == "/embeddings":
            if prov == "anthropic": return self._json(404, {"type": "error", "error": {"type": "not_found_error", "message": "Not found"}})
            inputs = req.get("input") or []
            if isinstance(inputs, str): inputs = [inputs]
            data = [{"object": "embedding", "index": i, "embedding": _fake_embed_vec(str(t))} for i, t in enumerate(inputs)]
            return self._json(200, {"object": "list", "model": model, "data": data})
        if model not in PROVIDER_MODELS[prov]:
            return self._json(404, {"error": {"message": f"The model '{model}' does not exist"}})
        if prov == "anthropic":
            if rest != "/messages": return self._json(404, {"type": "error", "error": {"type": "not_found_error", "message": "Not found"}})
            return self._messages(model, req)
        if prov == "google" and self._google_tier(req): return
        if req.get("stream") is True: return self._cc_stream(prov, model, req)   # the model doing the work: a streamed turn
        if "tools" in req: return self._cc_turn(prov, model, req)   # a worker's turn (the tool calls of /goal)
        if rest != "/chat/completions": return self._json(404, {"error": {"message": "Unknown request URL"}})
        if prov == "openai" and "max_tokens" in req:
            return self._json(400, {"error": {"message": "Unsupported parameter: 'max_tokens' is not supported with this model. Use 'max_completion_tokens' instead."}})
        eff = req.get("reasoning_effort")
        if eff is not None and eff not in EFFORTS[prov]:
            return self._json(400, {"error": {"message": f"Unsupported value: '{eff}' is not supported with the '{model}' model."}})
        brief = req["messages"][-1]["content"]
        if "SLOWADVICE" in brief: time.sleep(3)
        msg, why = {"role": "assistant", "content": advisor_text(brief)}, "stop"
        if "CUTADVICE" in brief: msg["content"], why = "", "length"
        if "REFUSEADVICE" in brief: msg["content"], msg["refusal"] = None, "I can't help with that."
        return self._json(200, {"id": "chatcmpl-fake", "object": "chat.completion", "model": model,
                                "choices": [{"index": 0, "message": msg, "finish_reason": why}],
                                "usage": dict({"prompt_tokens": 2000, "completion_tokens": 150, "total_tokens": 2150},
                                              **({"prompt_tokens_details": {"cached_tokens": 1500}} if "CACHE" in brief else {}))})
    def _google_tier(self, req):
        """Gemini's service_tier (flex | priority | standard): an unknown value is a 400. In the last user message FLEX400 is a model
        that is not on the Flex list (a 400 that names the field), FLEX503 a Flex queue that sheds the first two calls of that
        message (a 503), FLEX503ALL one that sheds every call. Returns True when the error is sent."""
        tier = req.get("service_tier")
        if tier is None: return False
        if tier not in ("flex", "priority", "standard", "default"):
            return self._json(400, {"error": {"message": f"Invalid value: service_tier '{tier}'", "status": "INVALID_ARGUMENT"}}) or True
        msgs = req.get("messages") or []
        typed = next((m.get("content") for m in reversed(msgs) if m.get("role") == "user" and isinstance(m.get("content"), str)), "")
        if tier == "flex" and "FLEX400" in typed:
            return self._json(400, {"error": {"message": "service_tier flex is not supported for this model", "status": "INVALID_ARGUMENT"}}) or True
        if tier == "flex" and ("FLEX503" in typed):
            FLEX_SEEN[typed] = FLEX_SEEN.get(typed, 0) + 1
            if "FLEX503ALL" in typed or FLEX_SEEN[typed] <= 2:
                return self._json(503, {"error": {"code": 503, "message": "Flex capacity is not available now.", "status": "UNAVAILABLE"}}) or True
        return False
    def _cc_turn(self, prov, model, req):
        """A worker's Chat Completions turn: TOOL_SCORE writes the score file (the score is the model's own, see SCORES), then reports."""
        msgs = req.get("messages") or []
        last = msgs[-1] if msgs else {}
        text = "\n".join(m["content"] for m in msgs if m.get("role") in ("user", "system") and isinstance(m.get("content"), str))
        if last.get("role") == "tool":
            first = str(last.get("content") or "").strip().splitlines()[:1]
            msg, why = {"role": "assistant", "content": "Tool said: " + (first[0][:60] if first else "")}, "stop"
        elif "TOOL_SCORE" in text:
            score = next((v for k, v in SCORES.items() if k in model), 5)
            msg = {"role": "assistant", "content": "", "tool_calls": [{"id": "call_score_1", "type": "function",
                   "function": {"name": "write_file", "arguments": json.dumps({"path": "score", "content": f"{score}\n"})}}]}
            why = "tool_calls"
        else:
            msg, why = {"role": "assistant", "content": "Done."}, "stop"
        return self._json(200, {"id": "chatcmpl-fake", "object": "chat.completion", "model": model, "choices": [{"index": 0, "message": msg, "finish_reason": why}],
                                "usage": {"prompt_tokens": 120, "completion_tokens": 12, "total_tokens": 132}})
    def _sse_data(self, chunks):
        """Chat Completions' event stream: "data: {chunk}" lines and a [DONE]; no event names."""
        try:
            self.send_response(200); self.send_header("Content-Type", "text/event-stream")
            self.send_header("Transfer-Encoding", "chunked"); self.end_headers()
            for c in chunks:
                b = (f"data: {json.dumps(c)}\n\n" if c != "[DONE]" else "data: [DONE]\n\n").encode()
                self.wfile.write(b"%x\r\n" % len(b) + b + b"\r\n"); self.wfile.flush()
            self.wfile.write(b"0\r\n\r\n"); self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            pass
    def _cc_stream(self, prov, model, req):
        """A streamed Chat Completions turn of the model doing the work, scripted by the same keywords as the Messages one.
        google behaves as Gemini does: every call at index 0, a thought signature on the first call that must come back (it
        is refused without), the name on a tool result, no reply cap, errors as an array over several lines."""
        bad = lambda m: self._json(400, {"error": {"message": m, "type": "invalid_request_error"}})
        gem = prov == "google"
        msgs = req.get("messages") or []
        if prov == "openai" and "max_tokens" in req: return bad("Unsupported parameter: 'max_tokens' is not supported with this model. Use 'max_completion_tokens' instead.")
        if gem and ("max_tokens" in req or "max_completion_tokens" in req): return bad("max tokens are not taken here")
        eff = req.get("reasoning_effort")
        if eff is not None and eff not in EFFORTS[prov]: return bad(f"Unsupported value: '{eff}' is not supported with the '{model}' model.")
        last_user = max([i for i, m in enumerate(msgs) if m.get("role") == "user"] or [0])
        if gem:
            for i, m in enumerate(msgs):
                calls = m.get("tool_calls") or []
                if m.get("role") == "assistant" and calls and i > last_user:   # the current turn: the first call of each step carries its signature
                    sig = (((calls[0].get("extra_content") or {}).get("google") or {}).get("thought_signature"))
                    if sig not in GEMINI_SIGS and sig != GEMINI_SKIP:
                        return self._json(400, [{"error": {"code": 400, "message": f"Function call `{calls[0]['function']['name']}` in the {i}. content block is missing a `thought_signature`.", "status": "INVALID_ARGUMENT"}}])
                if m.get("role") == "tool" and not m.get("name"):
                    return self._json(400, [{"error": {"code": 400, "message": "tool message without a function name", "status": "INVALID_ARGUMENT"}}])
        text = "\n".join(m["content"] for m in msgs if isinstance(m.get("content"), str))
        typed = msgs[last_user].get("content") if msgs and isinstance(msgs[last_user].get("content"), str) else ""
        if "GEMBAD" in typed:   # an error body that is no event stream: pretty-printed, as Gemini's
            b = json.dumps([{"error": {"code": 400, "message": "the fake says no", "status": "INVALID_ARGUMENT"}}], indent=2).encode()
            self.send_response(400); self.send_header("Content-Type", "application/json"); self.send_header("Content-Length", str(len(b))); self.end_headers(); self.wfile.write(b)
            return
        if "SLOW" in typed: time.sleep(3)
        calls, say = [], None
        if msgs and msgs[-1].get("role") == "tool":
            first = str(msgs[-1].get("content") or "").strip().splitlines()[:1]
            say = "Tool said: " + (first[0][:60] if first else "")
        elif "TOOL_PAR" in typed:
            say = "Two at once."
            calls = [("bash", {"command": "echo first-call"}), ("bash", {"command": "echo second-call"})]
        elif "TOOL_BASH" in typed:
            say = "Running it."
            calls = [("bash", {"command": "echo hello-from-tool"})]
        elif "persistent memory file" in text:
            say = "NO_CHANGE"
        else:
            say = "Echo: " + (typed.strip().splitlines()[0] if typed.strip() else "")
        chunks = [{"id": "chatcmpl-fake", "object": "chat.completion.chunk", "model": model, "choices": [{"index": 0, "delta": {"role": "assistant", "content": ""}}]}]
        if req.get("reasoning_effort") and not gem:
            chunks.append({"model": model, "choices": [{"index": 0, "delta": {"reasoning_content": "weighing it... "}}]})
        if say:
            half = max(1, len(say) // 2)
            for part in (say[:half], say[half:]):
                if part: chunks.append({"model": model, "choices": [{"index": 0, "delta": {"content": part}}]})
        for n, (name, args) in enumerate(calls):
            cid = f"fc_{len(PROVIDER_LOG)}_{n}" if gem else f"call_{n}"
            tc = {"index": 0 if gem else n, "id": cid, "type": "function", "function": {"name": name, "arguments": ""}}
            if gem and n == 0:
                sig = f"SIG-{len(GEMINI_SIGS) + 1}"; GEMINI_SIGS.add(sig)
                tc["extra_content"] = {"google": {"thought_signature": sig}}
            chunks.append({"model": model, "choices": [{"index": 0, "delta": {"tool_calls": [tc]}}]})
            body = json.dumps(args)
            for part in (body[:6], body[6:]):   # the arguments in pieces, as they stream
                chunks.append({"model": model, "choices": [{"index": 0, "delta": {"tool_calls": [{"index": 0 if gem else n, "function": {"arguments": part}}]}}]})
        chunks.append({"model": model, "choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls" if calls else "stop"}]})
        if (req.get("stream_options") or {}).get("include_usage"):
            usage = {"prompt_tokens": 120, "completion_tokens": 12, "total_tokens": 132}
            if "CACHE" in json.dumps(msgs): usage["prompt_tokens_details"] = {"cached_tokens": 100}
            chunks.append({"model": model, "choices": [], "usage": usage})
        chunks.append("[DONE]")
        return self._sse_data(chunks)
    def _messages(self, model, req):
        caps = PROVIDER_MODELS["anthropic"][model]["capabilities"]
        bad = lambda m: self._json(400, {"type": "error", "error": {"type": "invalid_request_error", "message": m}})
        if "fallbacks" in req and self.headers.get("anthropic-beta") != "server-side-fallback-2026-07-01": return bad("fallbacks: requires the beta header")
        if "fallbacks" in req and not model.startswith("claude-opus-5"): return bad("fallbacks: not available for this model")
        th = req.get("thinking", {}).get("type")
        if th and not caps["thinking"]["types"].get(th, {}).get("supported"): return bad(f"thinking.type: {th} is not supported on this model")
        if "output_config" in req and not caps["effort"]["supported"]: return bad("output_config.effort: not supported on this model")
        if not isinstance(req.get("max_tokens"), int): return bad("messages: malformed")
        msgs = req.get("messages") or []
        for i, m in enumerate(msgs):  # as the real API: every tool_use answered by a tool_result right after it
            uses = [b.get("id") for b in (m.get("content") if isinstance(m.get("content"), list) else []) if isinstance(b, dict) and b.get("type") == "tool_use"]
            nxt = msgs[i + 1].get("content") if i + 1 < len(msgs) else None
            have = [b.get("tool_use_id") for b in (nxt if isinstance(nxt, list) else []) if isinstance(b, dict) and b.get("type") == "tool_result"]
            missing = [u for u in uses if u not in have]
            if missing:
                return bad(f"messages.{i + 1}: `tool_use` ids were found without `tool_result` blocks immediately after: {', '.join(missing)}. "
                           "Each `tool_use` block must have a corresponding `tool_result` block in the next message.")
        typed = [t for t in (_typed(m) for m in msgs) if t is not None]
        if _stale_thinking(msgs) or (typed and "RESUME_BREAK" in typed[-1] and _has_thinking(msgs)):
            return bad("messages.1.content.0: Invalid `signature` in `thinking` block. The block is bound to a different conversation. "
                       "Remove the block, or set `thinking.block_binding.prefix_mismatch_behavior` to \"drop_block\".")
        if _sig_system_changed(msgs, _system_key(req)):
            return bad("messages.1.content.0: Invalid `signature` in `thinking` block. The block is bound to a different conversation. "
                       "Remove the block, or set `thinking.block_binding.prefix_mismatch_behavior` to \"drop_block\". "
                       "That setting requires the `thinking-binding-controls-2026-08-01` value in the `anthropic-beta` header. "
                       "The `system` prompt differs from the one this block was created with.")
        if _advisor_shape(req):
            brief = req["messages"][0]["content"]
            if "SLOWADVICE" in brief: time.sleep(3)
            usage = {"input_tokens": 1800, "cache_read_input_tokens": 200, "output_tokens": 120}
            if "REFUSEADVICE" in brief:
                return self._json(200, {"type": "message", "role": "assistant", "model": model, "content": [], "stop_reason": "refusal",
                                        "stop_details": {"type": "refusal", "category": "cyber", "explanation": "declined"}, "usage": usage})
            blocks = [{"type": "thinking", "thinking": "", "signature": "sig"}]
            if "CUTADVICE" not in brief: blocks.append({"type": "text", "text": advisor_text(brief)})
            return self._json(200, {"type": "message", "role": "assistant", "model": model, "content": blocks,
                                    "stop_reason": "max_tokens" if "CUTADVICE" in brief else "end_turn", "usage": usage})
        blocks, stop = _turn_blocks(req)
        if _pause_subagent(req) and req.get("stream") is not True:
            with INFLIGHT_LOCK:   # as the local sub-agents of a batch: slow enough that two calls are under way together (/_inflight counts them)
                INFLIGHT["now"] += 1; INFLIGHT["max"] = max(INFLIGHT["max"], INFLIGHT["now"])
            try: time.sleep(1.2)
            finally:
                with INFLIGHT_LOCK: INFLIGHT["now"] -= 1
        for b in blocks:   # the signature is bound to the system prompt of this request
            if b.get("type") == "thinking" and b.get("signature"): SIG_SYSTEM[b["signature"]] = _system_key(req)
        cu = _cache_usage(req)
        if any("THINK_LIVE" in (t or "") for t in typed):   # a real prompt size, so the client's context estimate will elide
            cu = dict(cu, input_tokens=max(1, len(json.dumps(req)) // 4))
        if req.get("stream") is True: return self._sse(_turn_events(model, blocks, stop, cu))
        return self._json(200, {"type": "message", "role": "assistant", "model": model, "content": blocks, "stop_reason": stop,
                                "usage": dict({"input_tokens": 100, "output_tokens": 20}, **cu)})
    def _sse(self, events):
        try:
            self.send_response(200); self.send_header("Content-Type", "text/event-stream")
            self.send_header("Transfer-Encoding", "chunked"); self.end_headers()
            for ev, data in events:
                b = f"event: {ev}\ndata: {json.dumps(data)}\n\n".encode()
                self.wfile.write(b"%x\r\n" % len(b) + b + b"\r\n"); self.wfile.flush()
            self.wfile.write(b"0\r\n\r\n"); self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            pass
    def do_GET(self):
        prov, rest = self._provider()
        if prov: return self._provider_get(prov, rest)
        if self.path == "/_provider_requests": return self._json(200, PROVIDER_LOG)
        if self.path == "/api/version": return self._json(200, {"version": "0.0.0-fake"})
        if self.path == "/api/tags": return self._json(200, {"models": MODELS})
        if self.path == "/_requests": return self._json(200, REQUEST_LOG)
        if self.path == "/_inflight":   # the most unstreamed chat calls that were under way at once, since last asked
            with INFLIGHT_LOCK: most, INFLIGHT["max"] = INFLIGHT["max"], 0
            return self._json(200, {"max": most})
        if self.path == "/api/ps":   # the loaded model: fake-slow is only half in GPU memory
            loaded = [{"name": "fake-coder:latest", "size": 8_000_000_000, "size_vram": 8_000_000_000},
                      {"name": "fake-slow:latest", "size": 8_000_000_000, "size_vram": 4_000_000_000}]
            return self._json(200, {"models": [m for m in loaded if m["name"] not in EVICTED]})
        self._json(404, {"error": "not found"})
    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(n) or b"{}"
        if self.headers.get("Content-Encoding", "").lower() == "gzip":
            if "/nogzip" in self.path:   # a server that cannot read a gzipped body says so (what the probe must see as a refusal)
                PROVIDER_LOG.append({"provider": self._provider()[0], "path": self.path, "headers": {k.lower(): v for k, v in self.headers.items()}, "body": None, "refused": True})
                return self._json(415, {"type": "error", "error": {"type": "invalid_request_error", "message": "Unsupported Content-Encoding: gzip"}})
            try: raw = gzip.decompress(raw)
            except OSError: return self._json(400, {"type": "error", "error": {"type": "invalid_request_error", "message": "The request body is not valid gzip"}})
        try: raw.decode("utf-8")
        except UnicodeDecodeError: return self._json(400, {"type": "error", "error": {"type": "invalid_request_error", "message": "The request body is not valid JSON: invalid unicode code point"}})
        req = json.loads(raw)
        model = req.get("model", "")
        prov, rest = self._provider()
        if prov: return self._provider_post(prov, rest, req)
        if self.path == "/api/embed":
            if model == "missing-embed": return self._json(404, {"error": f"model '{model}' not found"})
            inputs = req.get("input") or []
            if isinstance(inputs, str): inputs = [inputs]
            return self._json(200, {"model": model, "embeddings": [_fake_embed_vec(str(t)) for t in inputs]})
        if self.path == "/api/show":
            entry = next((m for m in MODELS if m["name"] == model), None) or CLOUD.get(model)
            if not entry: return self._json(404, {"error": f"model '{model}' not found"})
            info = {"model_info": {"general.architecture": "fake", "fake.context_length": 65536, "fake.embedding_length": 8},
                    "details": entry["details"], "capabilities": SHOW_CAPS.get(model, entry["capabilities"])}
            if model in SHOW_THINKING: info["thinking"] = SHOW_THINKING[model]
            if model == "fake-thinker:latest": info["parameters"] = "top_k 20\ndraft_num_predict 4\ntemperature 1"   # ships an MTP draft head
            return self._json(200, info)
        if self.path != "/api/chat": return self._json(404, {"error": "not found"})
        REQUEST_LOG.append(req)   # only chat requests: tests read the last one
        if model in CLOUD: return self._json(401, {"error": "Unauthorized"})   # relayed to ollama.com, which wants an account
        EVICTED.discard(model)   # a chat loads the model (again)
        entry = next((m for m in MODELS if m["name"] == model), None)
        if not entry:
            return self._json(404, {"error": f"model '{model}' not found"})
        # "think" is checked the way the real server (0.33) checks it: a closed set of values,
        # and anything but false is refused for a model that cannot think
        think = req.get("think")
        declared = [v for v in SHOW_THINKING.get(model, {}).get("values", []) if isinstance(v, str)]
        if isinstance(think, str) and think not in (declared or LEGACY_LEVELS):
            return self._json(400, {"error": f'invalid think value: "{think}" (must be "high", "medium", "low", "max", true, or false)'})
        if think and "thinking" not in SHOW_CAPS.get(model, entry["capabilities"]):
            return self._json(400, {"error": f'"{model}" does not support thinking'})
        msgs = req.get("messages", [])
        # Ollama trims an over-long prompt by dropping whole messages from the front, and its
        # qwen3.8 renderer then refuses a prompt the user's request has fallen out of. Play that
        # back for CTX_OVERFLOW once there are tool results, until the client has shrunk them.
        tool_msgs = [m for m in msgs if m["role"] == "tool"]
        if tool_msgs and any("CTX_OVERFLOW" in (m.get("content") or "") for m in msgs if m["role"] == "user") \
           and not any("elided to save context" in (m.get("content") or "") for m in tool_msgs):
            return self._json(500, {"error": "no user query found in messages"})
        gen = script(model, msgs, req)
        if req.get("stream") is False:
            # one answer in one piece (a worker of /orchestrate asks this way): the chunks, added up.
            # How many such calls are under way at once is counted: that is what the workers' threads are for.
            with INFLIGHT_LOCK:
                INFLIGHT["now"] += 1; INFLIGHT["max"] = max(INFLIGHT["max"], INFLIGHT["now"])
            try:
                whole = {"model": model, "message": {"role": "assistant", "content": ""}, "done": True}
                if any("PAUSE" in (m.get("content") or "") for m in msgs if m["role"] == "user"):
                    time.sleep(1.2)   # slow enough that two such calls are under way together (/_inflight counts them)
                for c in gen:
                    if c == "ERR": return self._json(500, {"error": "boom from fake"})
                    d = json.loads(c); m = d.get("message", {})
                    whole["message"]["content"] += m.get("content", "")
                    if m.get("tool_calls"): whole["message"].setdefault("tool_calls", []).extend(m["tool_calls"])
                    if d.get("done"): whole.update({k: v for k, v in d.items() if k != "message"})
                return self._json(200, whole)
            finally:
                with INFLIGHT_LOCK: INFLIGHT["now"] -= 1
        self.send_response(200); self.send_header("Content-Type", "application/x-ndjson")
        self.send_header("Transfer-Encoding", "chunked"); self.end_headers()
        try:
            for c in gen:
                if c == "ERR":
                    # simulate server error mid-stream (chunked body carrying an error object)
                    c = json.dumps({"error": "boom from fake"}) + "\n"
                b = c.encode(); self.wfile.write(b"%x\r\n" % len(b) + b + b"\r\n"); self.wfile.flush()
            self.wfile.write(b"0\r\n\r\n"); self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            pass   # client interrupted (Ctrl-C) — expected

def _fake_embed_vec(text):
    """Deterministic 4D concept vector for testing hybrid BM25 + dense vector retrieval."""
    t = text.lower()
    a = sum(1.0 for w in ("auth", "jwt", "bearer", "token", "oauth", "login", "verify") if w in t)
    b = sum(1.0 for w in ("cache", "prompt", "thinking", "signature", "prefix", "guard") if w in t)
    c = sum(1.0 for w in ("http", "curl", "socket", "retry", "timeout", "tls") if w in t)
    return [a, b, c, 0.1]

def serve(port, certfile=None, keyfile=None):
    srv = ThreadingHTTPServer(("127.0.0.1", port), H)   # several workers call at once
    srv.daemon_threads = True
    if certfile:   # the same server behind TLS: https:// for Ollama and for the hosted APIs
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); ctx.minimum_version = ssl.TLSVersion.TLSv1_2
        ctx.load_cert_chain(certfile, keyfile)
        srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
    srv.serve_forever()

if __name__ == "__main__":
    for name in sys.argv[2:]:
        MODELS.append({"name": name, "model": name, "size": 1, "digest": "x",
                       "details": {"parameter_size": "7B"}, "capabilities": ["completion", "tools"]})
    serve(int(sys.argv[1]) if len(sys.argv) > 1 else 11435)

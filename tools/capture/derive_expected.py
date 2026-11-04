#!/usr/bin/env python3
"""Derive canonical .expected files from fixture .json bodies.

Independent derivation of llmp-spec §6.1 written ONLY from the spec text
(llmp-spec §6.1 + json.md §1 dump rules) — deliberately NOT from the C++
source, so the corpus can judge the implementation, not echo it (fixtures
README: "goldens precede and judge code"). Cross-check: the C++
test_canonical_fixtures run must agree; disagreements are adjudicated against
the spec, never by regenerating this output from the implementation.

Interpretations mirrored from the spec's pinned decisions (json.md §2/§3 +
llmp-spec §6.1): parse-order keys, dump = compact JSON with escape table
{",\\,\\b\\f\\n\\r\\t, \\u00xx lowercase for other <0x20, \\u007f for DEL,
valid UTF-8 raw}, integral-valued number literals print as decimal ints,
pair form {"key":value} for trailing body fields, per-field 0x03 terminators
for tool_calls/tool_call_id, 0x04 message join, 0x05 completions suffix keys.

Usage: python3 tools/capture/derive_expected.py FILE.json [FILE2.json ...]
Writes FILE.expected next to each input (same stem).
"""

import json
import sys

VOLATILE = {
    "stream", "max_tokens", "max_completion_tokens", "n", "temperature",
    "top_p", "top_k", "min_p", "presence_penalty", "frequency_penalty",
    "seed", "stop", "user", "logit_bias", "logprobs", "top_logprobs",
}


def is_volatile(k):
    return k in VOLATILE or k.startswith("llmp_")


def esc(s):
    out = ['"']
    for ch in s:
        cp = ord(ch)
        if ch == '"':
            out.append('\\"')
        elif ch == "\\":
            out.append("\\\\")
        elif ch == "\b":
            out.append("\\b")
        elif ch == "\f":
            out.append("\\f")
        elif ch == "\n":
            out.append("\\n")
        elif ch == "\r":
            out.append("\\r")
        elif ch == "\t":
            out.append("\\t")
        elif cp < 0x20:
            out.append("\\u%04x" % cp)
        elif cp == 0x7F:
            out.append("\\u007f")
        else:
            out.append(ch)  # valid UTF-8 raw
    out.append('"')
    return "".join(out)


def dump(v):
    if v is None:
        return "null"
    if v is True:
        return "true"
    if v is False:
        return "false"
    if isinstance(v, str):
        return esc(v)
    if isinstance(v, int):
        return str(v)
    if isinstance(v, float):
        # Integral-valued literals are Ints per json.md §2 (fits int64); else
        # shortest-roundtrip decimal.
        if v.is_integer() and abs(v) < (1 << 63):
            return str(int(v))
        return repr(v)
    if isinstance(v, list):
        return "[" + ",".join(dump(e) for e in v) + "]"
    if isinstance(v, dict):
        return ("{" + ",".join(esc(k) + ":" + dump(x) for k, x in v.items())
                + "}")
    raise TypeError("unserializable %r" % type(v))


def text(v):
    return v if isinstance(v, str) else dump(v)  # "string as-is"


def canonical(body):
    if not isinstance(body, dict):
        return None
    if "messages" in body:  # chat form (§6.1)
        msgs = body["messages"]
        if not isinstance(msgs, list):
            return None
        out = []
        for m in msgs:
            if not isinstance(m, dict):
                m = {}
            s = text(m["role"]) if "role" in m else ""
            s += "\x00"
            s += text(m["content"]) if "content" in m else ""
            s += "\x01"
            if "name" in m:
                s += text(m["name"]) + "\x02"
            if "tool_calls" in m:
                s += dump(m["tool_calls"]) + "\x03"
            if "tool_call_id" in m:
                s += dump(m["tool_call_id"]) + "\x03"
            out.append(s)
        res = "\x04".join(out)
        for k, v in body.items():  # parse order; blacklist walk
            if k == "messages" or is_volatile(k):
                continue
            res += "{" + esc(k) + ":" + dump(v) + "}"
        return res
    if "prompt" in body:  # completions form (§6.1)
        p = body["prompt"]
        if isinstance(p, str):
            res = p
        elif isinstance(p, list):
            if all(isinstance(e, (int, float)) and not isinstance(e, bool)
                   for e in p):
                res = ",".join(
                    str(int(e)) if isinstance(e, int) or float(e).is_integer()
                    else repr(e) for e in p)
            else:
                res = "".join(text(e) for e in p)  # NO separator (pinned)
        elif isinstance(p, dict):
            res = text(p["prompt_string"]) if "prompt_string" in p else ""
            for k, v in p.items():
                if k == "prompt_string":
                    continue
                res += "{" + esc(k) + ":" + dump(v) + "}"
        else:
            return None
        for k, v in body.items():  # suffix keys in body order after 0x05
            if k in ("input_prefix", "input_suffix", "suffix"):
                res += "\x05" + text(v)
        for k, v in body.items():
            if k in ("prompt", "input_prefix", "input_suffix", "suffix") \
                    or is_volatile(k):
                continue
            res += "{" + esc(k) + ":" + dump(v) + "}"
        return res
    return None


def encode_expected(canon_bytes):
    # Fixtures README: one logical line; \\ for backslash, \xHH for byte HH;
    # single trailing newline. Escape all control bytes, DEL, and backslash.
    out = []
    for b in canon_bytes:
        c = chr(b)
        if b < 0x20 or b == 0x7F or b == 0x5C:
            out.append("\\x%02x" % b)
        else:
            out.append(c)
    return "".join(out) + "\n"


def main():
    for path in sys.argv[1:]:
        with open(path, "rb") as f:
            body = json.loads(f.read().decode("utf-8"))
        canon = canonical(body)
        if canon is None:
            print("%s: digest failure per §6.1 — no .expected" % path,
                  file=sys.stderr)
            return 1
        exp = path[:-5] + ".expected" if path.endswith(".json") \
            else path + ".expected"
        with open(exp, "w", encoding="utf-8") as f:
            f.write(encode_expected(canon.encode("utf-8")))
        print("wrote %s (%d canonical bytes)" % (exp, len(canon.encode())))
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""M5c real-topology conformance (repo copy; dev tool, stdlib only).

Run against scripts/topology-llama.sh (3 real llama-server + llmp). Checks
control plane, SSE relay, affinity binding, REAL KV-cache reuse via
timings.prompt_n (requires --metrics on all backends), spreading, non-stream,
and §6.1 volatile-key stability. With a --tune tier active it additionally pins the perf
pipeline against REAL llama timings (M6 extension — SKIPs at --tune=off). Findings so far: keep-alive races (fixed in
http §8 transparent reconnect) and TooManyConns health misclassification
(fixed proxy §7.3 symmetry).
"""
import json
import socket
import time
import sys

LLMP = ("127.0.0.1", 8108)
results = []


def check(name, ok, detail=""):
    results.append((name, ok, detail))
    print(f"{'PASS' if ok else 'FAIL'}  {name}" + (f"  [{detail}]" if detail else ""))


def post_stream(port, body, path="/v1/chat/completions", headers=None):
    s = socket.create_connection(("127.0.0.1", port), timeout=180)
    hs = {"Content-Type": "application/json", "Host": "127.0.0.1"}
    hs.update(headers or {})
    payload = json.dumps(body).encode()
    req = (f"POST {path} HTTP/1.1\r\n" + "".join(f"{k}: {v}\r\n" for k, v in hs.items()) +
           f"Content-Length: {len(payload)}\r\n\r\n").encode() + payload
    s.sendall(req)
    buf = b""
    while b"\r\n\r\n" not in buf:
        buf += s.recv(65536)
    head, rest = buf.split(b"\r\n\r\n", 1)
    status = int(head.split(b" ")[1])
    hdrs = {}
    for line in head.split(b"\r\n")[1:]:
        k, _, v = line.partition(b": ")
        hdrs[k.decode().lower()] = v.decode()
    body_text = rest.decode("utf8", "replace")
    if hdrs.get("transfer-encoding", "").lower() == "chunked":
        # decode chunks until [DONE] (chat) or terminator
        while b"\r\n0\r\n" not in rest and b"[DONE]" not in rest:
            c = s.recv(65536)
            if not c:
                break
            rest += c
        body_text = b"".join(_chunk_bodies(rest)).decode("utf8", "replace")
    s.close()
    return status, hdrs, body_text


def _chunk_bodies(raw):
    i = 0
    while i < len(raw):
        nl = raw.find(b"\r\n", i)
        if nl < 0:
            return
        try:
            n = int(raw[i:nl].split(b";")[0], 16)
        except ValueError:
            return
        if n == 0:
            return
        yield raw[nl + 2:nl + 2 + n]
        i = nl + 2 + n + 2


def get(path):
    s = socket.create_connection(LLMP, timeout=15)
    s.sendall(f"GET {path} HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n".encode())
    d = b""
    while True:
        c = s.recv(65536)
        if not c:
            break
        d += c
    s.close()
    head, _, body = d.partition(b"\r\n\r\n")
    return int(head.split(b" ")[1]), body.decode()


def chat(prompt, stream=True, extra=None):
    b = {"model": "qwen3-4b", "messages": [{"role": "user", "content": prompt}], "stream": stream,
         "max_tokens": 16}
    if extra:
        b.update(extra)
    return b


def timing_eval_ms(body_text):
    for line in body_text.splitlines():
        if line.startswith("data: ") and ("timings" in line or "timing_ms" in line):
            try:
                j = json.loads(line[6:])
                return j.get("timings", j.get("timing_ms", {}))
            except Exception:
                pass
    return {}


TS = time.strftime("%H%M%S")

# ---- 1. control plane ----
code, body = get("/stats")
st = json.loads(body)
check("GET /stats 200 + JSON", code == 200 and isinstance(st, dict))
backends = {b["name"]: b for b in st.get("backends", [])}
check("3 backends healthy", set(backends) == {"jaguar", "taddy-1", "taddy-2"} and
      all(b["healthy"] for b in backends.values()))
check("real slots parsed (2/1/1)", backends["jaguar"]["slots"] == 2 and
      backends["taddy-1"]["slots"] == 1 and backends["taddy-2"]["slots"] == 1,
      str({k: v["slots"] for k, v in backends.items()}))

code, body = get("/v1/models")
models = json.loads(body)
ids = sorted(m.get("id", "") for m in models.get("data", []))
# Single-model fleet: all three backends report the same alias (qwen3-4b), so
# the /v1/models union is exactly one id. v1 does NOT route by model (spec §1),
# so listing only the model the backends actually load is the honest config.
check("/v1/models has the served id", code == 200 and "qwen3-4b" in ids, ",".join(ids)[:120])

# ---- 2. streaming relay ----
code, hdrs, txt = post_stream(8108, chat(f"conformance stream probe {TS}"))
check("SSE relay 200 + [DONE]", code == 200 and "[DONE]" in txt)
be1 = hdrs.get("x-llmp-backend", "")
check("X-LLMP-Backend present", be1 in ("jaguar", "taddy-1", "taddy-2"), be1)

# ---- 3. affinity: same conversation -> same backend + real KV-cache speedup ----
# Build a >1024-byte prompt so multiple checkpoints exist, then follow up.
# TS goes at the FRONT: shared filler with a trailing-only TS let request 1 of
# a repeat run hit the previous run's cached prefix (~494/500 tokens) and
# silently measure reuse-of-reuse (conformance run 2 caught this).
long_ctx = (f"{TS} The quarterly report covers: " + ("alpha beta gamma delta " * 90))
code, h1, t1 = post_stream(8108, chat(long_ctx))
b1 = h1.get("x-llmp-backend")
tm1 = timing_eval_ms(t1)
time.sleep(0.5)
code, h2, t2 = post_stream(8108, chat(long_ctx + "\nAnd a follow-up question: summarize briefly."))
b2 = h2.get("x-llmp-backend")
tm2 = timing_eval_ms(t2)
check("follow-up bound to same backend", b1 == b2 and b1 != "", f"{b1} == {b2}")
# Real llama.cpp (with --metrics) reports timings.prompt_n = tokens ACTUALLY
# prefilled after KV cache reuse; wall prompt_ms includes continuation
# overhead and is NOT the honest signal (M5c run 1 learned this).
n1 = int(tm1.get("prompt_n", -1))
n2 = int(tm2.get("prompt_n", -1))
m1 = float(tm1.get("prompt_ms", -1)); m2 = float(tm2.get("prompt_ms", -1))
check("real KV reuse: follow-up prefills << first (prompt_n)",
      n1 > 0 and n2 >= 0 and n2 < 0.35 * n1,
      f"prefill {n1} -> {n2} tokens (ms {m1:.0f} -> {m2:.0f})")

# ---- 4. spreading: a CONCURRENT burst lands on >= 2 backends ----
# Sequential small requests legitimately all ride the fastest idle backend
# (speed-weighted scoring over an idle fleet — run 2 of the first version
# pinned that, not a bug). Spreading is only meaningful while slots are
# occupied: 4 concurrent streams vs jaguar's 2 slots + two 1-slot taddies.
import threading
seen = set()
seen_lock = threading.Lock()


def burst(i):
    code, h, t = post_stream(8108, chat(f"burst conversation {i} {TS} " + ("filler " * 60),
                                        extra={"max_tokens": 48}))
    with seen_lock:
        seen.add(h.get("x-llmp-backend") or ("MISSING:" + str(code)))


ths = [threading.Thread(target=burst, args=(i,)) for i in range(4)]
for t in ths:
    t.start()
for t in ths:
    t.join()
check("concurrent burst spreads (>=2 backends)", len(seen) >= 2, ",".join(sorted(seen)))

# ---- 5. non-stream passthrough ----
code, hdrs, txt = post_stream(8108, chat("non-stream conformance", stream=False))
ok = code == 200 and "choices" in txt
check("non-stream completion 200+choices", ok)

# ---- 6. volatiles don't break affinity ----
v1 = chat("volatile affinity check " + ("pad " * 200) + TS)
code, hv, tv = post_stream(8108, v1)
bv = hv.get("x-llmp-backend")
v1b = dict(v1, temperature=0.9, max_tokens=32)
code, hv2, tv2 = post_stream(8108, v1b)
check("§6.1 volatile change keeps binding", hv2.get("x-llmp-backend") == bv, f"{bv}")

# ---- 7. perf pipeline on REAL llama timings (M6 extension) ----
# SKIPs cleanly while the instance runs --tune=off (byte-identical build);
# with a tier active it pins that llmp's model consumes REAL llama.cpp
# timings correctly (the semantics the tune=load/cache tiers price on).
code, body = get("/stats")
st = json.loads(body)
if "perf" not in st:
    print("SKIP  perf tier — rerun llmp with --tune=observe|speed|load|cache "
          "to exercise these")
else:
    perf = st["perf"]
    be = perf.get("backends", {})
    check("perf: per-backend stats from real traffic", len(be) > 0, ",".join(be))
    bins = [b for v in be.values() for b in v.get("tps_by_k", [])]
    check("perf: tps_by_k populated (real predicted_per_second)",
          any(b.get("samples", 0) > 0 for b in bins))
    check("perf: prefill bins from real prompt_n/prompt_ms",
          any(v.get("prefill", {}).get("samples", 0) > 0 for v in be.values()))
    check("perf: real KV reuse visible in cache_hit ratio",
          any(v.get("cache_hit", {}).get("ratio", 0) > 0 for v in be.values()))
    check("perf: gen_tokens root stat present (M6d key, load tier input)",
          "gen_tokens" in perf)
    if st.get("backends"):
        names = {b["name"] for b in st["backends"]}
        check("perf: stats keyed by backend name",
              set(be) <= names, f"{sorted(set(be))} vs {sorted(names)}")

fails = [r for r in results if not r[1]]
print(f"\n{len(results) - len(fails)}/{len(results)} conformance checks passed")
sys.exit(1 if fails else 0)

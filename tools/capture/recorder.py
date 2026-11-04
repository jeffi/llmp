#!/usr/bin/env python3
"""OpenCode request-capture recorder (decision #19f, dev tool — stdlib only).

Points OpenCode at this server; it records every request body verbatim to
tests/fixtures/raw/NNN.json and answers with a canned OpenAI-compatible
completion so the conversation keeps flowing (multi-turn = growing prefixes,
which is exactly what the digest-chain fixtures need).

Run:   python3 tools/capture/recorder.py [--port 9998] [--out DIR]
Stop:  Ctrl-C. Captures survive Ctrl-C (each body is written on arrival).

Then:  tell the orchestrator — raw captures are anonymized and finalized into
tests/fixtures/canonical/ (NN_name.json + hand-derived NN.expected). NEVER
commit tests/fixtures/raw/ contents directly.
"""

import argparse
import json
import os
import re
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

counter_lock = threading.Lock()
counter = 0
out_dir = "tests/fixtures/raw"


def next_n():
    global counter
    with counter_lock:
        counter += 1
        return counter


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):  # quiet, one line per capture
        pass

    # ------------------------------------------------------------- helpers --
    def _send_json(self, obj, status=200):
        body = json.dumps(obj).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _record(self):
        length = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(length) if length else b""
        n = next_n()
        path = os.path.join(out_dir, "%03d.json" % n)
        with open(path, "wb") as f:
            f.write(raw)
        model, nmsg = "?", "?"
        try:
            j = json.loads(raw)
            model = j.get("model", "?")
            msgs = j.get("messages") or j.get("prompt")
            nmsg = len(msgs) if isinstance(msgs, list) else "prompt"
        except Exception:
            pass
        print("captured %s  model=%s  msgs=%s  %d bytes  (%s %s)"
              % (os.path.basename(path), model, nmsg, len(raw),
                 self.command, self.path), flush=True)
        return raw

    # ------------------------------------------------------------- routes --
    def do_GET(self):
        p = self.path.split("?")[0]
        if p in ("/v1/models", "/models"):
            self._send_json({"object": "list", "data": [{
                "id": "capture-model", "object": "model",
                "owned_by": "llmp-capture", "created": int(time.time())}]})
        elif p in ("/health", "/"):
            self._send_json({"status": "ok"})
        else:
            self._send_json({"error": {"message": "recorder: no route " + p}},
                            404)

    def do_POST(self):
        p = self.path.split("?")[0]
        if p not in ("/v1/chat/completions", "/chat/completions",
                     "/v1/completions", "/completions"):
            self._record()  # record anything unexpected anyway
            self._send_json({"error": {"message": "recorder: no route " + p}},
                            404)
            return
        raw = self._record()
        stream = False
        try:
            stream = bool(json.loads(raw).get("stream"))
        except Exception:
            pass
        if stream:
            self._sse_reply()
        else:
            self._plain_reply()

    # ------------------------------------------------------------ replies --
    TEXT = ("Captured. (This is a canned recorder reply for OpenCode "
            "fixture capture; no model is attached.)")

    def _plain_reply(self):
        self._send_json({
            "id": "chatcmpl-recorder", "object": "chat.completion",
            "created": int(time.time()), "model": "capture-model",
            "choices": [{"index": 0, "finish_reason": "stop",
                         "message": {"role": "assistant",
                                     "content": self.TEXT}}],
            "usage": {"prompt_tokens": 1, "completion_tokens": 16,
                      "total_tokens": 17}})

    def _sse_reply(self):
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.send_header("Connection", "close")
        self.end_headers()
        self.protocol_version = "HTTP/1.0"  # close-delimited stream
        try:
            self._sse_chunks()
        except (BrokenPipeError, ConnectionResetError):
            pass  # client hung up mid-stream: capture already on disk

    def _sse_chunks(self):

        def chunk(delta, finish=None):
            obj = {"id": "chatcmpl-recorder", "object":
                   "chat.completion.chunk", "created": int(time.time()),
                   "model": "capture-model",
                   "choices": [{"index": 0, "delta": delta,
                                "finish_reason": finish}]}
            self.wfile.write(b"data: " + json.dumps(obj).encode() + b"\n\n")
            self.wfile.flush()

        words = re.findall(r"\S+\s*", self.TEXT)
        chunk({"role": "assistant", "content": ""})
        for w in words:
            chunk({"content": w})
            time.sleep(0.01)
        chunk({}, finish="stop")
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()


def main():
    global out_dir
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=9998)
    ap.add_argument("--out", default="tests/fixtures/raw")
    a = ap.parse_args()
    out_dir = a.out
    os.makedirs(out_dir, exist_ok=True)
    srv = ThreadingHTTPServer(("127.0.0.1", a.port), Handler)
    print("recorder on http://127.0.0.1:%d/v1  ->  %s/   (Ctrl-C stops)"
          % (a.port, out_dir), flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        print("\nstopped.", flush=True)
        return 0


if __name__ == "__main__":
    sys.exit(main())

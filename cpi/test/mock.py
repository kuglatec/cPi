#!/usr/bin/env python3
"""Mock LLM server: records request bodies, replays canned SSE.

Usage: mock.py PORT RECORD_DIR
Each request N (per process) is saved to RECORD_DIR/req-N.json.
Script: first turn -> tool call `bash {"command":"echo hi"}`, request 2+ -> text "done".
Works for /v1/messages (anthropic) and /chat/completions (openai).
"""
import json
import os
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1])
RECORD = sys.argv[2]
os.makedirs(RECORD, exist_ok=True)
count = {"n": 0}


def sse(handler, events):
    handler.send_response(200)
    handler.send_header("content-type", "text/event-stream")
    handler.end_headers()
    for ev, data in events:
        chunk = (f"event: {ev}\n" if ev else "") + f"data: {data if isinstance(data, str) else json.dumps(data)}\n\n"
        handler.wfile.write(chunk.encode())
        handler.wfile.flush()


def anthropic(handler, n):
    usage = {"input_tokens": 100, "output_tokens": 0, "cache_read_input_tokens": 0, "cache_creation_input_tokens": 0}
    ev = [("message_start", {"type": "message_start", "message": {"id": f"msg_{n}", "usage": usage}})]
    if n == 1:
        ev += [
            ("content_block_start", {"type": "content_block_start", "index": 0, "content_block": {"type": "text", "text": ""}}),
            ("content_block_delta", {"type": "content_block_delta", "index": 0, "delta": {"type": "text_delta", "text": "Running it."}}),
            ("content_block_stop", {"type": "content_block_stop", "index": 0}),
            ("content_block_start", {"type": "content_block_start", "index": 1, "content_block": {"type": "tool_use", "id": "toolu_1", "name": "bash", "input": {}}}),
            ("content_block_delta", {"type": "content_block_delta", "index": 1, "delta": {"type": "input_json_delta", "partial_json": '{"command":'}}),
            ("content_block_delta", {"type": "content_block_delta", "index": 1, "delta": {"type": "input_json_delta", "partial_json": '"echo hi"}'}}),
            ("content_block_stop", {"type": "content_block_stop", "index": 1}),
            ("message_delta", {"type": "message_delta", "delta": {"stop_reason": "tool_use"}, "usage": {"output_tokens": 20}}),
        ]
    else:
        ev += [
            ("content_block_start", {"type": "content_block_start", "index": 0, "content_block": {"type": "text", "text": ""}}),
            ("content_block_delta", {"type": "content_block_delta", "index": 0, "delta": {"type": "text_delta", "text": "do"}}),
            ("content_block_delta", {"type": "content_block_delta", "index": 0, "delta": {"type": "text_delta", "text": "ne"}}),
            ("content_block_stop", {"type": "content_block_stop", "index": 0}),
            ("message_delta", {"type": "message_delta", "delta": {"stop_reason": "end_turn"}, "usage": {"output_tokens": 5}}),
        ]
    ev.append(("message_stop", {"type": "message_stop"}))
    sse(handler, ev)


def slow(handler):
    import time
    handler.send_response(200)
    handler.send_header("content-type", "text/event-stream")
    handler.end_headers()
    try:
        for i in range(50):
            c = {"id": "slow", "choices": [{"index": 0, "delta": {"content": f"word{i} "}, "finish_reason": None}]}
            handler.wfile.write(f"data: {json.dumps(c)}\n\n".encode())
            handler.wfile.flush()
            time.sleep(0.2)
        handler.wfile.write(b'data: {"choices":[{"index":0,"delta":{},"finish_reason":"stop"}]}\n\ndata: [DONE]\n\n')
    except (BrokenPipeError, ConnectionResetError):
        pass


def openai(handler, n):
    def chunk(delta, finish=None, usage=None):
        c = {"id": f"chatcmpl-{n}", "model": "mock", "choices": [{"index": 0, "delta": delta, "finish_reason": finish}]}
        if usage:
            c["usage"] = usage
        return (None, c)

    if n == 1:
        ev = [
            chunk({"role": "assistant", "content": "Running it."}),
            chunk({"tool_calls": [{"index": 0, "id": "call_1", "type": "function", "function": {"name": "bash", "arguments": '{"command":'}}]}),
            chunk({"tool_calls": [{"index": 0, "function": {"arguments": '"echo hi"}'}}]}),
            chunk({}, "tool_calls", {"prompt_tokens": 100, "completion_tokens": 20}),
        ]
    else:
        ev = [chunk({"reasoning_content": "thinking..."}), chunk({"content": "do"}), chunk({"content": "ne"}),
              chunk({}, "stop", {"prompt_tokens": 120, "completion_tokens": 5})]
    ev.append((None, "[DONE]"))
    sse(handler, ev)


class H(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_POST(self):
        body = self.rfile.read(int(self.headers.get("content-length", 0)))
        if not os.path.isdir(RECORD):  # test harness cleared the dir: new recording
            os.makedirs(RECORD, exist_ok=True)
            count["n"] = 0
        count["n"] += 1
        n = count["n"]
        with open(os.path.join(RECORD, f"req-{n}.json"), "wb") as f:
            f.write(body)
        with open(os.path.join(RECORD, f"req-{n}.headers"), "w") as f:
            f.write("\n".join(f"{k.lower()}: {v}" for k, v in self.headers.items()))
        # first turn of a conversation -> tool call; after a tool result -> text
        has_result = b'"tool_result"' in body or b'"role":"tool"' in body or b'"role": "tool"' in body
        step = 2 if has_result or b'"tools"' not in body else 1  # no tools offered (e.g. summarization) -> text
        if b"SLOWSTREAM" in body.split(b'"role":"assistant"')[0] and step == 1:
            slow(self)
        elif self.path.startswith("/v1/messages"):
            anthropic(self, step)
        else:
            openai(self, step)


ThreadingHTTPServer(("127.0.0.1", PORT), H).serve_forever()

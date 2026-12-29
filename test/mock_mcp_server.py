# SPDX-License-Identifier: AGPL-3.0-only
"""Minimal third-party MCP server used to test ahk-mcp upstream aggregation.

Modes:
  --mode stdio            newline-delimited JSON-RPC on stdin/stdout
  --mode tcp  --port N    newline-delimited JSON-RPC over TCP (prints PORT=<n>)
  --mode http --port N    Streamable HTTP on /mcp (prints PORT=<n>); `add` replies via SSE

Tools: echo, add (structuredContent), fail (isError), slow (sleep), crash (exit),
       dotted.name (sanitized by the hub), grow (adds a tool + tools/list_changed).
"""
import argparse
import json
import os
import socket
import sys
import threading
import time
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PROTO = "2025-03-26"
STATE_LOCK = threading.Lock()
STATE = {"extra_tool": False}


def tool_defs():
    tools = [
        {"name": "echo", "description": "Echo text back",
         "inputSchema": {"type": "object", "properties": {"text": {"type": "string"}}, "required": ["text"]}},
        {"name": "add", "description": "Add two numbers",
         "inputSchema": {"type": "object", "properties": {"a": {"type": "number"}, "b": {"type": "number"}}}},
        {"name": "fail", "description": "Always returns isError", "inputSchema": {"type": "object"}},
        {"name": "slow", "description": "Sleep ms", "inputSchema": {"type": "object", "properties": {"ms": {"type": "integer"}}}},
        {"name": "crash", "description": "Exit the server process", "inputSchema": {"type": "object"}},
        {"name": "dotted.name", "description": "Tool name with a dot"},
        {"name": "grow", "description": "Adds tool 'extra' and emits tools/list_changed", "inputSchema": {"type": "object"}},
    ]
    with STATE_LOCK:
        if STATE["extra_tool"]:
            tools.append({"name": "extra", "description": "Appears after grow", "inputSchema": {"type": "object"}})
    return tools


def text(t, is_error=False):
    r = {"content": [{"type": "text", "text": t}]}
    if is_error:
        r["isError"] = True
    return r


def handle(msg, notify):
    """Returns a response dict, or None for notifications."""
    method = msg.get("method")
    mid = msg.get("id")
    if mid is None:
        return None
    params = msg.get("params") or {}
    if method == "initialize":
        result = {"protocolVersion": PROTO, "capabilities": {"tools": {"listChanged": True}},
                  "serverInfo": {"name": "mock-mcp", "version": "1.0.0"}}
    elif method == "ping":
        result = {}
    elif method == "tools/list":
        result = {"tools": tool_defs()}
    elif method == "tools/call":
        name = params.get("name")
        args = params.get("arguments") or {}
        if name == "echo":
            # Interleave a log notification before the reply to exercise the hub's demuxer.
            notify({"jsonrpc": "2.0", "method": "notifications/message", "params": {"level": "info", "data": "echo"}})
            result = text("echo:" + str(args.get("text", "")))
        elif name == "add":
            s = (args.get("a") or 0) + (args.get("b") or 0)
            result = text(json.dumps({"sum": s}))
            result["structuredContent"] = {"sum": s}
        elif name == "fail":
            result = text("boom", is_error=True)
        elif name == "slow":
            time.sleep(int(args.get("ms", 1000)) / 1000.0)
            result = text("slept")
        elif name == "crash":
            sys.stderr.write("mock crashing on request\n")
            sys.stderr.flush()
            os._exit(3)
        elif name == "dotted.name":
            result = text("dotted-ok")
        elif name == "grow":
            with STATE_LOCK:
                STATE["extra_tool"] = True
            notify({"jsonrpc": "2.0", "method": "notifications/tools/list_changed"})
            result = text("grown")
        elif name == "extra":
            result = text("extra-ok")
        else:
            return {"jsonrpc": "2.0", "id": mid, "error": {"code": -32602, "message": "unknown tool " + str(name)}}
    else:
        return {"jsonrpc": "2.0", "id": mid, "error": {"code": -32601, "message": "method not found"}}
    return {"jsonrpc": "2.0", "id": mid, "result": result}


def serve_lines(read_line, write_line):
    lock = threading.Lock()

    def notify(m):
        with lock:
            write_line(json.dumps(m))

    while True:
        line = read_line()
        if not line:
            break
        line = line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except ValueError:
            continue
        if "method" not in msg:
            continue  # replies to our own requests (none) are ignored
        resp = handle(msg, notify)
        if resp is not None:
            with lock:
                write_line(json.dumps(resp))


def run_stdio():
    sys.stderr.write("mock-mcp stdio starting\n")
    sys.stderr.flush()
    print("this stray non-JSON log line must be ignored by the hub", flush=True)

    def wl(s):
        sys.stdout.write(s + "\n")
        sys.stdout.flush()

    serve_lines(sys.stdin.readline, wl)


def run_tcp(port):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port))
    srv.listen(4)
    print("PORT=%d" % srv.getsockname()[1], flush=True)

    def client(conn):
        f = conn.makefile("rwb")

        def rl():
            b = f.readline()
            return b.decode("utf-8") if b else ""

        def wl(s):
            f.write((s + "\n").encode("utf-8"))
            f.flush()

        try:
            serve_lines(rl, wl)
        except OSError:
            pass
        finally:
            conn.close()

    while True:
        c, _ = srv.accept()
        threading.Thread(target=client, args=(c,), daemon=True).start()


class HttpHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    sessions = set()

    def log_message(self, *a):
        pass

    def do_POST(self):
        self.close_connection = True
        if self.path != "/mcp":
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.flush()
            return
        body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
        if self.headers.get("X-Test-Auth") != "secret":
            payload = b"missing auth header"
            self.send_response(401)
            self.send_header("Content-Length", str(len(payload)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(payload)
            self.wfile.flush()
            return
        msg = json.loads(body)
        sid = self.headers.get("Mcp-Session-Id")
        with STATE_LOCK:
            known_sid = sid in self.sessions
        if msg.get("method") != "initialize" and not known_sid:
            payload = b"missing or unknown session"
            self.send_response(400)
            self.send_header("Content-Length", str(len(payload)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(payload)
            self.wfile.flush()
            return
        pending = []
        resp = handle(msg, pending.append)
        if resp is None:
            self.send_response(202)
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.flush()
            return
        headers = {}
        if msg.get("method") == "initialize":
            sid = uuid.uuid4().hex
            with STATE_LOCK:
                self.sessions.add(sid)
            headers["Mcp-Session-Id"] = sid
        use_sse = msg.get("method") == "tools/call" and (msg.get("params") or {}).get("name") in ("add", "echo")
        if use_sse:
            events = pending + [resp]
            payload = "".join("event: message\ndata: %s\n\n" % json.dumps(e) for e in events).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
        else:
            payload = json.dumps(resp).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
        for k, v in headers.items():
            self.send_header(k, v)
        self.send_header("Content-Length", str(len(payload)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(payload)
        self.wfile.flush()


class _MockThreadingHttp(ThreadingHTTPServer):
    daemon_threads = True
    request_queue_size = 32


def run_http(port):
    srv = _MockThreadingHttp(("127.0.0.1", port), HttpHandler)
    print("PORT=%d" % srv.server_address[1], flush=True)
    srv.serve_forever()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", default="stdio", choices=["stdio", "tcp", "http"])
    ap.add_argument("--port", type=int, default=0)
    a = ap.parse_args()
    if a.mode == "stdio":
        run_stdio()
    elif a.mode == "tcp":
        run_tcp(a.port)
    else:
        run_http(a.port)


if __name__ == "__main__":
    main()

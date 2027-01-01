#!/usr/bin/env python3
"""JSON API request context, response helpers and route after middleware."""

import http.client
import json
import os
import subprocess
import sys
import tempfile
import time

from harness import *  # noqa: F401,F403

# Sanitizer builds start workers and child processes much more slowly; the
# port line is printed before thread/process handlers finish binding.
SERVER_START_DELAY = (
    1.5
    if os.environ.get("ASAN_OPTIONS") or os.environ.get("UBSAN_OPTIONS")
    else 0.1
)


EXAMPLE_HTTP_DIR = os.path.abspath(os.path.join(
    os.path.dirname(__file__), "..", "..", "examples", "http"))

# Port -> (subprocess, label), used to surface early server exits with stderr
# instead of waiting for the connection retry deadline.
_SERVER_PROCS = {}


def _read_proc_stderr(proc):
    try:
        return proc.stderr.read()
    except Exception:
        return ""


def _terminate_server(proc):
    if proc.poll() is not None:
        return
    proc.terminate()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)


def _start_server_proc(proc, label):
    line = proc.stdout.readline().strip()
    if not line.isdigit():
        _terminate_server(proc)
        stderr = _read_proc_stderr(proc)
        raise AssertionError(
            f"{label} did not listen: {line!r} "
            f"rc={proc.returncode} stderr={stderr!r}")
    port = int(line)
    # The port is printed before worker pools finish binding their handlers.
    time.sleep(SERVER_START_DELAY)
    if proc.poll() is not None:
        stderr = _read_proc_stderr(proc)
        raise AssertionError(
            f"{label} exited before serving: rc={proc.returncode} "
            f"stderr={stderr!r}")
    _SERVER_PROCS[port] = (proc, label)
    return proc, port


def start_server(source, label, attempts=2):
    last_error = None
    for attempt in range(attempts):
        proc = subprocess.Popen(
            [BIN],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
        )
        proc.stdin.write(source)
        proc.stdin.close()
        try:
            return _start_server_proc(proc, label)
        except AssertionError as exc:
            last_error = exc
            if attempt + 1 >= attempts:
                raise
    raise last_error


def start_server_file(path, label, env=None, attempts=2):
    last_error = None
    for attempt in range(attempts):
        proc = subprocess.Popen(
            [BIN, path],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            env=env,
        )
        try:
            return _start_server_proc(proc, label)
        except AssertionError as exc:
            last_error = exc
            if attempt + 1 >= attempts:
                raise
    raise last_error


def stop_server(proc):
    for port, entry in list(_SERVER_PROCS.items()):
        if entry[0] is proc:
            _SERVER_PROCS.pop(port, None)
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)
    stderr = proc.stderr.read()
    return stderr


def connect_with_retry(port, timeout=5, deadline_seconds=10.0):
    deadline = time.monotonic() + deadline_seconds
    delay = 0.02
    while True:
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
        try:
            conn.connect()
            return conn
        except ConnectionRefusedError as exc:
            conn.close()
            entry = _SERVER_PROCS.get(port)
            if entry is not None and entry[0].poll() is not None:
                proc, label = _SERVER_PROCS.pop(port)
                stderr = _read_proc_stderr(proc)
                raise AssertionError(
                    f"{label} exited before accepting connections: "
                    f"rc={proc.returncode} stderr={stderr!r}") from exc
            if time.monotonic() >= deadline:
                detail = ""
                if entry is not None:
                    detail = f" ({entry[1]} still running)"
                raise AssertionError(
                    f"could not connect to 127.0.0.1:{port} within "
                    f"{deadline_seconds}s{detail}") from exc
            time.sleep(delay)
            delay = min(delay * 2, 0.2)


def request(port, path, headers=None):
    conn = connect_with_retry(port)
    conn.request("GET", path, headers=headers or {})
    response = conn.getresponse()
    body = response.read().decode("utf-8")
    values = response.getheaders()
    conn.close()
    return response.status, values, body


def request_headers(port, path, headers):
    conn = connect_with_retry(port)
    conn.putrequest("GET", path)
    for name, value in headers:
        conn.putheader(name, value)
    conn.endheaders()
    response = conn.getresponse()
    body = response.read().decode("utf-8")
    values = response.getheaders()
    conn.close()
    return response.status, values, body


def header_values(headers, name):
    target = name.lower()
    return [value for key, value in headers if key.lower() == target]


def run_cases():
    source = """
import std;

let srv = std.http.server({
  "model": std.server.Model.Fiber,
  "protocol": std.http.Protocol.Http1,
  "listen": {"host": "127.0.0.1", "port": 0},
  "handler": func(req) {
    return std.http.json_response(200, {
      \"path\": req[\"path\"],
      \"target\": req[\"target\"],
      \"query\": req[\"query\"],
      \"cookies\": req[\"cookies\"],
      \"request_id\": req[\"request_id\"],
      \"client_ip\": req[\"client_ip\"],
      \"forwarded_proto\": req[\"forwarded_proto\"],
      \"x_values\": req[\"header_values\"][\"x-multi\"],
      \"trace_id\": req[\"trace_id\"],
      \"span_id\": req[\"span_id\"],
      \"parent_span_id\": req[\"parent_span_id\"],
      \"trace_flags\": req[\"trace_flags\"],
      \"traceparent\": req[\"traceparent\"]
    }, {
      \"Set-Cookie\": [\"a=1; Path=/\", \"b=2; Path=/\"]
    });
  },
  "limits": {"max_requests": 1}
});
std.console.write_line(str(srv.listener[\"port\"]));
std.io.flush(std.io.stdout);
let n = srv.serve();
std.console.write_line(\"served \" + str(n));
"""
    proc, port = start_server(source, "http api context")
    try:
        status, headers, body = request_headers(
            port,
            "/hello?x=1&x=2&y=hi%20there",
            [
                ("Host", "127.0.0.1"),
                ("Cookie", "a=1; b=two"),
                ("X-Request-Id", "req-123"),
                ("X-Multi", "one"),
                ("X-Multi", "two"),
                ("X-Forwarded-Proto", "https"),
                ("traceparent",
                 "00-4bf92f3577b34da6a3ce929d0e0e4736-"
                 "00f067aa0ba902b7-01"),
            ],
        )
        assert status == 200, status
        cookies = header_values(headers, "Set-Cookie")
        assert cookies == ["a=1; Path=/", "b=2; Path=/"], cookies
        assert header_values(headers, "X-Request-Id") == ["req-123"], headers
        payload = json.loads(body)
        assert payload["path"] == "/hello", payload
        assert payload["target"] == "/hello?x=1&x=2&y=hi%20there", payload
        assert payload["query"] == {"x": ["1", "2"], "y": "hi there"}, payload
        assert payload["cookies"] == {"a": "1", "b": "two"}, payload
        assert payload["request_id"] == "req-123", payload
        assert payload["client_ip"] == "127.0.0.1", payload
        assert payload["forwarded_proto"] == "https", payload
        assert payload["x_values"] == ["one", "two"], payload
        assert payload["trace_id"] == (
            "4bf92f3577b34da6a3ce929d0e0e4736"), payload
        assert payload["parent_span_id"] == "00f067aa0ba902b7", payload
        assert len(payload["span_id"]) == 16, payload
        assert payload["span_id"] != payload["parent_span_id"], payload
        assert payload["trace_flags"] == "01", payload
        assert payload["traceparent"] == (
            "00-4bf92f3577b34da6a3ce929d0e0e4736-"
            + payload["span_id"] + "-01"), payload
        assert header_values(headers, "X-Trace-Id") == [
            "4bf92f3577b34da6a3ce929d0e0e4736"], headers
    finally:
        stop_server(proc)

    source = """
import std;
import web.route;

let app = route.new();
app.use_after(func(req, res) {
  res[\"headers\"][\"X-After\"] = \"yes\";
  return res;
});
app.get(\"/err\", func(req) {
  return std.http.json_error(422, \"BAD_INPUT\", \"name is required\",
                             {\"field\": \"name\"});
});
app.get(\"/ok\", func(req) {
  return std.http.json_response(200, {\"ok\": true});
});
app.get(\"/boom\", func(req) { std.error.fail!(\"boom\"); });

let srv = std.http.server({
  "model": std.server.Model.Fiber,
  "protocol": std.http.Protocol.Http1,
  "listen": {"host": "127.0.0.1", "port": 0},
  "handler": func(req) { return app.dispatch(req); },
  "limits": {"max_requests": 3}
});
std.console.write_line(str(srv.listener[\"port\"]));
std.io.flush(std.io.stdout);
let n = srv.serve();
std.console.write_line(\"served \" + str(n));
"""
    proc, port = start_server(source, "http api route")
    try:
        status, headers, body = request(port, "/err")
        assert status == 422, status
        assert header_values(headers, "X-After") == ["yes"], headers
        payload = json.loads(body)
        assert payload["error"]["code"] == "BAD_INPUT", payload
        assert payload["error"]["details"] == {"field": "name"}, payload
        assert header_values(headers, "X-Request-Id"), headers

        status, headers, body = request(port, "/ok")
        assert status == 200, status
        assert header_values(headers, "X-After") == ["yes"], headers
        assert json.loads(body) == {"ok": True}, body

        status, headers, body = request(port, "/boom")
        assert status == 500, status
        payload = json.loads(body)
        assert payload["error"]["code"] == "internal_error", payload
        assert header_values(headers, "X-Request-Id"), headers
    finally:
        stop_server(proc)

    source = """
import std;

let srv = std.http.server({
  "model": std.server.Model.Fiber,
  "protocol": std.http.Protocol.Http1,
  "listen": {"host": "127.0.0.1", "port": 0},
  "handler": func(req) {
    return std.task.sleep(500);
  },
  "limits": {"max_requests": 1, "handler_timeout_ms": 50}
});
std.console.write_line(str(srv.listener[\"port\"]));
std.io.flush(std.io.stdout);
let n = srv.serve();
std.console.write_line(\"served \" + str(n));
"""
    proc, port = start_server(source, "http api timeout")
    try:
        status, headers, body = request(port, "/slow")
        assert status == 504, status
        payload = json.loads(body)
        assert payload["error"]["code"] == "timeout", payload
        assert header_values(headers, "X-Request-Id"), headers
    finally:
        stop_server(proc)

    source = """
import std;

let srv = std.http.server({
  "model": std.server.Model.Fiber,
  "protocol": std.http.Protocol.Http2,
  "listen": {"host": "127.0.0.1", "port": 0},
  "handler": func(req) {
    if (req[\"path\"] == \"/boom\") {
      std.error.fail!(\"boom\");
    }
    if (req[\"path\"] == \"/slow\") {
      return std.task.sleep(500);
    }
    return std.http.json_response(200, {
      \"path\": req[\"path\"],
      \"query\": req[\"query\"],
      \"cookies\": req[\"cookies\"],
      \"request_id\": req[\"request_id\"]
    }, {
      \"Set-Cookie\": [\"x=1; Path=/\", \"y=2; Path=/\"]
    });
  },
  "limits": {"max_requests": 3, "handler_timeout_ms": 50}
});
std.console.write_line(str(srv.listener[\"port\"]));
std.io.flush(std.io.stdout);
let n = srv.serve();
std.console.write_line(\"served \" + str(n));
"""
    proc, port = start_server(source, "http2 api context")
    try:
        client = run(
            "import std;\n"
            f'let a = std.http.get("http://127.0.0.1:{port}/ctx?a=1",\n'
            '  {"headers": {"Cookie": "sid=abc"}});\n'
            'std.console.write_line(str(a["status"]));\n'
            'std.console.write_line(str((a["set_cookie"]).length()));\n'
            'std.console.write_line(std.bytes.to_string(a["body"]));\n'
            f'let b = std.http.get("http://127.0.0.1:{port}/boom");\n'
            'std.console.write_line(str(b["status"]));\n'
            'std.console.write_line(std.bytes.to_string(b["body"]));\n'
            f'let c = std.http.get("http://127.0.0.1:{port}/slow");\n'
            'std.console.write_line(str(c["status"]));\n'
            'std.console.write_line(std.bytes.to_string(c["body"]));\n'
        )
        assert client.returncode == 0, client.stderr
        lines = client.stdout.strip().splitlines()
        assert lines[0] == "200", lines
        assert lines[1] == "2", lines
        payload = json.loads(lines[2])
        assert payload["path"] == "/ctx", payload
        assert payload["query"] == {"a": "1"}, payload
        assert payload["cookies"] == {"sid": "abc"}, payload
        assert payload["request_id"], payload
        assert lines[3] == "500", lines
        payload = json.loads(lines[4])
        assert payload["error"]["code"] == "internal_error", payload
        assert lines[5] == "504", lines
        payload = json.loads(lines[6])
        assert payload["error"]["code"] == "timeout", payload
    finally:
        stop_server(proc)

    with tempfile.TemporaryDirectory(prefix="ski-http-api-") as tmp:
        worker = os.path.join(tmp, "worker.ski")
        with open(worker, "w", encoding="utf-8") as handle:
            handle.write(
                "import std;\n"
                "func handle(req) {\n"
                "  return std.http.json_response(200, {\n"
                '    "path": req["path"],\n'
                '    "query": req["query"],\n'
                '    "cookies": req["cookies"],\n'
                '    "request_id": req["request_id"],\n'
                '    "client_ip": req["client_ip"]\n'
                "  });\n"
                "}\n"
            )
        worker_text = worker.replace("\\", "\\\\")
        source = (
            "import std;\n"
            "let srv = std.http.server({\n"
            '  "model": std.server.Model.Threads,\n'
            '  "strategy": std.server.Strategy.Auto,\n'
            '  "protocol": std.http.Protocol.Auto,\n'
            '  "listen": {"host": "127.0.0.1", "port": 0},\n'
            f'  "entry": {{"script": "{worker_text}", "func": "handle"}},\n'
            '  "workers": 2,\n'
            '  "limits": {"max_requests": 1}\n'
            "});\n"
            'std.console.write_line(str(srv.listener["port"]));\n'
            "std.io.flush(std.io.stdout);\n"
            "srv.start();\n"
            "srv.join(20000);\n"
        )
        proc, port = start_server(source, "http api threads")
        try:
            status, headers, body = request(
                port,
                "/thread?q=1",
                {"Cookie": "sid=t", "X-Request-Id": "thread-1"},
            )
            assert status == 200, status
            payload = json.loads(body)
            assert payload["path"] == "/thread", payload
            assert payload["query"] == {"q": "1"}, payload
            assert payload["cookies"] == {"sid": "t"}, payload
            assert payload["request_id"] == "thread-1", payload
            assert payload["client_ip"] == "127.0.0.1", payload
        finally:
            stop_server(proc)

        source = (
            "import std;\n"
            "let srv = std.http.server({\n"
            '  "model": std.server.Model.Processes,\n'
            '  "strategy": std.server.Strategy.Auto,\n'
            '  "protocol": std.http.Protocol.Auto,\n'
            '  "listen": {"host": "127.0.0.1", "port": 0},\n'
            f'  "entry": {{"script": "{worker_text}", "func": "handle"}},\n'
            '  "workers": 1,\n'
            '  "limits": {"max_requests": 1}\n'
            "});\n"
            'std.console.write_line(str(srv.listener["port"]));\n'
            "std.io.flush(std.io.stdout);\n"
            "srv.start();\n"
            "srv.join(20000);\n"
        )
        proc, port = start_server(source, "http api processes")
        try:
            status, headers, body = request(
                port,
                "/process?q=2",
                {"Cookie": "sid=p", "X-Request-Id": "process-1"},
            )
            assert status == 200, status
            payload = json.loads(body)
            assert payload["path"] == "/process", payload
            assert payload["query"] == {"q": "2"}, payload
            assert payload["cookies"] == {"sid": "p"}, payload
            assert payload["request_id"] == "process-1", payload
            assert payload["client_ip"] == "127.0.0.1", payload
        finally:
            stop_server(proc)

        # Unified model-first server API: protocol is a server option.
        source = (
            "import std;\n"
            "let srv = std.http.server({\n"
            '  "model": std.server.Model.Fiber,\n'
            '  "protocol": std.http.Protocol.Http1,\n'
            '  "listen": {"host": "127.0.0.1", "port": 0},\n'
            '  "handler": func(req) {\n'
            '    return {"status": 200,\n'
            '            "headers": {"Content-Type": "text/plain"},\n'
            '            "body": "unified " + req["path"]};\n'
            '  },\n'
            '  "limits": {"max_requests": 1}\n'
            "});\n"
            'std.console.write_line(str(srv.listener["port"]));\n'
            "std.io.flush(std.io.stdout);\n"
            "srv.serve();\n"
        )
        proc, port = start_server(source, "unified fiber server")
        try:
            status, headers, body = request(port, "/fiber")
            assert status == 200, status
            assert body == "unified /fiber", body
            assert ("Content-Type", "text/plain") in headers, headers
        finally:
            stop_server(proc)

        source = (
            "import std;\n"
            "let srv = std.http.server({\n"
            '  "model": std.server.Model.Threads,\n'
            '  "strategy": std.server.Strategy.Dispatch,\n'
            '  "protocol": std.http.Protocol.Http1,\n'
            '  "listen": {"host": "127.0.0.1", "port": 0},\n'
            f'  "entry": {{"script": "{worker_text}", "func": "handle"}},\n'
            '  "workers": 2,\n'
            '  "limits": {"max_requests": 1}\n'
            "});\n"
            'std.console.write_line(str(srv.listener["port"]));\n'
            "std.io.flush(std.io.stdout);\n"
            "srv.serve();\n"
        )
        proc, port = start_server(source, "unified threads server")
        try:
            status, headers, body = request(port, "/threads")
            assert status == 200, status
            assert json.loads(body)["path"] == "/threads", body
        finally:
            stop_server(proc)

    check(
        "std.http protocol parser",
        "import std;\n"
        'std.console.write_line(std.enum.tag(std.http.protocol("auto")));\n'
        'std.console.write_line(std.enum.tag(std.http.protocol("http1")));\n'
        'std.console.write_line(std.enum.tag(std.http.protocol("http2")));\n'
        'std.console.write_line(std.http.protocol_name(\n'
        '  std.http.Protocol.Http2));\n',
        stdout_all=[
            "std.http.Protocol.Auto",
            "std.http.Protocol.Http1",
            "std.http.Protocol.Http2",
            "http2",
        ],
    )
    check(
        "std.http rejects string server protocol",
        "import std;\n"
        "std.http.server({\n"
        '  "model": std.server.Model.Fiber,\n'
        '  "protocol": "http1",\n'
        '  "listen": {"host": "127.0.0.1", "port": 0},\n'
        '  "handler": func(req) { return {"status": 200}; }\n'
        "});\n",
        stderr="protocol must be std.http.Protocol",
    )

    check(
        "std.http.server exposes model, strategy and protocol",
        "import std;\n"
        "let srv = std.http.server({\n"
        '  "model": std.server.Model.Fiber,\n'
        '  "protocol": std.http.Protocol.Http1,\n'
        '  "listen": {"host": "127.0.0.1", "port": 0},\n'
        '  "handler": func(req) { return {"status": 200, "body": "ok"}; }\n'
        "});\n"
        'std.console.write_line(std.server.model_name(srv.model) + " "'
        ' + std.server.strategy_name(srv.strategy) + " " + srv.protocol);\n',
        stdout="fiber dispatch http1",
    )

    check(
        "std.server facade delegates to the HTTP runtime",
        "import std;\n"
        "import std.server;\n"
        'let srv = std.server.new({\n'
        '  "model": std.server.Model.Fiber,\n'
        '  "protocol": "http1",\n'
        '  "listen": {"host": "127.0.0.1", "port": 0},\n'
        '  "handler": func(req) { return {"status": 200, "body": "ok"}; }\n'
        "});\n"
        'std.console.write_line(std.server.model_name(srv.model) + " "'
        ' + std.server.strategy_name(srv.strategy) + " " + srv.protocol);\n',
        stdout="fiber dispatch http1",
    )

    # Runnable examples in examples/http/ must work as documented. The auto
    # selector exercises the platform-preferred pool; the explicit scripts
    # keep both patterns visible and verifiable.
    for script in ("example.ski", "server_threads.ski"):
        proc, port = start_server_file(
            os.path.join(EXAMPLE_HTTP_DIR, script), f"http example {script}")
        try:
            status, headers, body = request(port, f"/{script}")
            assert status == 200, (script, status)
            assert body == f"hello /{script}", (script, body)
            assert ("Content-Type", "text/plain") in headers, headers
        finally:
            stop_server(proc)

    if sys.platform.startswith("linux"):
        proc, port = start_server_file(
            os.path.join(EXAMPLE_HTTP_DIR, "server_processes.ski"),
            "http example processes")
        try:
            status, headers, body = request(port, "/server_processes.ski")
            assert status == 200, status
            assert body == "hello /server_processes.ski", body
            assert ("Content-Type", "text/plain") in headers, headers
        finally:
            stop_server(proc)

    # "auto" is a recommendation: it resolves to reuse_port where available
    # and to dispatch elsewhere. Explicit reuse_port on an unsupported
    # platform still errors (covered by dedicated cases in harness.py).
    reuse_supported = (
        sys.platform.startswith("linux") or
        sys.platform.startswith("freebsd") or
        sys.platform.startswith("dragonfly") or
        sys.platform == "sunos" or
        sys.platform.startswith("aix")
    )
    cap_worker = os.path.join(EXAMPLE_HTTP_DIR, "worker.ski")
    cap_worker_text = cap_worker.replace("\\", "\\\\")
    check(
        "std.http.server auto strategy resolves by platform",
        "import std;\n"
        "let srv = std.http.server({\n"
        '  "model": std.server.Model.Threads,\n'
        '  "strategy": std.server.Strategy.Auto,\n'
        '  "protocol": std.http.Protocol.Auto,\n'
        '  "listen": {"host": "127.0.0.1", "port": 0},\n'
        f'  "entry": {{"script": "{cap_worker_text}", "func": "handle"}},\n'
        '  "workers": 1\n'
        "});\n"
        'std.console.write_line(std.server.strategy_name('
        'srv.capabilities()["strategy"]));\n',
        stdout="reuse_port" if reuse_supported else "dispatch",
    )
    check(
        "std.sys.os_info reuse_port matches platform",
        "import std;\n"
        'std.console.write_line(str(std.sys.os_info()["reuse_port"]));\n',
        stdout="true" if reuse_supported else "false",
    )

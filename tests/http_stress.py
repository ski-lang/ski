#!/usr/bin/env python3
"""Drive repeated HTTP requests through the unified threads server model.

Checks teardown once the server has stopped.
"""
import os
import subprocess
import sys
import tempfile
import threading
import urllib.request

BIN = sys.argv[1]
REQUESTS = 200
CLIENTS = 8


def main():
    with tempfile.TemporaryDirectory() as tmp:
        worker = os.path.join(tmp, "worker.ski")
        with open(worker, "w", encoding="utf-8") as handle:
            handle.write(
                "import std;\n"
                "func handle(payload) {\n"
                "    let xs = std.utils.range(0, 50);\n"
                "    for (let x in xs) {\n"
                "        let f = func() { return f; };\n"
                "    }\n"
                '    return {"status": 200, "body": "ok"};\n'
                "}\n"
            )
        worker_text = worker.replace("\\", "\\\\")
        source = (
            "import std;\n"
            "let base = std.thread.debug_counts();\n"
            "let srv = std.http.server({\n"
            '  "model": std.server.Model.Threads,\n'
            '  "strategy": std.server.Strategy.Dispatch,\n'
            '  "protocol": std.http.Protocol.Auto,\n'
            '  "listen": {"host": "127.0.0.1", "port": 0},\n'
            f'  "entry": {{"script": "{worker_text}", "func": "handle"}},\n'
            '  "workers": 2,\n'
            '  "limits": {"max_requests": 200, "max_per_connection": 10}\n'
            "});\n"
            'std.console.write_line(str(srv.listener["port"]));\n'
            "std.io.flush(std.io.stdout);\n"
            "srv.start();\n"
            "let served = srv.join(15000);\n"
            "srv = null;\n"
            "std.thread.collect();\n"
            "let after = std.thread.debug_counts();\n"
            'std.console.write("served=" + str(served) + "|");\n'
            'std.console.write("m=" + str(after["messages"] - base["messages"]) + "|");\n'
            'std.console.write("c=" + str(after["channels"] - base["channels"]) + "|");\n'
            'std.console.write("d=" + str(after["pairs"] - base["pairs"]) + "|");\n'
            'std.console.write("e=" + str(after["endpoints"] - base["endpoints"]) + "|");\n'
        )
        env = os.environ.copy()
        env["SKI_GC_STATS"] = "1"
        server = subprocess.Popen(
            [BIN],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            env=env,
        )
        server.stdin.write(source)
        server.stdin.close()
        port_line = server.stdout.readline().strip()
        if not port_line.isdigit():
            sys.stderr.write(port_line + "\n" + server.stderr.read())
            server.kill()
            server.wait()
            return 1
        port = int(port_line)
        failures = []
        lock = threading.Lock()

        def client(count):
            try:
                for _ in range(count):
                    with urllib.request.urlopen(
                            f"http://127.0.0.1:{port}/stress", timeout=10) as r:
                        body = r.read()
                    if r.status != 200 or body != b"ok":
                        raise AssertionError((r.status, body))
            except Exception as exc:
                with lock:
                    failures.append(repr(exc))

        per_client = REQUESTS // CLIENTS
        threads = [threading.Thread(target=client, args=(per_client,))
                   for _ in range(CLIENTS)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        out, err = server.communicate(timeout=30)
        if server.returncode != 0:
            sys.stderr.write(err)
            return 1
        if failures:
            sys.stderr.write(repr(failures) + "\n")
            return 1
        max_live_cells = 0
        max_live_funcs = 0
        saw_gc = False
        for line in err.splitlines():
            if not line.startswith("[gc]"):
                continue
            saw_gc = True
            fields = {}
            for token in line.split()[1:]:
                key, _, value = token.partition("=")
                fields[key] = value
            try:
                max_live_cells = max(max_live_cells,
                                     int(fields.get("live_cells", 0)))
                max_live_funcs = max(max_live_funcs,
                                     int(fields.get("live_funcs", 0)))
            except ValueError:
                continue
        if not saw_gc:
            sys.stderr.write("http-stress: no [gc] stats emitted\n" + err)
            return 1
        if max_live_cells > 50000 or max_live_funcs > 50000:
            sys.stderr.write(
                f"http-stress retained objects: live_cells={max_live_cells} "
                f"live_funcs={max_live_funcs}\n")
            return 1
        expected = "served=200|m=0|c=0|d=0|e=0|"
        if expected not in out:
            sys.stderr.write(out + err)
            return 1
        return 0


if __name__ == "__main__":
    sys.exit(main())

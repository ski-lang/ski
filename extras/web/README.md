# web example module

`extras/web` contains the high-level Web framework packages that used to live
in `std`:

- `web.route` — route registration, parameters, middleware and schema validation
- `web.web` — body parsers, file uploads, CORS, rate limiting, security headers,
  access/error logging, metrics and health routes
- `web.auth` — optional thin HTTP adapter over the standalone `extras/auth`
  module (middleware, roles, bearer, session helpers)

The module is intentionally outside the standard library for now, so it can
evolve independently.

## Named types

`web.web` documents the dict-based HTTP shapes with structs; the runtime still
passes plain dicts, so both forms are accepted.

```text
Request    method, path, headers, query, params, cookies, body, remote
           Request.new(raw: dict) / to_dict() / header(name[, fallback]) / cookie(name)
Response   status, headers, body
           Response.to_dict() / with_header(name, value)

CorsOptions            origins, credentials, methods, headers, max_age, expose_headers
SecurityHeadersOptions frame_options, referrer_policy, hsts, hsts_value, csp,
                       permissions_policy, headers
RateLimitOptions       limit, window_ms, key_fn, message, cache, prefix
StaticFilesOptions     root, prefix, index, cache_control, max_bytes, fallthrough
ErrorLogOptions        logger, max_body, stack, max_frames, sample_rate, stack_paths
AccessLogOptions       logger, sample, always_errors
AsyncAccessLogOptions  logger, queue, sample, always_errors
DebugOptions           secret, header, level, logger, max_events, max_value,
                       max_fields, redact_fields
BodyOptions            max_bytes, require_content_type, allow_empty, max_fields
UploadOptions          max_bytes, require_content_type, max_fields,
                       create_dir, overwrite
Middleware             before, after (callables); use_middleware(app, m)
```

Structural contracts (adapters turn functions into structs):

```text
Handler        proto { func call(self, req: dict); }        handler(fn)
MiddlewareApi  proto { func before(self, req: dict);
                       func after(self, req: dict, response: dict); }
               middleware_fn([before[, after]])
```

Add `extras` to the module search path:

```bash
SKI_PACKAGE_PATH=extras ./build/ski app.ski
# or
./build/ski -I extras app.ski
```

Application imports:

```ski
import std;
import web.route;
import web.web;

let app = route.new();
app.post("/users", func(req) {
  return std.http.json_response(200, {"name": req["json"]["name"]});
}, {
  "body": {"name": "string"}
});

let srv = std.http.server({
  "model": std.server.Model.Fiber,
  "protocol": std.http.Protocol.Http1,
  "listen": {"host": "127.0.0.1", "port": 8080},
  "handler": func(req) { return app.dispatch(req); },
  "limits": {"max_requests": 100}
});
srv.serve();
```

`std` now keeps the transport and general-purpose primitives: `std.http`,
`std.server`, `std.websocket`, `std.net`, `std.json`, `std.db`, `std.cache`,
`std.metrics` and related modules. Authentication lives in `extras/auth`.

## Response and cookie helpers

`web.web` adds small helpers over `std.http`:

```ski
import web.web;

web.response(201, "made", {"X-Request-Id": "1"});
web.json(200, {"ok": true});
web.text(400, "bad input");
web.html(200, "<p>hi</p>");
web.redirect("/login");            // 302, optional status
web.no_content();                 // 204
web.error_response(422, "invalid", "bad input", {"field": "name"});

web.set_cookie("sid", "abc", {"http_only": true, "same_site": std.http.SameSite.Lax});
web.cookie(req, "sid");            // request jar lookup, null when absent
```

Static files are a before-middleware:

```ski
app.use(web.static_files(web.StaticFilesOptions {"root": "public", "prefix": "/assets"}));
app.use(web.static_files(web.StaticFilesOptions {"root": "public", "fallthrough": false}));
```

Options: `root` (required), `prefix` (`/`), `index` (`index.html`), `cache_control`,
`max_bytes` (64 MiB), `fallthrough` (`true`). Traversal segments are rejected;
`GET` / `HEAD` only; directory paths serve `index`.

Large files can be streamed instead of buffered:

```ski
app.get("/download", func(req) {
  return web.send_file("data/report.pdf",
                       {"cache_control": "max-age=300"});
});
```

`send_file` opens the file inside a generator (closed with `defer`), yields
chunks, and returns a `body_stream` response. The server sends it chunked, so
memory stays bounded and TLS / HTTP/2 keep working. Options: `chunk_size`
(64 KiB), `status`, `headers`, `cache_control`, `zero_copy` (default true).
Scripts never see a file descriptor.

With `zero_copy` the response carries a plain `body_file` marker
(`{path, offset, length}`) instead of a generator. The connection owner sets
`Content-Length` and, on a plaintext HTTP/1 TCP stream, sends the file with
`uv_fs_sendfile`; TLS, HTTP/2, Windows or any sendfile error fall back to
chunked reads. Passing `zero_copy: false` forces the streaming body.

Access logging can move the write off the request fiber:

```ski
let access = web.async_access_log(web.AsyncAccessLogOptions {"sample": 10});
app.use(access["before"]);
app.use_after(access["after"]);
access["flush"]();   // wait for the queue to drain
access["close"]();   // stop the worker
```

One background fiber per worker drains a bounded queue (`queue`, default
1024; oldest entries are dropped and counted). `sample` / `always_errors`
behave like `access_log`. The writer is a detached fiber in the same worker,
not a separate OS thread.

## Scope

The module stays intentionally small:

```text
route     trie routing, params, middleware, schema validation
web       body parsers, uploads, CORS, headers, logs, metrics, health,
          rate limit, response / cookie helpers
```

Deliberately not included:

```text
template engine / SSR
ORM
OpenAPI generation
admin UI
DI container
plugin system
```

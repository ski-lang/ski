# web example module

`extras/web` contains the high-level Web framework packages that used to live
in `std`:

- `web.route` — route registration, parameters, middleware and schema validation
- `web.web` — body parsers, file uploads, CORS, rate limiting, security headers,
  access/error logging, metrics and health routes

The module is intentionally outside the standard library for now, so it can
evolve independently.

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

# auth example module

`extras/auth` contains the `auth` package that used to live in `std`.
It is intentionally outside the standard library for now, so it can evolve
independently and later be published as a standalone package.

Add `extras` to the module search path:

```bash
SKI_PACKAGE_PATH=extras ./build/ski app.ski
# or
./build/ski -I extras app.ski
```

Application import:

```ski
import auth.auth as auth;
```

## API

`auth` 提供 Cookie Session、CSRF、HMAC token 和 JWT 的基础能力：

```ski
import std;
import auth.auth as auth;

let store = auth.new_store({"ttl": 3600, "cookie_name": "sid"});
let sid = store.create({"user_id": 1});
let value = store.get(sid);
store.set(sid, {"user_id": 2});
let new_sid = store.rotate(sid);
store.delete(sid);

let current = auth.session_from_request(store, req);  // session value / null
let set_cookie = auth.session_cookie(store, sid, {"secure": false});
let clear_cookie = auth.clear_session_cookie(store, {"secure": false});

let token = auth.sign_token({"user_id": 1}, secret, 900);
let payload = auth.verify_token(token, secret);   // dict / null

let jwt = auth.jwt_sign({"sub": "user-1"}, secret, 900);
let claims = auth.jwt_verify(jwt, secret, {
  "iss": "issuer", "aud": "api", "clock_skew": 30
});

let csrf = auth.csrf_token();
let ok = auth.csrf_verify(request_token, csrf);

let bearer = auth.bearer(req);                    // token / null
let identity = auth.require_bearer(req, secret, {"aud": "api"});
let who = auth.authenticate(store, req, secret);  // session / bearer / null
let denied = auth.unauthorized_response("login required");
let forbidden = auth.forbidden_response("forbidden");
```

- Session store 默认是进程内内存实现；传入 `{"cache": cache_client}` 可切换到
  `std.cache` 共享 store，此时 `prefix` 默认是 `ski:session:`。
- 共享 Session store 的 value 必须可 JSON 序列化；TTL 由 Redis/Valkey 维护，
  `cleanup()` 返回 0。
- `sign_token` / `verify_token` 是简化的 HMAC token；`jwt_sign` / `jwt_verify`
  生成标准 HS256 JWT（`header.payload.signature`）。
- JWT 校验 `alg=HS256`、签名、`exp`、`nbf`，可选校验 `iss` / `aud` / `sub`
  和 `clock_skew`。
- `require_bearer` 解析 `Authorization: Bearer ...` 并校验 JWT。
- `authenticate` 先查 Cookie Session，再查 Bearer JWT，返回统一身份结构。
- `constant_time_equal` 可用于比较签名或 CSRF token，支持 string 和 bytes。
- `session_cookie` 默认 `HttpOnly`、`Secure`、`SameSite=Lax`；本地开发可显式
  传 `{"secure": false}`。
- `auth.auth_middleware(store, secret[, options])` 只负责认证门禁；
  `options.jwt` 传给 JWT 校验，`options.required=false` 时允许匿名。
- `auth.require_roles(store, secret, roles[, options])` 和
  `auth.require_permissions(store, secret, permissions[, options])` 会重新认证并
  检查 identity / claims 中的 `roles` / `permissions`；默认任一匹配，
  `{"all": true}` 要求全部匹配。
- `auth.has_role(identity, role)` / `auth.has_permission(identity, permission)`
  可用于 handler 内部判断。
- `auth.unauthorized_response([message])` / `auth.forbidden_response([message])`
  返回 401 / 403 JSON 错误响应；401 带 `WWW-Authenticate: Bearer`。

`SessionStore` 的操作是满足 `auth.SessionStoreApi` 的方法：`create` / `get` / `set` / `delete` / `rotate` / `cleanup`。函数参数可标注 `store: auth.SessionStoreApi` 做类型检查；原来的 callable 字段已改为方法，`cookie_name` 和 `ttl` 仍是公开数据字段，调用写法 `store.get(sid)` 不变。

## Named types

```text
StoreOptions  ttl, cookie_name, cache, prefix      (new_store)
JwtOptions    clock_skew, issuer ("iss"), audience ("aud"), subject ("sub")
Identity      user_id, roles, permissions, claims
              has_role(role) / has_permission(permission) / claim(name[, fallback])
```

Both the structs and equivalent dicts are accepted.


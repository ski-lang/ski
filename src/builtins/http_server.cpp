#include "http_server_internal.h"
#include "builtins_support.h"

#include "builtins_internal.h"
#include "fs_api.h"
#include "net_internal.h"
#include "path.h"
#include "path_option.h"
#include "platform.h"
#include "process_spawn.h"
#include "runtime_context.h"
#include "thread_channel.h"
#include "runtime_state.h"
#include "worker_pool.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

using ski::builtins_internal::free_args;

#if SKI_HAS_REUSE_PORT
#endif


using ski::builtins_internal::dict_get;

/* Public server options use std.server enums; internals keep the lower-case
 * names used by the scheduling logic and generated worker sources. */
bool read_server_model(value_t *value, std::string &out,
                              const char *who) {
    out = "fiber";
    if (!value || value->type == T_null)
        return true;
    int variant = -1;
    if (!builtin_enum_arg(value, "std.server", "Model", variant)) {
        yyerror("%s model must be std.server.Model", who);
        return false;
    }
    const std::string name = builtin_enum_variant_name(value);
    if (name == "Fiber") {
        out = "fiber";
        return true;
    }
    if (name == "Threads") {
        out = "threads";
        return true;
    }
    if (name == "Processes") {
        out = "processes";
        return true;
    }
    yyerror("%s model must be std.server.Model", who);
    return false;
}

bool read_server_strategy(value_t *value, std::string &out,
                                 const char *who) {
    out = "auto";
    if (!value || value->type == T_null)
        return true;
    int variant = -1;
    if (!builtin_enum_arg(value, "std.server", "Strategy", variant)) {
        yyerror("%s strategy must be std.server.Strategy", who);
        return false;
    }
    const std::string name = builtin_enum_variant_name(value);
    if (name == "Auto") {
        out = "auto";
        return true;
    }
    if (name == "Dispatch") {
        out = "dispatch";
        return true;
    }
    if (name == "ReusePort") {
        out = "reuse_port";
        return true;
    }
    yyerror("%s strategy must be std.server.Strategy", who);
    return false;
}

bool read_server_unsupported_policy(value_t *value, std::string &out,
                                           const char *who) {
    out = "error";
    if (!value || value->type == T_null)
        return true;
    int variant = -1;
    if (!builtin_enum_arg(value, "std.server", "UnsupportedPolicy",
                          variant)) {
        yyerror("%s on_unsupported must be std.server.UnsupportedPolicy",
                who);
        return false;
    }
    const std::string name = builtin_enum_variant_name(value);
    if (name == "Error") {
        out = "error";
        return true;
    }
    if (name == "Warn") {
        out = "warn";
        return true;
    }
    if (name == "Status501") {
        out = "501";
        return true;
    }
    yyerror("%s on_unsupported must be std.server.UnsupportedPolicy", who);
    return false;
}

value_t *server_model_enum(const std::string &model) {
    const char *variant = "Fiber";
    if (model == "threads")
        variant = "Threads";
    else if (model == "processes")
        variant = "Processes";
    return builtin_enum_value("std.server", "Model", variant);
}

value_t *server_strategy_enum(const std::string &strategy) {
    const char *variant = "Auto";
    if (strategy == "dispatch")
        variant = "Dispatch";
    else if (strategy == "reuse_port")
        variant = "ReusePort";
    return builtin_enum_value("std.server", "Strategy", variant);
}

value_t *http_protocol_enum(const std::string &protocol) {
    const char *variant = "Auto";
    if (protocol == "http1")
        variant = "Http1";
    else if (protocol == "http2")
        variant = "Http2";
    return builtin_enum_value("std.http", "Protocol", variant);
}

using ski::builtins_internal::dict_set;
/* Compatibility entry point for callers that only hold the payload. */
/* Compatibility entry point for callers that only hold the payload. */
std::shared_ptr<http_shared_state> map_shared_state_file(
    const std::string &path, bool create, std::string &error) {
#if defined(_WIN32)
    (void)path;
    (void)create;
    error = "shared state is not supported on this platform";
    return nullptr;
#else
    int fd = ::open(path.c_str(), O_RDWR | O_CREAT, 0600);
    if (fd < 0) {
        error = "cannot open shared state: " +
                std::string(std::strerror(errno));
        return nullptr;
    }
    if (::ftruncate(fd, (off_t)sizeof(http_shared_state)) != 0) {
        int saved = errno;
        ::close(fd);
        error = "cannot size shared state: " +
                std::string(std::strerror(saved));
        return nullptr;
    }
    void *memory = ::mmap(nullptr, sizeof(http_shared_state),
                          PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int saved = errno;
    ::close(fd);
    if (memory == MAP_FAILED) {
        error = "cannot map shared state: " +
                std::string(std::strerror(saved));
        return nullptr;
    }
    auto *state = reinterpret_cast<http_shared_state *>(memory);
    if (create)
        new (state) http_shared_state();
    return std::shared_ptr<http_shared_state>(
        state, [](http_shared_state *value) {
            ::munmap(value, sizeof(http_shared_state));
        });
#endif
}
std::shared_ptr<http_shared_state> http_server_map_shared_state_file(
    const std::string &path, bool create, std::string &error) {
    return map_shared_state_file(path, create, error);
}

std::string escape_ski_string(const std::string &text) {
    std::string out;
    for (char c : text) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out += c; break;
        }
    }
    return out;
}

#if SKI_HAS_REUSE_PORT
#ifdef SKI_ENABLE_TLS
static std::string tls_certs_source(
    const std::vector<ski_tls_server_options::sni_cert> &certs) {
    std::string out = "[";
    for (size_t i = 0; i < certs.size(); ++i) {
        if (i > 0)
            out += ", ";
        out += "{\"server_name\": \"" +
               escape_ski_string(certs[i].server_name) +
               "\", \"cert_path\": \"" +
               escape_ski_string(certs[i].cert_file) +
               "\", \"key_path\": \"" +
               escape_ski_string(certs[i].key_file) + "\"}";
    }
    out += "]";
    return out;
}
#endif

std::string make_reuse_port_bootstrap(
    const std::string &host, long long port,
    const std::string &script, const std::string &entry,
    long long max_requests, long long max_per_connection,
    long long idle_timeout_ms, long long max_connections,
    std::size_t max_header_bytes, std::size_t max_headers,
    std::size_t max_body_bytes, long long h2_max_concurrent_streams,
    const std::string &protocol, bool stream_request_body,
    const std::string &shared_path,
    const std::string &cert_file, const std::string &key_file,
    const std::string &client_ca_file, const std::string &client_auth,
    const std::vector<ski_tls_server_options::sni_cert> &sni_certs,
    bool unsupported_501, const std::string &unsupported_message) {
    (void)sni_certs;
    std::string source = "import std;\n";
    source += "let srv = std.server.new({\n";
    source += "  \"listen\": {\"host\": \"" + http_server_escape_ski_string(host) +
              "\", \"port\": " + std::to_string(port) + "},\n";
    if (!cert_file.empty()) {
        source += "  \"tls\": {\"cert_path\": \"" +
                  http_server_escape_ski_string(cert_file) + "\", \"key_path\": \"" +
                  http_server_escape_ski_string(key_file) + "\"";
        if (!client_ca_file.empty())
            source += ", \"client_ca_path\": \"" +
                      http_server_escape_ski_string(client_ca_file) + "\"";
        if (client_auth != "none")
            source += ", \"client_auth\": " +
                      std::string(ski_tls_server_options::client_auth_literal(
                          client_auth));
#ifdef SKI_ENABLE_TLS
        if (!sni_certs.empty())
            source += ", \"certs\": " + tls_certs_source(sni_certs);
#endif
        source += "},\n";
    }
    source += "  \"model\": std.server.Model.Threads,\n";
    source += "  \"strategy\": std.server.Strategy.ReusePort,\n";
    source += "  \"protocol\": \"" + http_server_escape_ski_string(protocol) +
              "\",\n";
    source += "  \"entry\": {\"script\": \"" +
              http_server_escape_ski_string(script) + "\", \"func\": \"" +
              http_server_escape_ski_string(entry) + "\"},\n";
    source += "  \"workers\": 1,\n";
    source += "  \"limits\": {\n";
    source += "    \"max_requests\": " + std::to_string(max_requests) +
              ",\n";
    source += "    \"max_per_connection\": " +
              std::to_string(max_per_connection) + ",\n";
    source += "    \"idle_timeout_ms\": " +
              std::to_string(idle_timeout_ms) + ",\n";
    source += "    \"max_connections\": " +
              std::to_string(max_connections) + ",\n";
    source += "    \"max_header_bytes\": " +
              std::to_string(max_header_bytes) + ",\n";
    source += "    \"max_headers\": " + std::to_string(max_headers) +
              ",\n";
    source += "    \"max_body_bytes\": " +
              std::to_string(max_body_bytes) + ",\n";
    source += "    \"h2_max_concurrent_streams\": " +
              std::to_string(h2_max_concurrent_streams) + "\n";
    source += "  },\n";
    source += "  \"stream_request_body\": ";
    source += stream_request_body ? "true" : "false";
    source += ",\n";
    source += "  \"options\": {\"defer_listen\": true, \"shared_state_path\": \"" +
              http_server_escape_ski_string(shared_path) + "\", \"unsupported_501\": ";
    source += unsupported_501 ? "true" : "false";
    source += ", \"unsupported_message\": \"" +
              http_server_escape_ski_string(unsupported_message) + "\"}\n";
    source += "});\n";
    source += "srv.start();\n";
    source += "std.console.write_line(\"ready\");\n";
    source += "std.io.flush(std.io.stdout);\n";
    source += "let served = srv.join();\n";
    source += "std.console.write_line(\"served=\" + str(served));\n";
    return source;
}
#endif

std::string make_worker_bootstrap(const std::string &script,
                                  const std::string &entry) {
    std::string source = R"(import std;

let pool = std.thread.pool(1, "@SCRIPT@", {"entry": "@ENTRY@"});
std.io.write_all(std.io.stdout, std.bytes.from_string(
    "{\"ready\":true,\"version\":1,\"protocol\":\"hybrid\"}\n"));
std.io.flush(std.io.stdout);

while (true) {
    let line: any = std.io.read_line(std.io.stdin);
    if (line == null) { break; }
    let request = std.json.parse(std.bytes.to_string(line));
    let body = std.bytes.from_string("");
    if (request["body_len"] > 0) {
        body = std.io.read_exact(std.io.stdin, request["body_len"]);
    }
    let req = {
        "method": request["params"][0],
        "path": request["params"][1],
        "headers": request["params"][2],
        "body": body,
        "http_major": 0,
        "http_minor": 0,
        "keep_alive": false,
        "remote_addr": null,
        "remote_port": 0
    };
    if ((request["params"]).length() > 3) {
        req["http_major"] = request["params"][3];
    }
    if ((request["params"]).length() > 4) {
        req["http_minor"] = request["params"][4];
    }
    if ((request["params"]).length() > 5) {
        req["keep_alive"] = request["params"][5];
    }
    if ((request["params"]).length() > 6) {
        req["remote_addr"] = request["params"][6];
    }
    if ((request["params"]).length() > 7) {
        req["remote_port"] = request["params"][7];
    }
    if ((request["params"]).length() > 8 &&
        std.type.kind_of(request["params"][8]) == "dict") {
        let context = request["params"][8];
        for (let key in std.dict.keys(context)) {
            req[key] = context[key];
        }
    }
    let future = pool.submit(req);
    let result = future.wait();
    if (result["ok"]) {
        let response = result["value"];
        let body_value = response["body"];
        let response_body = std.bytes.from_string("");
        if (std.type.name(body_value) == "bytes") {
            response_body = body_value;
        } else if (body_value != null) {
            response_body = std.bytes.from_string(str(body_value));
        }
        let reply = {"id": request["id"], "ok": true,
                     "result": {"status": response["status"],
                                "headers": response["headers"]},
                     "body_len": (response_body).length()};
        std.io.write_all(std.io.stdout,
            std.bytes.from_string(std.json.stringify(reply) + "\n"));
        std.io.write_all(std.io.stdout, response_body);
        std.io.flush(std.io.stdout);
    } else {
        let error_text = "worker handler failed";
        if (result["error"] != null) {
            error_text = str(result["error"]);
        }
        let reply = {"id": request["id"], "ok": false,
                     "error": error_text};
        std.io.write_all(std.io.stdout,
            std.bytes.from_string(std.json.stringify(reply) + "\n"));
        std.io.flush(std.io.stdout);
    }
}
)";
    const std::string script_marker = "@SCRIPT@";
    const std::string entry_marker = "@ENTRY@";
    auto replace_all = [&source](const std::string &marker,
                                 const std::string &value) {
        size_t pos = 0;
        while ((pos = source.find(marker, pos)) != std::string::npos) {
            source.replace(pos, marker.size(), value);
            pos += value.size();
        }
    };
    replace_all(script_marker, escape_ski_string(script));
    replace_all(entry_marker, escape_ski_string(entry));
    return source;
}

bool write_worker_bootstrap(const std::string &source, std::string &path,
                            std::string &error) {
    std::string directory;
    if (!platform_get_env("TEMP", directory) &&
        !platform_get_env("TMPDIR", directory))
        directory = ".";
    static std::atomic<unsigned long long> counter{0};
    unsigned long long serial = counter.fetch_add(1);
    unsigned long long stamp =
        (unsigned long long)std::chrono::steady_clock::now()
            .time_since_epoch()
            .count();
    path = directory + "/ski-http-worker-" + std::to_string(stamp) +
           "-" + std::to_string(serial) + ".ski";
    if (!platform_write_file(path, source, false, error))
        return false;
    return true;
}

std::string http_server_escape_ski_string(const std::string &text) {
    return escape_ski_string(text);
}

std::string http_server_make_worker_bootstrap(const std::string &script,
                                              const std::string &entry) {
    return make_worker_bootstrap(script, entry);
}

bool http_server_write_worker_bootstrap(const std::string &source,
                                        std::string &path,
                                        std::string &error) {
    return write_worker_bootstrap(source, path, error);
}

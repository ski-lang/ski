#include "typecheck_builtins.h"

#include "builtin_registry.h"
#include "builtin_ids.h"
#include "typecheck_types.h"

#include <initializer_list>
#include <vector>

namespace ski {
namespace typecheck {
namespace detail {

namespace {

const TypeNode *builtin_sig(
    std::initializer_list<const TypeNode *> params,
    const TypeNode *result) {
    std::vector<const TypeNode *> args(params);
    args.push_back(result);
    return type_container(TYPE_BUILTIN, args);
}

const TypeNode *num() { return type_builtin(TYPE_NUMBER); }
const TypeNode *integer() { return type_builtin(TYPE_INT); }
const TypeNode *real() { return type_builtin(TYPE_FLOAT); }
const TypeNode *boolean() { return type_builtin(TYPE_BOOL); }
const TypeNode *text() { return type_builtin(TYPE_STRING); }
const TypeNode *any_type() { return type_any(); }
const TypeNode *builtin_kind_type(builtins::builtin_kind kind) {
    switch (kind) {
        case builtins::builtin_kind::Number:
            return num();
        case builtins::builtin_kind::Int:
            return integer();
        case builtins::builtin_kind::Bool:
            return boolean();
        case builtins::builtin_kind::String:
            return text();
        case builtins::builtin_kind::Bytes:
            return type_builtin(TYPE_BYTES);
        case builtins::builtin_kind::Char:
            return type_builtin(TYPE_CHAR);
        case builtins::builtin_kind::Byte:
            return type_builtin(TYPE_BYTE);
        case builtins::builtin_kind::Any:
            return any_type();
    }
    return any_type();
}

const TypeNode *builtin_sig_from_spec(
    const builtins::builtin_signature &signature) {
    std::vector<const TypeNode *> args;
    for (std::uint8_t i = 0; i < signature.arity && i < 3; ++i)
        args.push_back(builtin_kind_type(signature.args[i]));
    args.push_back(builtin_kind_type(signature.result));
    return type_container(TYPE_BUILTIN, args);
}

const TypeNode *file_type() { return type_builtin(TYPE_FILE); }
const TypeNode *watcher_type() { return type_builtin(TYPE_FS_WATCHER); }
const TypeNode *stream_type() { return type_builtin(TYPE_STREAM); }
const TypeNode *bytes_type() { return type_builtin(TYPE_BYTES); }
const TypeNode *byte_order_type() {
    return type_named("std.bytes", "ByteOrder");
}
const TypeNode *address_family_type() {
    return type_named("std.net", "AddressFamily");
}
const TypeNode *multicast_action_type() {
    return type_named("std.net", "MulticastAction");
}
const TypeNode *tcp_socket_type() { return type_builtin(TYPE_TCP_SOCKET); }
const TypeNode *tcp_listener_type() {
    return type_builtin(TYPE_TCP_LISTENER);
}
const TypeNode *udp_socket_type() { return type_builtin(TYPE_UDP_SOCKET); }
const TypeNode *tensor_dtype_type() {
    return type_named("std.tensor", "DType");
}
const TypeNode *open_mode_type() {
    return type_named("std.fs", "OpenMode");
}
const TypeNode *seek_whence_type() {
    return type_named("std.io", "SeekWhence");
}
const TypeNode *encoding_error_mode_type() {
    return type_named("std.encoding", "ErrorMode");
}
const TypeNode *normalization_form_type() {
    return type_named("std.unicode", "NormalizationForm");
}
const TypeNode *stderr_mode_type() {
    return type_named("std.process", "StderrMode");
}
const TypeNode *tls_client_auth_type() {
    return type_named("std.tls", "ClientAuth");
}
const TypeNode *log_format_type() {
    return type_named("std.log", "Format");
}
const TypeNode *log_output_type() {
    return type_named("std.log", "Output");
}
const TypeNode *log_timezone_type() {
    return type_named("std.log", "TimeZone");
}
const TypeNode *log_on_error_type() {
    return type_named("std.log", "OnError");
}
const TypeNode *http_protocol_type() {
    return type_named("std.http", "Protocol");
}
const TypeNode *http_same_site_type() {
    return type_named("std.http", "SameSite");
}
const TypeNode *tensor_type() { return type_builtin(TYPE_TENSOR); }
const TypeNode *null_type() { return type_builtin(TYPE_NULL); }

const TypeNode *poly_var(const char *name) { return type_variable(name); }

const TypeNode *poly_list(const TypeNode *element) {
    return type_container(TYPE_LIST, {element});
}

const TypeNode *poly_dict(const TypeNode *key, const TypeNode *value) {
    return type_container(TYPE_DICT, {key, value});
}

const TypeNode *poly_set(const TypeNode *element) {
    return type_container(TYPE_SET, {element});
}

const TypeNode *poly_deque(const TypeNode *element) {
    return type_container(TYPE_DEQUE, {element});
}

const TypeNode *poly_heap(const TypeNode *element) {
    return type_container(TYPE_HEAP, {element});
}

const TypeNode *poly_task(const TypeNode *result) {
    return type_container(TYPE_TASK, {result});
}

const TypeNode *poly_generator(const TypeNode *element,
                               const TypeNode *send = nullptr) {
    return type_container(
        TYPE_GENERATOR,
        {element, send ? send : static_cast<const TypeNode *>(type_any())});
}

const TypeNode *poly_iterable(const TypeNode *element) {
    /* Protocol binding narrows built-in iterables; unknown implementations
     * fall back to `any` so first-class builtins stay gradual. */
    return type_container(
        TYPE_UNION,
        {type_named_generic("std.traits", "Iterable", {element}),
         type_any()});
}

const TypeNode *poly_builtin(
    std::initializer_list<const TypeNode *> params,
    const TypeNode *result, int optional_params = 0,
    bool variadic = false) {
    std::vector<const TypeNode *> args(params);
    args.push_back(result);
    return make_function_type(TYPE_BUILTIN, args, optional_params, variadic);
}

const TypeNode *poly_callback(
    std::initializer_list<const TypeNode *> params,
    const TypeNode *result) {
    std::vector<const TypeNode *> args(params);
    args.push_back(result);
    return type_container(TYPE_CALLABLE, args);
}

} // namespace

const TypeNode *builtin_polymorphic_type(const std::string &path) {
    const TypeNode *T = poly_var("T");
    const TypeNode *U = poly_var("U");
    const TypeNode *K = poly_var("K");
    const TypeNode *V = poly_var("V");
    const TypeNode *A = poly_var("A");
    const TypeNode *B = poly_var("B");
    const TypeNode *C = poly_var("C");

    const TypeNode *list_t = poly_list(T);
    const TypeNode *iterable_t = poly_iterable(T);
    const TypeNode *dict_kv = poly_dict(K, V);
    const TypeNode *set_t = poly_set(T);
    const TypeNode *deque_t = poly_deque(T);
    const TypeNode *heap_t = poly_heap(T);
    const TypeNode *integer_type = integer();
    const TypeNode *bool_type = boolean();

    if (path == "std.list.new")
        return poly_builtin({any_type()}, list_t, 1);
    if (path == "std.tuple.new")
        return poly_builtin(
            {any_type()},
            type_container(TYPE_TUPLE, {any_type(), any_type()}), 1);
    if (path == "std.tuple.length")
        return poly_builtin({any_type()}, integer_type);
    if (path == "std.tuple.iter")
        return poly_builtin({any_type()}, poly_generator(any_type()));
    if (path == "std.pair.new")
        return poly_builtin(
            {any_type(), any_type()},
            type_container(TYPE_PAIR, {any_type(), any_type()}), 1);
    if (path == "std.pair.length")
        return poly_builtin({any_type()}, integer_type);
    if (path == "std.pair.iter")
        return poly_builtin({any_type()}, poly_generator(any_type()));
    if (path == "std.list.length")
        return poly_builtin({list_t}, integer_type);
    if (path == "std.list.iter")
        return poly_builtin({list_t}, poly_generator(T));
    if (path == "std.list.slice")
        return poly_builtin({list_t, integer_type, integer_type}, list_t,
                            1);
    if (path == "std.list.contains")
        return poly_builtin({list_t, T}, bool_type);
    if (path == "std.list.index")
        return poly_builtin({list_t, T}, integer_type);
    if (path == "std.list.reverse" ||
        path == "std.list.reverse_in_place")
        return poly_builtin({list_t}, list_t);
    if (path == "std.list.sort" ||
        path == "std.list.sort_in_place")
        return poly_builtin({list_t, any_type()}, list_t, 1);
    if (path == "std.list.sort_desc")
        return poly_builtin({list_t}, list_t);
    if (path == "std.list.unique" ||
        path == "std.list.unique_in_place")
        return poly_builtin({list_t, poly_callback({T}, U)}, list_t,
                            1);
    if (path == "std.list.is_sorted")
        return poly_builtin({list_t, any_type()}, bool_type, 1);
    if (path == "std.list.append" ||
        path == "std.list.append_in_place")
        return poly_builtin({list_t, T}, list_t);
    if (path == "std.list.insert")
        return poly_builtin({list_t, integer_type, T}, list_t);
    if (path == "std.list.remove_at")
        return poly_builtin({list_t, integer_type}, list_t);
    if (path == "std.list.top_k")
        return poly_builtin({list_t, integer_type, any_type()}, list_t,
                            1);
    if (path == "std.list.map")
        return poly_builtin({list_t, poly_callback({T}, U)},
                            poly_list(U));
    if (path == "std.list.filter")
        return poly_builtin({list_t, poly_callback({T}, bool_type)},
                            list_t);
    if (path == "std.list.reduce")
        return poly_builtin(
            {list_t, poly_callback({A, T}, A), A}, A, 1);
    if (path == "std.list.sort_by")
        return poly_builtin(
            {list_t, poly_callback({T}, U), any_type()}, list_t, 1);
    if (path == "std.list.unique_by")
        return poly_builtin({list_t, poly_callback({T}, U)}, list_t);
    if (path == "std.list.group_by")
        return poly_builtin({list_t, poly_callback({T}, K)},
                            poly_dict(K, list_t));
    if (path == "std.list.chunk")
        return poly_builtin({list_t, integer_type},
                            poly_list(poly_list(T)));
    if (path == "std.list.window")
        return poly_builtin({list_t, integer_type, integer_type},
                            poly_list(poly_list(T)), 1);
    if (path == "std.list.zip")
        return poly_builtin(
            {list_t, poly_list(U)},
            poly_list(type_container(TYPE_PAIR, {T, U})), 0, true);
    if (path == "std.list.binary_search")
        return poly_builtin(
            {list_t, T, any_type()},
            poly_dict(text(), any_type()), 1);

    if (path == "std.iter.map")
        return poly_builtin({iterable_t, poly_callback({T}, U)},
                            poly_generator(U));
    if (path == "std.iter.filter")
        return poly_builtin({iterable_t, poly_callback({T}, bool_type)},
                            poly_generator(T));
    if (path == "std.iter.take" || path == "std.iter.drop")
        return poly_builtin({iterable_t, integer_type}, poly_generator(T));
    if (path == "std.iter.enumerate")
        return poly_builtin(
            {iterable_t},
            poly_generator(type_container(TYPE_PAIR, {integer_type, T})));
    if (path == "std.iter.collect")
        return poly_builtin({iterable_t}, poly_list(T));
    if (path == "std.iter.elements")
        return poly_builtin({any_type()}, poly_generator(T));
    if (path == "std.iter.keys")
        return poly_builtin({dict_kv}, poly_generator(K));
    if (path == "std.iter.values")
        return poly_builtin({dict_kv}, poly_generator(V));
    if (path == "std.iter.items")
        return poly_builtin(
            {dict_kv},
            poly_generator(type_container(TYPE_PAIR, {K, V})));
    if (path == "std.iter.for_each")
        return poly_builtin({any_type(), any_type()},
                            type_builtin(TYPE_NULL));

    if (path == "std.ref.set") {
        const TypeNode *ref_t = type_container(TYPE_REF, {T});
        return poly_builtin({ref_t, T}, type_builtin(TYPE_NULL));
    }
    if (path == "std.ref.upgrade") {
        const TypeNode *ref_t = type_container(TYPE_REF, {T});
        const TypeNode *weak_t = type_container(TYPE_WEAK, {T});
        return poly_builtin({type_nullable(weak_t)},
                            type_nullable(ref_t));
    }
    if (path == "std.ref.snapshot" || path == "std.ref.get")
        return poly_builtin({any_type()}, any_type());

    if (path == "std.fn.compose")
        return poly_builtin(
            {poly_callback({B}, C), poly_callback({A}, B)},
            poly_callback({A}, C));
    if (path == "std.fn.pipe")
        return poly_builtin(
            {poly_callback({A}, B), poly_callback({B}, C)},
            poly_callback({A}, C));

    if (path == "std.task.launch")
        return poly_builtin({poly_callback({}, T)}, poly_task(T));
    if (path == "std.task.wait")
        return poly_builtin({poly_task(T), integer_type}, T, 1);
    if (path == "std.task.wait_all")
        return poly_builtin(
            {poly_list(poly_task(T)), integer_type}, poly_list(T), 1);
    if (path == "std.task.done" || path == "std.task.cancel")
        return poly_builtin({poly_task(T)}, bool_type);
    if (path == "std.task.detach")
        return poly_builtin({poly_task(T)}, poly_task(T));
    if (path == "std.task.sleep")
        return poly_builtin({integer_type},
                            poly_task(type_builtin(TYPE_NULL)));
    if (path == "std.task.yield")
        return poly_builtin({}, poly_task(type_builtin(TYPE_NULL)));
    if (path == "std.task.in_fiber")
        return builtin_sig({}, bool_type);
    if (path == "std.task.select")
        return poly_builtin(
            {poly_list(poly_task(T)), integer_type},
            poly_dict(text(), any_type()), 1);

    const TypeNode *error_type = type_builtin(TYPE_ERROR);
    const TypeNode *result_t =
        type_container(TYPE_RESULT, {T, error_type});
    if (path == "std.task.catch")
        return poly_builtin({poly_task(T)}, poly_task(result_t));
    if (path == "std.task.try_wait")
        return poly_builtin({poly_task(T), integer_type}, result_t, 1);
    if (path == "std.task.try_wait_all")
        return poly_builtin(
            {poly_list(poly_task(T)), integer_type},
            type_container(TYPE_RESULT, {poly_list(T), error_type}), 1);
    if (path == "std.task.timeout")
        return poly_builtin({poly_task(T), integer_type}, result_t);
    if (path == "std.task.retry")
        return poly_builtin(
            {poly_callback({}, any_type()),
             poly_dict(text(), any_type())},
            poly_task(any_type()), 1);
    if (path == "std.task.rate_limit")
        return poly_builtin({type_builtin(TYPE_NUMBER),
                             type_builtin(TYPE_NUMBER)},
                            type_builtin(TYPE_USERDATA));
    if (path == "std.task.acquire")
        return poly_builtin({type_builtin(TYPE_USERDATA), integer_type},
                            bool_type, 1);
    if (path == "std.task.bounded_parallel_map")
        return poly_builtin(
            {poly_list(T), integer_type, poly_callback({T}, any_type())},
            poly_list(type_container(TYPE_RESULT,
                                     {any_type(), error_type})));

    if (path == "std.generator.next")
        return poly_builtin(
            {poly_generator(T, U), U},
            poly_dict(text(), T), 1);
    if (path == "std.generator.done" ||
        path == "std.generator.close")
        return poly_builtin({poly_generator(T)}, bool_type);

    const TypeNode *tcp_socket_type = type_builtin(TYPE_TCP_SOCKET);
    const TypeNode *tcp_listener_type = type_builtin(TYPE_TCP_LISTENER);
    const TypeNode *udp_socket_type = type_builtin(TYPE_UDP_SOCKET);
    const TypeNode *websocket_type = type_builtin(TYPE_WEBSOCKET);
    const TypeNode *socket_type = type_builtin(TYPE_SOCKET);
    const TypeNode *listener_type = type_builtin(TYPE_LISTENER);
    const TypeNode *stream_type = type_builtin(TYPE_STREAM);
    const TypeNode *bytes_type = type_builtin(TYPE_BYTES);
    const TypeNode *null_type = type_builtin(TYPE_NULL);
    const TypeNode *dict_any = poly_dict(text(), any_type());

    if (path == "std.io.read")
        return poly_builtin({stream_type, integer_type, dict_any},
                            type_nullable(bytes_type), 1);
    if (path == "std.io.read_exact")
        return poly_builtin({stream_type, integer_type, dict_any},
                            bytes_type, 1);
    if (path == "std.io.read_all")
        return poly_builtin({stream_type, dict_any}, bytes_type, 1);
    if (path == "std.io.read_line")
        return poly_builtin({stream_type, dict_any},
                            type_nullable(bytes_type), 1);
    if (path == "std.io.read_text")
        return poly_builtin({stream_type, integer_type, dict_any},
                            type_nullable(text()), 1);
    if (path == "std.io.read_line_text")
        return poly_builtin({stream_type, dict_any},
                            type_nullable(text()), 1);
    if (path == "std.io.write" || path == "std.io.write_all")
        return poly_builtin({stream_type, bytes_type, dict_any},
                            integer_type, 1);
    if (path == "std.io.write_text")
        return poly_builtin({stream_type, text(), dict_any},
                            integer_type, 1);
    if (path == "std.io.flush")
        return poly_builtin({stream_type}, null_type);
    if (path == "std.io.close")
        return poly_builtin({stream_type}, bool_type);
    if (path == "std.io.eof" || path == "std.io.readable" ||
        path == "std.io.writable" || path == "std.io.seekable")
        return poly_builtin({stream_type}, bool_type);
    if (path == "std.io.seek")
        return poly_builtin({stream_type, integer_type, dict_any},
                            integer_type, 1);
    if (path == "std.io.tell")
        return poly_builtin({stream_type}, integer_type);
    if (path == "std.io.copy")
        return poly_builtin({stream_type, stream_type, dict_any},
                            integer_type, 1);

    if (path == "std.fs.read_bytes" ||
        path == "std.fs.read_bytes_async")
        return poly_builtin({text(), dict_any}, bytes_type, 1);
    if (path == "std.fs.read_text" ||
        path == "std.fs.read_text_async")
        return poly_builtin({text(), dict_any}, text(), 1);
    if (path == "std.fs.write_bytes" ||
        path == "std.fs.write_bytes_async" ||
        path == "std.fs.append_bytes" ||
        path == "std.fs.append_bytes_async")
        return poly_builtin({text(), bytes_type, dict_any},
                            integer_type, 1);
    if (path == "std.fs.write_text" ||
        path == "std.fs.write_text_async" ||
        path == "std.fs.append_text" ||
        path == "std.fs.append_text_async")
        return poly_builtin({text(), text(), dict_any},
                            integer_type, 1);
    if (path == "std.fs.exists")
        return poly_builtin({text()}, bool_type);
    if (path == "std.fs.exists_async")
        return poly_builtin({text(), dict_any}, bool_type, 1);
    if (path == "std.fs.listdir" ||
        path == "std.fs.listdir_async")
        return poly_builtin({text(), dict_any},
                            poly_list(text()), 1);
    if (path == "std.fs.stat" || path == "std.fs.stat_async")
        return poly_builtin({text(), dict_any}, dict_any, 1);
    if (path == "std.fs.mkdir" || path == "std.fs.mkdir_async" ||
        path == "std.fs.remove" || path == "std.fs.remove_async")
        return poly_builtin({text(), dict_any}, bool_type, 1);
    if (path == "std.fs.rename" || path == "std.fs.rename_async")
        return poly_builtin({text(), text(), dict_any},
                            null_type, 1);
    if (path == "std.fs.copy" || path == "std.fs.copy_async")
        return poly_builtin({text(), text(), dict_any},
                            integer_type, 1);
    if (path == "std.fs.cwd")
        return poly_builtin({}, text());
    if (path == "std.fs.chdir")
        return poly_builtin({text()}, null_type);
    if (path == "std.fs.glob" || path == "std.fs.glob_async")
        return poly_builtin({text(), dict_any},
                            poly_list(text()), 1);
    if (path == "std.fs.which" || path == "std.fs.which_async")
        return poly_builtin({text(), dict_any},
                            type_nullable(text()), 1);
    if (path == "std.fs.mkdtemp" ||
        path == "std.fs.mkdtemp_async")
        return poly_builtin({dict_any}, text(), 1);

    if (path == "std.bytes.byte_order")
        return poly_builtin({text()}, byte_order_type());
    if (path == "std.bytes.find")
        return poly_builtin(
            {bytes_type, any_type(), integer_type}, integer_type, 1);
    if (path == "std.bytes.view" || path == "std.bytes.slice")
        return poly_builtin(
            {bytes_type, integer_type, integer_type}, bytes_type, 1);
    if (path == "std.bytes.from_f16" ||
        path == "std.bytes.from_f32" ||
        path == "std.bytes.from_f64" ||
        path == "std.bytes.from_bf16")
        return poly_builtin(
            {type_builtin(TYPE_NUMBER), byte_order_type()},
            bytes_type, 1);
    if (path == "std.bytes.from_i32")
        return poly_builtin(
            {integer_type, byte_order_type()}, bytes_type, 1);
    if (path == "std.bytes.from_int")
        return poly_builtin(
            {integer_type, integer_type, byte_order_type()},
            bytes_type, 1);
    if (path == "std.bytes.from_byte")
        return poly_builtin({any_type()}, bytes_type);
    if (path == "std.bytes.to_int")
        return poly_builtin(
            {bytes_type, integer_type, byte_order_type(), integer_type,
             bool_type},
            integer_type, 2);

    if (path == "std.string.join")
        return poly_builtin({poly_list(any_type()), text()}, text());
    if (path == "std.string.split")
        return poly_builtin({text(), text()},
                            poly_list(text()), 1);
    if (path == "std.string.format")
        return poly_builtin({any_type()}, text(), 0, true);

    if (path == "std.net.close")
        return poly_builtin({any_type()}, null_type);
    if (path == "std.process.stderr_mode")
        return poly_builtin({text()}, stderr_mode_type());

    if (path == "std.net.address_family")
        return poly_builtin({text()}, address_family_type());
    if (path == "std.net.tcp_connect_async")
        return poly_builtin(
            {text(), integer_type, integer_type, address_family_type()},
            tcp_socket_type, 2);
    if (path == "std.net.tcp_listen_async")
        return poly_builtin(
            {text(), integer_type, integer_type, address_family_type(),
             dict_any},
            tcp_listener_type, 2);
    if (path == "std.net.tcp_accept_async")
        return poly_builtin({listener_type, integer_type},
                            tcp_socket_type, 1);
    if (path == "std.net.tcp_send_async")
        return poly_builtin({tcp_socket_type, any_type(), integer_type},
                            integer_type, 1);
    if (path == "std.net.tcp_recv_async")
        return poly_builtin(
            {tcp_socket_type, integer_type, integer_type},
            bytes_type, 1);
    if (path == "std.net.resolve_async")
        return poly_builtin(
            {text(), integer_type, address_family_type()},
            poly_list(dict_any), 2);
    if (path == "std.net.tcp_shutdown_async")
        return poly_builtin({tcp_socket_type, integer_type},
                            null_type, 1);

    if (path == "std.net.tcp_connect")
        return poly_builtin(
            {text(), integer_type, integer_type, address_family_type()},
            tcp_socket_type, 2);
    if (path == "std.net.tcp_listen")
        return poly_builtin(
            {text(), integer_type, integer_type, address_family_type(),
             dict_any},
            tcp_listener_type, 3);
    if (path == "std.net.tcp_accept")
        return poly_builtin({listener_type, integer_type}, tcp_socket_type, 1);
    if (path == "std.net.tcp_send")
        return poly_builtin({tcp_socket_type, any_type(), integer_type},
                            integer_type, 1);
    if (path == "std.net.tcp_recv")
        return poly_builtin({tcp_socket_type, integer_type, integer_type},
                            bytes_type, 1);
    if (path == "std.net.resolve")
        return poly_builtin(
            {text(), integer_type, address_family_type()},
            poly_list(dict_any), 2);
    if (path == "std.net.tcp_shutdown")
        return poly_builtin({tcp_socket_type, integer_type}, null_type, 1);
    if (path == "std.net.local_addr")
        return poly_builtin({socket_type}, dict_any);
    if (path == "std.net.tcp_peer_addr")
        return poly_builtin({tcp_socket_type}, dict_any);

    const TypeNode *udp_datagram = poly_dict(text(), any_type());
    if (path == "std.net.udp_open")
        return poly_builtin({address_family_type()}, udp_socket_type, 1);
    if (path == "std.net.udp_bind")
        return poly_builtin(
            {text(), integer_type, integer_type, address_family_type(),
             dict_any},
            udp_socket_type, 3);
    if (path == "std.net.udp_bind_async")
        return poly_builtin(
            {text(), integer_type, integer_type, address_family_type(),
             dict_any},
            udp_socket_type, 3);
    if (path == "std.net.udp_sendto")
        return poly_builtin(
            {udp_socket_type, any_type(), text(), integer_type,
             integer_type, address_family_type()},
            integer_type, 2);
    if (path == "std.net.udp_sendto_async")
        return poly_builtin(
            {udp_socket_type, any_type(), text(), integer_type,
             integer_type, address_family_type()},
            integer_type, 2);
    if (path == "std.net.udp_recvfrom")
        return poly_builtin({udp_socket_type, integer_type, integer_type},
                            udp_datagram, 1);
    if (path == "std.net.udp_recvfrom_async")
        return poly_builtin({udp_socket_type, integer_type, integer_type},
                            udp_datagram, 1);
    if (path == "std.net.udp_set_broadcast" ||
        path == "std.net.udp_set_multicast_loop")
        return poly_builtin({udp_socket_type, bool_type}, null_type);
    if (path == "std.net.udp_set_ttl" ||
        path == "std.net.udp_set_multicast_ttl")
        return poly_builtin({udp_socket_type, integer_type}, null_type);
    if (path == "std.net.udp_set_membership")
        return poly_builtin(
            {udp_socket_type, text(), text(), multicast_action_type()},
            null_type);

    if (path == "std.io.read_async")
        return poly_builtin({stream_type, integer_type, dict_any},
                            type_nullable(bytes_type), 1);
    if (path == "std.io.read_exact_async")
        return poly_builtin({stream_type, integer_type, dict_any},
                            bytes_type, 1);
    if (path == "std.io.read_all_async")
        return poly_builtin({stream_type, dict_any},
                            bytes_type, 1);
    if (path == "std.io.read_line_async")
        return poly_builtin({stream_type, dict_any},
                            type_nullable(bytes_type), 1);
    if (path == "std.io.read_text_async")
        return poly_builtin({stream_type, integer_type, dict_any},
                            type_nullable(text()), 1);
    if (path == "std.io.read_line_text_async")
        return poly_builtin({stream_type, dict_any},
                            type_nullable(text()), 1);
    if (path == "std.io.write_async")
        return poly_builtin({stream_type, bytes_type, dict_any},
                            integer_type, 1);
    if (path == "std.io.write_all_async")
        return poly_builtin({stream_type, bytes_type, dict_any},
                            integer_type, 1);
    if (path == "std.io.write_text_async")
        return poly_builtin({stream_type, text(), dict_any},
                            integer_type, 1);
    if (path == "std.io.copy_async")
        return poly_builtin({stream_type, stream_type, dict_any},
                            integer_type, 1);
    if (path == "std.io.flush_async")
        return poly_builtin({stream_type, dict_any},
                            null_type, 1);
    if (path == "std.io.close_async")
        return poly_builtin({stream_type, dict_any},
                            bool_type, 1);
    if (path == "std.io.buffered")
        return poly_builtin({stream_type, dict_any}, stream_type, 1);
    if (path == "std.io.select")
        return poly_builtin(
            {poly_list(stream_type), integer_type},
            poly_dict(text(), any_type()), 1);
    if (path == "std.fs.open")
        return poly_builtin({text(), open_mode_type(), dict_any},
                            file_type(), 1);
    if (path == "std.fs.open_mode")
        return builtin_sig({text()}, open_mode_type());
    if (path == "std.fs.watch")
        return poly_builtin({text(), dict_any}, watcher_type(), 1);

    if (path == "std.http.request_async")
        return poly_builtin({text(), text(), dict_any},
                            dict_any, 1);
    if (path == "std.http.get_async")
        return poly_builtin({text(), dict_any}, dict_any, 1);
    if (path == "std.http.post_async")
        return poly_builtin({text(), any_type(), dict_any},
                            dict_any, 2);
    if (path == "std.http.request_many_async")
        return poly_builtin({poly_list(any_type()), dict_any},
                            poly_list(dict_any), 1);
    if (path == "std.http.accept_async")
        return poly_builtin({dict_any, integer_type},
                            dict_any, 1);

    if (path == "std.websocket.connect_async")
        return poly_builtin({text(), dict_any},
                            websocket_type, 1);
    if (path == "std.websocket.send_async")
        return poly_builtin({websocket_type, any_type(), integer_type},
                            bool_type, 1);
    if (path == "std.websocket.receive_async")
        return poly_builtin({websocket_type, integer_type},
                            dict_any, 1);

    if (path == "std.dict.new")
        return poly_builtin({any_type()}, dict_kv, 1);
    if (path == "std.dict.length")
        return poly_builtin({dict_kv}, integer_type);
    if (path == "std.set.length")
        return poly_builtin({set_t}, integer_type);
    if (path == "std.deque.length")
        return poly_builtin({deque_t}, integer_type);
    if (path == "std.heap.length")
        return poly_builtin({heap_t}, integer_type);
    if (path == "std.dict.has")
        return poly_builtin({dict_kv, K}, bool_type);
    if (path == "std.dict.keys")
        return poly_builtin({dict_kv}, poly_list(K));
    if (path == "std.dict.values")
        return poly_builtin({dict_kv}, poly_list(V));
    if (path == "std.dict.items")
        return poly_builtin(
            {dict_kv},
            poly_list(type_container(TYPE_PAIR, {K, V})));
    if (path == "std.dict.iter" || path == "std.dict.iter_items")
        return poly_builtin(
            {dict_kv},
            poly_generator(type_container(TYPE_PAIR, {K, V})));
    if (path == "std.dict.iter_keys")
        return poly_builtin({dict_kv}, poly_generator(K));
    if (path == "std.dict.iter_values")
        return poly_builtin({dict_kv}, poly_generator(V));
    if (path == "std.dict.delete" ||
        path == "std.dict.delete_in_place")
        return poly_builtin({dict_kv, K}, dict_kv);
    if (path == "std.dict.merge")
        return poly_builtin({dict_kv, dict_kv}, dict_kv);
    if (path == "std.dict.index_by")
        return poly_builtin({poly_list(T), poly_callback({T}, K)},
                            poly_dict(K, T));

    if (path == "std.set.from_list")
        return poly_builtin({list_t}, set_t);
    if (path == "std.set.add" || path == "std.set.remove")
        return poly_builtin({set_t, T}, set_t);
    if (path == "std.set.has")
        return poly_builtin({set_t, T}, bool_type);
    if (path == "std.set.size")
        return poly_builtin({set_t}, integer_type);
    if (path == "std.set.iter")
        return poly_builtin({set_t}, poly_generator(T));
    if (path == "std.set.values")
        return poly_builtin({set_t}, poly_list(T));
    if (path == "std.set.union" || path == "std.set.intersect" ||
        path == "std.set.difference")
        return poly_builtin({set_t, set_t}, set_t);
    if (path == "std.set.is_subset")
        return poly_builtin({set_t, set_t}, bool_type);

    if (path == "std.deque.from_list")
        return poly_builtin({list_t}, deque_t);
    if (path == "std.deque.size")
        return poly_builtin({deque_t}, integer_type);
    if (path == "std.deque.iter")
        return poly_builtin({deque_t}, poly_generator(T));
    if (path == "std.deque.push_front" || path == "std.deque.push_back")
        return poly_builtin({deque_t, T}, deque_t);
    if (path == "std.deque.peek_front" ||
        path == "std.deque.peek_back")
        return poly_builtin({deque_t}, type_nullable(T));
    if (path == "std.deque.pop_front" ||
        path == "std.deque.pop_back")
        return poly_builtin({deque_t}, poly_dict(text(), any_type()));
    if (path == "std.deque.to_list")
        return poly_builtin({deque_t}, poly_list(T));

    if (path == "std.heap.new")
        return poly_builtin({poly_callback({T, T}, bool_type)}, heap_t);
    if (path == "std.heap.from_list")
        return poly_builtin(
            {list_t, poly_callback({T, T}, bool_type)}, heap_t);
    if (path == "std.heap.size")
        return poly_builtin({heap_t}, integer_type);
    if (path == "std.heap.iter")
        return poly_builtin({heap_t}, poly_generator(T));
    if (path == "std.heap.push")
        return poly_builtin({heap_t, T}, heap_t);
    if (path == "std.heap.peek")
        return poly_builtin({heap_t}, type_nullable(T));
    if (path == "std.heap.pop")
        return poly_builtin({heap_t}, poly_dict(text(), any_type()));
    if (path == "std.heap.to_list")
        return poly_builtin({heap_t}, poly_list(T));
    if (path == "std.bytes.extend_in_place")
        return poly_builtin({type_builtin(TYPE_BYTES), any_type()},
                            type_builtin(TYPE_BYTES));

    return NULL;
}

const TypeNode *builtin_function_type(int functype) {
    if (const builtins::builtin_spec *spec =
            builtins::find_builtin_spec(functype)) {
        if (spec->signature)
            return builtin_sig_from_spec(*spec->signature);
    }
    const TypeNode *dict_any = poly_dict(text(), any_type());
    const TypeNode *T = poly_var("T");
    switch (functype) {
        case B_task_select:
            return poly_builtin(
                {poly_list(poly_task(T)), integer()}, dict_any, 1);
        case B_io_select:
            return poly_builtin(
                {poly_list(type_builtin(TYPE_STREAM)), integer()},
                dict_any, 1);
        case B_meta_type_info:
        case B_meta_generic_info:
            return builtin_sig({any_type()},
                               poly_dict(text(), any_type()));
        case B_meta_fields:
        case B_meta_variants:
        case B_meta_methods:
        case B_meta_protocols:
        case B_meta_type_args:
        case B_meta_type_params:
            return builtin_sig({any_type()}, poly_list(any_type()));
        case B_meta_implements:
            return builtin_sig({any_type(), any_type()}, boolean());
        case B_meta_has_type:
            return builtin_sig({any_type()}, boolean());
        case B_meta_has_method:
        case B_meta_has_field:
            return builtin_sig({any_type(), text()}, boolean());
        case B_pow_numeric:
            return builtin_sig({num(), num()}, num());
        case B_complex_exp:
        case B_complex_log:
        case B_complex_sqrt:
        case B_complex_sin:
        case B_complex_cos:
        case B_complex_tan:
        case B_complex_sinh:
        case B_complex_cosh:
        case B_complex_tanh:
            return builtin_sig(
                {num(), num()},
                type_container(TYPE_PAIR, {real(), real()}));
        case B_complex_pow:
            return builtin_sig(
                {num(), num(), num(), num()},
                type_container(TYPE_PAIR, {real(), real()}));
        case B_tensor_zeros:
            return poly_builtin(
                {poly_list(integer()), tensor_dtype_type(), text()},
                tensor_type(), 2);
        case B_tensor_full:
            return poly_builtin(
                {poly_list(integer()), num(), tensor_dtype_type(), text()},
                tensor_type(), 2);
        case B_tensor_from_list:
            return poly_builtin(
                {any_type(), tensor_dtype_type(), text()}, tensor_type(), 2);
        case B_tensor_copy:
            return builtin_sig({tensor_type()}, tensor_type());
        case B_tensor_shape:
        case B_tensor_strides:
            return builtin_sig({tensor_type()}, poly_list(integer()));
        case B_tensor_rank:
        case B_tensor_numel:
            return builtin_sig({tensor_type()}, integer());
        case B_tensor_dtype:
            return builtin_sig({tensor_type()}, tensor_dtype_type());
        case B_tensor_dtype_name:
            return builtin_sig({tensor_type()}, text());
        case B_tensor_dtype_from_string:
            return builtin_sig({text()}, tensor_dtype_type());
        case B_tensor_is_contiguous:
            return builtin_sig({tensor_type()}, boolean());
        case B_tensor_get:
            return builtin_sig({tensor_type(), integer()}, num());
        case B_tensor_set:
            return builtin_sig({tensor_type(), integer(), num()},
                               tensor_type());
        case B_tensor_set_many:
            return builtin_sig(
                {tensor_type(), any_type(), any_type()}, tensor_type());
        case B_tensor_set_slice:
        case B_tensor_set_slice_in_place:
            return builtin_sig(
                {tensor_type(), integer(), integer(), integer(), any_type()},
                tensor_type());
        case B_tensor_add_assign:
        case B_tensor_sub_assign:
        case B_tensor_mul_assign:
        case B_tensor_div_assign:
            return builtin_sig({tensor_type(), tensor_type()},
                               tensor_type());
        case B_tensor_scale_assign:
        case B_tensor_fill_in_place:
            return builtin_sig({tensor_type(), num()}, tensor_type());
        case B_tensor_clamp_assign:
            return builtin_sig({tensor_type(), num(), num()},
                               tensor_type());
        case B_tensor_abs_assign:
            return builtin_sig({tensor_type()}, tensor_type());
        case B_tensor_set_at:
            return builtin_sig(
                {tensor_type(), poly_list(integer()), num()},
                tensor_type());
        case B_tensor_set_many_at:
            return builtin_sig(
                {tensor_type(), poly_list(poly_list(integer())), any_type()},
                tensor_type());
        case B_tensor_get_pair:
            return builtin_sig({tensor_type(), integer()},
                               type_container(TYPE_PAIR, {real(), real()}));
        case B_tensor_set_pair:
            return builtin_sig(
                {tensor_type(), integer(), num(), num()}, tensor_type());
        case B_tensor_real:
        case B_tensor_imag:
        case B_tensor_conj:
            return builtin_sig({tensor_type()}, tensor_type());
        case B_tensor_from_parts:
            return builtin_sig({tensor_type(), tensor_type()}, tensor_type());
        case B_tensor_bmm:
            return builtin_sig({tensor_type(), tensor_type()}, tensor_type());
        case B_tensor_broadcast_to:
            return builtin_sig({tensor_type(), poly_list(integer())},
                               tensor_type());
        case B_tensor_concat:
            return builtin_sig({poly_list(tensor_type()), integer()},
                               tensor_type());
        case B_tensor_split:
            return builtin_sig({tensor_type(), integer(), integer()},
                               poly_list(tensor_type()));
        case B_tensor_gather:
            return builtin_sig({tensor_type(), tensor_type(), integer()},
                               tensor_type());
        case B_tensor_quantize_symmetric:
            return poly_builtin({tensor_type(), integer()},
                                poly_list(tensor_type()), 1);
        case B_tensor_quantize_symmetric_axis:
            return poly_builtin({tensor_type(), integer(), integer()},
                                poly_list(tensor_type()), 2);
        case B_tensor_dequantize_symmetric:
            return poly_builtin(
                {tensor_type(), tensor_type(), integer(),
                 tensor_dtype_type()},
                tensor_type(), 3);
        case B_tensor_unfold2d:
            return poly_builtin(
                {tensor_type(), integer(), integer(), integer(), integer(),
                 integer(), integer()},
                tensor_type(), 3);
        case B_tensor_matmul_i8_scaled:
            return poly_builtin(
                {tensor_type(), tensor_type(), tensor_type(), integer(),
                 type_nullable(tensor_type()), tensor_dtype_type()},
                tensor_type(), 4);
        case B_tensor_conv2d_i8_scaled:
            return poly_builtin(
                {tensor_type(), tensor_type(), tensor_type(), integer(),
                 integer(), integer(), integer(),
                 type_nullable(tensor_type()), tensor_dtype_type()},
                tensor_type(), 3);
        case B_tensor_to_list:
            return builtin_sig({tensor_type()}, poly_list(any_type()));
        case B_tensor_slice:
            return poly_builtin(
                {tensor_type(), integer(), integer(), integer(), integer()},
                tensor_type(), 1);
        case B_tensor_transpose:
        case B_tensor_contiguous:
            return builtin_sig({tensor_type()}, tensor_type());
        case B_tensor_reshape:
            return builtin_sig(
                {tensor_type(), poly_list(integer())}, tensor_type());
        case B_tensor_astype:
            return builtin_sig({tensor_type(), tensor_dtype_type()},
                               tensor_type());
        case B_tensor_add:
        case B_tensor_sub:
        case B_tensor_mul:
        case B_tensor_div:
            return builtin_sig({tensor_type(), tensor_type()}, tensor_type());
        case B_tensor_neg:
            return builtin_sig({tensor_type()}, tensor_type());
        case B_tensor_scale:
            return builtin_sig({tensor_type(), num()}, tensor_type());
        case B_tensor_sum:
        case B_tensor_mean:
        case B_tensor_min:
        case B_tensor_max:
            return builtin_sig({tensor_type()}, num());
        case B_tensor_sum_squares:
        case B_tensor_max_abs:
            return builtin_sig({tensor_type()}, num());
        case B_tensor_attention:
            return poly_builtin(
                {tensor_type(), tensor_type(), tensor_type(),
                 type_nullable(tensor_type()), type_nullable(num()),
                 boolean(), integer(), type_nullable(tensor_type())},
                tensor_type(), 3);
        case B_tensor_attention_backward:
            return poly_builtin(
                {tensor_type(), tensor_type(), tensor_type(),
                 tensor_type(), tensor_type(),
                 type_nullable(tensor_type()),
                 type_nullable(tensor_type()), type_nullable(num()),
                 boolean(), integer()},
                poly_list(tensor_type()), 5);
        case B_tensor_cross_entropy:
            return builtin_sig({tensor_type(), tensor_type()}, num());
        case B_tensor_add_bias:
            return builtin_sig({tensor_type(), tensor_type()},
                               tensor_type());
        case B_tensor_lerp_assign:
            return builtin_sig(
                {tensor_type(), tensor_type(), num(), num()},
                tensor_type());
        case B_tensor_mul_add:
            return builtin_sig(
                {tensor_type(), tensor_type(), tensor_type()},
                tensor_type());
        case B_tensor_scale_add:
            return builtin_sig(
                {tensor_type(), num(), num()}, tensor_type());
        case B_tensor_matmul_epilogue:
            return poly_builtin(
                {tensor_type(), tensor_type(),
                 type_nullable(tensor_type()), integer()},
                tensor_type(), 2);
        case B_tensor_layer_norm:
            return poly_builtin(
                {tensor_type(), num(), type_nullable(tensor_type()),
                 type_nullable(tensor_type()),
                 type_nullable(tensor_type())},
                tensor_type(), 1);
        case B_tensor_rms_norm:
            return poly_builtin(
                {tensor_type(), num(), type_nullable(tensor_type())},
                tensor_type(), 1);
        case B_tensor_sum_axis:
        case B_tensor_mean_axis:
        case B_tensor_min_axis:
        case B_tensor_max_axis:
        case B_tensor_argmax_axis:
        case B_tensor_argmin_axis:
            return poly_builtin(
                {tensor_type(), integer(), boolean()}, tensor_type(), 1);
        case B_tensor_argmax:
        case B_tensor_argmin:
            return builtin_sig({tensor_type()}, integer());
        case B_tensor_permute:
            return builtin_sig({tensor_type(), poly_list(integer())},
                               tensor_type());
        case B_tensor_squeeze:
            return poly_builtin({tensor_type(), integer()}, tensor_type(), 1);
        case B_tensor_unsqueeze:
            return builtin_sig({tensor_type(), integer()}, tensor_type());
        case B_tensor_slice_multi:
            return builtin_sig(
                {tensor_type(), poly_list(integer()), poly_list(integer())},
                tensor_type());
        case B_tensor_at:
            return builtin_sig({tensor_type(), poly_list(integer())}, num());
        case B_tensor_take:
            return builtin_sig({tensor_type(), tensor_type()}, tensor_type());
        case B_tensor_abs:
        case B_tensor_sqrt:
        case B_tensor_exp:
        case B_tensor_log:
        case B_tensor_tanh:
        case B_tensor_sin:
        case B_tensor_cos:
            return builtin_sig({tensor_type()}, tensor_type());
        case B_tensor_pow:
            return builtin_sig({tensor_type(), tensor_type()}, tensor_type());
        case B_tensor_where:
            return builtin_sig({tensor_type(), any_type(), any_type()},
                               tensor_type());
        case B_tensor_clamp:
            return builtin_sig({tensor_type(), num(), num()}, tensor_type());
        case B_tensor_to_bytes:
            return builtin_sig({tensor_type()}, bytes_type());
        case B_tensor_from_bytes:
            return poly_builtin({bytes_type(), tensor_dtype_type()},
                                tensor_type(), 1);
        case B_tensor_rand:
        case B_tensor_randn:
            return poly_builtin(
                {poly_list(integer()), tensor_dtype_type()}, tensor_type(),
                1);
        case B_tensor_randint:
            return poly_builtin(
                {poly_list(integer()), integer(), integer(),
                 tensor_dtype_type()},
                tensor_type(), 1);
        case B_tensor_seed:
            return builtin_sig({integer()}, boolean());
        case B_tensor_set_threads:
            return builtin_sig({integer()}, integer());
        case B_tensor_threads:
            return builtin_sig({}, integer());
        case B_tensor_sort:
        case B_tensor_argsort:
            return poly_builtin({tensor_type(), integer(), boolean()},
                                tensor_type(), 2);
        case B_tensor_top_k:
            return poly_builtin({tensor_type(), integer(), integer()},
                                poly_list(tensor_type()), 1);
        case B_tensor_matmul:
            return builtin_sig({tensor_type(), tensor_type()}, tensor_type());
        case B_tensor_equal:
        case B_tensor_all_close:
            return builtin_sig({tensor_type(), tensor_type()}, boolean());
        case B_tensor_call:
            return poly_builtin({text(), any_type(), any_type()}, any_type(),
                                1);
        case B_tensor_has_op:
            return builtin_sig({text()}, boolean());
        case B_tensor_ops:
            return builtin_sig({}, poly_list(text()));
        case B_tensor_plugin_load:
            return builtin_sig({text()}, text());
        case B_tensor_plugin_unload:
            return builtin_sig({text()}, boolean());
        case B_tensor_plugin_list:
            return builtin_sig({}, poly_list(any_type()));
        case B_tensor_bind:
            return builtin_sig({text()}, any_type());
        case B_tensor_call_bound:
            return poly_builtin({any_type(), any_type(), any_type()},
                                any_type(), 1);
        case B_tensor_op_close:
            return builtin_sig({any_type()}, boolean());
        case B_tensor_set_backend:
            return poly_builtin({text(), text(), any_type()}, text(), 1);
        case B_tensor_clear_backend:
            return poly_builtin({text(), any_type()}, boolean(), 1);
        case B_tensor_backend:
            return poly_builtin({text(), any_type()}, any_type(), 1);
        case B_tensor_backends:
            return builtin_sig({}, poly_list(poly_dict(text(), text())));
        case B_tensor_device:
            return builtin_sig({tensor_type()}, text());
        case B_tensor_devices:
            return builtin_sig({}, poly_list(text()));
        case B_tensor_to_device:
            return builtin_sig({tensor_type(), text()}, tensor_type());
        case B_tensor_cpu:
            return builtin_sig({tensor_type()}, tensor_type());
        case B_tensor_synchronize:
            return builtin_sig({tensor_type()}, null_type());
        case B_tensor_backend_providers:
            return builtin_sig({}, poly_list(any_type()));
        case B_tensor_resolve_backend:
            return poly_builtin({text(), any_type()},
                                type_nullable(text()), 1);
        case B_tensor_from_raw_bytes:
            return poly_builtin(
                {bytes_type(), poly_list(integer()), tensor_dtype_type()},
                tensor_type(), 1);
        case B_tensor_to_raw_bytes:
            return builtin_sig({tensor_type()}, bytes_type());
        case B_tensor_eq:
        case B_tensor_ne:
        case B_tensor_lt:
        case B_tensor_le:
        case B_tensor_gt:
        case B_tensor_ge:
        case B_tensor_logical_and:
        case B_tensor_logical_or:
            return builtin_sig({tensor_type(), tensor_type()}, tensor_type());
        case B_tensor_logical_not:
        case B_tensor_isnan:
        case B_tensor_isinf:
        case B_tensor_isfinite:
            return builtin_sig({tensor_type()}, tensor_type());
        case B_tensor_floor:
        case B_tensor_ceil:
        case B_tensor_round:
        case B_tensor_trunc:
        case B_tensor_sign:
        case B_tensor_reciprocal:
        case B_tensor_rsqrt:
        case B_tensor_exp2:
        case B_tensor_log2:
        case B_tensor_log10:
            return builtin_sig({tensor_type()}, tensor_type());
        case B_tensor_minimum:
        case B_tensor_maximum:
        case B_tensor_fmod:
        case B_tensor_remainder:
            return builtin_sig({tensor_type(), tensor_type()}, tensor_type());
        case B_tensor_pad:
            return poly_builtin(
                {tensor_type(), poly_list(poly_list(integer())), text(),
                 num()},
                tensor_type(), 2);
        case B_tensor_flip:
            return builtin_sig({tensor_type(), poly_list(integer())},
                               tensor_type());
        case B_tensor_roll:
            return builtin_sig({tensor_type(), integer(), integer()},
                               tensor_type());
        case B_tensor_tile:
            return builtin_sig({tensor_type(), poly_list(integer())},
                               tensor_type());
        case B_tensor_stack:
            return poly_builtin({poly_list(tensor_type()), integer()},
                                tensor_type(), 1);
        case B_tensor_unbind:
            return poly_builtin({tensor_type(), integer()},
                                poly_list(tensor_type()), 1);
        case B_tensor_nonzero:
            return builtin_sig({tensor_type()}, tensor_type());
        case B_tensor_masked_select:
            return builtin_sig({tensor_type(), tensor_type()}, tensor_type());
        case B_tensor_scatter:
            return poly_builtin(
                {tensor_type(), tensor_type(), tensor_type(), text()},
                tensor_type(), 1);
        case B_tensor_scatter_add:
        case B_tensor_index_put:
            return builtin_sig({tensor_type(), tensor_type(), tensor_type()},
                               tensor_type());
        case B_tensor_unique:
            return builtin_sig({tensor_type()}, tensor_type());
        case B_tensor_searchsorted:
            return builtin_sig({tensor_type(), tensor_type()}, tensor_type());
        case B_tensor_any:
        case B_tensor_all:
        case B_tensor_prod:
        case B_tensor_count_nonzero:
            return poly_builtin({tensor_type(), integer(), boolean()},
                                any_type(), 2);
        case B_linalg_det:
            return builtin_sig({tensor_type()}, num());
        case B_linalg_solve:
            return builtin_sig({tensor_type(), tensor_type()}, tensor_type());
        case B_linalg_inverse:
            return builtin_sig({tensor_type()}, tensor_type());
        case B_linalg_identity:
            return poly_builtin({integer(), text()}, tensor_type(), 1);
        case B_linalg_diag:
            return builtin_sig({tensor_type()}, tensor_type());
        case B_linalg_qr:
        case B_linalg_svd:
        case B_linalg_eigh:
        case B_linalg_eigvals:
        case B_linalg_eig:
            return builtin_sig({tensor_type()}, poly_list(tensor_type()));
        case B_linalg_cholesky:
            return builtin_sig({tensor_type()}, tensor_type());
        case B_linalg_lstsq:
            return builtin_sig({tensor_type(), tensor_type()}, tensor_type());
        case B_linalg_complex_solve:
            return builtin_sig({tensor_type(), tensor_type(), tensor_type(),
                                tensor_type()},
                               poly_list(tensor_type()));
        case B_linalg_complex_inverse:
        case B_linalg_complex_det:
        case B_linalg_complex_eig:
        case B_linalg_complex_eigvals:
            return builtin_sig({tensor_type(), tensor_type()},
                               poly_list(tensor_type()));
        case B_len:
            return builtin_sig({any_type()}, integer());
        case B_list:
            return poly_builtin({any_type()}, poly_list(any_type()), 1);
        case B_dict:
            return poly_builtin({any_type()},
                                poly_dict(any_type(), any_type()), 1);
        case B_tuple:
            return poly_builtin(
                {any_type()},
                type_container(TYPE_TUPLE, {any_type(), any_type()}), 1);
        case B_pair:
            return poly_builtin(
                {any_type(), any_type()},
                type_container(TYPE_PAIR, {any_type(), any_type()}), 1);
        case B_int:
            return builtin_sig({any_type()}, integer());
        case B_float:
            return builtin_sig({any_type()}, real());
        case B_bool:
            return builtin_sig({any_type()}, boolean());
        case B_str:
            return builtin_sig({any_type()}, text());
        case B_char:
            return builtin_sig({any_type()}, type_builtin(TYPE_CHAR));
        case B_byte:
            return builtin_sig({any_type()}, type_builtin(TYPE_BYTE));
        case B_kind_of:
        case B_type_name:
        case B_type_package:
        case B_type_module_name:
        case B_type_source:
            return builtin_sig({any_type()}, text());
        case B_unicode_casefold:
            return builtin_sig({text()}, text());
        case B_unicode_normalize:
            return builtin_sig({text(), normalization_form_type()}, text());
        case B_unicode_is_normalized:
            return builtin_sig({text(), normalization_form_type()}, boolean());
        case B_unicode_normalization_form:
            return builtin_sig({text()}, normalization_form_type());
        case B_process_stderr_mode:
            return builtin_sig({text()}, stderr_mode_type());
        case B_tls_client_auth:
            return builtin_sig({text()}, tls_client_auth_type());
        case B_log_format:
            return builtin_sig({text()}, log_format_type());
        case B_log_output:
            return builtin_sig({text()}, log_output_type());
        case B_log_timezone:
            return builtin_sig({text()}, log_timezone_type());
        case B_log_on_error:
            return builtin_sig({text()}, log_on_error_type());
        case B_http_protocol:
            return builtin_sig({text()}, http_protocol_type());
        case B_http_protocol_name:
            return builtin_sig({http_protocol_type()}, text());
        case B_http_same_site:
            return builtin_sig({text()}, http_same_site_type());
        case B_http_same_site_name:
            return builtin_sig({http_same_site_type()}, text());
        case B_in_op:
            return builtin_sig({any_type(), any_type()}, boolean());
        case B_error_trace:
            return builtin_sig(
                {type_builtin(TYPE_ERROR)},
                type_container(TYPE_LIST, {any_type()}));
        case B_error_location:
            return builtin_sig({type_builtin(TYPE_ERROR)}, any_type());
        case B_error_format_trace:
            return builtin_sig({type_builtin(TYPE_ERROR)}, text());
        case B_split:
            return poly_builtin(
                {text(), text()},
                type_container(TYPE_LIST, {text()}), 1);
        case B_bytes_find:
            return poly_builtin(
                {type_builtin(TYPE_BYTES), any_type(), integer()},
                integer(), 1);
        case B_bytes_view:
            return poly_builtin(
                {bytes_type(), integer(), integer()},
                bytes_type(), 1);
        case B_int_to_bytes:
            return builtin_sig(
                {integer(), integer(), byte_order_type()},
                type_builtin(TYPE_BYTES));
        case B_bytes_to_int:
            return poly_builtin(
                {bytes_type(), integer(), byte_order_type(), integer(),
                 boolean()},
                integer(), 2);
        case B_bytes_byte_order:
            return builtin_sig({text()}, byte_order_type());
        case B_net_address_family:
            return builtin_sig({text()}, address_family_type());
        case B_net_tcp_connect:
            return poly_builtin(
                {text(), integer(), integer(), address_family_type()},
                tcp_socket_type(), 2);
        case B_net_tcp_connect_async:
            return poly_builtin(
                {text(), integer(), integer(), address_family_type()},
                poly_task(tcp_socket_type()), 2);
        case B_net_tcp_listen:
            return poly_builtin(
                {text(), integer(), integer(), address_family_type(),
                 dict_any},
                tcp_listener_type(), 3);
        case B_net_tcp_listen_async:
            return poly_builtin(
                {text(), integer(), integer(), address_family_type(),
                 dict_any},
                poly_task(tcp_listener_type()), 3);
        case B_net_resolve:
            return poly_builtin(
                {text(), integer(), address_family_type()},
                poly_list(dict_any), 2);
        case B_net_resolve_async:
            return poly_builtin(
                {text(), integer(), address_family_type()},
                poly_task(poly_list(dict_any)), 2);
        case B_net_udp_open:
            return poly_builtin({address_family_type()},
                                udp_socket_type(), 1);
        case B_net_udp_bind:
            return poly_builtin(
                {text(), integer(), integer(), address_family_type(),
                 dict_any},
                udp_socket_type(), 3);
        case B_net_udp_bind_async:
            return poly_builtin(
                {text(), integer(), integer(), address_family_type(),
                 dict_any},
                poly_task(udp_socket_type()), 3);
        case B_net_udp_sendto:
            return poly_builtin(
                {udp_socket_type(), any_type(), text(), integer(),
                 integer(), address_family_type()},
                integer(), 2);
        case B_net_udp_sendto_async:
            return poly_builtin(
                {udp_socket_type(), any_type(), text(), integer(),
                 integer(), address_family_type()},
                poly_task(integer()), 2);
        case B_net_udp_set_membership:
            return builtin_sig(
                {udp_socket_type(), text(), text(),
                 multicast_action_type()},
                null_type());
        case B_fs_exists:
            return builtin_sig({text()}, boolean());
        case B_fs_open:
            return poly_builtin({text(), open_mode_type(), dict_any},
                                file_type(), 1);
        case B_fs_open_mode:
            return builtin_sig({text()}, open_mode_type());
        case B_io_seek_whence:
            return builtin_sig({text()}, seek_whence_type());
        case B_encoding_error_mode:
            return builtin_sig({text()}, encoding_error_mode_type());
        case B_encoding_decode:
            return poly_builtin(
                {bytes_type(), text(), encoding_error_mode_type()},
                text(), 1);
        case B_encoding_encode:
            return poly_builtin(
                {text(), text(), encoding_error_mode_type()},
                bytes_type(), 1);
        case B_encoding_supports:
            return builtin_sig({text()}, boolean());
        case B_input:
            return poly_builtin({text()}, type_nullable(text()), 1);
        case B_console_read_line:
            return builtin_sig({}, type_nullable(text()));
        case B_console_write:
        case B_console_write_line:
            return poly_builtin({any_type()}, null_type(), 1);

        case B_read_bytes:
            return poly_builtin({text(), dict_any}, bytes_type(), 1);
        case B_write_bytes:
        case B_append_bytes:
            return poly_builtin({text(), bytes_type(), dict_any},
                                integer(), 1);

        case B_read_text:
            return poly_builtin({text(), dict_any}, text(), 1);
        case B_write_text:
        case B_fs_append_text:
            return poly_builtin({text(), text(), dict_any}, integer(), 1);

        case B_fs_read_bytes_async:
            return poly_builtin({text(), dict_any},
                                bytes_type(), 1);
        case B_fs_read_text_async:
            return poly_builtin({text(), dict_any}, text(), 1);
        case B_fs_write_bytes_async:
        case B_fs_append_bytes_async:
            return poly_builtin({text(), bytes_type(), dict_any},
                                integer(), 1);
        case B_fs_write_text_async:
        case B_fs_append_text_async:
            return poly_builtin({text(), text(), dict_any},
                                integer(), 1);
        case B_fs_exists_async:
            return poly_builtin({text(), dict_any}, boolean(), 1);

        case B_io_read:
            return poly_builtin({stream_type(), integer(), dict_any},
                                type_nullable(bytes_type()), 1);
        case B_io_write:
        case B_io_write_all:
            return poly_builtin({stream_type(), bytes_type(), dict_any},
                                integer(), 1);
        case B_io_flush:
            return builtin_sig({stream_type()}, null_type());
        case B_io_close:
        case B_io_eof:
        case B_io_readable:
        case B_io_writable:
        case B_io_seekable:
            return builtin_sig({stream_type()}, boolean());
        case B_io_seek:
            return poly_builtin({stream_type(), integer(), dict_any},
                                integer(), 1);
        case B_io_tell:
            return builtin_sig({stream_type()}, integer());
        case B_io_read_exact:
            return poly_builtin({stream_type(), integer(), dict_any},
                                bytes_type(), 1);
        case B_io_read_all:
            return poly_builtin({stream_type(), dict_any}, bytes_type(), 1);
        case B_io_read_line:
            return poly_builtin({stream_type(), dict_any},
                                type_nullable(bytes_type()), 1);
        case B_io_read_text:
            return poly_builtin({stream_type(), integer(), dict_any},
                                type_nullable(text()), 1);
        case B_io_read_line_text:
            return poly_builtin({stream_type(), dict_any},
                                type_nullable(text()), 1);
        case B_io_write_text:
            return poly_builtin({stream_type(), text(), dict_any},
                                integer(), 1);
        case B_io_copy:
            return poly_builtin({stream_type(), stream_type(), dict_any},
                                integer(), 1);
        case B_io_buffered:
            return poly_builtin({stream_type(), dict_any}, stream_type(), 1);
        case B_io_read_async:
            return poly_builtin({stream_type(), integer(), dict_any},
                                type_nullable(bytes_type()), 1);
        case B_io_read_exact_async:
            return poly_builtin({stream_type(), integer(), dict_any},
                                bytes_type(), 1);
        case B_io_read_all_async:
            return poly_builtin({stream_type(), dict_any},
                                bytes_type(), 1);
        case B_io_read_line_async:
            return poly_builtin({stream_type(), dict_any},
                                type_nullable(bytes_type()), 1);
        case B_io_read_text_async:
            return poly_builtin({stream_type(), integer(), dict_any},
                                type_nullable(text()), 1);
        case B_io_read_line_text_async:
            return poly_builtin({stream_type(), dict_any},
                                type_nullable(text()), 1);
        case B_io_write_async:
            return poly_builtin({stream_type(), bytes_type(), dict_any},
                                integer(), 1);
        case B_io_write_all_async:
            return poly_builtin({stream_type(), bytes_type(), dict_any},
                                integer(), 1);
        case B_io_write_text_async:
            return poly_builtin({stream_type(), text(), dict_any},
                                integer(), 1);
        case B_io_copy_async:
            return poly_builtin({stream_type(), stream_type(), dict_any},
                                integer(), 1);
        case B_io_flush_async:
            return poly_builtin({stream_type(), dict_any},
                                null_type(), 1);
        case B_io_close_async:
            return poly_builtin({stream_type(), dict_any},
                                boolean(), 1);

        case B_fs_listdir:
        case B_fs_glob:
            return poly_builtin({text(), dict_any}, poly_list(text()), 1);
        case B_fs_mkdir:
        case B_fs_remove:
            return poly_builtin({text(), dict_any}, boolean(), 1);
        case B_fs_rename:
            return poly_builtin({text(), text(), dict_any}, null_type(), 1);
        case B_fs_copy:
            return poly_builtin({text(), text(), dict_any}, integer(), 1);
        case B_fs_stat:
            return poly_builtin({text(), dict_any},
                                poly_dict(text(), any_type()), 1);
        case B_fs_cwd:
            return builtin_sig({}, text());
        case B_fs_chdir:
            return builtin_sig({text()}, null_type());
        case B_fs_which:
            return builtin_sig({text()}, type_nullable(text()));
        case B_fs_mkdtemp:
            return poly_builtin({dict_any}, text(), 1);
        case B_fs_stat_async:
            return poly_builtin(
                {text(), dict_any},
                poly_dict(text(), any_type()), 1);
        case B_fs_listdir_async:
        case B_fs_glob_async:
            return poly_builtin({text(), dict_any},
                                poly_list(text()), 1);
        case B_fs_mkdir_async:
        case B_fs_remove_async:
            return poly_builtin({text(), dict_any}, boolean(), 1);
        case B_fs_rename_async:
            return poly_builtin({text(), text(), dict_any},
                                null_type(), 1);
        case B_fs_copy_async:
            return poly_builtin({text(), text(), dict_any},
                                integer(), 1);
        case B_fs_which_async:
            return poly_builtin({text(), dict_any},
                                type_nullable(text()), 1);
        case B_fs_mkdtemp_async:
            return poly_builtin({dict_any}, text(), 1);
        case B_fs_watch:
            return poly_builtin({text(), dict_any}, watcher_type(), 1);
        case B_time_now:
        case B_time_now_ms:
        case B_time_monotonic_ms:
        case B_time_utc_offset:
            return builtin_sig({}, integer());
        case B_time_format:
            return poly_builtin({integer(), text(), boolean()}, text(), 2);
        case B_time_parse:
            return poly_builtin({text(), text(), boolean()}, integer(), 2);
        case B_time_sleep:
            return builtin_sig({integer()}, null_type());
        case B_random_seed:
            return builtin_sig({integer()}, null_type());
        case B_random_int:
            return builtin_sig({integer(), integer()}, integer());
        case B_random_float:
            return builtin_sig({}, real());
        case B_random_bytes:
            return builtin_sig({integer()}, bytes_type());
        case B_random_choice:
            return poly_builtin({poly_list(T)}, T);
        case B_random_shuffle:
            return poly_builtin({poly_list(T)}, poly_list(T));
        case B_random_uuid:
            return builtin_sig({}, text());
        case B_json_parse:
            return builtin_sig({any_type()}, any_type());
        case B_json_try_parse:
            return builtin_sig(
                {any_type()},
                type_container(TYPE_RESULT,
                               {any_type(), type_builtin(TYPE_ERROR)}));
        case B_json_stringify:
            return builtin_sig({any_type()}, text());
        case B_encoding_base64_encode:
            return builtin_sig({bytes_type()}, text());
        case B_encoding_base64_decode:
            return builtin_sig({text()}, bytes_type());
        case B_encoding_url_encode:
        case B_encoding_url_decode:
            return builtin_sig({text()}, text());
        case B_unicode_version:
            return builtin_sig({}, text());
        case B_path_host_style:
            return builtin_sig({}, text());
        case B_regex_match:
            return poly_builtin({text(), text(), any_type()}, boolean(), 1);
        case B_regex_search:
            return poly_builtin(
                {text(), text(), any_type()},
                type_nullable(poly_dict(text(), any_type())), 1);
        case B_regex_find_all:
            return poly_builtin(
                {text(), text(), any_type(), any_type()},
                poly_list(poly_dict(text(), any_type())), 2);
        case B_regex_replace:
            return poly_builtin(
                {text(), text(), any_type(), any_type()}, text(), 1);
        case B_regex_split:
            return poly_builtin({text(), text(), any_type()},
                                poly_list(text()), 1);
        default:
            return NULL;
    }
}


} // namespace detail
} // namespace typecheck
} // namespace ski

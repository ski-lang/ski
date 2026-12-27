#include "static_type.h"

#include "diagnostics.h"
#include "runtime_state.h"
#include "source_compile.h"
#include "structtype.h"
#include "typecheck_types.h"
#include "typecheck_state.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace ski {
namespace typecheck {

namespace {



const char *builtin_kind_name(enum type_constraint_kind kind) {
    switch (kind) {
        case TYPE_ANY: return "any";
        case TYPE_INT: return "int";
        case TYPE_FLOAT: return "float";
        case TYPE_NUMBER: return "number";
        case TYPE_BOOL: return "bool";
        case TYPE_STRING: return "string";
        case TYPE_CHAR: return "char";
        case TYPE_BYTE: return "byte";
        case TYPE_BYTES: return "bytes";
        case TYPE_LIST: return "list";
        case TYPE_DICT: return "dict";
        case TYPE_DEQUE: return "deque";
        case TYPE_HEAP: return "heap";
        case TYPE_SET: return "set";
        case TYPE_FUNCTION: return "function";
        case TYPE_BUILTIN: return "builtin";
        case TYPE_CALLABLE: return "callable";
        case TYPE_NULL: return "null";
        case TYPE_VOID: return "void";
        case TYPE_USERDATA: return "userdata";
        case TYPE_RESULT: return "result";
        case TYPE_ERROR: return "error";
        case TYPE_NAMED: return "invalid";
        case TYPE_REF: return "ref";
        case TYPE_WEAK: return "weak";
        case TYPE_VAR: return "T";
        case TYPE_TASK: return "task";
        case TYPE_GENERATOR: return "generator";
        case TYPE_TCP_SOCKET: return "tcp_socket";
        case TYPE_TCP_LISTENER: return "tcp_listener";
        case TYPE_UDP_SOCKET: return "udp_socket";
        case TYPE_WEBSOCKET: return "websocket";
        case TYPE_SOCKET: return "socket";
        case TYPE_LISTENER: return "listener";
        case TYPE_STREAM: return "stream";
        case TYPE_WORKER_POOL: return "worker_pool";
        case TYPE_WORKER_JOB: return "worker_job";
        case TYPE_THREAD: return "thread";
        case TYPE_THREAD_MESSAGE: return "thread_message";
        case TYPE_THREAD_ENDPOINT: return "thread_endpoint";
        case TYPE_THREAD_POOL: return "thread_pool";
        case TYPE_THREAD_FUTURE: return "thread_future";
        case TYPE_ENDPOINT: return "endpoint";
        case TYPE_JOB: return "job";
        case TYPE_PROCESS: return "process";
        case TYPE_PROCESS_IO: return "process_io";
        case TYPE_PROCESS_PIPE: return "process_pipe";
        case TYPE_PROCESS_HANDLE: return "process_handle";
        case TYPE_FILE: return "file";
        case TYPE_FS_WATCHER: return "watcher";
        case TYPE_PAIR: return "pair";
        case TYPE_UNION: return "union";
        case TYPE_INTERSECTION: return "intersection";
        case TYPE_TUPLE: return "tuple";
        case TYPE_TENSOR: return "tensor";
        case TYPE_SHARED: return "Shared";
        case TYPE_LOCKED: return "Locked";
        case TYPE_LOCKED_GUARD: return "LockedGuard";
        case TYPE_INVALID:
        default: return "invalid";
    }
}

/*
 * Interned nodes are referenced by type constraints that can outlive the
 * thread that created them.  Worker threads parse and typecheck scripts with
 * their own runtime state, but symbols, generic defaults, and transferred
 * function definitions keep non-owning TypeNode pointers in process-wide
 * tables.  The pool therefore has process lifetime, not thread lifetime.
 * Parser work is already serialized by parser_mutex; the mutex here also
 * covers runtime type_from_constraint() calls from other threads.
 */
std::unordered_map<std::string, std::unique_ptr<TypeNode>> &type_pool() {
    static std::unordered_map<std::string, std::unique_ptr<TypeNode>> pool;
    return pool;
}

std::mutex &type_pool_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::string node_key(enum type_constraint_kind kind, const std::string &name,
                     const std::string &source, bool nullable,
                     const std::vector<const TypeNode *> &args,
                     int optional_params, bool variadic,
                     const TypeNode *rest) {
    /* Arguments and `rest` are themselves interned nodes with stable
     * addresses, so their pointers identify their structure exactly.  A
     * binary key avoids recursively serializing the whole type graph to
     * text on every nested container or generic function type. */
    std::string key;
    key.reserve(sizeof(std::int32_t) * 4 + source.size() + name.size() +
                (args.size() + 1) * sizeof(std::uintptr_t) + 16);
    auto append_u32 = [&key](std::uint32_t value) {
        key.append(reinterpret_cast<const char *>(&value), sizeof(value));
    };
    auto append_ptr = [&key](const TypeNode *node) {
        const std::uintptr_t value =
            reinterpret_cast<std::uintptr_t>(node);
        key.append(reinterpret_cast<const char *>(&value), sizeof(value));
    };
    auto append_text = [&](const std::string &text) {
        append_u32(static_cast<std::uint32_t>(text.size()));
        key.append(text);
    };
    append_u32(static_cast<std::uint32_t>(kind));
    append_text(source);
    append_text(name);
    append_u32((nullable ? 1u : 0u) | (variadic ? 2u : 0u));
    append_u32(static_cast<std::uint32_t>(optional_params));
    append_ptr(rest);
    append_u32(static_cast<std::uint32_t>(args.size()));
    for (const TypeNode *arg : args)
        append_ptr(arg);
    return key;
}

std::string function_arg_display(const TypeNode *type) {
    if (!type)
        return "any";
    if (type_is_function_signature(type))
        return "(" + type->display + ")";
    return type->display;
}

std::string node_display(enum type_constraint_kind kind,
                         const std::string &name,
                         const std::vector<const TypeNode *> &args,
                         bool nullable, bool variadic,
                         const TypeNode *rest) {
    std::string text;
    if (kind == TYPE_VAR) {
        if (name.rfind("__implicit_", 0) == 0)
            text = "T";
        else
            text = name.empty() ? "T" : name;
    } else if (kind == TYPE_NAMED) {
        text = name.empty() ? "invalid" : name;
        if (!args.empty()) {
            text += '[';
            for (std::size_t i = 0; i < args.size(); ++i) {
                if (i != 0)
                    text += ", ";
                text += function_arg_display(args[i]);
            }
            text += ']';
        }
        if (nullable)
            text += '?';
        return text;
    } else if ((kind == TYPE_CALLABLE || kind == TYPE_FUNCTION ||
                kind == TYPE_BUILTIN) && !args.empty()) {
        if (!variadic && args.size() == 2 && args[0] &&
            type_is_function_signature(args[0])) {
            text = function_arg_display(args[0]);
        } else {
            text = "(";
            std::size_t fixed = args.size() - 1;
            for (std::size_t i = 0; i < fixed; ++i) {
                if (i != 0) text += ", ";
                text += function_arg_display(args[i]);
            }
            if (variadic) {
                if (fixed != 0) text += ", ";
                text += "...";
                if (rest)
                    text += function_arg_display(rest);
            }
            text += ")";
        }
        text += " -> ";
        text += function_arg_display(args.back());
        if (nullable)
            text = "(" + text + ")?";
        return text;
    } else if (kind == TYPE_UNION && args.size() == 2 && args[0] &&
               args[1] &&
               ((args[0]->kind == TYPE_NULL) !=
                (args[1]->kind == TYPE_NULL))) {
        const TypeNode *inner =
            args[0]->kind == TYPE_NULL ? args[1] : args[0];
        text = function_arg_display(inner);
        text += '?';
        return text;
    } else if (kind == TYPE_INTERSECTION && !args.empty()) {
        text.clear();
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (i != 0)
                text += " & ";
            const TypeNode *arg = args[i];
            const bool parenthesize = arg && arg->kind == TYPE_UNION;
            if (parenthesize)
                text += '(';
            text += function_arg_display(arg);
            if (parenthesize)
                text += ')';
        }
        if (nullable)
            text = '(' + text + ")?";
        return text;
    } else if ((kind == TYPE_REF || kind == TYPE_WEAK) && !args.empty()) {
        text = builtin_kind_name(kind);
        text += ' ';
        text += function_arg_display(args[0]);
        if (nullable)
            text += '?';
        return text;
    } else if (type_container_arity(kind) > 0 && !args.empty()) {
        text = builtin_kind_name(kind);
        text += '[';
        std::size_t count =
            (kind == TYPE_GENERATOR && args.size() == 2 &&
             type_is_any(args[1]))
                ? 1
                : args.size();
        for (std::size_t i = 0; i < count; ++i) {
            if (i != 0) text += ", ";
            text += args[i] ? args[i]->display : "any";
        }
        text += ']';
    } else {
        text = builtin_kind_name(kind);
    }
    if (nullable)
        text += '?';
    return text;
}

/*
 * The runtime cannot walk TypeNode, so it keeps only the pair/tuple arity
 * needed to reject values whose shape contradicts the annotation.
 */
void attach_type_detail(struct type_constraint *type, const TypeNode *node) {
    if (!type)
        return;
    type->detail = node;
    type->arity = 0;
    if (!node)
        return;
    /*
     * Nullable pair/tuple annotations keep their runtime kind (the nullable
     * flag handles null), so look through the union wrapper to recover the
     * shape.  Genuine unions are validated statically and stay permissive at
     * runtime, so their arity is irrelevant.
     */
    const TypeNode *shape = node;
    if (node->kind == TYPE_UNION) {
        for (const TypeNode *member : node->args) {
            if (member && member->kind != TYPE_NULL) {
                shape = member;
                break;
            }
        }
    }
    if (shape->kind == TYPE_PAIR || shape->kind == TYPE_TUPLE)
        type->arity = static_cast<int>(shape->args.size());
}

const TypeNode *intern_type_variable(const std::string &name) {
    static SKI_THREAD_LOCAL const TypeNode *last = nullptr;
    if (last && last->name == name)
        return last;
    static std::unordered_map<std::string, std::unique_ptr<TypeNode>>
        variable_pool;
    std::lock_guard<std::mutex> lock(type_pool_mutex());
    auto it = variable_pool.find(name);
    if (it != variable_pool.end()) {
        last = it->second.get();
        return it->second.get();
    }
    std::unique_ptr<TypeNode> node(new TypeNode());
    node->kind = TYPE_VAR;
    node->name = name;
    node->nullable = false;
    node->display =
        name.rfind("__implicit_", 0) == 0 ? "T" : (name.empty() ? "T" : name);
    const TypeNode *raw = node.get();
    variable_pool.emplace(name, std::move(node));
    last = raw;
    return raw;
}

const TypeNode *intern_type(enum type_constraint_kind kind,
                            const std::string &name,
                            const std::string &source, bool nullable,
                            const std::vector<const TypeNode *> &args,
                            int optional_params = 0,
                            bool variadic = false,
                            const TypeNode *rest = nullptr) {
    if (kind == TYPE_VAR && !nullable && args.empty() &&
        optional_params == 0 && !variadic && !rest && source.empty())
        return intern_type_variable(name);
    /*
     * Consecutive identical requests are common while checking one
     * expression (field reads, coercions), so remember the last interned
     * node per thread.  Compare against the immutable node itself instead
     * of mirroring its strings/arguments in a second cache entry.
     */
    static SKI_THREAD_LOCAL const TypeNode *last_node = nullptr;
    if (last_node && last_node->kind == kind &&
        last_node->nullable == nullable &&
        last_node->optional_params == optional_params &&
        last_node->variadic == variadic && last_node->rest == rest &&
        last_node->name == name && last_node->source == source &&
        last_node->args == args) {
        return last_node;
    }
    std::string key = node_key(kind, name, source, nullable, args,
                               optional_params, variadic, rest);
    std::lock_guard<std::mutex> lock(type_pool_mutex());
    auto &pool = type_pool();
    auto it = pool.find(key);
    if (it != pool.end()) {
        last_node = it->second.get();
        return it->second.get();
    }

    std::unique_ptr<TypeNode> node(new TypeNode());
    node->kind = kind;
    node->name = name;
    node->source = source;
    node->nullable = nullable;
    node->args = args;
    node->optional_params = optional_params;
    node->variadic = variadic;
    node->rest = rest;
    node->display = node_display(kind, name, args, nullable, variadic, rest);
    const TypeNode *raw = node.get();
    pool.emplace(std::move(key), std::move(node));
    last_node = raw;
    return raw;
}

/*
 * Nullable types are normalized to union[T, null] in the static type graph.
 * Keep the nullable flag only for internal type variables, where generic
 * binding needs to distinguish T? from T.
 */
const TypeNode *strip_nullable_node(const TypeNode *type) {
    if (!type || !type->nullable)
        return type;
    return intern_type(type->kind, type->name, type->source, false,
                       type->args, type->optional_params, type->variadic,
                       type->rest);
}

bool union_has_null(const TypeNode *type) {
    if (!type || type->kind != TYPE_UNION)
        return false;
    for (const TypeNode *arg : type->args) {
        if (arg && arg->kind == TYPE_NULL)
            return true;
    }
    return false;
}

namespace {

std::uint64_t type_node_member_mask(const TypeNode *type) {
    if (!type)
        return 0;
    switch (type->kind) {
        case TYPE_ANY: return TYPE_MEMBER_ALL;
        case TYPE_INT: return TYPE_MEMBER_INT;
        case TYPE_FLOAT: return TYPE_MEMBER_FLOAT;
        case TYPE_NUMBER: return TYPE_MEMBER_NUMBER;
        case TYPE_BOOL: return TYPE_MEMBER_BOOL;
        case TYPE_STRING: return TYPE_MEMBER_STRING;
        case TYPE_CHAR: return TYPE_MEMBER_CHAR;
        case TYPE_BYTE: return TYPE_MEMBER_BYTE;
        case TYPE_BYTES: return TYPE_MEMBER_BYTES;
        case TYPE_TENSOR: return TYPE_MEMBER_TENSOR;
        case TYPE_LIST: return TYPE_MEMBER_LIST;
        case TYPE_DICT: return TYPE_MEMBER_DICT;
        case TYPE_DEQUE: return TYPE_MEMBER_DEQUE;
        case TYPE_HEAP: return TYPE_MEMBER_HEAP;
        case TYPE_SET: return TYPE_MEMBER_SET;
        case TYPE_FUNCTION: return TYPE_MEMBER_FUNCTION;
        case TYPE_BUILTIN: return TYPE_MEMBER_BUILTIN;
        case TYPE_CALLABLE: return TYPE_MEMBER_CALLABLE;
        case TYPE_NULL:
        case TYPE_VOID: return TYPE_MEMBER_NULL;
        case TYPE_RESULT: return TYPE_MEMBER_RESULT;
        case TYPE_ERROR: return TYPE_MEMBER_ERROR;
        case TYPE_GENERATOR: return TYPE_MEMBER_GENERATOR;
        case TYPE_TASK: return TYPE_MEMBER_TASK;
        case TYPE_USERDATA: return TYPE_MEMBER_USERDATA;
        default: return 0;
    }
}

/* Members whose runtime check is exactly the kind test; a hit is a match. */
std::uint64_t type_node_exact_mask(const TypeNode *type) {
    if (!type)
        return 0;
    switch (type->kind) {
        case TYPE_ANY:
        case TYPE_VAR: return TYPE_MEMBER_ALL;
        case TYPE_INT: return TYPE_MEMBER_INT;
        case TYPE_FLOAT: return TYPE_MEMBER_FLOAT;
        case TYPE_NUMBER: return TYPE_MEMBER_NUMBER;
        case TYPE_BOOL: return TYPE_MEMBER_BOOL;
        case TYPE_STRING: return TYPE_MEMBER_STRING;
        case TYPE_CHAR: return TYPE_MEMBER_CHAR;
        case TYPE_BYTE: return TYPE_MEMBER_BYTE;
        case TYPE_BYTES: return TYPE_MEMBER_BYTES;
        case TYPE_TENSOR: return TYPE_MEMBER_TENSOR;
        case TYPE_LIST: return TYPE_MEMBER_LIST;
        case TYPE_DICT: return TYPE_MEMBER_DICT;
        case TYPE_DEQUE: return TYPE_MEMBER_DEQUE;
        case TYPE_HEAP: return TYPE_MEMBER_HEAP;
        case TYPE_SET: return TYPE_MEMBER_SET;
        case TYPE_FUNCTION: return TYPE_MEMBER_FUNCTION;
        case TYPE_BUILTIN: return TYPE_MEMBER_BUILTIN;
        case TYPE_CALLABLE: return TYPE_MEMBER_CALLABLE;
        case TYPE_NULL:
        case TYPE_VOID: return TYPE_MEMBER_NULL;
        case TYPE_RESULT: return TYPE_MEMBER_RESULT;
        case TYPE_ERROR: return TYPE_MEMBER_ERROR;
        case TYPE_GENERATOR: return TYPE_MEMBER_GENERATOR;
        case TYPE_TASK: return TYPE_MEMBER_TASK;
        case TYPE_USERDATA: return TYPE_MEMBER_USERDATA;
        default: return 0;
    }
}

std::uint64_t union_exact_mask(
    const std::vector<const TypeNode *> &members) {
    std::uint64_t mask = 0;
    for (const TypeNode *member : members)
        mask |= type_node_exact_mask(member);
    return mask;
}

/* A union mask is usable only when every member has a kind bit; otherwise a
 * miss would not prove anything. */
std::uint64_t union_member_mask(
    const std::vector<const TypeNode *> &members) {
    std::uint64_t mask = 0;
    for (const TypeNode *member : members) {
        const std::uint64_t bit = type_node_member_mask(member);
        if (bit == 0)
            return 0;
        mask |= bit;
    }
    return mask;
}

} // namespace

struct type_constraint *finish_union_constraint(
    struct type_constraint *base,
    const std::vector<const TypeNode *> &members) {
    bool has_any = false;
    bool has_null = false;
    std::vector<const TypeNode *> kept;
    kept.reserve(members.size());
    for (const TypeNode *member : members) {
        if (!member) {
            member = type_any();
        }
        if (member->kind == TYPE_ANY) {
            has_any = true;
        }
        if (member->kind == TYPE_NULL) {
            has_null = true;
            continue;
        }
        kept.push_back(member);
    }
    if (has_any) {
        const TypeNode *any = type_any();
        base->kind = TYPE_ANY;
        base->name = NULL;
        base->source = NULL;
        base->nullable = false;
        base->display = any->display.c_str();
        attach_type_detail(base, any);
        return base;
    }

    /* Null is never kept as a union member: it lives in the nullable flag.
     * This makes union[T, S, null] and (T | S)? the same type. */
    const bool nullable = base->nullable || has_null;
    if (kept.empty()) {
        const TypeNode *null_type = type_builtin(TYPE_NULL);
        base->kind = TYPE_NULL;
        base->name = NULL;
        base->source = NULL;
        base->nullable = false;
        base->display = null_type->display.c_str();
        attach_type_detail(base, null_type);
        return base;
    }

    /* Canonicalize duplicate members (`union[int, int]`).  Subsumption
     * (`int | number` -> `number`) stays out of annotations: the runtime
     * uses the member list for ref unwrapping, so collapsing it would
     * change store behavior. */
    if (kept.size() > 1) {
        std::vector<const TypeNode *> unique;
        unique.reserve(kept.size());
        for (const TypeNode *member : kept) {
            bool seen = false;
            for (const TypeNode *existing : unique) {
                if (existing == member) {
                    seen = true;
                    break;
                }
            }
            if (!seen)
                unique.push_back(member);
        }
        kept.swap(unique);
    }

    const TypeNode *node = type_container(TYPE_UNION, kept, nullable);
    if (kept.size() == 1 && kept[0]->kind != TYPE_VAR &&
        kept[0]->kind != TYPE_INVALID) {
        const TypeNode *sole = kept[0];
        node = nullable ? type_nullable(sole) : sole;
        base->kind = sole->kind;
        base->name = sole->kind == TYPE_NAMED ? sole->name.c_str() : NULL;
        base->source = sole->kind == TYPE_NAMED ? sole->source.c_str() : NULL;
    }
    base->nullable = nullable;
    base->display = node->display.c_str();
    attach_type_detail(base, node);
    if (base->kind == TYPE_UNION) {
        base->member_mask = union_member_mask(kept);
        base->exact_mask = union_exact_mask(kept);
    }
    return base;
}

} // namespace

const TypeNode *type_any() {
    return type_builtin(TYPE_ANY);
}

const TypeNode *type_builtin(enum type_constraint_kind kind, bool nullable) {
    /*
     * Builtin leaf types repeat constantly while checking; memoize per thread
     * so the intern key (string building plus pool lock) is paid only once
     * per kind.  Interned nodes are process-wide and immutable.
     */
    constexpr std::size_t kSlots = 512;
    static SKI_THREAD_LOCAL const TypeNode *cache[kSlots] = {};
    const std::size_t index =
        static_cast<std::size_t>(kind) * 2 + (nullable ? 1 : 0);
    if (index < kSlots && cache[index])
        return cache[index];
    const TypeNode *node =
        intern_type(kind, std::string(), std::string(), nullable,
                    std::vector<const TypeNode *>());
    if (index < kSlots)
        cache[index] = node;
    return node;
}

const TypeNode *type_named(const char *source, const char *name,
                           bool nullable) {
    return intern_type(TYPE_NAMED, name ? name : "",
                       source ? source : "", nullable,
                       std::vector<const TypeNode *>());
}

const TypeNode *type_named_generic(
    const char *source, const char *name,
    const std::vector<const TypeNode *> &args, bool nullable) {
    return intern_type(TYPE_NAMED, name ? name : "",
                       source ? source : "", nullable, args);
}

const TypeNode *type_variable(const char *name) {
    return intern_type_variable(name ? name : "");
}

const TypeNode *type_container(enum type_constraint_kind kind,
                               const std::vector<const TypeNode *> &args,
                               bool nullable) {
    return intern_type(kind, std::string(), std::string(), nullable, args);
}

const TypeNode *make_function_type(
    enum type_constraint_kind kind,
    const std::vector<const TypeNode *> &args, int optional_params,
    bool variadic, bool nullable, const TypeNode *rest) {
    return intern_type(kind, std::string(), std::string(), nullable, args,
                       optional_params, variadic, rest);
}

const TypeNode *type_nullable(const TypeNode *type) {
    if (!type)
        return type_any();
    if (type->nullable)
        type = strip_nullable_node(type);
    if (type->kind == TYPE_ANY || type->kind == TYPE_NULL)
        return type;
    if (type->kind == TYPE_VAR) {
        return intern_type(TYPE_VAR, type->name, type->source, true,
                           type->args, type->optional_params, type->variadic,
                           type->rest);
    }
    if (type->kind == TYPE_UNION) {
        if (union_has_null(type))
            return type;
        std::vector<const TypeNode *> members = type->args;
        members.push_back(type_builtin(TYPE_NULL));
        return type_container(TYPE_UNION, members);
    }
    std::vector<const TypeNode *> members;
    members.push_back(type);
    members.push_back(type_builtin(TYPE_NULL));
    return type_container(TYPE_UNION, members);
}

const TypeNode *type_rebuild(const TypeNode *node,
                             const std::vector<const TypeNode *> &args,
                             const TypeNode *rest) {
    if (!node)
        return type_any();
    return intern_type(node->kind, node->name, node->source, node->nullable,
                       args, node->optional_params, node->variadic, rest);
}

const TypeNode *type_erase_implicit_vars(const TypeNode *type) {
    if (!type)
        return type;
    if (type->kind == TYPE_VAR && type->name.rfind("__implicit_", 0) == 0)
        return type_any();
    std::vector<const TypeNode *> args;
    bool changed = false;
    for (const TypeNode *arg : type->args) {
        const TypeNode *updated = type_erase_implicit_vars(arg);
        changed = changed || updated != arg;
        args.push_back(updated);
    }
    const TypeNode *rest = type_erase_implicit_vars(type->rest);
    changed = changed || rest != type->rest;
    if (!changed)
        return type;
    return intern_type(type->kind, type->name, type->source, type->nullable,
                       args, type->optional_params, type->variadic, rest);
}

const TypeNode *type_intern(enum type_constraint_kind kind,
                            const std::string &name,
                            const std::string &source, bool nullable,
                            const std::vector<const TypeNode *> &args,
                            int optional_params, bool variadic,
                            const TypeNode *rest) {
    return intern_type(kind, name, source, nullable, args, optional_params,
                       variadic, rest);
}

struct type_constraint *type_constraint_from_node(const TypeNode *node) {
    if (!node)
        return NULL;
    struct type_constraint *type = new_named_type_constraint(
        node->name.empty() ? NULL : node->name.c_str(),
        node->source.empty() ? NULL : node->source.c_str());
    type->kind = node->kind;
    type->nullable = node->nullable;
    type->display = node->display.c_str();
    attach_type_detail(type, node);
    type->member_mask =
        node->kind == TYPE_UNION ? union_member_mask(node->args) : 0;
    type->exact_mask =
        node->kind == TYPE_UNION ? union_exact_mask(node->args) : 0;
    return type;
}

static const TypeNode *expand_generic_defaults(const TypeNode *node) {
    if (!node || node->kind != TYPE_NAMED || !node->args.empty())
        return node;
    std::string key = detail::generic_defaults_key(
        node->source.c_str(), node->name.c_str());
    auto it = detail::g_generic_default_types.find(key);
    if (it == detail::g_generic_default_types.end() ||
        it->second.empty())
        return node;
    return type_named_generic(node->source.c_str(), node->name.c_str(),
                              it->second, node->nullable);
}

const TypeNode *type_from_constraint(const struct type_constraint *type) {
    if (!type)
        return type_any();
    if (type->detail) {
        const TypeNode *node =
            expand_generic_defaults(
                static_cast<const TypeNode *>(type->detail));
        if (type->nullable)
            return type_nullable(node);
        return node;
    }
    const bool named =
        type->kind == TYPE_NAMED || type->kind == TYPE_VAR;
    const TypeNode *node =
        intern_type(type->kind, named && type->name ? type->name : "",
                    named && type->source ? type->source : "", false,
                    std::vector<const TypeNode *>());
    node = expand_generic_defaults(node);
    return type->nullable ? type_nullable(node) : node;
}

bool type_is_any(const TypeNode *type) {
    return !type || type->kind == TYPE_ANY;
}

int type_container_arity(enum type_constraint_kind kind) {
    switch (kind) {
        case TYPE_LIST:
        case TYPE_SET:
        case TYPE_DEQUE:
        case TYPE_HEAP:
        case TYPE_TASK:
        case TYPE_REF:
        case TYPE_WEAK:
        case TYPE_SHARED:
        case TYPE_LOCKED:
        case TYPE_LOCKED_GUARD:
            return 1;
        case TYPE_DICT:
        case TYPE_RESULT:
            return 2;
        case TYPE_GENERATOR:
        case TYPE_PAIR:
        case TYPE_UNION:
        case TYPE_TUPLE:
            return 2;
        default:
            return -1;
    }
}

bool type_is_container(const TypeNode *type) {
    return type && type_container_arity(type->kind) > 0;
}

bool type_is_function_signature(const TypeNode *type) {
    return type && (type->kind == TYPE_CALLABLE ||
                    type->kind == TYPE_FUNCTION ||
                    type->kind == TYPE_BUILTIN) &&
           !type->args.empty();
}

int type_function_param_count(const TypeNode *type) {
    if (!type_is_function_signature(type))
        return -1;
    return static_cast<int>(type->args.size() - 1);
}

int type_function_optional_params(const TypeNode *type) {
    if (!type_is_function_signature(type))
        return 0;
    return type->optional_params;
}

bool type_function_is_variadic(const TypeNode *type) {
    return type_is_function_signature(type) && type->variadic;
}

const TypeNode *type_function_rest(const TypeNode *type) {
    if (!type_is_function_signature(type) || !type->variadic)
        return type_any();
    return type->rest ? type->rest : type_any();
}

const TypeNode *type_function_param(const TypeNode *type,
                                     std::size_t index) {
    if (!type_is_function_signature(type) || index + 1 >= type->args.size())
        return type_any();
    return type->args[index];
}

const TypeNode *type_function_result(const TypeNode *type) {
    if (!type_is_function_signature(type))
        return type_any();
    return type->args.back();
}

bool type_constraint_has_arguments(const struct type_constraint *type) {
    if (!type || !type->detail)
        return false;
    const TypeNode *node = static_cast<const TypeNode *>(type->detail);
    return !node->args.empty();
}

bool type_constraint_is_function_type(const struct type_constraint *type) {
    if (!type || !type->detail)
        return false;
    const TypeNode *node = static_cast<const TypeNode *>(type->detail);
    return node->kind == TYPE_CALLABLE && !node->args.empty();
}

const TypeNode *type_element(const TypeNode *type, std::size_t index) {
    if (!type || index >= type->args.size())
        return type_any();
    return type->args[index] ? type->args[index] : type_any();
}

const char *type_display(const TypeNode *type) {
    return type ? type->display.c_str() : "any";
}

bool type_equal(const TypeNode *a, const TypeNode *b) {
    return a == b;
}

struct type_constraint *type_apply_generic(struct type_constraint *base,
                                           struct type_constraint *arg1,
                                           struct type_constraint *arg2) {
    if (!base) {
        free_type_constraint(arg1);
        free_type_constraint(arg2);
        return NULL;
    }

    if (base->kind == TYPE_GENERATOR) {
        if (!arg1) {
            char message[256];
            std::snprintf(message, sizeof(message),
                          "type generator expects 1 or 2 type argument(s)");
            diag_report(g_token_line, g_token_column, "type error", message);
            g_statement_invalid = true;
            free_type_constraint(arg1);
            free_type_constraint(arg2);
            return base;
        }
        std::vector<const TypeNode *> args;
        args.push_back(type_from_constraint(arg1));
        args.push_back(arg2 ? type_from_constraint(arg2) : type_any());
        free_type_constraint(arg1);
        free_type_constraint(arg2);
        const TypeNode *node =
            type_container(TYPE_GENERATOR, args, base->nullable);
        base->display = node->display.c_str();
        attach_type_detail(base, node);
        return base;
    }

    if (base->kind == TYPE_TUPLE) {
        std::vector<const TypeNode *> args;
        if (arg1)
            args.push_back(type_from_constraint(arg1));
        if (arg2)
            args.push_back(type_from_constraint(arg2));
        free_type_constraint(arg1);
        free_type_constraint(arg2);
        const TypeNode *node =
            type_container(TYPE_TUPLE, args, base->nullable);
        base->display = node->display.c_str();
        attach_type_detail(base, node);
        return base;
    }

    int arity = type_container_arity(base->kind);
    if (arity < 0) {
        char message[256];
        std::snprintf(message, sizeof(message),
                      "type %s does not accept type arguments",
                      type_constraint_name(base));
        diag_report(g_token_line, g_token_column, "type error", message);
        g_statement_invalid = true;
        free_type_constraint(arg1);
        free_type_constraint(arg2);
        return base;
    }
    if ((arity == 1 && (!arg1 || arg2)) ||
        (arity == 2 && (!arg1 || !arg2))) {
        char message[256];
        std::snprintf(message, sizeof(message),
                      "type %s expects %d type argument(s)",
                      type_constraint_name(base), arity);
        diag_report(g_token_line, g_token_column, "type error", message);
        g_statement_invalid = true;
        free_type_constraint(arg1);
        free_type_constraint(arg2);
        return base;
    }

    std::vector<const TypeNode *> args;
    args.push_back(type_from_constraint(arg1));
    if (arity == 2)
        args.push_back(type_from_constraint(arg2));
    free_type_constraint(arg1);
    free_type_constraint(arg2);

    if (base->kind == TYPE_UNION) {
        std::vector<const TypeNode *> members;
        std::function<void(const TypeNode *)> append =
            [&](const TypeNode *type) {
                if (type && type->kind == TYPE_UNION) {
                    for (const TypeNode *member : type->args)
                        append(member);
                    return;
                }
                members.push_back(type ? type : type_any());
            };
        for (const TypeNode *arg : args)
            append(arg);
        return finish_union_constraint(base, members);
    }

    const TypeNode *node = type_container(base->kind, args, base->nullable);
    base->display = node->display.c_str();
    attach_type_detail(base, node);
    return base;
}

struct type_constraint *type_apply_generic_list(
    struct type_constraint *base,
    const std::vector<struct type_constraint *> &args) {
    if (!base) {
        for (struct type_constraint *arg : args)
            free_type_constraint(arg);
        return NULL;
    }

    if (base->kind == TYPE_TUPLE) {
        std::vector<const TypeNode *> members;
        members.reserve(args.size());
        for (struct type_constraint *arg : args)
            members.push_back(type_from_constraint(arg));
        for (struct type_constraint *arg : args)
            free_type_constraint(arg);
        const TypeNode *node =
            type_container(TYPE_TUPLE, members, base->nullable);
        base->display = node->display.c_str();
        attach_type_detail(base, node);
        return base;
    }

    if (base->kind == TYPE_UNION) {
        if (args.size() < 2) {
            char message[256];
            std::snprintf(message, sizeof(message),
                          "type union expects at least 2 type argument(s)");
            diag_report(g_token_line, g_token_column, "type error", message);
            g_statement_invalid = true;
            for (struct type_constraint *arg : args)
                free_type_constraint(arg);
            return base;
        }
        std::vector<const TypeNode *> members;
        std::function<void(const TypeNode *)> append =
            [&](const TypeNode *type) {
                if (type && type->kind == TYPE_UNION) {
                    for (const TypeNode *member : type->args)
                        append(member);
                    return;
                }
                members.push_back(type ? type : type_any());
            };
        for (struct type_constraint *arg : args)
            append(type_from_constraint(arg));
        for (struct type_constraint *arg : args)
            free_type_constraint(arg);
        return finish_union_constraint(base, members);
    }

    int arity = type_container_arity(base->kind);
    if (arity < 0 || args.size() != static_cast<std::size_t>(arity)) {
        char message[256];
        if (arity < 0) {
            std::snprintf(message, sizeof(message),
                          "type %s does not accept type arguments",
                          type_constraint_name(base));
        } else {
            std::snprintf(message, sizeof(message),
                          "type %s expects %d type argument(s)",
                          type_constraint_name(base), arity);
        }
        diag_report(g_token_line, g_token_column, "type error", message);
        g_statement_invalid = true;
        for (struct type_constraint *arg : args)
            free_type_constraint(arg);
        return base;
    }

    std::vector<const TypeNode *> members;
    members.reserve(args.size());
    for (struct type_constraint *arg : args)
        members.push_back(type_from_constraint(arg));
    for (struct type_constraint *arg : args)
        free_type_constraint(arg);
    const TypeNode *node =
        type_container(base->kind, members, base->nullable);
    base->display = node->display.c_str();
    attach_type_detail(base, node);
    return base;
}

struct type_constraint *type_apply_named_generic(
    struct type_constraint *base,
    const std::vector<struct type_constraint *> &args) {
    if (!base) {
        for (struct type_constraint *arg : args)
            free_type_constraint(arg);
        return NULL;
    }
    std::vector<const TypeNode *> type_args;
    type_args.reserve(args.size());
    for (struct type_constraint *arg : args)
        type_args.push_back(type_from_constraint(arg));
    for (struct type_constraint *arg : args)
        free_type_constraint(arg);
    const TypeNode *node = intern_type(
        TYPE_NAMED, base->name ? base->name : "",
        base->source ? base->source : "", base->nullable, type_args);
    base->display = node->display.c_str();
    attach_type_detail(base, node);
    return base;
}

struct type_constraint *type_apply_function(
    const std::vector<struct type_constraint *> &params,
    struct type_constraint *result) {
    std::vector<const TypeNode *> args;
    args.reserve(params.size() + 1);
    for (struct type_constraint *param : params)
        args.push_back(type_from_constraint(param));
    args.push_back(type_from_constraint(result));

    const TypeNode *node = type_container(TYPE_CALLABLE, args);
    struct type_constraint *type = new_type_constraint(TYPE_CALLABLE);
    type->display = node->display.c_str();
    attach_type_detail(type, node);

    for (struct type_constraint *param : params)
        free_type_constraint(param);
    free_type_constraint(result);
    return type;
}

struct type_constraint *type_apply_prefix(enum type_constraint_kind kind,
                                          struct type_constraint *inner) {
    if (!inner)
        return NULL;
    const TypeNode *inner_node = type_from_constraint(inner);
    const TypeNode *node =
        type_container(kind, std::vector<const TypeNode *>{inner_node});
    struct type_constraint *type = new_type_constraint(kind);
    type->name = inner->name;
    type->source = inner->source;
    type->display = node->display.c_str();
    attach_type_detail(type, node);
    free_type_constraint(inner);
    return type;
}

struct type_constraint *type_apply_nullable(struct type_constraint *base) {
    if (!base)
        return NULL;
    const TypeNode *node = type_from_constraint(base);
    const TypeNode *nullable = type_nullable(node);
    base->nullable = true;
    base->display = nullable->display.c_str();
    attach_type_detail(base, nullable);
    return base;
}

struct type_constraint *type_make_union(struct type_constraint *left,
                                        struct type_constraint *right) {
    struct type_constraint *base = new_type_constraint(TYPE_UNION);
    std::vector<struct type_constraint *> args;
    if (left)
        args.push_back(left);
    if (right)
        args.push_back(right);
    return type_apply_generic_list(base, args);
}

struct type_constraint *type_make_intersection(
    struct type_constraint *left, struct type_constraint *right) {
    struct type_constraint *base = new_type_constraint(TYPE_INTERSECTION);
    std::vector<const TypeNode *> members;
    std::function<void(const TypeNode *)> append =
        [&](const TypeNode *type) {
            if (!type) {
                members.push_back(type_any());
                return;
            }
            if (type->kind == TYPE_INTERSECTION) {
                for (const TypeNode *member : type->args)
                    append(member);
                return;
            }
            members.push_back(type);
        };
    append(type_from_constraint(left));
    append(type_from_constraint(right));
    free_type_constraint(left);
    free_type_constraint(right);
    std::vector<const TypeNode *> unique;
    for (const TypeNode *member : members) {
        bool seen = false;
        for (const TypeNode *existing : unique) {
            if (existing == member) {
                seen = true;
                break;
            }
        }
        if (!seen)
            unique.push_back(member);
    }
    const TypeNode *node = unique.size() == 1
                               ? unique[0]
                               : type_container(TYPE_INTERSECTION, unique,
                                                base->nullable);
    base->display = node->display.c_str();
    attach_type_detail(base, node);
    return base;
}


namespace detail {
/* One hard-coded relation between two runtime type kinds.  `Same` is
 * containment (match_type), `Convert` is an implicit scalar conversion,
 * `Narrow` is a runtime narrowing of an open numeric supertype. */
struct kind_relation_entry {
    enum type_constraint_kind actual;
    enum type_constraint_kind expected;
    StoreRelation relation;
};

constexpr kind_relation_entry kKindRelations[] = {
    /* Capability and handle families. */
    {TYPE_TCP_SOCKET, TYPE_SOCKET, StoreRelation::Same},
    {TYPE_TCP_LISTENER, TYPE_SOCKET, StoreRelation::Same},
    {TYPE_UDP_SOCKET, TYPE_SOCKET, StoreRelation::Same},
    {TYPE_LISTENER, TYPE_SOCKET, StoreRelation::Same},
    {TYPE_TCP_LISTENER, TYPE_LISTENER, StoreRelation::Same},
    {TYPE_TCP_SOCKET, TYPE_STREAM, StoreRelation::Same},
    {TYPE_FILE, TYPE_STREAM, StoreRelation::Same},
    {TYPE_PROCESS_PIPE, TYPE_STREAM, StoreRelation::Same},
    {TYPE_THREAD_ENDPOINT, TYPE_ENDPOINT, StoreRelation::Same},
    {TYPE_THREAD_FUTURE, TYPE_JOB, StoreRelation::Same},
    {TYPE_WORKER_JOB, TYPE_JOB, StoreRelation::Same},
    {TYPE_PROCESS, TYPE_PROCESS_HANDLE, StoreRelation::Same},

    /* `number` is the numeric supertype. */
    {TYPE_INT, TYPE_NUMBER, StoreRelation::Same},
    {TYPE_FLOAT, TYPE_NUMBER, StoreRelation::Same},
    {TYPE_NUMBER, TYPE_NUMBER, StoreRelation::Same},
    {TYPE_BYTE, TYPE_NUMBER, StoreRelation::Same},
    {TYPE_NUMBER, TYPE_INT, StoreRelation::Narrow},
    {TYPE_NUMBER, TYPE_FLOAT, StoreRelation::Narrow},
    {TYPE_NUMBER, TYPE_BYTE, StoreRelation::Narrow},
    {TYPE_NUMBER, TYPE_CHAR, StoreRelation::Narrow},

    /* Implicit scalar conversions. */
    {TYPE_BYTE, TYPE_INT, StoreRelation::Convert},
    {TYPE_CHAR, TYPE_INT, StoreRelation::Convert},
    {TYPE_INT, TYPE_FLOAT, StoreRelation::Convert},
    {TYPE_BYTE, TYPE_FLOAT, StoreRelation::Convert},
    {TYPE_CHAR, TYPE_FLOAT, StoreRelation::Convert},
    {TYPE_BYTE, TYPE_CHAR, StoreRelation::Convert},
};

/* One named-type conversion.  A null source name matches `actual_kind`
 * instead of a named type; a null target name matches `target_kind`. */
struct named_conversion_entry {
    const char *source;
    const char *name;
    enum type_constraint_kind actual_kind;
    const char *target_source;
    const char *target_name;
    enum type_constraint_kind target_kind;
};

constexpr named_conversion_entry kNamedConversions[] = {
    /* Numeric scalars build a Complex value. */
    {nullptr, nullptr, TYPE_INT, "std.complex", "Complex", TYPE_INVALID},
    {nullptr, nullptr, TYPE_FLOAT, "std.complex", "Complex", TYPE_INVALID},
    {nullptr, nullptr, TYPE_NUMBER, "std.complex", "Complex", TYPE_INVALID},
    {nullptr, nullptr, TYPE_BYTE, "std.complex", "Complex", TYPE_INVALID},

    /* Linear-algebra views. */
    {"std.linalg", "MatrixLine", TYPE_INVALID, nullptr, nullptr,
     TYPE_NUMBER},
    {"std.linalg", "MatrixLine", TYPE_INVALID, nullptr, nullptr,
     TYPE_FLOAT},
    {"std.linalg", "MatrixLine", TYPE_INVALID, "std.linalg", "Matrix",
     TYPE_INVALID},
    {"std.linalg", "MatrixLine", TYPE_INVALID, "std.linalg", "Vector",
     TYPE_INVALID},
    {"std.linalg", "Matrix", TYPE_INVALID, "std.linalg", "Vector",
     TYPE_INVALID},
    {"std.linalg", "ComplexMatrixLine", TYPE_INVALID, "std.linalg",
     "ComplexMatrix", TYPE_INVALID},
    {"std.linalg", "ComplexMatrixLine", TYPE_INVALID, "std.linalg",
     "ComplexVector", TYPE_INVALID},
    {"std.linalg", "ComplexMatrixLine", TYPE_INVALID, "std.complex",
     "Complex", TYPE_INVALID},
    {"std.linalg", "ComplexMatrix", TYPE_INVALID, "std.linalg",
     "ComplexVector", TYPE_INVALID},
};

bool named_type_is(const TypeNode *type, const char *source,
                   const char *name) {
    if (!type || type->kind != TYPE_NAMED || !name)
        return false;
    structtype_lookup_result lookup;
    if (!lookup_named_type(type, lookup))
        return false;
    const type_def *def =
        lookup.structure
            ? static_cast<const type_def *>(lookup.structure)
            : static_cast<const type_def *>(lookup.enumeration);
    if (!def)
        return false;
    return def->package == source && def->name == name;
}

bool lookup_kind_relation(enum type_constraint_kind actual,
                          enum type_constraint_kind expected,
                          StoreRelation &relation) {
    for (const kind_relation_entry &entry : kKindRelations) {
        if (entry.actual != actual || entry.expected != expected)
            continue;
        relation = entry.relation;
        return true;
    }
    return false;
}

bool lookup_named_conversion(const TypeNode *actual,
                             const TypeNode *expected) {
    if (!actual || !expected)
        return false;
    for (const named_conversion_entry &entry : kNamedConversions) {
        const bool actual_matches =
            entry.name ? named_type_is(actual, entry.source, entry.name)
                       : actual->kind == entry.actual_kind;
        if (!actual_matches)
            continue;
        const bool target_matches =
            entry.target_name
                ? named_type_is(expected, entry.target_source,
                                entry.target_name)
                : expected->kind == entry.target_kind;
        if (target_matches)
            return true;
    }
    return false;
}


std::unordered_map<std::string, std::vector<const TypeNode *>>
    g_generic_default_types;

std::unordered_map<std::string,
                   std::unordered_map<std::string, std::string>>
    g_selective_imports;

std::unordered_map<std::string,
                   std::unordered_map<std::string, std::string>>
    g_selective_import_names;

bool lookup_named_type(const TypeNode *type,
                       structtype_lookup_result &out) {
    if (!type || type->kind != TYPE_NAMED)
        return false;
    out = structtype_lookup_result();

    const char *logical_module = diag_current_package_name().c_str();
    const char *resolved_source = type->source.c_str();
    std::string selected_source;
    std::string selected_name = type->name;
    auto source_it = g_selective_imports.find(type->source);
    if (source_it != g_selective_imports.end()) {
        auto alias_it = source_it->second.find(type->name);
        if (alias_it != source_it->second.end()) {
            selected_source = alias_it->second;
            resolved_source = selected_source.c_str();
            auto name_it = g_selective_import_names.find(type->source);
            if (name_it != g_selective_import_names.end()) {
                auto original_it = name_it->second.find(type->name);
                if (original_it != name_it->second.end())
                    selected_name = original_it->second;
            }
        }
    }

    struct_def *structure =
        structtype_find_struct(resolved_source, selected_name.c_str());
    if (!structure)
        structure = structtype_find_struct_by_name(logical_module,
                                                   selected_name.c_str(), NULL);
    if (!structure && !selected_source.empty())
        structure = structtype_find_struct_by_name(NULL, selected_name.c_str(),
                                                   NULL);
    if (structure) {
        out.kind = STRUCTTYPE_LOOKUP_STRUCT;
        out.structure = structure;
        return true;
    }
    enum_def *enumeration =
        structtype_find_enum(resolved_source, selected_name.c_str());
    if (!enumeration)
        enumeration = structtype_find_enum_by_name(logical_module,
                                                   selected_name.c_str(), NULL);
    if (!enumeration && !selected_source.empty())
        enumeration = structtype_find_enum_by_name(NULL, selected_name.c_str(),
                                                   NULL);
    if (enumeration) {
        out.kind = STRUCTTYPE_LOOKUP_ENUM;
        out.enumeration = enumeration;
        return true;
    }
    protocol_def *protocol =
        structtype_find_protocol(resolved_source, selected_name.c_str());
    if (!protocol)
        protocol = structtype_find_protocol_by_name(logical_module,
                                                    selected_name.c_str(), NULL);
    if (!protocol && !selected_source.empty())
        protocol = structtype_find_protocol_by_name(NULL, selected_name.c_str(),
                                                    NULL);
    if (protocol) {
        out.kind = STRUCTTYPE_LOOKUP_PROTOCOL;
        out.protocol = protocol;
        return true;
    }

    std::string error;
    return structtype_lookup_type(resolved_source,
                                  diag_current_package_name().c_str(),
                                  selected_name.c_str(), out, error) ==
           STRUCTTYPE_LOOKUP_FOUND;
}

namespace {

/* True when `general` accepts every value of `specific` and therefore makes
 * it redundant as a union member.  Protocol members never swallow concrete
 * ones: keeping the concrete member is more useful for hover and calls. */
bool union_member_accepts(const TypeNode *general, const TypeNode *specific) {
    if (!general || !specific || general == specific)
        return false;
    if (general->kind == TYPE_ANY)
        return true;
    if (general->kind == TYPE_VAR || general->kind == TYPE_INVALID)
        return false;
    if (general->kind == TYPE_NAMED && specific->kind != TYPE_NAMED)
        return false;
    if (general->kind == TYPE_NAMED && specific->kind == TYPE_NAMED &&
        (general->source != specific->source ||
         general->name != specific->name))
        return false;
    /* Without the frontend's matcher keep every member: a union that is not
     * minimized is still correct, just more verbose. */
    const ski::source_compile::hooks &source_hooks =
        ski::source_compile::current();
    if (!source_hooks.match_type)
        return false;
    if (source_hooks.match_type(specific, general) != MatchResult::Ok)
        return false;
    return source_hooks.match_type(general, specific) != MatchResult::Ok ||
           general->args.size() > specific->args.size();
}
} // namespace

const TypeNode *minimize_union(const TypeNode *type) {
    if (!type)
        return type_any();
    if (type->kind != TYPE_UNION)
        return normalize_nullable(type);
    std::vector<const TypeNode *> members;
    std::vector<const TypeNode *> pending(type->args.rbegin(),
                                          type->args.rend());
    while (!pending.empty()) {
        const TypeNode *member = pending.back();
        pending.pop_back();
        if (!member)
            member = type_any();
        if (member->kind == TYPE_UNION) {
            for (auto it = member->args.rbegin(); it != member->args.rend();
                 ++it)
                pending.push_back(*it);
            continue;
        }
        if (member->kind == TYPE_ANY)
            return type_any();
        bool seen = false;
        for (const TypeNode *existing : members) {
            if (existing == member) {
                seen = true;
                break;
            }
        }
        if (!seen)
            members.push_back(member);
    }
    std::vector<const TypeNode *> kept;
    kept.reserve(members.size());
    for (std::size_t i = 0; i < members.size(); ++i) {
        bool redundant = false;
        for (std::size_t j = 0; j < members.size() && !redundant; ++j) {
            if (i != j && union_member_accepts(members[j], members[i]))
                redundant = true;
        }
        if (!redundant)
            kept.push_back(members[i]);
    }
    if (kept.empty())
        return type_any();
    if (kept.size() == 1)
        return kept[0];
    /* `number` is exactly the union of the numeric scalar types, so a
     * union of int/float members is the same type as `number`. */
    bool numeric_union = true;
    for (const TypeNode *member : kept) {
        if (!member || (member->kind != TYPE_INT &&
                        member->kind != TYPE_FLOAT &&
                        member->kind != TYPE_NUMBER)) {
            numeric_union = false;
            break;
        }
    }
    if (numeric_union)
        return type_builtin(TYPE_NUMBER, type->nullable);
    return type_container(TYPE_UNION, kept, type->nullable);
}

const TypeNode *instantiate_type(const TypeNode *type,
                                 const TypeBindings &bindings) {
    constexpr int kMaxSubstitutionDepth = 512;
    struct expander {
        const TypeBindings &bindings;
        const TypeNode *run(const TypeNode *type, int depth) {
            if (!type)
                return type_any();
            if (depth > kMaxSubstitutionDepth)
                return type_any();
            if (type->kind == TYPE_VAR) {
                auto it = bindings.find(type->name);
                if (it == bindings.end() || !it->second)
                    return type_any();
                const TypeNode *bound = it->second;
                /* Follow variable-to-variable chains only; a bound
                 * container is returned as-is, matching the original
                 * substituted value.  The hop limit breaks cycles. */
                int hops = 0;
                while (bound->kind == TYPE_VAR && hops < kMaxSubstitutionDepth) {
                    if (bound == type)
                        break;
                    auto next = bindings.find(bound->name);
                    if (next == bindings.end() || !next->second ||
                        next->second == bound)
                        break;
                    bound = next->second;
                    ++hops;
                }
                if (hops >= kMaxSubstitutionDepth)
                    return type_any();
                if (type->nullable && !bound->nullable)
                    return type_nullable(bound);
                return bound;
            }
            if (type->args.empty())
                return type;
            std::vector<const TypeNode *> args;
            args.reserve(type->args.size());
            bool changed = false;
            for (const TypeNode *arg : type->args) {
                const TypeNode *instantiated = run(arg, depth + 1);
                args.push_back(instantiated);
                if (instantiated != arg)
                    changed = true;
            }
            const TypeNode *rest = type->rest
                                       ? run(type->rest, depth + 1)
                                       : nullptr;
            if (rest != type->rest)
                changed = true;
            if (!changed)
                return type;
            if (type->kind == TYPE_NAMED) {
                return type_named_generic(type->source.c_str(),
                                          type->name.c_str(), args,
                                          type->nullable);
            }
            if (type->kind == TYPE_CALLABLE ||
                type->kind == TYPE_FUNCTION ||
                type->kind == TYPE_BUILTIN) {
                return make_function_type(
                    type->kind, args, type->optional_params,
                    type->variadic, type->nullable, rest);
            }
            if (type->kind == TYPE_UNION)
                return minimize_union(
                    type_container(TYPE_UNION, args, type->nullable));
            return type_container(type->kind, args, type->nullable);
        }
    };
    expander expand{bindings};
    return expand.run(type, 0);
}

} // namespace detail

} // namespace typecheck
} // namespace ski

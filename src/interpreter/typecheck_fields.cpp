#include "typecheck_fields.h"
#include "typecheck_generic.h"

#include <cstring>
#include <initializer_list>
#include <vector>

namespace ski {
namespace typecheck {

using namespace detail;

const TypeNode *unwrap_ref_type(const TypeNode *type) {
    if (!type)
        return type;
    if (type->kind == TYPE_REF || type->kind == TYPE_WEAK) {
        const TypeNode *inner = type_element(type, 0);
        return inner ? unwrap_ref_type(inner) : type;
    }
    if (type->nullable) {
        const TypeNode *inner =
            type_container(type->kind, type->args, false);
        if (inner && inner != type)
            return unwrap_ref_type(inner);
    }
    return type;
}

const TypeNode *native_handle_field_type(const TypeNode *base_type,
                                         const char *name) {
    if (!base_type || !name)
        return NULL;
    const TypeNode *integer = type_builtin(TYPE_INT);
    const TypeNode *boolean = type_builtin(TYPE_BOOL);
    const TypeNode *null_type = type_builtin(TYPE_NULL);
    const TypeNode *endpoint = type_builtin(TYPE_ENDPOINT);
    const TypeNode *thread_future = type_builtin(TYPE_THREAD_FUTURE);
    const TypeNode *dict_any = type_container(
        TYPE_DICT, {type_builtin(TYPE_STRING), type_any()});
    const TypeNode *event_list = type_container(TYPE_LIST, {dict_any});
    auto callable = [](std::initializer_list<const TypeNode *> params,
                       const TypeNode *result, int optional = 0) {
        std::vector<const TypeNode *> args(params);
        args.push_back(result);
        return make_function_type(TYPE_CALLABLE, args, optional);
    };

    switch (base_type->kind) {
        case TYPE_ENDPOINT:
        case TYPE_THREAD_ENDPOINT:
            if (std::strcmp(name, "send") == 0)
                return callable({type_any()}, null_type);
            if (std::strcmp(name, "try_send") == 0)
                return callable({type_any()}, boolean);
            if (std::strcmp(name, "recv") == 0)
                return callable(
                    {integer},
                    type_nullable(type_builtin(TYPE_THREAD_MESSAGE)), 1);
            if (std::strcmp(name, "try_recv") == 0)
                return callable({}, dict_any);
            if (std::strcmp(name, "close") == 0 ||
                std::strcmp(name, "close_send") == 0 ||
                std::strcmp(name, "close_recv") == 0)
                return callable({}, null_type);
            if (std::strcmp(name, "child") == 0 ||
                std::strcmp(name, "peer") == 0)
                return endpoint;
            if (std::strcmp(name, "closed") == 0 ||
                std::strcmp(name, "send_closed") == 0 ||
                std::strcmp(name, "recv_closed") == 0)
                return boolean;
            if (std::strcmp(name, "capacity") == 0 ||
                std::strcmp(name, "length") == 0 ||
                std::strcmp(name, "waiters") == 0 ||
                std::strcmp(name, "send_waiters") == 0 ||
                std::strcmp(name, "recv_waiters") == 0 ||
                std::strcmp(name, "total_sends") == 0 ||
                std::strcmp(name, "total_recvs") == 0 ||
                std::strcmp(name, "send_timeouts") == 0 ||
                std::strcmp(name, "recv_timeouts") == 0)
                return integer;
            if (std::strcmp(name, "stats") == 0)
                return dict_any;
            return NULL;

        case TYPE_SHARED: {
            const TypeNode *inner = type_element(base_type, 0);
            if (std::strcmp(name, "get") == 0 ||
                std::strcmp(name, "load") == 0)
                return callable({}, inner);
            return NULL;
        }

        case TYPE_LOCKED: {
            const TypeNode *inner = type_element(base_type, 0);
            if (std::strcmp(name, "lock") == 0)
                return callable({type_any()}, type_any());
            if (std::strcmp(name, "lock_timeout") == 0)
                return callable({type_any(), integer}, type_any());
            if (std::strcmp(name, "get") == 0)
                return callable({}, inner);
            if (std::strcmp(name, "set") == 0)
                return callable({inner}, inner);
            if (std::strcmp(name, "acquire") == 0)
                return callable(
                    {integer},
                    type_container(TYPE_LOCKED_GUARD,
                                   {inner ? inner : type_any()}),
                    1);
            if (std::strcmp(name, "wait") == 0)
                return callable({type_any(), integer}, boolean, 1);
            if (std::strcmp(name, "notify") == 0 ||
                std::strcmp(name, "notify_all") == 0)
                return callable({}, null_type);
            return NULL;
        }

        case TYPE_LOCKED_GUARD: {
            const TypeNode *inner = type_element(base_type, 0);
            const TypeNode *value_type = inner ? inner : type_any();
            if (std::strcmp(name, "value") == 0)
                return value_type;
            if (std::strcmp(name, "set") == 0)
                return callable({value_type}, value_type);
            if (std::strcmp(name, "release") == 0)
                return callable({}, boolean);
            return NULL;
        }

        case TYPE_THREAD_MESSAGE:
            if (std::strcmp(name, "payload") == 0)
                return type_any();
            if (std::strcmp(name, "handles") == 0)
                return dict_any;
            return NULL;

        case TYPE_THREAD_FUTURE:
            if (std::strcmp(name, "wait") == 0)
                return callable({integer}, type_any(), 1);
            if (std::strcmp(name, "try_wait") == 0)
                return callable({}, dict_any);
            if (std::strcmp(name, "cancel") == 0)
                return callable({}, boolean);
            return NULL;

        case TYPE_FS_WATCHER:
            if (std::strcmp(name, "events") == 0)
                return callable({integer}, event_list, 1);
            if (std::strcmp(name, "events_async") == 0)
                return callable({integer}, event_list, 1);
            if (std::strcmp(name, "close") == 0)
                return callable({}, boolean);
            return NULL;

        case TYPE_JOB:
            if (std::strcmp(name, "wait") == 0)
                return callable({integer}, type_any(), 1);
            return NULL;

        case TYPE_WORKER_JOB:
            if (std::strcmp(name, "wait") == 0)
                return callable({integer}, type_any(), 1);
            if (std::strcmp(name, "done") == 0)
                return boolean;
            if (std::strcmp(name, "id") == 0)
                return integer;
            return NULL;

        case TYPE_THREAD:
            if (std::strcmp(name, "join") == 0)
                return callable({integer}, type_any(), 1);
            if (std::strcmp(name, "detach") == 0)
                return callable({}, null_type);
            if (std::strcmp(name, "is_alive") == 0 ||
                std::strcmp(name, "cancel") == 0)
                return callable({}, boolean);
            if (std::strcmp(name, "channel") == 0)
                return type_nullable(endpoint);
            if (std::strcmp(name, "id") == 0)
                return integer;
            return NULL;

        case TYPE_THREAD_POOL:
            if (std::strcmp(name, "submit") == 0)
                return callable({type_any(), integer}, thread_future, 1);
            if (std::strcmp(name, "close") == 0 ||
                std::strcmp(name, "join") == 0)
                return callable({}, null_type);
            if (std::strcmp(name, "stats") == 0)
                return callable({}, dict_any);
            if (std::strcmp(name, "size") == 0)
                return integer;
            return NULL;

        case TYPE_WORKER_POOL:
            if (std::strcmp(name, "call") == 0)
                return callable({type_any(), type_any(), integer},
                                type_any(), 1);
            if (std::strcmp(name, "call_bytes") == 0)
                return callable(
                    {type_any(), type_any(), type_builtin(TYPE_BYTES),
                     integer},
                    type_any(), 1);
            if (std::strcmp(name, "submit") == 0)
                return callable({type_any(), type_any()},
                                type_builtin(TYPE_WORKER_JOB));
            if (std::strcmp(name, "submit_bytes") == 0)
                return callable(
                    {type_any(), type_any(), type_builtin(TYPE_BYTES)},
                    type_builtin(TYPE_WORKER_JOB));
            if (std::strcmp(name, "map") == 0)
                return callable(
                    {type_any(), type_any(), integer},
                    type_container(TYPE_LIST, {type_any()}), 1);
            if (std::strcmp(name, "shutdown") == 0)
                return callable({}, null_type);
            if (std::strcmp(name, "stats") == 0)
                return callable({}, dict_any);
            return NULL;

        default:
            return NULL;
    }
}

StaticTypeInfo *find_static_info(StaticTypeMap &types,
                                 const TypeNode *type) {
    type = unwrap_ref_type(type);
    if (!type || type->kind != TYPE_NAMED)
        return NULL;
    auto it = types.find(detail::generic_defaults_key(
        type->source.c_str(), type->name.c_str()));
    return it == types.end() ? NULL : &it->second;
}

const TypeNode *static_field_type(StaticTypeMap &types,
                                  const TypeNode *type,
                                  const char *field) {
    StaticTypeInfo *info = find_static_info(types, type);
    const ConstTypeMap *fields = NULL;
    const std::vector<std::string> *params = NULL;
    if (info) {
        fields = &info->fields;
        params = &info->generic_params;
    } else if (type && type->kind == TYPE_NAMED) {
        auto meta = g_generic_type_meta.find(detail::generic_defaults_key(
            type->source.c_str(), type->name.c_str()));
        if (meta != g_generic_type_meta.end()) {
            fields = &meta->second.fields;
            params = &meta->second.params;
        }
    }
    if (!fields)
        return type_any();
    auto it = fields->find(field ? field : "");
    if (it == fields->end())
        return type_any();
    if (!params || params->empty() || !type ||
        type->args.size() != params->size())
        return it->second;
    TypeBindings bindings;
    for (std::size_t i = 0; i < params->size(); ++i)
        bindings[(*params)[i]] = type->args[i];
    return instantiate_type(it->second, bindings);
}

} // namespace typecheck
} // namespace ski

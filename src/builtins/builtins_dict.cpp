#include "builtins_internal.h"

struct value_t *call_dict_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    struct value_t *arg = args.empty() ? NULL : args[0];
    struct value_t *ret = NULL;
    switch (functype) {
        case B_dict_get:
        case B_dict_has: {
            if (args[0]->type != T_dict) {
                yyerror("%s expects a dict, got %s",
                        functype == B_dict_get ? "std.dict.get"
                                               : "std.dict.has",
                        typename_of(args[0]));
                break;
            }
            struct dict_value_t *dict = (struct dict_value_t *)args[0];
            int found_index = -1;
            if (args[1]->type == T_string) {
                found_index = dict_find_index_string_fast(dict, args[1]);
                if (found_index < 0 && dict->payload &&
                    dict->payload->lazy_member)
                    found_index = dict_find_index(dict, args[1]);
            } else {
                if (!dict_key_allowed(args[1])) {
                    yyerror("%s: %s, got %s",
                            functype == B_dict_get ? "std.dict.get"
                                                   : "std.dict.has",
                            dict_key_error(), typename_of(args[1]));
                    break;
                }
                found_index = dict_find_index(dict, args[1]);
            }
            struct value_t *found =
                found_index >= 0
                    ? dict->payload->items[(size_t)found_index].second
                    : NULL;
            if (functype == B_dict_has) {
                ret = newintval(found ? 1 : 0);
            } else if (found) {
                ret = dupval(found);
            } else if (args.size() == 3) {
                ret = dupval(args[2]);
            } else {
                ret = newnull();
            }
            break;
        }
        case B_dict_keys:
        case B_dict_values: {
            if (arg->type != T_dict) {
                yyerror("%s expects a dict, got %s",
                        functype == B_dict_keys ? "std.dict.keys"
                                                : "std.dict.values",
                        typename_of(arg));
                break;
            }
            struct dict_value_t *dict = (struct dict_value_t *)arg;
            struct list_value_t *out = newlistval();
            out->payload->items.reserve(dict->payload->items.size());
            for (auto &entry : dict->payload->items)
                out->payload->items.push_back(dupval(
                    functype == B_dict_keys ? entry.first : entry.second));
            ret = (struct value_t *)out;
            break;
        }
        case B_dict_items: {
            if (arg->type != T_dict) {
                yyerror("std.dict.items expects a dict, got %s",
                        typename_of(arg));
                break;
            }
            struct dict_value_t *dict = (struct dict_value_t *)arg;
            struct list_value_t *out = newlistval();
            out->payload->items.reserve(dict->payload->items.size());
            for (auto &entry : dict->payload->items) {
                struct list_value_t *pair = newtupleval();
                pair->payload->items.push_back(dupval(entry.first));
                pair->payload->items.push_back(dupval(entry.second));
                out->payload->items.push_back((struct value_t *)pair);
            }
            ret = (struct value_t *)out;
            break;
        }
        case B_dict_delete_in_place: {
            if (args.size() != 2 || args[0]->type != T_dict) {
                yyerror("std.dict.delete_in_place expects a dict and a key");
                break;
            }
            if (value_is_readonly(args[0])) {
                yyerror("cannot modify a read-only dict");
                break;
            }
            struct dict_value_t *dict = (struct dict_value_t *)args[0];
            if (!dict_key_allowed(args[1])) {
                yyerror("std.dict.delete_in_place: %s, got %s",
                        dict_key_error(), typename_of(args[1]));
                break;
            }
            int remove_index = dict_find_index(dict, args[1]);
            if (remove_index < 0) {
                ret = dupval(args[0]);
                break;
            }
            if (dict->payload.use_count() > 2) {
                auto copy = ski::make_intrusive<struct dict_payload>();
                copy->is_namespace = dict->payload->is_namespace;
                copy->logical_package = dict->payload->logical_package;
                copy->items.reserve(dict->payload->items.size());
                for (const auto &entry : dict->payload->items)
                    copy->items.push_back(
                        {dupval(entry.first), dupval(entry.second)});
                dict->payload = std::move(copy);
                dict->payload_raw = dict->payload.get();
            }
            value_t *removed_key =
                dict->payload->items[remove_index].first;
            value_t *removed_value =
                dict->payload->items[remove_index].second;
            dict->payload->items.erase(
                dict->payload->items.begin() + remove_index);
            /* vector::erase destroys the pair but not the values. */
            freeval(removed_key);
            freeval(removed_value);
            dict->payload->index.clear();
            dict->payload->index_valid = false;
            dict->payload->index_size = 0;
            ret = dupval(args[0]);
            break;
        }
        case B_dict_delete: {
            if (args[0]->type != T_dict) {
                yyerror("std.dict.delete expects a dict, got %s",
                        typename_of(args[0]));
                break;
            }
            struct dict_value_t *source = (struct dict_value_t *)args[0];
            if (!dict_key_allowed(args[1])) {
                yyerror("std.dict.delete: %s, got %s", dict_key_error(),
                        typename_of(args[1]));
                break;
            }
            int remove_index = dict_find_index(source, args[1]);
            struct dict_value_t *out = newdictval();
            out->payload->items.reserve(source->payload->items.size());
            for (size_t i = 0; i < source->payload->items.size(); ++i) {
                if ((int)i == remove_index)
                    continue;
                dict_append_item(out,
                                 dupval(source->payload->items[i].first),
                                 dupval(source->payload->items[i].second));
            }
            ret = (struct value_t *)out;
            break;
        }
        case B_dict_merge: {
            if (args[0]->type != T_dict || args[1]->type != T_dict) {
                yyerror("std.dict.merge expects two dicts");
                break;
            }
            struct dict_value_t *left = (struct dict_value_t *)args[0];
            struct dict_value_t *right = (struct dict_value_t *)args[1];
            struct dict_value_t *out = newdictval();
            out->payload->items.reserve(left->payload->items.size() +
                                        right->payload->items.size());
            for (auto &entry : left->payload->items) {
                if (!dict_key_allowed(entry.first)) {
                    yyerror("std.dict.merge: %s, got %s", dict_key_error(),
                            typename_of(entry.first));
                    freeval((struct value_t *)out);
                    return NULL;
                }
                dict_append_item(out, dupval(entry.first),
                                 dupval(entry.second));
            }
            for (auto &entry : right->payload->items) {
                if (!dict_key_allowed(entry.first)) {
                    yyerror("std.dict.merge: %s, got %s", dict_key_error(),
                            typename_of(entry.first));
                    freeval((struct value_t *)out);
                    return NULL;
                }
                int found = dict_find_index(out, entry.first);
                if (found >= 0) {
                    freeval(out->payload->items[(size_t)found].second);
                    out->payload->items[(size_t)found].second =
                        dupval(entry.second);
                } else {
                    dict_append_item(out, dupval(entry.first),
                                     dupval(entry.second));
                }
            }
            ret = (struct value_t *)out;
            break;
        }
        case B_dict_index_by: {
            if (args.size() < 2 || args[0]->type != T_list) {
                yyerror("std.dict.index_by expects a list and a key function");
                break;
            }
            struct list_value_t *list = (struct list_value_t *)args[0];
            struct value_t *key_fn = args[1];
            struct dict_value_t *out = newdictval();
            gc_root_scope roots(active_scope_context());
            roots.add(key_fn);
            roots.add((struct value_t *)out);
            for (struct value_t *item : list->payload->items) {
                std::vector<struct value_t *> call_args;
                call_args.push_back(dupval(item));
                struct value_t *key =
                    ski_call_function(key_fn, std::move(call_args));
                if (!key) {
                    roots.reset();
                    freeval((struct value_t *)out);
                    return NULL;
                }
                if (!dict_key_allowed(key)) {
                    yyerror("std.dict.index_by: %s, got %s",
                            dict_key_error(), typename_of(key));
                    freeval(key);
                    roots.reset();
                    freeval((struct value_t *)out);
                    return NULL;
                }
                int found = dict_find_index(out, key);
                if (found >= 0) {
                    freeval(key);
                    freeval(out->payload->items[(size_t)found].second);
                    out->payload->items[(size_t)found].second =
                        dupval(item);
                } else {
                    dict_append_item(out, key, dupval(item));
                }
            }
            roots.reset();
            ret = (struct value_t *)out;
            break;
        }
        default:
            yyerror("unknown built-in function %d", functype);
            break;
    }
    return ret;
}

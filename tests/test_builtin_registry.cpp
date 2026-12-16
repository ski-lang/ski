/*
 * Registry metadata guard: the method table shared by the type checker and
 * ref dispatch must stay consistent with the builtin specs.
 */
#include "builtin_ids.h"
#include "builtin_methods.h"
#include "builtin_registry.h"

#include <cstdio>
#include <cstring>
#include <string>

namespace {

const ski::builtins::builtin_method_spec *find_joined(
    const ski::builtins::builtin_method_spec *specs, std::size_t count,
    const builtin_method_info &info) {
    for (std::size_t i = 0; i < count; ++i) {
        if (specs[i].receiver == info.receiver &&
            std::strcmp(specs[i].name, info.name) == 0)
            return &specs[i];
    }
    return nullptr;
}

} // namespace

int main() {
    std::string error;
    if (!ski::builtins::validate_builtin_specs(error)) {
        std::fprintf(stderr, "builtin registry: %s\n", error.c_str());
        return 1;
    }

    std::size_t info_count = 0;
    const builtin_method_info *infos = builtin_method_infos(info_count);
    std::size_t spec_count = 0;
    const ski::builtins::builtin_method_spec *specs =
        ski::builtins::builtin_method_specs(spec_count);
    if (!infos || info_count == 0 || !specs ||
        spec_count != info_count)
        return 1;

    for (std::size_t i = 0; i < info_count; ++i) {
        const builtin_method_info &info = infos[i];
        const ski::builtins::builtin_method_spec *joined =
            find_joined(specs, spec_count, info);
        if (!joined || joined->id <= 0 || joined->canonical.empty() ||
            joined->effect != info.effect ||
            joined->callable != info.callable)
            return 1;
        if (info.callable !=
            (ski::builtins::find_builtin_method(info.receiver, info.name) !=
             nullptr))
            return 1;
        /* An _in_place variant only exists when its value method does.
         * `bytes.extend_in_place` is the known exception tracked by the
         * value API plan (F6); it disappears when P3 settles the naming. */
        const std::string method_name(info.name);
        constexpr const char *suffix = "_in_place";
        constexpr std::size_t suffix_len = 9;
        const bool known_orphan =
            info.receiver == builtin_receiver::bytes &&
            method_name == "extend_in_place";
        if (!known_orphan && method_name.size() > suffix_len &&
            method_name.compare(method_name.size() - suffix_len, suffix_len,
                                suffix) == 0 &&
            !find_builtin_method_info(
                info.receiver,
                method_name.substr(0, method_name.size() - suffix_len)
                    .c_str()))
            return 1;
    }

    const ski::builtins::builtin_method_spec *append =
        ski::builtins::find_builtin_method(builtin_receiver::list, "append");
    if (!append || append->id != B_list_append ||
        append->effect != builtin_effect::replace_target)
        return 1;
    const ski::builtins::builtin_method_spec *contains =
        ski::builtins::find_builtin_method(builtin_receiver::list,
                                           "contains");
    if (!contains || contains->effect != builtin_effect::read_only)
        return 1;
    /* Ref-only metadata must not become a type-checked method. */
    if (ski::builtins::find_builtin_method(builtin_receiver::string, "join"))
        return 1;
    const builtin_method_info *join =
        find_builtin_method_info(builtin_receiver::string, "join");
    if (!join || join->effect != builtin_effect::read_only)
        return 1;
    return 0;
}

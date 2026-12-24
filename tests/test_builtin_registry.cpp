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
         * value API plan (F6); it disappears when P3 settles the naming.
         * Tensor methods dispatch directly to `std.tensor.*_assign` kernels
         * and tensor value ops stay free functions, so they have no
         * same-named method counterpart. */
        const std::string method_name(info.name);
        constexpr const char *suffix = "_in_place";
        constexpr std::size_t suffix_len = 9;
        const bool known_orphan =
            info.receiver == builtin_receiver::tensor ||
            (info.receiver == builtin_receiver::bytes &&
             method_name == "extend_in_place");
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

    /* Every _in_place / _assign registry entry should have a value
     * counterpart in the same module.  Known exceptions are tracked by
     * the value API plan: `bytes.extend_in_place` (F6/F7) and fused
     * tensor kernels that intentionally expose no value counterpart
     * (`tensor.fill_assign`, `tensor.lerp_assign`). */
    std::size_t builtin_count = 0;
    const ski::builtins::builtin_spec *builtin_list =
        ski::builtins::builtin_specs(builtin_count);
    auto has_spec = [builtin_list, builtin_count](const char *module,
                                                  const char *name) {
        for (std::size_t i = 0; i < builtin_count; ++i) {
            if (std::strcmp(builtin_list[i].module, module) == 0 &&
                std::strcmp(builtin_list[i].name, name) == 0)
                return true;
        }
        return false;
    };
    for (std::size_t i = 0; i < builtin_count; ++i) {
        const std::string name(builtin_list[i].name);
        constexpr const char *in_place = "_in_place";
        constexpr const char *assign = "_assign";
        std::size_t suffix = 0;
        if (name.size() > 9 && name.compare(name.size() - 9, 9, in_place) == 0)
            suffix = 9;
        else if (name.size() > 7 &&
                 name.compare(name.size() - 7, 7, assign) == 0)
            suffix = 7;
        if (suffix == 0)
            continue;
        const std::string base = name.substr(0, name.size() - suffix);
        if (has_spec(builtin_list[i].module, base.c_str()))
            continue;
        if (std::strcmp(builtin_list[i].module, "_bytes") == 0 &&
            name == "extend_in_place")
            continue;
        if (std::strcmp(builtin_list[i].module, "_tensor") == 0 &&
            (name == "fill_assign" || name == "lerp_assign"))
            continue;
        std::fprintf(stderr, "no value counterpart for %s.%s\n",
                     builtin_list[i].module, builtin_list[i].name);
        return 1;
    }
    return 0;
}

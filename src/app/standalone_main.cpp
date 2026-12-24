/* Standalone runtime entry: run the image appended to this executable
 * without the CLI, tools, REPL or source parser. */
#include "ast.h"
#include "builtins.h"
#include "diagnostics.h"
#include "error_report.h"
#include "eval.h"
#include "eval_context.h"
#include "event_loop.h"
#include "fiber.h"
#include "http.h"
#include "http2.h"
#include "image_store.h"
#include "native_provider.h"
#include "native_async.h"
#include "net.h"
#include "packed_image.h"
#include "package.h"
#include "platform.h"
#include "process_spawn.h"
#include "refvalue.h"
#include "runtime_context.h"
#include "runtime_state.h"
#include "scopestack.h"
#include "startup_profile.h"
#include "structtype.h"
#include "task.h"
#include "typecheck.h"
#include "valuetype.h"
#include "vm.h"
#include "vm_internal.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace {

#ifdef SKI_NATIVE_AOT_RUNTIME
constexpr const char *kRuntimeName = "ski_native_runtime";
#else
constexpr const char *kRuntimeName = "ski_bytecode_runtime";
#endif

struct startup_profile_guard {
    ~startup_profile_guard() { ski::startup_profile::finish(); }
};

struct value_t *runtime_call(struct value_t *callee,
                             std::vector<struct value_t *> args) {
    return call_value_args(callee, std::move(args));
}

struct value_t *runtime_call_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    return call_builtin(functype, args);
}

struct value_t *runtime_call_builtin_raw(
    int functype, const std::vector<struct value_t *> &args) {
    return call_builtin_raw(functype, args);
}

} // namespace

int main(int argc, char **argv) {
    ski::startup_profile::begin();
    startup_profile_guard startup;

    platform_init();
    platform_install_interrupt_handler();
    ski::startup_profile::mark("platform_init");

    ski::typecheck::Mode mode = ski::typecheck::Mode::Warn;
    if (const char *env_mode = std::getenv("SKI_TYPECHECK")) {
        ski::typecheck::Mode parsed;
        if (ski::typecheck::parse_mode(env_mode, parsed))
            mode = parsed;
    }
    ski::typecheck::set_mode(mode);

    struct ski_context runtime_hooks = {runtime_call,
                                        runtime_call_builtin,
                                        runtime_call_builtin_raw,
                                        runtime_error_report};
    ski::native_async::install(&runtime_hooks);
    ski_context_set(&runtime_hooks);

    std::string module_error;
    if (!builtins_register_modules(module_error)) {
        std::fprintf(stderr, "%s: %s\n", kRuntimeName,
                     module_error.c_str());
        return 1;
    }

    ski::app::packed_image packed;
    if (!packed.open()) {
        std::fprintf(stderr, "%s: no application image is attached\n",
                     kRuntimeName);
        return 2;
    }
    ski::bc::store::artifact_header expected;
    ski::bc::store::apply_runtime_profile(expected);
    expected.typecheck_mode = (std::uint32_t)mode;
    ski::bc::store::application_image image;
    std::string error;
    if (!ski::bc::store::decode_image(packed.view(), expected, image, error)) {
        std::fprintf(stderr, "%s: %s\n", kRuntimeName, error.c_str());
        return 2;
    }
    ski::bc::store::install_active_image(image);
    std::unique_ptr<ski::aot::native_provider> native_holder;
    if (!image.native_provider.empty()) {
        native_holder = std::make_unique<ski::aot::native_provider>();
        std::string native_error;
        if (native_holder->load_from_bytes(image.native_provider,
                                           native_error)) {
            ski::aot::set_active_native_provider(native_holder.get());
        } else {
            std::fprintf(stderr, "%s: cannot load native provider: %s\n",
                         kRuntimeName, native_error.c_str());
            return 2;
        }
    }
#ifdef SKI_NATIVE_AOT_RUNTIME
    if (!native_holder) {
        std::fprintf(stderr, "%s: image has no native provider\n",
                     kRuntimeName);
        return 2;
    }
#endif
    if (image.entry.protos.empty()) {
        std::fprintf(stderr, "%s: image has no compiled entry\n",
                     kRuntimeName);
        return 2;
    }

    const std::string executable = platform_executable_path();
    const std::vector<std::string> command_line =
        platform_command_line_args(argc, argv);
    std::vector<std::string> script_args;
    for (std::size_t i = 1; i < command_line.size(); ++i)
        script_args.push_back(command_line[i]);
    sys_invocation_set(std::move(script_args), image.entry.source_name,
                       executable);
    package_configure(executable, {});
    diag_set_package_name("main");
    diag_set_module_name("");
    diag_set_source_name(image.entry.source_name);
    g_interactive = false;

    eval_context context;
    set_active_eval_context(&context);
    eval_begin_root_defers();
    initscope();
    ski_vm_ensure_host();
    package_install_default_std();
    ski::startup_profile::mark("eval_init");

    int status = 0;
    for (std::string_view payload : image.entry.protos) {
        std::shared_ptr<ski::bc::Proto> proto;
        std::string decode_error;
        if (!ski_vm_decode_proto_payload(payload, proto, decode_error)) {
            std::fprintf(stderr, "%s: %s\n", kRuntimeName,
                         decode_error.c_str());
            status = 1;
            break;
        }
        const ski_aot_entry *native_entry =
            native_holder ? native_holder->find(
                                ski::aot::proto_fingerprint(*proto))
                          : nullptr;
        if (native_entry) {
            using entry_type = value_t *(*)(void *, value_t **);
            ski::aot::native_call_scope scope(proto.get(), nullptr, true);
            value_t *native_value =
                ((entry_type)native_entry->entry)(native_holder->helpers(),
                                                  nullptr);
            freeval(native_value);
            if (diag_error_count() > 0) {
                status = 1;
                break;
            }
            continue;
        }
#ifdef SKI_NATIVE_AOT_RUNTIME
        std::fprintf(stderr,
                     "%s: image entry has no native implementation\n",
                     kRuntimeName);
        status = 1;
        break;
#else
        if (native_holder) {
            std::fprintf(stderr,
                         "%s: image entry has no native implementation\n",
                         kRuntimeName);
            status = 1;
            break;
        }
        value_t *value = ski_vm_execute_proto(*proto);
        freeval(value);
        if (diag_error_count() > 0) {
            status = 1;
            break;
        }
#endif
    }
    ski::startup_profile::mark("parse_eval");

    eval_run_root_defers();
    fiber_disable_generator_warnings();
    task_shutdown();
    fiber_shutdown();
#if defined(SKI_ENABLE_HTTP)
    http_shutdown();
#endif
#if defined(SKI_ENABLE_HTTP2)
    http2_shutdown();
#endif
#if defined(SKI_ENABLE_NET)
    net_shutdown();
#endif
    donescope();
    ski::aot::set_active_native_provider(nullptr);
    native_holder.reset();
    ski::bc::store::uninstall_active_image();
    package_clear_import_seeds();
    ref_shutdown();
    ast_thread_shutdown();
    process_spawn_shutdown();
    ski_vm_shutdown();
    structtype_shutdown();
    event_loop_shutdown();
    process_spawn_finish();
    set_active_eval_context(nullptr);
    value_runtime_thread_shutdown();
    ski::startup_profile::mark("shutdown");
    if (diag_error_count() > 0)
        status = 1;
    drain_finish();
    return status;
}

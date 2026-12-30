#include "vm.h"
#include "vm_internal.h"

#include "ast.h"
#include "compiler.h"
#include "cycle.h"
#include "diagnostics.h"
#include "dict.h"
#include "eval.h"
#include "eval_context.h"
#include "eval_internal.h"
#include "gc_roots.h"
#include "pattern.h"
#include "native_provider.h"
#include "bytecode_ir_store.h"
#include "refvalue.h"
#include "scalar_contract.h"
#include "scopestack.h"
#include "source_compile.h"
#include "structtype.h"
#include "symbol.h"
#include "typecheck.h"
#include "typecheck_types.h"
#include "valuetype.h"
#include "platform.h"
#include "runtime_context.h"
#include "runtime_state.h"
#include "vm_host.h"
#include "vm_config.h"

#ifdef SKI_ENABLE_JIT
#include "jit.h"
#endif

#include <chrono>
#include <limits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "control_runtime.h"

#if defined(_MSC_VER)
#define SKI_VM_ALWAYS_INLINE __forceinline
#elif defined(__GNUC__) || defined(__clang__)
#define SKI_VM_ALWAYS_INLINE inline __attribute__((always_inline))
#else
#define SKI_VM_ALWAYS_INLINE inline
#endif

namespace {

struct default_cache_entry {
    std::vector<ski::bc::BytecodeIrPtr> irs;
};

/*
 * Bytecode compilation has two failure modes:
 *  - Fallback: the compiler declined (unsupported construct or a rejection
 *    that still needs the AST backend to diagnose), so the caller may run AST.
 *  - Semantic: the compiler already reported a source error; running AST would
 *    execute part of an invalid function or duplicate the diagnostic.
 */
enum class CompileFailure { None, Fallback, Semantic };

struct function_vm_cache {
    function_code *code = nullptr;
    /*
     * A cached code may be shared with other threads (transferred entry
     * functions).  Keep it alive while this cache exists so freeing the
     * last external reference cannot leave a dangling cache entry.
     */
    std::shared_ptr<function_code> keepalive;
    ski::bc::BytecodeIrPtr ir;
    std::shared_ptr<const compiled_pattern_set> param_patterns;
    struct ParamPatternPlan {
        enum class Kind { None, List, Dict };
        Kind kind = Kind::None;
        bool checked = false;
        bool valid = false;
        std::vector<uint32_t> slots;
        std::vector<std::string> keys;
    };
    std::vector<ParamPatternPlan> param_plans;
#ifdef SKI_ENABLE_JIT
    ski::jit::JitCode *jit = nullptr;
    uint32_t jit_hits = 0;
    bool jit_failed = false;
    /* -1 unknown, 0 no loop, 1 body contains a backward branch. */
    int8_t jit_loops = -1;
    /* Whether the compiled entry takes a destructuring parameter frame. */
    bool jit_pattern_frame = false;
    /* Direct JIT calls stay on the generic path for tail-call bodies. */
    bool jit_has_tail_call = false;
#endif
    CompileFailure failure = CompileFailure::None;
};

/* Compiled default expressions are shared across threads that execute the
 * same function_code, so this cache is process-wide and locked. */
struct DefaultCacheState {
    std::mutex mutex;
    std::unordered_map<function_code *, default_cache_entry> map;
};
static DefaultCacheState &default_cache_state() {
    static DefaultCacheState *s = new DefaultCacheState();
    return *s;
}
/*
 * Registry used only for lifecycle management.  The hot path reaches the
 * cache through function_code::vm_cache, so no hash lookup happens per call.
 */
SKI_THREAD_LOCAL std::unordered_map<function_code *, std::unique_ptr<function_vm_cache>>
    vm_caches;
static SKI_THREAD_LOCAL bool cache_clearing = false;
static SKI_THREAD_LOCAL bool vm_bridge_teardown = false;

/*
 * Destroying vm_caches at thread exit releases each cache's keepalive
 * shared_ptr, whose function_code destructor can re-enter
 * ski_vm_forget_function_code() and erase from vm_caches while it is being
 * destroyed.  Initialized after vm_caches so its destructor runs first.
 */
struct VmCachesTeardownGuard {
    ~VmCachesTeardownGuard() {
        cache_clearing = true;
        vm_bridge_teardown = true;
    }
};
SKI_THREAD_LOCAL VmCachesTeardownGuard vm_caches_teardown_guard;

/* Protects the shared function_code::vm_cache handoff between threads. */
std::mutex cache_transfer_mutex;

void release_jit_code(function_vm_cache *cache) {
#ifdef SKI_ENABLE_JIT
    if (cache && cache->jit) {
        ski::jit::release(cache->jit);
        cache->jit = nullptr;
    }
#else
    (void)cache;
#endif
}

SKI_THREAD_LOCAL function_code *last_cache_code = nullptr;
SKI_THREAD_LOCAL function_vm_cache *last_cache = nullptr;
/* Second slot keeps alternating callers (e.g. pattern helpers) map-free. */
SKI_THREAD_LOCAL function_code *last_cache_code2 = nullptr;
SKI_THREAD_LOCAL function_vm_cache *last_cache2 = nullptr;

function_vm_cache *cache_for(function_code *code) {
    /* Ensure vm_caches is initialized before the teardown guard so the guard's
     * destructor runs before vm_caches' destructor. */
    (void)vm_caches;
    (void)vm_caches_teardown_guard;
    if (last_cache_code == code && last_cache)
        return last_cache;
    if (last_cache_code2 == code && last_cache2) {
        std::swap(last_cache_code, last_cache_code2);
        std::swap(last_cache, last_cache2);
        return last_cache;
    }
    auto existing = vm_caches.find(code);
    if (existing != vm_caches.end()) {
        last_cache_code2 = last_cache_code;
        last_cache2 = last_cache;
        last_cache_code = code;
        last_cache = existing->second.get();
        return last_cache;
    }

    /*
     * Code transferred from another thread may carry a cache with a compiled
     * ir.  Clone the ir so each thread owns its mutable inline caches;
     * never share the cache object itself across threads.
     */
    std::unique_ptr<function_vm_cache> entry(new function_vm_cache());
    entry->code = code;
    entry->keepalive = code->shared_from_this();
    {
        std::lock_guard<std::mutex> lock(cache_transfer_mutex);
        function_vm_cache *source = code->vm_cache
            ? static_cast<function_vm_cache *>(code->vm_cache)
            : nullptr;
        if (source && source->ir) {
            entry->ir = std::make_shared<ski::bc::BytecodeIr>(*source->ir);
            entry->ir->name_ic.clear();
            entry->ir->member_ic.clear();
            entry->ir->index_read_ic.clear();
            entry->ir->index_write_ic.clear();
            entry->ir->global_ic.clear();
            entry->ir->call_ic.clear();
            entry->ir->call_method_ic.clear();
            entry->param_patterns = source->param_patterns;
            entry->failure = source->failure;
        } else if (code->retained_ir) {
            entry->ir =
                std::make_shared<ski::bc::BytecodeIr>(*code->retained_ir);
            entry->ir->name_ic.clear();
            entry->ir->member_ic.clear();
            entry->ir->index_read_ic.clear();
            entry->ir->index_write_ic.clear();
            entry->ir->global_ic.clear();
            entry->ir->call_ic.clear();
            entry->ir->call_method_ic.clear();
        }
    }
    function_vm_cache *raw = entry.get();
    vm_caches.emplace(code, std::move(entry));
    if (!code->vm_cache)
        code->vm_cache = raw;
    last_cache_code2 = last_cache_code;
    last_cache2 = last_cache;
    last_cache_code = code;
    last_cache = raw;
    return raw;
}

void release_vm_cache(function_vm_cache *cache) {
    if (!cache)
        return;
    release_jit_code(cache);
    function_code *released_code = nullptr;
    {
        std::lock_guard<std::mutex> lock(cache_transfer_mutex);
        if (cache->code && cache->code->vm_cache == cache) {
            released_code = cache->code;
            cache->code->vm_cache = nullptr;
        }
    }
    if (released_code)
        released_code->identity_cache.reset();
    if (last_cache == cache) {
        last_cache = nullptr;
        last_cache_code = nullptr;
    }
    if (last_cache2 == cache) {
        last_cache2 = nullptr;
        last_cache_code2 = nullptr;
    }
}

bool read_bool_env(const char *name, bool fallback) {
    const char *value = std::getenv(name);
    if (!value || !*value)
        return fallback;
    if (std::strcmp(value, "0") == 0 || std::strcmp(value, "false") == 0 ||
        std::strcmp(value, "off") == 0 || std::strcmp(value, "no") == 0)
        return false;
    return true;
}

[[maybe_unused]] bool keep_function_ast() {
    if (read_bool_env("SKI_KEEP_AST", false))
        return true;
    /* Type checking runs incrementally (including interactive sessions),
     * so call-site instantiation may still need function bodies after the
     * VM has compiled an earlier call.  Keep the AST tree for all functions
     * together so nested lambda bodies never outlive their parents. */
    return ski::typecheck::mode() != ski::typecheck::Mode::Off;
}

#ifdef SKI_ENABLE_JIT
int read_int_env(const char *name, int fallback) {
    const char *value = std::getenv(name);
    if (!value || !*value)
        return fallback;
    int parsed = std::atoi(value);
    return parsed >= 0 ? parsed : fallback;
}
#endif

[[maybe_unused]] uint64_t elapsed_ns(std::chrono::steady_clock::time_point start) {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start)
            .count());
}

[[maybe_unused]] void record_fallback_reason(
    const std::string &reason,
    const std::string &context = std::string()) {
    std::string path;
    if (platform_get_env("SKI_VM_FALLBACK_FILE", path) && !path.empty()) {
        FILE *out = platform_open_file(path, "a");
        if (out) {
            std::fprintf(out, "%s\t%s\n",
                         reason.empty() ? "unknown" : reason.c_str(),
                         context.c_str());
            std::fclose(out);
        }
    }
    if (!vm_stats_enabled)
        return;
    std::string key = reason.empty() ? "unknown" : reason;
    if (key.size() > 120)
        key.resize(120);
    ++vm_stats.fallback_reasons[key];
}

/* In SKI_VM_STRICT mode an AST fallback is a hard error, so the test
 * corpus can prove that the VM covers every executed construct. */
[[maybe_unused]] bool vm_strict_fallback(const std::string &what,
                                         const std::string &detail) {
    if (!ski::vm::vm_strict_enabled())
        return false;
    std::string message = "VM strict mode: no VM path for " + what;
    if (!detail.empty()) {
        message += " (";
        message += detail;
        message += ")";
    }
    yyerror("%s", message.c_str());
    return true;
}

ski::bc::BytecodeIrPtr prepare_function_body_code(function_code *code) {
    if (!code)
        return nullptr;
    function_vm_cache &cache = *cache_for(code);
    if (cache.failure != CompileFailure::None)
        return nullptr;
    if (cache.ir)
        return cache.ir;
    if (code->retained_ir) {
        ski::bc::BytecodeIrPtr ir =
            std::make_shared<ski::bc::BytecodeIr>(*code->retained_ir);
        ir->name_ic.clear();
        ir->member_ic.clear();
        ir->index_read_ic.clear();
        ir->index_write_ic.clear();
        ir->global_ic.clear();
        ir->call_ic.clear();
        ir->call_method_ic.clear();
        cache.ir = ir;
        return ir;
    }
    {
        std::shared_ptr<const ski::bc::BytecodeIr> probed;
        {
            std::lock_guard<std::mutex> lock(
                code->scalar_signature_cache.mutex);
            if (code->scalar_signature_cache.value) {
                auto sig = std::static_pointer_cast<
                    function_scalar_signature>(
                    code->scalar_signature_cache.value);
                if (sig)
                    probed = sig->probe_ir;
            }
        }
        if (probed) {
            ski::bc::BytecodeIrPtr ir =
                std::make_shared<ski::bc::BytecodeIr>(*probed);
            cache.ir = ir;
            return ir;
        }
    }

    ski_vm_ensure_stats_flags();
    const auto compile_start = std::chrono::steady_clock::now();
    std::string error;
    int errors_before = active_eval_context().runtime_error_count;
    const ski::source_compile::hooks &source_hooks =
        ski::source_compile::current();
    if (!source_hooks.compile_function_body)
        return nullptr;
    ski::bc::BytecodeIrPtr ir =
        source_hooks.compile_function_body(code, code->package, error);
    if (vm_stats_enabled)
        vm_stats.compile_ns += elapsed_ns(compile_start);
    if (!ir) {
        bool semantic =
            active_eval_context().runtime_error_count != errors_before;
        cache.failure = semantic ? CompileFailure::Semantic
                                 : CompileFailure::Fallback;
        if (semantic) {
            if (read_bool_env("SKI_VM_DEBUG", false) && !error.empty())
                std::fprintf(stderr, "[vm] compile error function %s: %s\n",
                             code->name.c_str(), error.c_str());
            return nullptr;
        }
        if (vm_stats_enabled)
            ++vm_stats.functions_fallback;
        record_fallback_reason(
            error, "function " + code->name + " @" +
                       std::to_string(code->def_line) + ":" +
                       std::to_string(code->def_column));
        if (read_bool_env("SKI_VM_DEBUG", false) && !error.empty())
            std::fprintf(stderr, "[vm] fallback function %s: %s\n",
                         code->name.c_str(), error.c_str());
        return nullptr;
    }
    cache.ir = ir;
    if (vm_stats_enabled)
        ++vm_stats.functions_compiled;
    if (!keep_function_ast())
        clear_function_body_ast(code);
    return ir;
}

ski::bc::BytecodeIrPtr prepare_function_body(
    const ski::intrusive_ptr<function_def> &def) {
    if (!def || !def->code)
        return nullptr;
    return prepare_function_body_code(def->code.get());
}

struct bridge_depth_guard {
    eval_context &context;
    explicit bridge_depth_guard(eval_context &ctx) : context(ctx) {
        ++context.vm_call_depth;
    }
    ~bridge_depth_guard() { --context.vm_call_depth; }
};

#ifdef SKI_ENABLE_JIT
void jit_debug_ir(const char *what, const ski::bc::BytecodeIr &ir) {
    if (!read_bool_env("SKI_JIT_DEBUG", false))
        return;
    std::fprintf(stderr,
                 "[jit] %s %s params_direct=%d names=%d slots=%zu "
                 "closures=%d defers=%d handlers=%d method=%d gen=%d "
                 "variadic=%d nparams=%u required=%u stack_depth=%zu\n",
                 what, ir.name.empty() ? "<anonymous>" : ir.name.c_str(),
                 ir.params_direct ? 1 : 0, ir.uses_names ? 1 : 0,
                 ir.slots.size(), ir.has_closures ? 1 : 0,
                 ir.uses_defers ? 1 : 0, ir.uses_handlers ? 1 : 0,
                 ir.is_method ? 1 : 0, ir.is_generator ? 1 : 0,
                 ir.variadic ? 1 : 0,
                 ir.nparams, ir.required_params,
                 ir.stack_depth.size());
}

bool jit_code_may_suspend(function_code *code) {
    /* Generators own their suspend/resume opcodes.  Ordinary functions may
     * suspend inside native task.wait() calls; JIT slots stay in memory and
     * are visited as fiber GC roots, so those frames are JIT-safe. */
    return code && code->is_generator;
}

void jit_debug_suspendable(function_code *code) {
    if (!read_bool_env("SKI_JIT_DEBUG", false))
        return;
    std::fprintf(stderr, "[jit] suspendable %s\n",
                 !code || code->name.empty() ? "<anonymous>"
                                             : code->name.c_str());
}

/* Short reason string for stats: why can_compile declined this ir. */
const char *jit_decline_reason(const ski::bc::BytecodeIr &ir) {
    if (ir.uses_handlers)
        return "handlers";
    if (ir.uses_defers)
        return "defers";
    if (ir.has_closures)
        return "closures";
    if (ski::bc::bytecode_ir_may_suspend(ir))
        return "suspend";
    if (ir.variadic)
        return "variadic";
    if (!ir.upvalues.empty())
        return "upvalues";
    if (!ir.params_direct)
        return "params";
    if (ir.uses_names)
        return "names";
    if (ir.nparams != ir.required_params)
        return "defaults";
    return "other";
}

bool jit_function_eligible(function_code *code) {
    return code && !code->is_generator &&
           !code->variadic && code->required_params == code->nparams;
}

bool jit_args_match(function_code *code, value_t **args, uint32_t argc,
                    bool pattern_frame, uint64_t static_args = 0) {
    if ((int)argc != code->nparams)
        return false;
    if (code->is_method)
        static_args = 0;
    int index = 0;
    for (struct symlist *sl = code->sl; sl; sl = sl->next, ++index) {
        if (sl->variadic || (sl->has_pattern && !pattern_frame))
            return false;
        const bool exact =
            index < 64 && ((static_args >> index) & 1ULL) != 0;
        if (!exact &&
            !type_constraint_matches(sl->type, args[(size_t)index]))
            return false;
    }
    return true;
}

static bool jit_params_all_any(function_code *code, bool pattern_frame) {
    for (struct symlist *sl = code->sl; sl; sl = sl->next) {
        if (sl->variadic || (sl->has_pattern && !pattern_frame))
            return false;
        if (sl->type && sl->type->kind != TYPE_ANY)
            return false;
    }
    return true;
}

bool jit_params_have_patterns(function_code *code) {
    for (struct symlist *sl = code->sl; sl; sl = sl->next)
        if (sl->has_pattern)
            return true;
    return false;
}

bool jit_patterns_ready(function_code *code) {
    function_vm_cache *cache = cache_for(code);
    if (cache->param_patterns)
        return !cache->param_patterns->failed;
    std::string error;
    const ski::source_compile::hooks &source_hooks =
        ski::source_compile::current();
    if (!source_hooks.compile_parameter_patterns)
        return false;
    std::shared_ptr<const compiled_pattern_set> compiled =
        source_hooks.compile_parameter_patterns(code, code->package, error);
    if (!compiled) {
        std::shared_ptr<compiled_pattern_set> failed =
            std::make_shared<compiled_pattern_set>();
        failed->failed = true;
        cache->param_patterns = failed;
        code->identity_cache.reset();
        return false;
    }
    cache->param_patterns = compiled;
    code->identity_cache.reset();
    /* Keep the parameter pattern ASTs: the function body ir binds
     * destructuring parameters into slots at frame entry, so it still needs
     * them after the AST fallback has compiled its own pattern set. */
    return true;
}

uint32_t jit_threshold() {
    static int threshold = 100;
    static std::once_flag once;
    std::call_once(once, [] {
        threshold = read_int_env("SKI_JIT_THRESHOLD", 100);
    });
    return (uint32_t)threshold;
}

bool jit_loop_entry_enabled() {
    static int enabled = 1;
    static std::once_flag once;
    std::call_once(once, [] {
        enabled = read_bool_env("SKI_JIT_LOOPS", true) ? 1 : 0;
    });
    return enabled != 0;
}

/*
 * A function whose body contains a backward branch can spend a long time in
 * a single call, so waiting for SKI_JIT_THRESHOLD calls can miss the whole
 * hot region (a helper called once with a million-iteration loop is never
 * "hot" by call count).  Compile such bodies on their first call.  A tail
 * call is included because recursive tail calls must enter the JIT: a
 * standalone VM frame cannot reuse itself for a tail call.
 */
bool ir_has_loop(const ski::bc::BytecodeIr &ir) {
    for (size_t pc = 0; pc < ir.code.size(); ++pc) {
        const ski::bc::Instr &ins = ir.code[pc];
        switch (static_cast<ski::bc::Op>(ins.op)) {
            case ski::bc::Op::TailCall:
                return true;
            case ski::bc::Op::Jump:
            case ski::bc::Op::JumpIfFalse:
            case ski::bc::Op::JumpIfTrue:
            case ski::bc::Op::CmpJump:
                if (ins.b <= pc)
                    return true;
                break;
            default:
                break;
        }
    }
    return false;
}

bool function_has_loop(const ski::intrusive_ptr<function_def> &def,
                       function_vm_cache *cache) {
    if (cache->jit_loops >= 0)
        return cache->jit_loops != 0;
    ski::bc::BytecodeIrPtr ir = prepare_function_body(def);
    cache->jit_loops = ir && ir_has_loop(*ir) ? 1 : 0;
    return cache->jit_loops != 0;
}

/*
 * Try a direct JIT call.  Returns true when the JIT handled the call and
 * consumed the argument pointers; `out` is then the result (or null on
 * error).  Returns false when the caller should continue with the normal VM
 * fast-call path; arguments are untouched in that case.  The callee value is
 * always borrowed.
 */
bool jit_resolve_and_enter(value_t *callee, value_t **args,
                           uint32_t argc, ski::jit::thread_state *ts,
                           value_t **out, uint64_t static_args = 0) {
    *out = nullptr;
    if (!callee || !ts)
        return false;

    ski::intrusive_ptr<function_def> def;
    function_code *code = nullptr;
    struct method_value_t *method = nullptr;
    std::array<value_t *, 8> inline_args;
    std::vector<value_t *> heap_args;
    value_t **call_args = args;
    uint32_t call_argc = argc;

    if (callee->type == T_func) {
        struct func_value_t *fv = (struct func_value_t *)callee;
        if (!fv->def || !fv->def->code || fv->def->code->is_method)
            return false;
        def = fv->def;
        code = def->code.get();
    } else if (callee->type == T_method) {
        method = (struct method_value_t *)callee;
        if (!method->method || !method->method->code)
            return false;
        def = method->method;
        code = def->code.get();
        if (!code->is_method)
            return false;
    } else {
        return false;
    }

    /*
     * Hot path: only touch the per-function cache until the callee is
     * compiled or hot enough to attempt compilation.  Argument and
     * eligibility checks must not run on every call of functions that will
     * never be compiled.
     */
    function_vm_cache *cache = cache_for(code);
    if (cache->jit_failed)
        return false;
    if (!cache->jit) {
        const bool hot = cache->jit_hits++ >= jit_threshold();
        if (!hot &&
            !(jit_loop_entry_enabled() && function_has_loop(def, cache)))
            return false;
    }

    bool pattern_frame = cache->jit_pattern_frame;
    if (method) {
        call_argc = argc + 1;
        if ((int)call_argc != code->nparams)
            return false;
        if (call_argc <= inline_args.size()) {
            call_args = inline_args.data();
        } else {
            heap_args.resize(call_argc);
            call_args = heap_args.data();
        }
        call_args[0] = method->receiver ? method->receiver : newnull();
        for (uint32_t i = 0; i < argc; ++i)
            call_args[i + 1] = args[i];
    }

    if (!cache->jit) {
        if (!ski_vm_enabled())
            return false;
        if (jit_code_may_suspend(code)) {
            jit_debug_suspendable(code);
            cache->jit_failed = true;
            if (vm_stats_enabled) {
                ++vm_stats.jit_functions_declined;
                ++vm_stats.jit_decline_reasons["suspend"];
            }
            return false;
        }
        pattern_frame = jit_params_have_patterns(code);
        if (!jit_function_eligible(code) || (method && pattern_frame)) {
            cache->jit_failed = true;
            if (vm_stats_enabled) {
                ++vm_stats.jit_functions_declined;
                ++vm_stats.jit_decline_reasons["other"];
            }
            return false;
        }
        if (pattern_frame && !jit_patterns_ready(code))
            return false;
        if (!jit_args_match(code, call_args, call_argc, pattern_frame,
                            static_args))
            return false;
        ski::bc::BytecodeIrPtr ir = prepare_function_body(def);
        if (ir)
            jit_debug_ir("try", *ir);
        if (ir && ski::bc::bytecode_ir_may_suspend(*ir)) {
            if (read_bool_env("SKI_JIT_DEBUG", false))
                std::fprintf(stderr, "[jit] suspendable %s\n",
                             code->name.empty() ? "<anonymous>"
                                                : code->name.c_str());
            cache->jit_failed = true;
            if (vm_stats_enabled) {
                ++vm_stats.jit_functions_declined;
                ++vm_stats.jit_decline_reasons["suspend"];
            }
            return false;
        }
        if (!ir ||
            !ski::jit::can_compile(*ir, false, pattern_frame)) {
            if (read_bool_env("SKI_JIT_DEBUG", false))
                std::fprintf(stderr, "[jit] cannot compile %s\n",
                             code->name.empty() ? "<anonymous>"
                                                 : code->name.c_str());
            cache->jit_failed = true;
            if (vm_stats_enabled) {
                ++vm_stats.jit_functions_declined;
                ++vm_stats.jit_decline_reasons[ir
                                                   ? jit_decline_reason(*ir)
                                                   : "no-ir"];
            }
            return false;
        }
        const auto jit_compile_start = std::chrono::steady_clock::now();
        cache->jit = ski::jit::compile(*ir, false, pattern_frame);
        if (vm_stats_enabled)
            vm_stats.jit_compile_ns += elapsed_ns(jit_compile_start);
        if (!cache->jit) {
            cache->jit_failed = true;
            if (vm_stats_enabled)
                ++vm_stats.jit_compile_failures;
            return false;
        }
        cache->jit_pattern_frame = pattern_frame;
        cache->jit_has_tail_call = false;
        for (const ski::bc::Instr &ins : ir->code) {
            if (static_cast<ski::bc::Op>(ins.op) ==
                ski::bc::Op::TailCall) {
                cache->jit_has_tail_call = true;
                break;
            }
        }
        if (vm_stats_enabled)
            ++vm_stats.jit_functions_compiled;
    } else if (!jit_args_match(code, call_args, call_argc, pattern_frame,
                               static_args)) {
        return false;
    }

    if (method)
        method->receiver = nullptr;
    private_package_guard private_guard(
        def && def->code ? &def->code->package : nullptr);
    /*
     * Root the callee and arguments only now: this is the first point where
     * the JIT will run user code and a collection could happen.  Doing it
     * earlier would charge every declined call for a root frame.
     */
    gc_root_scope roots(active_eval_context().scopes);
    roots.add(callee);
    for (uint32_t i = 0; i < call_argc; ++i)
        roots.add(call_args[i]);
    if (!ts->root_set) {
        ts->root_module = diag_current_package_name();
        ts->root_source = diag_current_source_name();
        ts->root_set = true;
    }
    *out = ski::jit::enter(cache->jit, ts, def.get(), call_args,
                             call_argc);
    /* Protos that validate their own result in the epilogue must not be
     * coerced twice. */
    if (!(cache->ir && cache->ir->checks_return_type)) {
        if (*out && def && def->code) {
            *out = coerce_return_value(def->code->ret_type.get(), *out);
            if (!*out) {
                if (vm_stats_enabled)
                    ++vm_stats.jit_calls;
                return true;
            }
        }
    }
    if (vm_stats_enabled)
        ++vm_stats.jit_calls;
    return true;
}

bool ski_vm_try_jit_call_impl(value_t *callee, value_t **args,
                                uint32_t argc, value_t **out,
                                bool tail_call,
                                const std::vector<std::shared_ptr<
                                    const struct type_constraint>>
                                    *type_args = nullptr,
                                uint64_t static_args = 0) {
    *out = nullptr;
    if (!ski::jit::available() || !callee)
        return false;

    /* A callee value may carry its own type arguments (`let g = f[int];
     * g(...)`); the call site's win. */
    if ((!type_args || type_args->empty()) && callee->type == T_func) {
        const auto &bound = ((const struct func_value_t *)callee)->type_args;
        if (!bound.empty())
            type_args = &bound;
    } else if ((!type_args || type_args->empty()) &&
               callee->type == T_method) {
        const auto &bound =
            ((const struct method_value_t *)callee)->type_args;
        if (!bound.empty())
            type_args = &bound;
    }

    ski::jit::thread_state ts;
    ts.ctx = &active_eval_context();
    ts.max_depth = ski_vm_max_depth();
    ts.tail_call = tail_call;
    ts.pending_type_args = type_args;

    value_t *result = nullptr;
    if (!jit_resolve_and_enter(callee, args, argc, &ts, &result,
                               tail_call ? 0 : static_args))
        return false;

    while (ts.tail_pending) {
        value_t *next_callee = ts.tail_callee;
        std::vector<value_t *> next_args = std::move(ts.tail_args);
        uint32_t next_argc = ts.tail_argc;
        ts.tail_pending = false;
        ts.tail_callee = nullptr;
        ts.tail_argc = 0;
        ts.tail_call = false;

        value_t *next_out = nullptr;
        bool entered = false;
        {
            gc_root_scope roots(active_eval_context().scopes);
            roots.add(next_callee);
            for (value_t *arg : next_args)
                roots.add(arg);
            entered = jit_resolve_and_enter(next_callee, next_args.data(),
                                            next_argc, &ts, &next_out, 0);
        }
        if (!entered) {
            value_t *vm_result = ski_vm_call_value_args(
                next_callee, std::move(next_args));
            freeval(next_callee);
            result = vm_result;
            break;
        }
        freeval(next_callee);
        result = next_out;
        if (!ts.tail_pending)
            break;
    }

    *out = result;
    diag_set_package_name(ts.root_module);
    diag_set_source_name(ts.root_source);
    for (int i = 0; i < ts.retained_diag_frames; ++i)
        diag_pop_call();
    return true;
}

static bool find_param_binding_slot(
    const std::vector<ski::bc::PatternSlotDesc> &slots,
    const std::string &name, uint32_t &slot) {
    for (const auto &entry : slots) {
        if (entry.name == name && entry.slot != UINT32_MAX) {
            slot = entry.slot;
            return true;
        }
    }
    return false;
}

static bool build_param_pattern_plan(
    const ski::bc::BytecodeIr &ir, uint32_t root,
    function_vm_cache::ParamPatternPlan &plan) {
    plan.checked = true;
    plan.valid = false;
    plan.kind = function_vm_cache::ParamPatternPlan::Kind::None;
    plan.slots.clear();
    plan.keys.clear();
    if (root == UINT32_MAX || root >= ir.patterns.size())
        return false;
    const ski::bc::PatternDesc &pattern = ir.patterns[root];

    if (pattern.kind == ski::bc::PatternDesc::Kind::List) {
        for (uint32_t item_index : pattern.items) {
            if (item_index >= ir.patterns.size())
                return false;
            const ski::bc::PatternDesc &item = ir.patterns[item_index];
            if (item.kind != ski::bc::PatternDesc::Kind::Binding)
                return false;
            uint32_t slot = UINT32_MAX;
            if (!find_param_binding_slot(pattern.binding_slots, item.name,
                                         slot))
                return false;
            plan.slots.push_back(slot);
        }
        plan.kind = function_vm_cache::ParamPatternPlan::Kind::List;
        plan.valid = true;
        return true;
    }

    if (pattern.kind == ski::bc::PatternDesc::Kind::Container &&
        pattern.is_dict && pattern.variant.empty() &&
        pattern.type_name.empty()) {
        for (const auto &field : pattern.fields) {
            if (field.rest || field.pattern >= ir.patterns.size())
                return false;
            const ski::bc::PatternDesc &item =
                ir.patterns[field.pattern];
            if (item.kind != ski::bc::PatternDesc::Kind::Binding)
                return false;
            uint32_t slot = UINT32_MAX;
            if (!find_param_binding_slot(pattern.binding_slots, item.name,
                                         slot))
                return false;
            plan.keys.push_back(field.key);
            plan.slots.push_back(slot);
        }
        plan.kind = function_vm_cache::ParamPatternPlan::Kind::Dict;
        plan.valid = true;
        return true;
    }
    return false;
}

static int find_param_dict_key(struct dict_value_t *dict,
                               const std::string &key) {
    struct string_value_t probe;
    probe.type = T_string;
    probe.value = const_cast<char *>(key.c_str());
    const auto &items = dict->payload->items;
    if (dict->payload->lazy_member || items.size() >= 16)
        return dict_find_index(dict, (struct value_t *)&probe);
    for (size_t i = 0; i < items.size(); ++i) {
        if (dict_key_equals(items[i].first, (struct value_t *)&probe))
            return static_cast<int>(i);
    }
    return -1;
}

static bool bind_param_pattern_plan(
    value_t *arg, const function_vm_cache::ParamPatternPlan &plan,
    value_t **values, size_t slot_base) {
    if (plan.kind == function_vm_cache::ParamPatternPlan::Kind::List) {
        if (!arg || arg->type != T_list)
            return false;
        struct list_value_t *list = (struct list_value_t *)arg;
        if (!list->payload || list->payload->items.size() != plan.slots.size())
            return false;
        const bool steal = list->payload.use_count() == 1;
        for (size_t i = 0; i < plan.slots.size(); ++i) {
            if (steal) {
                values[slot_base + plan.slots[i]] =
                    list->payload->items[i];
                list->payload->items[i] = nullptr;
            } else {
                values[slot_base + plan.slots[i]] =
                    dupval(list->payload->items[i]);
            }
        }
        freeval(arg);
        return true;
    }
    if (plan.kind == function_vm_cache::ParamPatternPlan::Kind::Dict) {
        if (!arg || arg->type != T_dict)
            return false;
        struct dict_value_t *dict = (struct dict_value_t *)arg;
        if (!dict->payload)
            return false;
        int inline_found[8];
        std::vector<int> heap_found;
        int *found = inline_found;
        if (plan.keys.size() > 8) {
            heap_found.resize(plan.keys.size());
            found = heap_found.data();
        }
        for (size_t i = 0; i < plan.keys.size(); ++i) {
            int index = find_param_dict_key(dict, plan.keys[i]);
            if (index < 0)
                return false;
            found[i] = index;
        }
        bool steal = dict->payload.use_count() == 1;
        if (steal) {
            for (size_t i = 0; i < plan.keys.size() && steal; ++i) {
                for (size_t j = 0; j < i; ++j) {
                    if (found[j] == found[i]) {
                        steal = false;
                        break;
                    }
                }
            }
        }
        for (size_t i = 0; i < plan.keys.size(); ++i) {
            auto &entry = dict->payload->items[(size_t)found[i]];
            if (steal) {
                values[slot_base + plan.slots[i]] = entry.second;
                entry.second = nullptr;
            } else {
                values[slot_base + plan.slots[i]] =
                    dupval(entry.second);
            }
        }
        freeval(arg);
        return true;
    }
    return false;
}

static bool param_pattern_plan_arg_matches(
    value_t *arg, const function_vm_cache::ParamPatternPlan &plan) {
    if (plan.kind == function_vm_cache::ParamPatternPlan::Kind::List) {
        if (!arg || arg->type != T_list)
            return false;
        struct list_value_t *list = (struct list_value_t *)arg;
        return list->payload && list->payload->items.size() == plan.slots.size();
    }
    if (plan.kind == function_vm_cache::ParamPatternPlan::Kind::Dict) {
        if (!arg || arg->type != T_dict)
            return false;
        struct dict_value_t *dict = (struct dict_value_t *)arg;
        if (!dict->payload)
            return false;
        for (const std::string &key : plan.keys) {
            if (find_param_dict_key(dict, key) < 0)
                return false;
        }
        return true;
    }
    return false;
}

int ski_vm_bind_pattern_frame(function_def *def, value_t **values,
                                uint32_t argc) {
    if (!def || !def->code)
        return 0;
    /*
     * Fast path for simple all-pattern frames whose compiled body binds
     * destructured values directly into slots.  No closure scope or scope
     * symbol binding is needed, so avoid pushing/popping a scope on every
     * call while keeping the slow path for complex patterns or frames.
     */
    function_code *code = def->code.get();
    function_vm_cache *fast_cache = cache_for(code);
    if (fast_cache && fast_cache->ir &&
        fast_cache->ir->param_patterns_bound) {
        const ski::bc::BytecodeIr &ir = *fast_cache->ir;
        if (ir.params_direct && !ir.uses_names &&
            !ir.has_closures && !ir.uses_handlers &&
            !ir.uses_defers) {
            int pattern_count = 0;
            bool all_patterns = true;
            for (struct symlist *sl = code->sl; sl; sl = sl->next) {
                if (!sl->has_pattern || sl->variadic) {
                    all_patterns = false;
                    break;
                }
                ++pattern_count;
            }
            if (all_patterns && pattern_count > 0 &&
                pattern_count == (int)ir.nparams &&
                pattern_count == (int)argc) {
                if (fast_cache->param_plans.size() <
                    (size_t)pattern_count)
                    fast_cache->param_plans.resize(
                        (size_t)pattern_count);
                bool plans_ok = true;
                for (int i = 0; i < pattern_count; ++i) {
                    uint32_t root =
                        (size_t)i < ir.param_patterns.size()
                            ? ir.param_patterns[(size_t)i]
                            : UINT32_MAX;
                    if (root == UINT32_MAX ||
                        root >= ir.patterns.size()) {
                        plans_ok = false;
                        break;
                    }
                    function_vm_cache::ParamPatternPlan &plan =
                        fast_cache->param_plans[(size_t)i];
                    if (!plan.checked)
                        build_param_pattern_plan(ir, root, plan);
                    if (!plan.valid) {
                        plans_ok = false;
                        break;
                    }
                }
                if (plans_ok && pattern_count == 1) {
                    if (bind_param_pattern_plan(
                            values[0], fast_cache->param_plans[0],
                            values, ir.nparams)) {
                        values[0] = NULL;
                        return 1;
                    }
                } else if (plans_ok) {
                    bool matches = true;
                    for (int i = 0; i < pattern_count; ++i) {
                        if (!param_pattern_plan_arg_matches(
                                values[(size_t)i],
                                fast_cache->param_plans[(size_t)i])) {
                            matches = false;
                            break;
                        }
                    }
                    if (matches) {
                        bool bound = true;
                        for (int i = 0; i < pattern_count; ++i) {
                            if (!bind_param_pattern_plan(
                                    values[(size_t)i],
                                    fast_cache->param_plans[(size_t)i],
                                    values, ir.nparams)) {
                                bound = false;
                                break;
                            }
                            values[(size_t)i] = NULL;
                        }
                        if (bound)
                            return 1;
                    }
                }
            }
        }
    }
    ski_vm_eval_push_closure_scope(def->closure);

    ski::intrusive_ptr<function_def> def_ref =
        ski::intrusive_ptr<function_def>::retain(def);
    /* When the compiled body binds destructuring parameters into slots, the
     * JIT frame stores those slots directly after the parameters and the body
     * reads them from there.  Otherwise the body resolves the bound names
     * through scope symbols. */
    ski::bc::BytecodeIrPtr ir = prepare_function_body(def_ref);
    const bool slot_mode = ir && ir->param_patterns_bound;
    const size_t slot_base = ir ? (size_t)ir->nparams : 0;
    function_vm_cache *cache =
        slot_mode ? cache_for(def->code.get()) : nullptr;

    int index = 0;
    for (struct symlist *sl = def->code->sl;
         sl && !sl->variadic; sl = sl->next, ++index) {
        if (index >= (int)argc)
            break;
        if (sl->has_pattern) {
            if (slot_mode && cache) {
                uint32_t root =
                    (size_t)index < ir->param_patterns.size()
                        ? ir->param_patterns[(size_t)index]
                        : UINT32_MAX;
                if (root != UINT32_MAX && root < ir->patterns.size()) {
                    if (cache->param_plans.size() <= (size_t)index)
                        cache->param_plans.resize((size_t)index + 1);
                    function_vm_cache::ParamPatternPlan &plan =
                        cache->param_plans[(size_t)index];
                    if (!plan.checked)
                        build_param_pattern_plan(*ir, root, plan);
                    if (plan.valid &&
                        bind_param_pattern_plan(values[(size_t)index], plan,
                                                values, slot_base)) {
                        values[(size_t)index] = NULL;
                        continue;
                    }
                }
            }
            std::vector<pattern_binding> bindings;
            ParamPatternResult native = ski_vm_match_parameter_pattern(
                def_ref, index, values[(size_t)index], bindings);
            if (native != ParamPatternResult::Matched) {
                free_pattern_bindings(bindings);
                int call_line = 0;
                int call_column = 0;
                if (diag_current_call_site(call_line, call_column))
                    diag_set_location(call_line, call_column);
                yyerror("function parameter does not match its pattern");
                return 0;
            }
            if (slot_mode) {
                uint32_t root =
                    (size_t)index < ir->param_patterns.size()
                        ? ir->param_patterns[(size_t)index]
                        : UINT32_MAX;
                if (root == UINT32_MAX || root >= ir->patterns.size()) {
                    free_pattern_bindings(bindings);
                    yyerror("function parameter pattern is not compiled");
                    return 0;
                }
                const std::vector<ski::bc::PatternSlotDesc> &slots =
                    ir->patterns[root].binding_slots;
                for (auto &binding : bindings) {
                    bool bound = false;
                    for (const auto &slot : slots) {
                        if (slot.name != binding.name ||
                            slot.slot == UINT32_MAX)
                            continue;
                        values[slot_base + (size_t)slot.slot] =
                            binding.value;
                        binding.value = NULL;
                        bound = true;
                        break;
                    }
                    if (!bound) {
                        freeval(binding.value);
                        binding.value = NULL;
                    }
                }
            } else {
                for (auto &binding : bindings) {
                    struct symbol *target = newsym(binding.name);
                    target->val = binding.value;
                    binding.value = NULL;
                    savesym(target);
                }
            }
            bindings.clear();
            freeval(values[(size_t)index]);
            values[(size_t)index] = NULL;
        } else {
            struct symbol *sym = newsym(sl->sym->name);
            sym->val = values[(size_t)index];
            values[(size_t)index] = NULL;
            if (sl->type)
                type_constraint_assign(&sym->type, sl->type);
            savesym(sym);
        }
    }
    return 1;
}

value_t *ski_vm_build_enum(const ski::bc::ConstructDesc &desc,
                            value_t **fields) {
    std::vector<std::shared_ptr<const struct type_constraint>> type_args =
        runtime_resolve_type_args(desc.type_args);
    value_t *built = build_enum_value_fields(
        desc.source.c_str(), desc.name.c_str(), desc.variant.c_str(),
        desc.fields, fields, desc.spread, type_args);
    attach_type_instance(built, type_args);
    return built;
}

value_t *ski_vm_build_struct(const ski::bc::ConstructDesc &desc,
                               value_t **fields) {
    auto fn = build_struct_value_fields;
    if (!fn) {
        for (size_t i = 0; i < desc.fields.size(); ++i)
            freeval(fields[i]);
        yyerror("JIT struct service is not installed");
        return nullptr;
    }
    std::vector<std::shared_ptr<const struct type_constraint>> type_args =
        runtime_resolve_type_args(desc.type_args);
    value_t *built = fn(desc.source.c_str(), desc.name.c_str(),
                        desc.fields, fields, desc.spread, desc.is_ref,
                        type_args);
    attach_type_instance(built, type_args);
    return built;
}

static bool jit_generator_step(value_t *value, value_t *&out, bool &done) {
    generator_ptr generator;
    if (!get_generator_value(value, generator))
        return false;
    return generator_next_value(generator, nullptr, out, done);
}

/*
 * Mirrors Executor::run_defer_scope for JIT frames.  Deferred bodies run as
 * regular bytecode functions with the captured cells as upvalues.
 */
static void jit_run_defer_scope(
    std::vector<ski::jit::thread_state::defer_record> &records) {
    if (records.empty())
        return;
    eval_context &context = active_eval_context();
    std::vector<ski::jit::thread_state::defer_record> defers =
        std::move(records);
    records.clear();

    eval_control_kind saved_control = context.control;
    value_t *saved_value = context.control_value;
    context.control = EVAL_CONTROL_NONE;
    context.control_value = NULL;

    bool saved_capture = context.capture_errors;
    if (saved_control != EVAL_CONTROL_NONE)
        context.capture_errors = false;

    eval_control_kind pending_control = EVAL_CONTROL_NONE;
    value_t *pending_value = NULL;

    for (size_t i = defers.size(); i > 0; --i) {
        value_t *result = nullptr;
        if (defers[i - 1].ir) {
            ski::intrusive_ptr<function_def> def =
                ski::make_intrusive<function_def>();
            def->upvalues = defers[i - 1].upvalues;
            result = ski_vm_execute_ir(*defers[i - 1].ir, def);
        }
        freeval(result);
        if (context.control == EVAL_CONTROL_NONE)
            continue;

        if (pending_control != EVAL_CONTROL_NONE ||
            (saved_control != EVAL_CONTROL_NONE &&
             saved_control != EVAL_CONTROL_CLOSE)) {
            if (context.control == EVAL_CONTROL_FAIL) {
                yyerror("error in defer: %s",
                        error_message_of(context.control_value).c_str());
            } else {
                yyerror("error in defer: recover outside error handler");
            }
            freeval(context.control_value);
            context.control_value = NULL;
            context.control = EVAL_CONTROL_NONE;
            continue;
        }

        pending_control = context.control;
        pending_value = context.control_value;
        context.control = EVAL_CONTROL_NONE;
        context.control_value = NULL;
        context.capture_errors = false;
    }

    if (saved_control == EVAL_CONTROL_CLOSE &&
        pending_control == EVAL_CONTROL_FAIL) {
        freeval(saved_value);
        context.control = pending_control;
        context.control_value = pending_value;
    } else if (saved_control != EVAL_CONTROL_NONE) {
        freeval(pending_value);
        context.control = saved_control;
        context.control_value = saved_value;
    } else if (pending_control != EVAL_CONTROL_NONE) {
        context.control = pending_control;
        context.control_value = pending_value;
    }

    context.capture_errors = saved_capture;
}

/* CALL helper used by generated code.  Always consumes callee and args. */
value_t *ski_vm_jit_invoke(value_t *callee, value_t **args, uint32_t argc) {
    value_t *out = nullptr;
    if (ski_vm_try_jit_call_impl(callee, args, argc, &out, false)) {
        freeval(callee);
        return out;
    }

    std::vector<value_t *> fallback(args, args + argc);
    value_t *result = ski_vm_call_value_args(callee, std::move(fallback));
    freeval(callee);
    return result;
}

/* Typed variant used by generated code when the call site has explicit
 * generic arguments.  The direct JIT entry already had its chance; this goes
 * straight to the evaluator with the type arguments attached. */
value_t *ski_vm_jit_invoke_typed(
    value_t *callee, value_t **args, uint32_t argc,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        *type_args) {
    std::vector<value_t *> fallback(args, args + argc);
    value_t *result =
        type_args && !type_args->empty()
            ? call_value_args_typed(callee, std::move(fallback), *type_args)
            : ski_vm_call_value_args(callee, std::move(fallback));
    freeval(callee);
    return result;
}

value_t *ski_vm_jit_invoke_raw(value_t *callee, value_t **args,
                                 uint32_t argc) {
    std::vector<value_t *> fallback(args, args + argc);
    value_t *result = ski_vm_call_value_args_raw(callee, std::move(fallback));
    freeval(callee);
    return result;
}

bool ski_vm_try_jit_call(
    value_t *callee, value_t **args, uint32_t argc, value_t **out,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        *type_args, uint64_t static_args) {
    return ski_vm_try_jit_call_impl(callee, args, argc, out, false,
                                    type_args, static_args);
}

value_t *ski_vm_jit_tail_invoke(value_t *callee, value_t **args,
                                  uint32_t argc) {
    value_t *out = nullptr;
    if (ski_vm_try_jit_call_impl(callee, args, argc, &out, true)) {
        freeval(callee);
        return out;
    }

    std::vector<value_t *> fallback(args, args + argc);
    value_t *result = ski_vm_call_value_args(callee, std::move(fallback));
    freeval(callee);
    return result;
}
#endif

} // namespace

bool ski_vm_try_jit_call_args(
    value_t *callee, std::vector<value_t *> &args, value_t **out,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        *type_args, uint64_t static_args) {
#ifdef SKI_ENABLE_JIT
    if (!ski_vm_enabled())
        return false;
    if (args.empty()) {
        if (!ski_vm_try_jit_call_impl(callee, nullptr, 0, out, false,
                                      type_args, static_args))
            return false;
        return true;
    }
    if (!ski_vm_try_jit_call_impl(callee, args.data(),
                                    static_cast<uint32_t>(args.size()), out,
                                    false, type_args, static_args))
        return false;
    args.clear();
    return true;
#else
    (void)callee;
    (void)args;
    (void)out;
    (void)type_args;
    (void)static_args;
    return false;
#endif
}

#ifdef SKI_ENABLE_JIT
/*
 * Cached method dispatch used by generated CALL_METHOD sites.  The cache is
 * per BytecodeIr call site and is cleared whenever a BytecodeIr crosses threads.
 */
static int vm_match_op(const ski::bc::BytecodeIr *ir, int op,
                       uint32_t index, value_t *subject, value_t **values,
                       int flags) {
    using ski::bc::Op;
    (void)flags;
    if (!ir || !subject)
        return -1;
    if (static_cast<Op>(op) == Op::MatchBegin)
        return ski_vm_match_exhaustive(*ir, index, subject) ? 1 : 0;

    const int errors_before = diag_error_count();
    std::vector<pattern_binding> bindings;
    const bool matched =
        ski_vm_match_pattern(*ir, index, subject, bindings);
    if (diag_error_count() != errors_before) {
        free_pattern_bindings(bindings);
        return -1;
    }
    if (!matched) {
        free_pattern_bindings(bindings);
        if (static_cast<Op>(op) == Op::MatchBind) {
            yyerror("destructuring pattern did not match %s",
                    typename_of(subject));
            return -1;
        }
        return 0;
    }
    const bool is_test = static_cast<Op>(op) == Op::MatchTest;
    if (!is_test) {
        for (const pattern_binding &binding : bindings) {
            if (isrepeated(binding.name)) {
                yyerror("symbol repeated %s", binding.name);
                free_pattern_bindings(bindings);
                return -1;
            }
        }
    }
    bool created_symbols = false;
    for (pattern_binding &binding : bindings) {
        uint32_t slot = UINT32_MAX;
        if (index < ir->patterns.size()) {
            for (const auto &entry : ir->patterns[index].binding_slots) {
                if (entry.name == binding.name) {
                    slot = entry.slot;
                    break;
                }
            }
        }
        const bool binding_const = is_test ? true : (flags & 1) != 0;
        if (binding.value) {
            if (binding_const)
                value_mark_readonly(binding.value);
            else
                value_thaw_for_store(binding.value);
        }
        if (slot != UINT32_MAX && values && slot < ir->slots.size()) {
            freeval(values[slot]);
            values[slot] = binding.value;
            binding.value = nullptr;
            continue;
        }
        /* Name-mode frames have no pattern slots: bind scope symbols like
         * the interpreter does. */
        struct symbol *sym = newsym(binding.name);
        sym->val = binding.value;
        binding.value = nullptr;
        sym->is_const = binding_const;
        savesym(sym);
        created_symbols = true;
    }
    if (created_symbols)
        ir->name_ic.clear();
    return 1;
}

static const char *tiny_field_name_from_desc(const ski::bc::BytecodeIr &ir,
                                             const ski::bc::IndexDesc &desc) {
    if (desc.base_kind != ski::bc::IndexBaseKind::Param ||
        desc.base_index != 0 || desc.fields.size() != 1 ||
        !desc.fields[0] ||
        (!desc.slices.empty() && desc.slices[0]) ||
        desc.const_key == UINT32_MAX ||
        desc.const_key >= ir.consts.size())
        return nullptr;
    const ski::bc::Constant &constant = ir.consts[desc.const_key];
    if (constant.kind != ski::bc::ConstantKind::Value ||
        !constant.value || constant.value->type != T_string)
        return nullptr;
    const char *name =
        ((const struct string_value_t *)constant.value.get())->value;
    return name && name[0] != '_' ? name : nullptr;
}

static uint8_t classify_tiny_return_mode(const function_code *fn_code,
                                         uint8_t &val_type);

static void analyze_tiny_method_call(const ski::bc::BytecodeIr &ir,
                                     const function_code *fn_code,
                                     const struct_def *def,
                                     ski::bc::MethodCallCacheEntry &cache) {
    cache.tiny_kind = 0;
    cache.tiny_param = 0;
    cache.tiny_op = 0;
    cache.tiny_field = -1;
    cache.tiny_const = 0;
    cache.tiny_return_mode = 0;
    cache.tiny_return_val_type = 0;
    if (!def || !ir.is_method || ir.variadic ||
        ir.is_generator || ir.suppress_inout_capture ||
        ir.required_params != ir.nparams ||
        ir.has_closures || ir.uses_defers ||
        ir.uses_handlers || ir.uses_names ||
        ir.generic_params.size() != 0 ||
        !ir.upvalues.empty() || !ir.param_patterns.empty())
        return;
    const auto &code = ir.code;
    auto op_at = [&](size_t index) {
        return static_cast<ski::bc::Op>(code[index].op);
    };
    int kind = 0;
    uint8_t op = 0;
    uint8_t param = 0;
    int64_t constant = 0;
    const char *field_name = nullptr;
    if (code.size() == 2 &&
        op_at(0) == ski::bc::Op::GetIndexBaseCached &&
        op_at(1) == ski::bc::Op::Return) {
        if (ir.inout_receiver && !ir.inout_self_unchanged)
            return;
        if (code[0].b >= ir.index_ops.size())
            return;
        field_name =
            tiny_field_name_from_desc(ir, ir.index_ops[code[0].b]);
        if (!field_name)
            return;
        kind = 1;
    } else if (code.size() == 4 &&
               op_at(0) == ski::bc::Op::GetIndexBaseCached &&
               op_at(1) == ski::bc::Op::LoadParam &&
               op_at(2) == ski::bc::Op::Add &&
               op_at(3) == ski::bc::Op::Return) {
        if (ir.inout_receiver && !ir.inout_self_unchanged)
            return;
        param = static_cast<uint8_t>(code[1].b);
        if (param == 0 || param >= ir.nparams ||
            code[0].b >= ir.index_ops.size())
            return;
        field_name =
            tiny_field_name_from_desc(ir, ir.index_ops[code[0].b]);
        if (!field_name)
            return;
        kind = 2;
        op = '+';
    } else if (code.size() == 4 &&
               op_at(0) == ski::bc::Op::LoadParam &&
               op_at(1) == ski::bc::Op::AssignIndex &&
               op_at(2) == ski::bc::Op::LoadNull &&
               op_at(3) == ski::bc::Op::Return) {
        if (!ir.inout_receiver || ir.inout_self_unchanged)
            return;
        param = static_cast<uint8_t>(code[0].b);
        if (param == 0 || param >= ir.nparams ||
            code[1].b >= ir.index_ops.size())
            return;
        field_name =
            tiny_field_name_from_desc(ir, ir.index_ops[code[1].b]);
        if (!field_name)
            return;
        kind = 4;
    } else if (code.size() == 4 &&
               (op_at(0) == ski::bc::Op::LoadConst ||
                op_at(0) == ski::bc::Op::LoadParam) &&
               op_at(1) == ski::bc::Op::CompoundIndex &&
               op_at(2) == ski::bc::Op::LoadNull &&
               op_at(3) == ski::bc::Op::Return) {
        if (!ir.inout_receiver || ir.inout_self_unchanged)
            return;
        if (code[1].b >= ir.index_ops.size() ||
            (code[1].flags & 0x7fu) != '+')
            return;
        field_name =
            tiny_field_name_from_desc(ir, ir.index_ops[code[1].b]);
        if (!field_name)
            return;
        if (op_at(0) == ski::bc::Op::LoadConst) {
            if (code[0].b >= ir.consts.size())
                return;
            const ski::bc::Constant &value = ir.consts[code[0].b];
            if (value.kind != ski::bc::ConstantKind::Value ||
                !value.value || value.value->type != T_int)
                return;
            constant =
                ((const struct int_value_t *)value.value.get())->value;
            kind = 3;
        } else {
            if (code[0].b == 0 || code[0].b > 255 ||
                code[0].b >= ir.nparams)
                return;
            param = static_cast<uint8_t>(code[0].b);
            kind = 5;
        }
    } else if (code.size() == 6 &&
               op_at(0) == ski::bc::Op::GetIndexBaseCached &&
               op_at(2) == ski::bc::Op::Add &&
               op_at(3) == ski::bc::Op::AssignIndex &&
               op_at(4) == ski::bc::Op::LoadNull &&
               op_at(5) == ski::bc::Op::Return) {
        if (!ir.inout_receiver || ir.inout_self_unchanged)
            return;
        if (code[0].b >= ir.index_ops.size() ||
            code[3].b >= ir.index_ops.size())
            return;
        const char *read_name =
            tiny_field_name_from_desc(ir, ir.index_ops[code[0].b]);
        const char *write_name =
            tiny_field_name_from_desc(ir, ir.index_ops[code[3].b]);
        if (!read_name || !write_name ||
            std::strcmp(read_name, write_name) != 0)
            return;
        field_name = read_name;
        if (op_at(1) == ski::bc::Op::LoadConst) {
            if (code[1].b >= ir.consts.size())
                return;
            const ski::bc::Constant &value = ir.consts[code[1].b];
            if (value.kind != ski::bc::ConstantKind::Value ||
                !value.value || value.value->type != T_int)
                return;
            constant =
                ((const struct int_value_t *)value.value.get())->value;
            kind = 3;
        } else if (op_at(1) == ski::bc::Op::LoadParam) {
            param = static_cast<uint8_t>(code[1].b);
            if (param == 0 || param >= ir.nparams)
                return;
            kind = 5;
        } else {
            return;
        }
    } else {
        return;
    }
    const int field = structtype_field_index(def, field_name);
    if (field < 0 || (size_t)field >= def->fields.size())
        return;
    if (kind >= 3 && def->fields[(size_t)field].type.kind != TYPE_INT)
        return;
    if (kind == 2 || kind == 4 || kind == 5) {
        cache.tiny_param = param;
        cache.tiny_op = op;
    }
    if (kind == 3)
        cache.tiny_const = constant;
    cache.tiny_kind = static_cast<uint8_t>(kind);
    cache.tiny_field = field;
    uint8_t return_type = 0;
    cache.tiny_return_mode =
        classify_tiny_return_mode(fn_code, return_type);
    cache.tiny_return_val_type = return_type;
}

static SKI_VM_ALWAYS_INLINE bool tiny_scalar_value(const value_t *value) {
    if (!value)
        return false;
    switch (value->type) {
        case T_int:
        case T_float:
        case T_bool:
        case T_string:
        case T_char:
        case T_byte:
        case T_null:
            return true;
        default:
            return false;
    }
}

static SKI_VM_ALWAYS_INLINE bool tiny_method_return_ok(
    const ski::bc::MethodCallCacheEntry *cache, const value_t *value) {
    if (!cache || !value)
        return false;
    if (cache->tiny_return_mode == 1)
        return tiny_scalar_value(value);
    if (cache->tiny_return_mode == 2)
        return value->type == cache->tiny_return_val_type;
    return false;
}

static SKI_VM_ALWAYS_INLINE void free_tiny_method_arg(value_t *value) {
    if (!value)
        return;
    if (value->type == T_int) {
        int_value_t *integer = (int_value_t *)value;
        if (!integer->interned)
            freeintval_fast(integer);
        return;
    }
    freeval(value);
}

static SKI_VM_ALWAYS_INLINE value_t *try_tiny_method_call(
    ski::bc::MethodCallCacheEntry *cache,
    const ski::intrusive_ptr<function_def> &method, value_t *receiver,
    value_t **args, uint32_t argc, ski::jit::thread_state *ts,
    bool &handled, bool release_receiver) {
    handled = false;
    if (!cache || !cache->tiny_kind || !method || !method->code ||
        !receiver || receiver->type != T_struct || !ts || !ts->ctx ||
        ts->tail_call || ts->tail_pending ||
        ts->ctx->vm_call_depth >= ts->max_depth)
        return nullptr;
    const bool mutating = cache->tiny_kind >= 3;
    /* A plain &self body that never writes self needs no token or write-back,
     * but callers must still provide a writable receiver and StoreBack slot.
     * Mutating tiny bodies publish the updated receiver token themselves. */
    if (cache->self_is_inout) {
        if (method->out_token ||
            method->code->suppress_inout_capture ||
            !ts->store_back_expected || value_is_readonly(receiver) ||
            (mutating ? cache->self_unchanged
                      : !cache->self_unchanged))
            return nullptr;
    } else if (mutating) {
        return nullptr;
    }
    if (mutating && method->code->ret_type)
        return nullptr;
    struct struct_value_t *sv = (struct struct_value_t *)receiver;
    if (!sv->def || cache->owner != sv->def || cache->tiny_field < 0 ||
        !sv->payload ||
        (size_t)cache->tiny_field >= sv->payload->fields.size())
        return nullptr;
    const size_t field = (size_t)cache->tiny_field;
    value_t *field_value = sv->payload->fields[field];
    value_t *result = nullptr;
    if (cache->tiny_kind == 1) {
        if (!field_value || !tiny_scalar_value(field_value) ||
            !tiny_method_return_ok(cache, field_value))
            return nullptr;
        result = dupval(field_value);
        if (!result)
            return nullptr;
    } else if (cache->tiny_kind == 2) {
        if (cache->tiny_param == 0 || cache->tiny_param > argc)
            return nullptr;
        value_t *param_value = args[(size_t)cache->tiny_param - 1];
        if (!param_value || !field_value || field_value->type != T_int ||
            param_value->type != T_int)
            return nullptr;
        const long long a = ((const struct int_value_t *)field_value)->value;
        const long long b =
            ((const struct int_value_t *)param_value)->value;
        if (cache->tiny_op != '+')
            return nullptr;
        const __int128 sum = (__int128)a + b;
        if (sum < std::numeric_limits<long long>::min() ||
            sum > std::numeric_limits<long long>::max())
            return nullptr;
        result = newintval_fast((long long)sum);
        if (!result)
            return nullptr;
        if (!tiny_method_return_ok(cache, result)) {
            freeval(result);
            return nullptr;
        }
    } else if (mutating) {
        value_t *new_field = nullptr;
        if (cache->tiny_kind == 3) {
            if (!field_value || field_value->type != T_int)
                return nullptr;
            const long long a =
                ((const struct int_value_t *)field_value)->value;
            const __int128 sum = (__int128)a + cache->tiny_const;
            if (sum < std::numeric_limits<long long>::min() ||
                sum > std::numeric_limits<long long>::max())
                return nullptr;
            new_field = newintval_fast((long long)sum);
            if (!new_field)
                return nullptr;
        } else if (cache->tiny_kind == 4) {
            if (cache->tiny_param == 0 || cache->tiny_param > argc)
                return nullptr;
            value_t *param_value = args[(size_t)cache->tiny_param - 1];
            if (!param_value || param_value->type != T_int ||
                (field_value && field_value->type != T_int))
                return nullptr;
            new_field = dupval(param_value);
            if (!new_field)
                return nullptr;
        } else if (cache->tiny_kind == 5) {
            if (cache->tiny_param == 0 || cache->tiny_param > argc)
                return nullptr;
            value_t *param_value = args[(size_t)cache->tiny_param - 1];
            if (!param_value || param_value->type != T_int ||
                !field_value || field_value->type != T_int)
                return nullptr;
            const long long a =
                ((const struct int_value_t *)field_value)->value;
            const long long b =
                ((const struct int_value_t *)param_value)->value;
            const __int128 sum = (__int128)a + b;
            if (sum < std::numeric_limits<long long>::min() ||
                sum > std::numeric_limits<long long>::max())
                return nullptr;
            new_field = newintval_fast((long long)sum);
            if (!new_field)
                return nullptr;
        } else {
            return nullptr;
        }
        scope_context &scope = active_scope_context();
        if (scope.pending_tiny_self) {
            freeval(new_field);
            return nullptr;
        }
        ensure_unique_struct_for_field(sv, field);
        if (!sv->payload || field >= sv->payload->fields.size()) {
            freeval(new_field);
            return nullptr;
        }
        if (sv->payload->fields[field])
            freeval(sv->payload->fields[field]);
        sv->payload->fields[field] = new_field;
        scope.pending_tiny_self = receiver;
        for (uint32_t i = 0; i < argc; ++i)
            free_tiny_method_arg(args[i]);
        handled = true;
        return newnull();
    } else {
        return nullptr;
    }
    value_t **method_args = args - 1;
    if (release_receiver)
        freeval(method_args[0]);
    for (uint32_t i = 0; i < argc; ++i)
        free_tiny_method_arg(args[i]);
    handled = true;
    return result;
}

value_t *ski_vm_jit_invoke_method_cached(
    value_t *receiver, const char *name, value_t **args, uint32_t argc,
    ski::bc::MethodCallCacheEntry *cache,
    ski::jit::thread_state *ts) {
    auto fallback = []() {
        return ski::jit::method_fallback_marker();
    };
    if (!cache || !ts || !receiver || !name)
        return fallback();

    const void *owner = nullptr;
    if (receiver->type == T_struct) {
        struct struct_value_t *sv = (struct struct_value_t *)receiver;
        if (sv->def)
            owner = sv->def;
    } else if (receiver->type == T_enum) {
        struct enum_value_t *ev = (struct enum_value_t *)receiver;
        if (ev->def)
            owner = ev->def;
    }
    if (!owner)
        return fallback();
    const struct type_def *owner_def = (const struct type_def *)owner;
    if (name[0] == '_' &&
        !private_member_access_allowed(name, owner_def->package.c_str()))
        return fallback();

    const uint64_t generation = structtype_method_generation();
    if (cache->valid && cache->jit_ready && cache->owner == owner &&
        cache->argc == argc && cache->method_generation == generation &&
        cache->method && cache->tiny_kind) {
        function_code *code = cache->method->code.get();
        value_t **method_args = args - 1;
        if (code && (cache->args_any ||
                     jit_args_match(code, method_args, argc + 1, false))) {
            bool tiny_handled = false;
            value_t *tiny = try_tiny_method_call(
                cache, cache->method, receiver, args, argc, ts,
                tiny_handled, true);
            if (tiny_handled) {
                if (runtime_interrupted() ||
                    (ts->ctx &&
                     (ts->ctx->control == EVAL_CONTROL_FAIL ||
                      ts->ctx->control == EVAL_CONTROL_RECOVER))) {
                    freeval(tiny);
                    return nullptr;
                }
                return tiny;
            }
        }
    }
    diag_set_location(cache->line, cache->column);
    if (cache->valid && cache->jit_ready && cache->owner == owner &&
        cache->argc == argc && cache->method_generation == generation &&
        cache->method && !cache->self_is_inout) {
        function_code *code = cache->method->code.get();
        value_t **method_args = args - 1;
        if (code && (cache->args_any ||
                     jit_args_match(code, method_args, argc + 1, false))) {
            using raw_entry = value_t *(*)(ski::jit::thread_state *,
                                           function_def *, value_t **,
                                           uint32_t);
            ski::intrusive_ptr<function_def> method = cache->method;
            value_t *result = reinterpret_cast<raw_entry>(cache->jit_entry)(
                ts, method.get(), method_args, argc + 1);
            if (runtime_interrupted() ||
                (ts->ctx &&
                 (ts->ctx->control == EVAL_CONTROL_FAIL ||
                  ts->ctx->control == EVAL_CONTROL_RECOVER))) {
                freeval(result);
                return nullptr;
            }
            return result;
        }
        return fallback();
    }
    if (cache->valid && cache->argc != argc) {
        cache->valid = false;
        cache->jit_ready = false;
    }

    const bool cache_hit =
        cache->valid && cache->owner == owner && cache->argc == argc &&
        cache->method_generation == generation && cache->method &&
        cache->jit_ready;
    ski::intrusive_ptr<function_def> method;
    void *jit_entry = nullptr;
    bool self_is_inout = false;
    bool self_unchanged = false;
    if (cache_hit) {
        method = cache->method;
        jit_entry = cache->jit_entry;
        self_is_inout = cache->self_is_inout;
        self_unchanged = cache->self_unchanged;
    } else {
        if (cache->valid && cache->owner == owner &&
            cache->argc == argc && cache->method_generation == generation &&
            cache->method) {
            method = cache->method;
            if (structtype_is_constructor(method.get())) {
                cache->valid = false;
                cache->jit_ready = false;
                method.reset();
            }
        }
        if (!method) {
            method = structtype_method((const type_def *)owner, name);
            if (method && structtype_is_constructor(method.get()))
                method.reset();
            if (method) {
                cache->owner = owner;
                cache->method = method;
                cache->argc = argc;
                cache->method_generation = generation;
                cache->valid = true;
                cache->jit_ready = false;
                cache->tail_calls = -1;
            }
        }
    }
    if (!method)
        return fallback();
    if (!cache_hit)
        self_is_inout = structtype_method_self_is_inout(method.get());
    if (self_is_inout && !ts->store_back_expected) {
        yyerror("&self method %s requires a writable variable, field or "
            "index; use ref(value) or std.inplace for shared targets", name);
        /* The JIT clears its operand slots without freeing them, so the
         * fast path owns the receiver and arguments it just refused. */
        freeval(receiver);
        for (uint32_t i = 0; i < argc; ++i)
            freeval(args[i]);
        return nullptr;
    }
    if (self_is_inout && value_is_readonly(receiver)) {
        yyerror("cannot call &self method %s on a read-only receiver", name);
        freeval(receiver);
        for (uint32_t i = 0; i < argc; ++i)
            freeval(args[i]);
        return nullptr;
    }

    function_code *code = method->code.get();
    if (!code)
        return fallback();
    if (!cache_hit) {
        if (!code->is_method || !jit_function_eligible(code) ||
            code->is_generator || code->variadic ||
            code->required_params != code->nparams ||
            (uint32_t)code->nparams != argc + 1) {
            return fallback();
        }
        function_vm_cache *vm = cache_for(code);
        if (!vm->jit || !vm->ir || vm->jit_pattern_frame)
            return fallback();
        if (cache->tail_calls < 0)
            cache->tail_calls = vm->jit_has_tail_call ? 1 : 0;
        if (cache->tail_calls != 0)
            return fallback();
        cache->jit_entry = ski::jit::entry(vm->jit);
        cache->self_is_inout = self_is_inout;
        cache->self_unchanged = vm->ir->inout_self_unchanged;
        cache->args_any = jit_params_all_any(code, false);
        analyze_tiny_method_call(
            *vm->ir, code,
            receiver->type == T_struct
                ? ((struct struct_value_t *)receiver)->def
                : nullptr,
            *cache);
        cache->jit_ready = true;
        jit_entry = cache->jit_entry;
        self_unchanged = cache->self_unchanged;
    }
    /* A value receiver's &self body needs a caller-owned token only when the
     * body can change `self`.  Unchanged bodies still push a null sentinel so
     * their Return cannot observe an enclosing call's pending token.  Ref
     * receivers share their target, and wrapper bodies get their token
     * from _inout.token. */
    const bool needs_self_writeback =
        self_is_inout && !code->suppress_inout_capture &&
        !is_ref_value(receiver);
    self_unchanged = needs_self_writeback && self_unchanged;
    const bool needs_call_token =
        needs_self_writeback && (!self_unchanged || method->out_token);
    function_def *invoke_def = method.get();
    ski::intrusive_ptr<function_def> call_def;
    if (needs_call_token && method->out_token) {
        call_def = ski::make_intrusive<function_def>(*method);
        call_def->out_token = inout_token_make(true);
        invoke_def = call_def.get();
    }

    value_t **method_args = args - 1;
    if (!cache->args_any &&
        !jit_args_match(code, method_args, argc + 1, false))
        return fallback();

    bool tiny_handled = false;
    value_t *tiny = try_tiny_method_call(cache, method, receiver, args, argc,
                                         ts, tiny_handled, true);
    if (tiny_handled) {
        if (runtime_interrupted() ||
            (ts->ctx &&
             (ts->ctx->control == EVAL_CONTROL_FAIL ||
              ts->ctx->control == EVAL_CONTROL_RECOVER))) {
            freeval(tiny);
            return nullptr;
        }
        return tiny;
    }

    const bool push_token = needs_call_token && !method->out_token;
    const bool push_sentinel =
        self_unchanged && !method->out_token && !push_token;
    if (push_token)
        ts->pending_out_tokens.push_back(inout_token_make(true));
    else if (push_sentinel)
        ts->pending_out_tokens.push_back(nullptr);
    struct pending_token_guard {
        ski::jit::thread_state *ts;
        bool active;
        ~pending_token_guard() {
            if (active)
                ts->pending_out_tokens.pop_back();
        }
    } token_guard{ts, push_token || push_sentinel};

    using raw_entry = value_t *(*)(ski::jit::thread_state *, function_def *,
                                   value_t **, uint32_t);
    raw_entry entry = reinterpret_cast<raw_entry>(jit_entry);
    value_t *result = entry(ts, invoke_def, method_args, argc + 1);
    if (runtime_interrupted() ||
        (ts->ctx &&
         (ts->ctx->control == EVAL_CONTROL_FAIL ||
          ts->ctx->control == EVAL_CONTROL_RECOVER))) {
        freeval(result);
        return nullptr;
    }
    return result;
}

static bool jit_method_args_match(function_code *code, value_t *receiver,
                                  value_t **args, uint32_t argc) {
    if (!code || !receiver || (uint32_t)code->nparams != argc + 1)
        return false;
    int index = 0;
    for (struct symlist *sl = code->sl; sl; sl = sl->next, ++index) {
        if (sl->variadic || sl->has_pattern)
            return false;
        value_t *value = nullptr;
        if (index == 0)
            value = receiver;
        else if (index <= (int)argc)
            value = args[index - 1];
        else
            return false;
        if (!type_constraint_matches(sl->type, value))
            return false;
    }
    return true;
}

/*
 * Fused LoadSlot receiver + simple arguments + CallMethod.  The receiver is
 * borrowed from its slot while tiny read-only value-receiver methods run;
 * the helper consumes arguments without freeing the borrowed receiver.  All
 * other cases fall back with an owned receiver copy in the receiver stack
 * slot, preserving the normal generic method path and diagnostics.
 */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static value_t *invoke_method_borrowed_slow(
    value_t *receiver, const char *name, value_t **args, uint32_t argc,
    ski::bc::MethodCallCacheEntry *cache,
    ski::jit::thread_state *ts) {
    if (!cache || !ts || !receiver || !name) {
        if (receiver && args) {
            value_t *owned = dupval(receiver);
            if (!owned) {
                for (uint32_t i = 0; i < argc; ++i)
                    freeval(args[i]);
                return nullptr;
            }
            args[-1] = owned;
        }
        return ski::jit::method_fallback_marker();
    }

    if (cache && ts && receiver && name &&
        cache->valid && cache->jit_ready && cache->tiny_kind >= 1 &&
        cache->tiny_kind <= 2) {
        const void *owner = nullptr;
        if (receiver->type == T_struct) {
            struct struct_value_t *sv = (struct struct_value_t *)receiver;
            if (sv->def)
                owner = sv->def;
        } else if (receiver->type == T_enum) {
            struct enum_value_t *ev = (struct enum_value_t *)receiver;
            if (ev->def)
                owner = ev->def;
        }
        if (owner) {
            const struct type_def *owner_def =
                (const struct type_def *)owner;
            const bool private_blocked =
                name[0] == '_' &&
                !private_member_access_allowed(name,
                                               owner_def->package.c_str());
            if (!private_blocked) {
                const uint64_t generation =
                    structtype_method_generation();
                if (cache->owner == owner && cache->argc == argc &&
                    cache->method_generation == generation &&
                    cache->method) {
                    function_code *code = cache->method->code.get();
                    if (code &&
                        (cache->args_any ||
                         jit_method_args_match(code, receiver, args, argc))) {
                        bool tiny_handled = false;
                        value_t *tiny = try_tiny_method_call(
                            cache, cache->method, receiver, args, argc, ts,
                            tiny_handled, false);
                        if (tiny_handled) {
                            if (runtime_interrupted() ||
                                (ts->ctx &&
                                 (ts->ctx->control ==
                                      EVAL_CONTROL_FAIL ||
                                  ts->ctx->control ==
                                      EVAL_CONTROL_RECOVER))) {
                                freeval(tiny);
                                return nullptr;
                            }
                            return tiny;
                        }
                    }
                }
            }
        }
    }

    value_t *owned = dupval(receiver);
    if (!owned) {
        for (uint32_t i = 0; i < argc; ++i)
            freeval(args[i]);
        return nullptr;
    }
    args[-1] = owned;
    return ski_vm_jit_invoke_method_cached(
        owned, name, args, argc, cache, ts);
}

value_t *ski_vm_jit_invoke_method_cached_borrowed(
    value_t *receiver, const char *name, value_t **args, uint32_t argc,
    ski::bc::MethodCallCacheEntry *cache,
    ski::jit::thread_state *ts) {
    if (cache && ts && receiver && name &&
        receiver->type == T_struct && name[0] != '_' &&
        cache->valid && cache->jit_ready && cache->tiny_kind == 2 &&
        cache->args_any && cache->argc == argc && cache->method &&
        cache->method->code && !cache->self_is_inout &&
        !ts->tail_call && !ts->tail_pending && ts->ctx &&
        ts->ctx->vm_call_depth < ts->max_depth) {
        struct struct_value_t *sv = (struct struct_value_t *)receiver;
        if (sv->def && cache->owner == sv->def &&
            cache->tiny_field >= 0 && sv->payload &&
            (size_t)cache->tiny_field < sv->payload->fields.size() &&
            cache->method_generation == structtype_method_generation() &&
            cache->tiny_param > 0 && cache->tiny_param <= argc &&
            cache->tiny_op == '+' && args) {
            value_t *field_value =
                sv->payload->fields[(size_t)cache->tiny_field];
            value_t *param_value = args[cache->tiny_param - 1];
            if (field_value && field_value->type == T_int &&
                param_value && param_value->type == T_int) {
                const __int128 sum =
                    (__int128)((const int_value_t *)field_value)->value +
                    ((const int_value_t *)param_value)->value;
                if (sum >= std::numeric_limits<long long>::min() &&
                    sum <= std::numeric_limits<long long>::max()) {
                    value_t *result = newintval_fast((long long)sum);
                    if (result) {
                        if (!tiny_method_return_ok(cache, result)) {
                            freeval(result);
                        } else {
                            for (uint32_t i = 0; i < argc; ++i)
                                free_tiny_method_arg(args[i]);
                            if (runtime_interrupted() ||
                                (ts->ctx &&
                                 (ts->ctx->control ==
                                      EVAL_CONTROL_FAIL ||
                                  ts->ctx->control ==
                                      EVAL_CONTROL_RECOVER))) {
                                freeval(result);
                                return nullptr;
                            }
                            return result;
                        }
                    }
                }
            }
        }
    }
    return invoke_method_borrowed_slow(
        receiver, name, args, argc, cache, ts);
}

/*
 * Fast-path resolver called from generated CALL code.  It only returns an
 * entry when the callee is already compiled and its arguments match; the
 * generic invoke path remains responsible for compiling, methods, builtins,
 * and VM fallbacks.  Pattern-frame entries bind their parameters in the
 * callee prologue, so they can use the direct path once compiled.
 */
static uint8_t classify_tiny_return_mode(const function_code *fn_code,
                                         uint8_t &val_type) {
    val_type = 0;
    if (!fn_code)
        return 0;
    const std::shared_ptr<const struct type_constraint> &ret =
        fn_code->ret_type;
    if (!ret)
        return 1;
    if (ret->nullable || ret->arity != 0 || ret->detail)
        return 0;
    switch (ret->kind) {
        case TYPE_INT: val_type = T_int; return 2;
        case TYPE_FLOAT: val_type = T_float; return 2;
        case TYPE_BOOL: val_type = T_bool; return 2;
        case TYPE_STRING: val_type = T_string; return 2;
        case TYPE_CHAR: val_type = T_char; return 2;
        case TYPE_BYTE: val_type = T_byte; return 2;
        case TYPE_NULL: val_type = T_null; return 2;
        default: return 0;
    }
}

static void analyze_tiny_pattern_direct_call(
    const ski::bc::BytecodeIr &ir, const function_code *fn_code,
    ski::bc::DirectCallCacheEntry &entry) {
    entry.tiny_kind = 0;
    entry.tiny_pattern_kind = 0;
    entry.tiny_a = 0;
    entry.tiny_b = 0;
    entry.tiny_op = 0;
    entry.tiny_return_mode = 0;
    entry.tiny_return_val_type = 0;
    entry.tiny_key_a.clear();
    entry.tiny_key_b.clear();
    entry.tiny_literal_order = 0;
    if (ir.is_method || ir.variadic || ir.is_generator ||
        ir.required_params != ir.nparams || ir.has_closures ||
        ir.uses_defers || ir.uses_handlers || ir.uses_names ||
        ir.may_need_type_env || ir.inout_receiver ||
        !ir.upvalues.empty() || !ir.param_patterns_bound ||
        ir.nparams != 1 || ir.param_patterns.size() != 1)
        return;
    const uint32_t root = ir.param_patterns[0];
    if (root >= ir.patterns.size())
        return;
    const auto &code = ir.code;
    if (code.size() != 4 ||
        static_cast<ski::bc::Op>(code[0].op) != ski::bc::Op::LoadSlot ||
        static_cast<ski::bc::Op>(code[1].op) != ski::bc::Op::LoadSlot ||
        static_cast<ski::bc::Op>(code[3].op) != ski::bc::Op::Return)
        return;
    auto op_at = [&](size_t index) {
        return static_cast<ski::bc::Op>(code[index].op);
    };
    uint8_t op = 0;
    switch (op_at(2)) {
        case ski::bc::Op::Add: op = '+'; break;
        case ski::bc::Op::Sub: op = '-'; break;
        case ski::bc::Op::Mul: op = '*'; break;
        default: return;
    }
    const ski::bc::PatternDesc &pattern = ir.patterns[root];
    uint32_t slots[2] = {UINT32_MAX, UINT32_MAX};
    auto find_slot = [&](const std::string &name, uint32_t &slot) {
        for (const auto &desc : pattern.binding_slots) {
            if (desc.name == name && desc.slot < ir.slots.size()) {
                slot = desc.slot;
                return true;
            }
        }
        return false;
    };
    if (pattern.kind == ski::bc::PatternDesc::Kind::List) {
        if (pattern.items.size() != 2)
            return;
        const char *names[2] = {nullptr, nullptr};
        for (size_t i = 0; i < 2; ++i) {
            uint32_t item_index = pattern.items[i];
            if (item_index >= ir.patterns.size())
                return;
            const auto &item = ir.patterns[item_index];
            if (item.kind != ski::bc::PatternDesc::Kind::Binding ||
                item.name.empty() || item.name == "_")
                return;
            if (i == 1 && names[0] && item.name == names[0])
                return;
            if (!find_slot(item.name, slots[i]))
                return;
            if (i == 1 && slots[0] == slots[1])
                return;
            names[i] = item.name.c_str();
        }
        entry.tiny_pattern_kind = 1;
    } else if (pattern.kind == ski::bc::PatternDesc::Kind::Container &&
               pattern.is_dict && pattern.variant.empty() &&
               pattern.type_name.empty() && pattern.fields.size() == 2) {
        const char *keys[2] = {nullptr, nullptr};
        for (size_t i = 0; i < 2; ++i) {
            const auto &field = pattern.fields[i];
            if (field.rest || field.key.empty() ||
                field.pattern >= ir.patterns.size())
                return;
            const auto &item = ir.patterns[field.pattern];
            if (item.kind != ski::bc::PatternDesc::Kind::Binding ||
                item.name.empty() || item.name == "_")
                return;
            if (i == 1 && (field.key == pattern.fields[0].key ||
                           item.name ==
                               ir.patterns[pattern.fields[0].pattern].name))
                return;
            if (!find_slot(item.name, slots[i]))
                return;
            if (i == 1 && slots[0] == slots[1])
                return;
            keys[i] = field.key.c_str();
        }
        entry.tiny_pattern_kind = 2;
        entry.tiny_key_a = keys[0];
        entry.tiny_key_b = keys[1];
    } else {
        return;
    }
    uint8_t source_a = 0;
    uint8_t source_b = 0;
    if (code[0].b == slots[0])
        source_a = 0;
    else if (code[0].b == slots[1])
        source_a = 1;
    else
        return;
    if (code[1].b == slots[0])
        source_b = 0;
    else if (code[1].b == slots[1])
        source_b = 1;
    else
        return;
    entry.tiny_kind = 4;
    entry.tiny_a = source_a;
    entry.tiny_b = source_b;
    entry.tiny_op = op;
    uint8_t return_type = 0;
    entry.tiny_return_mode =
        classify_tiny_return_mode(fn_code, return_type);
    entry.tiny_return_val_type = return_type;
    if (entry.tiny_return_mode == 0 ||
        (entry.tiny_return_mode == 2 && return_type != T_int)) {
        entry.tiny_kind = 0;
        entry.tiny_pattern_kind = 0;
    }
}

static void analyze_tiny_direct_call(const ski::bc::BytecodeIr &ir,
                                     const function_code *fn_code,
                                     ski::bc::DirectCallCacheEntry &entry) {
    entry.tiny_kind = 0;
    entry.tiny_constant.reset();
    entry.tiny_pattern_kind = 0;
    entry.tiny_return_mode = 0;
    entry.tiny_return_val_type = 0;
    entry.tiny_key_a.clear();
    entry.tiny_key_b.clear();
    entry.tiny_literal_order = 0;
    if (ir.is_method || ir.variadic || ir.is_generator ||
        ir.required_params != ir.nparams || ir.has_closures ||
        ir.uses_defers || ir.uses_handlers || ir.uses_names ||
        ir.may_need_type_env || ir.inout_receiver ||
        !ir.upvalues.empty())
        return;
    if (!ir.param_patterns.empty()) {
        analyze_tiny_pattern_direct_call(ir, fn_code, entry);
        return;
    }
    const auto &code = ir.code;
    auto finalize = [&]() {
        if (!entry.tiny_kind)
            return;
        uint8_t return_type = 0;
        entry.tiny_return_mode =
            classify_tiny_return_mode(fn_code, return_type);
        entry.tiny_return_val_type = return_type;
        if (entry.tiny_return_mode == 0 ||
            (entry.tiny_kind == 3 && entry.tiny_return_mode == 2 &&
             return_type != T_int)) {
            entry.tiny_kind = 0;
        }
    };
    if (code.size() == 2 &&
        static_cast<ski::bc::Op>(code[0].op) == ski::bc::Op::LoadParam &&
        static_cast<ski::bc::Op>(code[1].op) == ski::bc::Op::Return &&
        code[0].b < ir.nparams) {
        entry.tiny_kind = 1;
        entry.tiny_a = static_cast<uint8_t>(code[0].b);
        finalize();
        return;
    }
    if (code.size() == 2 &&
        static_cast<ski::bc::Op>(code[0].op) == ski::bc::Op::LoadConst &&
        static_cast<ski::bc::Op>(code[1].op) == ski::bc::Op::Return &&
        code[0].b < ir.consts.size()) {
        const ski::bc::Constant &constant = ir.consts[code[0].b];
        if (constant.kind == ski::bc::ConstantKind::Value && constant.value) {
            const enum val_type type = constant.value->type;
            if (type == T_int || type == T_float || type == T_bool ||
                type == T_string || type == T_char || type == T_byte ||
                type == T_null) {
                entry.tiny_kind = 2;
                entry.tiny_constant = constant.value;
                finalize();
            }
        }
        return;
    }
    if (code.size() == 4 &&
        static_cast<ski::bc::Op>(code[0].op) == ski::bc::Op::LoadParam &&
        static_cast<ski::bc::Op>(code[1].op) == ski::bc::Op::LoadParam &&
        static_cast<ski::bc::Op>(code[3].op) == ski::bc::Op::Return &&
        code[0].b < ir.nparams && code[1].b < ir.nparams) {
        uint8_t op = 0;
        switch (static_cast<ski::bc::Op>(code[2].op)) {
            case ski::bc::Op::Add: op = '+'; break;
            case ski::bc::Op::Sub: op = '-'; break;
            case ski::bc::Op::Mul: op = '*'; break;
            default: return;
        }
        entry.tiny_kind = 3;
        entry.tiny_a = static_cast<uint8_t>(code[0].b);
        entry.tiny_b = static_cast<uint8_t>(code[1].b);
        entry.tiny_op = op;
    }
    finalize();
}

static bool analyze_direct_call_arg_kind(const struct type_constraint *type,
                                         uint8_t &kind) {
    if (!type || type->kind == TYPE_ANY) {
        kind = 1;
        return true;
    }
    if (type->nullable || type->arity != 0 || type->detail)
        return false;
    switch (type->kind) {
        case TYPE_INT: kind = 2; return true;
        case TYPE_FLOAT: kind = 3; return true;
        case TYPE_BOOL: kind = 4; return true;
        case TYPE_STRING: kind = 5; return true;
        case TYPE_CHAR: kind = 6; return true;
        case TYPE_BYTE: kind = 7; return true;
        case TYPE_NULL: kind = 8; return true;
        default: return false;
    }
}

static void analyze_direct_call_args(function_code *code, uint32_t argc,
                                     ski::bc::DirectCallCacheEntry &entry) {
    entry.arg_simple_ok = false;
    entry.arg_count = 0;
    for (uint8_t &kind : entry.arg_kinds)
        kind = 0;
    if (!code || argc > 8)
        return;
    if (argc == 0) {
        entry.arg_simple_ok = true;
        return;
    }
    uint32_t index = 0;
    for (struct symlist *sl = code->sl; sl && index < argc;
         sl = sl->next, ++index) {
        if (sl->variadic || sl->has_pattern)
            return;
        uint8_t kind = 0;
        if (!analyze_direct_call_arg_kind(sl->type, kind))
            return;
        entry.arg_kinds[index] = kind;
    }
    if (index != argc)
        return;
    entry.arg_count = static_cast<uint8_t>(argc);
    entry.arg_simple_ok = true;
}

static bool jit_scalar_direct_kind_valid(uint8_t raw) {
    return raw >= static_cast<uint8_t>(ski::bc::ScalarKind::Int) &&
           raw <= static_cast<uint8_t>(ski::bc::ScalarKind::Byte);
}

static bool jit_scalar_ir_matches_signature(
    const ski::bc::BytecodeIr &ir, uint64_t packed) {
    uint8_t return_kind = 0;
    std::vector<uint8_t> param_kinds;
    if (!ski::scalar::unpack_scalar_direct_signature(
            packed, return_kind, param_kinds))
        return false;
    if (!jit_scalar_direct_kind_valid(return_kind))
        return false;
    const ski::bc::ScalarPlan &plan = ir.scalar_plan;
    if (!plan.eligible || plan.version != 1 ||
        plan.ops.size() != ir.code.size() ||
        ir.stack_depth.size() < ir.code.size() ||
        plan.params.size() != ir.nparams ||
        plan.slots.size() != ir.slots.size() ||
        plan.return_kind == ski::bc::ScalarKind::None ||
        static_cast<uint8_t>(plan.return_kind) != return_kind ||
        plan.params.size() != param_kinds.size())
        return false;
    for (size_t i = 0; i < param_kinds.size(); ++i) {
        if (!jit_scalar_direct_kind_valid(param_kinds[i]) ||
            static_cast<uint8_t>(plan.params[i].kind) != param_kinds[i])
            return false;
    }
    return true;
}

static struct symbol *jit_scalar_resolve_symbol(function_def *ctx_def,
                                                long long slot,
                                                const char *name) {
    if (!name || !*name)
        return nullptr;
    scope_context &scope = active_scope_context();
    if (slot >= 0 && static_cast<size_t>(slot) < scope.global_slots.size()) {
        struct symbol *sym = scope.global_slots[static_cast<size_t>(slot)];
        if (sym && sym->name && std::strcmp(sym->name, name) == 0)
            return sym;
    }
    scope_t *current = ctx_def ? ctx_def->closure.get() : nullptr;
    if (!current)
        current = scope.global_scope.get();
    for (; current; current = current->parent.get()) {
        if (struct symbol *sym = current->syms.find(name))
            return sym;
    }
    if (struct symbol *sym = lookupsym(name))
        return sym;
    if (scope.global_scope) {
        if (struct symbol *sym = scope.global_scope->syms.find(name))
            return sym;
    }
    return nullptr;
}

static ski::intrusive_ptr<function_def> jit_scalar_resolve_def(
    function_def *ctx_def, long long slot, const char *name) {
    struct symbol *sym = jit_scalar_resolve_symbol(ctx_def, slot, name);
    if (!sym || sym->is_uninitialized || !sym->val ||
        sym->val->type != T_func)
        return nullptr;
    struct func_value_t *fn = (struct func_value_t *)sym->val;
    if (!fn->def || !fn->def->code)
        return nullptr;
    return fn->def;
}

static void *jit_ensure_scalar_internal(function_def *def) {
    if (!def || !def->code)
        return nullptr;
    function_code *code = def->code.get();
    function_vm_cache *cache = cache_for(code);
    if (cache->jit) {
        void *entry = ski::jit::scalar_internal_entry(cache->jit);
        if (entry)
            return entry;
        return nullptr;
    }
    if (cache->jit_failed || !jit_function_eligible(code) ||
        jit_code_may_suspend(code))
        return nullptr;
    ski::bc::BytecodeIrPtr ir = prepare_function_body_code(code);
    if (!ir || ski::bc::bytecode_ir_may_suspend(*ir) ||
        !ski::jit::can_compile_scalar_ir(*ir) ||
        !ski::jit::can_compile(*ir, false, false))
        return nullptr;
    const auto jit_compile_start = std::chrono::steady_clock::now();
    cache->jit = ski::jit::compile(*ir, false, false);
    if (vm_stats_enabled)
        vm_stats.jit_compile_ns += elapsed_ns(jit_compile_start);
    if (!cache->jit) {
        cache->jit_failed = true;
        if (vm_stats_enabled)
            ++vm_stats.jit_compile_failures;
        return nullptr;
    }
    cache->jit_pattern_frame = false;
    cache->jit_has_tail_call = false;
    for (const ski::bc::Instr &ins : ir->code) {
        if (static_cast<ski::bc::Op>(ins.op) == ski::bc::Op::TailCall) {
            cache->jit_has_tail_call = true;
            break;
        }
    }
    if (vm_stats_enabled)
        ++vm_stats.jit_functions_compiled;
    return ski::jit::scalar_internal_entry(cache->jit);
}

static bool jit_validate_scalar_direct_graph(
    function_def *root_def, function_def *def,
    const ski::bc::BytecodeIr &ir, uint64_t signature,
    std::unordered_set<const ski::bc::BytecodeIr *> &visited,
    bool &cross_module) {
    if (!root_def || !root_def->code || !def || !def->code)
        return false;
    function_code *code = def->code.get();
    function_code *root_code = root_def->code.get();
    if (!code || code->variadic || code->is_generator || code->is_method ||
        !code->generic_params.empty())
        return false;
    if (def->closure != root_def->closure ||
        code->package != root_code->package ||
        code->source != root_code->source) {
        cross_module = true;
        return false;
    }
    if (!jit_scalar_ir_matches_signature(ir, signature))
        return false;
    if (!ski::jit::can_compile_scalar_ir(ir))
        return false;
    if (!jit_ensure_scalar_internal(def))
        return false;
    if (!visited.insert(&ir).second)
        return true;

    std::vector<uint32_t> direct_loads;
    std::vector<std::pair<uint32_t, const ski::bc::CallDesc *>> direct_calls;
    for (size_t pc = 0; pc < ir.code.size(); ++pc) {
        const ski::bc::Instr &ins = ir.code[pc];
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        if (op == ski::bc::Op::LoadGlobal ||
            op == ski::bc::Op::LoadName) {
            const bool self_load =
                (ins.flags & ski::bc::kInstrFlagScalarSelfCall) != 0;
            const bool direct_load =
                (ins.flags & ski::bc::kInstrFlagScalarDirectCall) != 0;
            if (!self_load && !direct_load)
                continue;
            if (self_load == direct_load ||
                ins.b >= ir.consts.size())
                return false;
            const char *name = ir.consts[ins.b].name.c_str();
            if (direct_load) {
                direct_loads.push_back(static_cast<uint32_t>(pc));
                continue;
            }
            const long long slot =
                op == ski::bc::Op::LoadGlobal
                    ? static_cast<long long>(ins.a)
                    : -1LL;
            ski::intrusive_ptr<function_def> bound =
                jit_scalar_resolve_def(root_def, slot, name);
            if (!bound || bound->code.get() != def->code.get())
                return false;
            if (bound->closure != root_def->closure ||
                bound->code->package != root_code->package ||
                bound->code->source != root_code->source) {
                cross_module = true;
                return false;
            }
            continue;
        }
        if (op != ski::bc::Op::Call && op != ski::bc::Op::TailCall)
            continue;
        const bool self_call =
            (ins.flags & ski::bc::kInstrFlagScalarSelfCall) != 0;
        const bool direct_call =
            (ins.flags & ski::bc::kInstrFlagScalarDirectCall) != 0;
        if (!self_call && !direct_call)
            continue;
        if (self_call == direct_call)
            return false;
        if (!direct_call)
            continue;
        if (ins.a >= ir.call_descs.size() || direct_loads.empty())
            return false;
        const ski::bc::CallDesc *desc = &ir.call_descs[ins.a];
        if (!desc->scalar_direct ||
            static_cast<size_t>(ins.b) !=
                desc->scalar_param_kinds.size())
            return false;
        const uint32_t load_pc = direct_loads.back();
        direct_loads.pop_back();
        direct_calls.emplace_back(load_pc, desc);
    }
    if (!direct_loads.empty())
        return false;
    for (const auto &site : direct_calls) {
        const uint32_t load_pc = site.first;
        const ski::bc::CallDesc *desc = site.second;
        if (load_pc >= ir.code.size())
            return false;
        const ski::bc::Instr &load_ins = ir.code[load_pc];
        const ski::bc::Op load_op = static_cast<ski::bc::Op>(load_ins.op);
        if ((load_op != ski::bc::Op::LoadGlobal &&
             load_op != ski::bc::Op::LoadName) ||
            load_ins.b >= ir.consts.size())
            return false;
        const long long slot =
            load_op == ski::bc::Op::LoadGlobal
                ? static_cast<long long>(load_ins.a)
                : -1LL;
        const char *name = ir.consts[load_ins.b].name.c_str();
        ski::intrusive_ptr<function_def> target =
            jit_scalar_resolve_def(root_def, slot, name);
        if (!target)
            return false;
        const uint64_t target_sig =
            ski::scalar::pack_scalar_direct_signature(
                desc->scalar_return_kind, desc->scalar_param_kinds);
        if (target_sig == 0)
            return false;
        ski::bc::BytecodeIrPtr target_ir = prepare_function_body(target);
        if (!target_ir)
            return false;
        if (!jit_validate_scalar_direct_graph(
                root_def, target.get(), *target_ir, target_sig,
                visited, cross_module))
            return false;
    }
    return true;
}

static void *jit_scalar_direct_resolve_callback(
    function_def *caller_def, const ski::bc::BytecodeIr *caller_ir,
    uint32_t slot, uint32_t name_index, uint64_t signature,
    function_def **target_def_out) {
    using Channel = ski::scalar::ScalarGuardChannel;
    const Channel channel = target_def_out ? Channel::JitResolve
                                          : Channel::JitGuard;
    if (target_def_out)
        *target_def_out = nullptr;
    auto fail = [&](bool cross_module = false) -> void * {
        ski::scalar::scalar_stats_note_guard(channel, false, cross_module);
        return nullptr;
    };
    if (!caller_def || !caller_def->code || !caller_ir ||
        name_index >= caller_ir->consts.size())
        return fail();
    const char *name = caller_ir->consts[name_index].name.c_str();
    if (!name || !*name)
        return fail();
    const long long resolved_slot =
        slot == UINT32_MAX ? -1LL : static_cast<long long>(slot);
    ski::intrusive_ptr<function_def> target =
        jit_scalar_resolve_def(caller_def, resolved_slot, name);
    if (!target || !target->code)
        return fail();
    ski::bc::BytecodeIrPtr target_ir = prepare_function_body(target);
    if (!target_ir)
        return fail();
    std::unordered_set<const ski::bc::BytecodeIr *> visited;
    bool cross_module = false;
    if (!jit_validate_scalar_direct_graph(
            caller_def, target.get(), *target_ir, signature, visited,
            cross_module))
        return fail(cross_module);
    void *entry = jit_ensure_scalar_internal(target.get());
    if (!entry)
        return fail();
    if (target_def_out)
        *target_def_out = target.get();
    ski::scalar::scalar_stats_note_guard(channel, true, false);
    return entry;
}

static void *jit_resolve_direct_target(value_t *callee, value_t **args,
                                       uint32_t argc,
                                       ski::jit::thread_state *ts,
                                       function_def **def_out,
                                       uint64_t static_args = 0) {
    if (def_out)
        *def_out = nullptr;
    if (!callee || callee->type != T_func || !ts)
        return nullptr;
    ski::bc::DirectCallCacheEntry *call_cache = ts->pending_direct_cache;
    if (call_cache)
        diag_set_location(call_cache->line, call_cache->column);
    /*
     * Tail calls and pending trampolines rely on per-call thread_state
     * ownership; keep those on the generic invoke path.
     */
    if (ts->tail_call || ts->tail_pending)
        return nullptr;
    struct func_value_t *fn = (struct func_value_t *)callee;
    if (!fn->def || !fn->def->code)
        return nullptr;
    function_code *code = fn->def->code.get();
    if (code->is_method || !jit_function_eligible(code))
        return nullptr;
    if ((uint32_t)code->nparams != argc)
        return nullptr;
    if (call_cache && call_cache->valid && call_cache->code == code &&
        call_cache->entry && call_cache->argc == argc) {
        if (!call_cache->all_args_any &&
            !jit_args_match(code, args, argc, call_cache->pattern_frame,
                            static_args))
            return nullptr;
        if (def_out)
            *def_out = fn->def.get();
        return call_cache->entry;
    }
    function_vm_cache *cache = cache_for(code);
    if (!cache->jit || !cache->ir)
        return nullptr;
    if (cache->jit_has_tail_call)
        return nullptr;
    if (!jit_args_match(code, args, argc, cache->jit_pattern_frame,
                        static_args))
        return nullptr;
    void *entry = ski::jit::entry(cache->jit);
    if (call_cache) {
        call_cache->keepalive = fn->def->code;
        call_cache->code = code;
        call_cache->entry = entry;
        call_cache->argc = argc;
        call_cache->pattern_frame = cache->jit_pattern_frame;
        call_cache->all_args_any =
            jit_params_all_any(code, cache->jit_pattern_frame);
        call_cache->tiny_kind = 0;
        call_cache->tiny_constant.reset();
        analyze_tiny_direct_call(*cache->ir, code, *call_cache);
        analyze_direct_call_args(code, argc, *call_cache);
        call_cache->valid = true;
    }
    if (def_out)
        *def_out = fn->def.get();
    return entry;
}
#endif

static void ensure_vm_host() {
    static const bool installed = []() {
        install_default_value_builder();
        vm_host &host = ski_vm_host();
        host.fn_bind_pattern_value = &bind_pattern_value;
        host.fn_free_pattern_bindings = &free_pattern_bindings;
        host.fn_resolve_qualified_literal_type =
            &resolve_qualified_literal_type;
        host.fn_build_struct_value = &build_struct_value;
        host.fn_build_enum_value = &build_enum_value;
        host.fn_build_struct_value_fields = &build_struct_value_fields;
        host.fn_build_enum_value_fields = &build_enum_value_fields;
        host.fn_declare_struct_meta = &declare_struct_meta;
        host.fn_declare_enum_meta = &declare_enum_meta;
        host.fn_declare_protocol_meta = &declare_protocol_meta;
        host.fn_declare_impl_meta = &declare_impl_meta;
        host.fn_fiber_await_task = &fiber_await_task;
        host.fn_fiber_launch_value = &fiber_launch_value;
        host.fn_fiber_is_generator = &fiber_is_generator;
        host.fn_fiber_yield_value = &fiber_yield_value;
        host.fn_generator_next_value = &generator_next_value;
        host.fn_get_generator_value = &get_generator_value;
        host.fn_get_task_value = &get_task_value;
        host.fn_package_build_namespace = &package_build_namespace;
        host.fn_package_import = &package_import;
        host.fn_try_native_call = &ski::aot::try_native_call;
        host.fn_package_is_loading = &package_is_loading;
        host.fn_package_publish = &package_publish;
        host.fn_ski_vm_call_value_args = &ski_vm_call_value_args;
        host.fn_ski_vm_call_value_args_typed =
            &ski_vm_call_value_args_typed;
        host.fn_ski_vm_call_value_args_raw =
            &ski_vm_call_value_args_raw;
        host.fn_ski_vm_call_value_args_raw_typed =
            &ski_vm_call_value_args_raw_typed;
        host.fn_ski_vm_prepare_function_body =
            &ski_vm_prepare_function_body;
#ifdef SKI_ENABLE_JIT
        host.fn_ski_vm_try_jit_call = &ski_vm_try_jit_call;
        host.fn_ski_vm_jit_invoke = &ski_vm_jit_invoke;
        ski::jit::set_invoke(&ski_vm_jit_invoke);
        ski::jit::set_invoke_typed(&ski_vm_jit_invoke_typed);
        ski::jit::set_raw_invoke(&ski_vm_jit_invoke_raw);
        ski::jit::set_direct(&jit_resolve_direct_target);
        ski::jit::set_scalar_direct_resolve(
            &jit_scalar_direct_resolve_callback);
        ski::jit::set_tail_invoke(&ski_vm_jit_tail_invoke);
        ski::jit::set_invoke_method_cached(
            &ski_vm_jit_invoke_method_cached);
        ski::jit::set_invoke_method_cached_borrowed(
            &ski_vm_jit_invoke_method_cached_borrowed);
        ski::jit::set_construct(&ski_vm_build_struct);
        ski::jit::set_enum_construct(&ski_vm_build_enum);
        ski::jit::set_bind_frame(&ski_vm_bind_pattern_frame);
        ski::jit::set_match_op(&vm_match_op);
        ski::jit::set_generator_test(&fiber_is_generator);
        ski::jit::set_generator_step(&jit_generator_step);
        ski::jit::set_build_enum(&build_enum_value);
        ski::jit::set_run_defer_scope(&jit_run_defer_scope);
        ski::jit::set_import(&package_import);
#endif
        return true;
    }();
    (void)installed;
}

struct value_t *ski_vm_call_value_args(
    struct value_t *callee, std::vector<struct value_t *> args) {
    return call_value_args(callee, std::move(args));
}

struct value_t *ski_vm_call_value_args_typed(
    struct value_t *callee, std::vector<struct value_t *> args,
    std::vector<std::shared_ptr<const struct type_constraint>> type_args) {
    return call_value_args_typed(callee, std::move(args),
                                 std::move(type_args));
}

struct value_t *ski_vm_call_value_args_raw(
    struct value_t *callee, std::vector<struct value_t *> args) {
    return call_value_args_raw(callee, std::move(args));
}

struct value_t *ski_vm_call_value_args_raw_typed(
    struct value_t *callee, std::vector<struct value_t *> args,
    std::vector<std::shared_ptr<const struct type_constraint>> type_args) {
    return call_value_args_raw_typed(callee, std::move(args),
                                     std::move(type_args));
}

ski::bc::BytecodeIrPtr ski_vm_prepare_function_body(
    const ski::intrusive_ptr<function_def> &def) {
    ensure_vm_host();
    return prepare_function_body(def);
}

ski::bc::BytecodeIrPtr ski_vm_cached_function_body(
    const ski::intrusive_ptr<function_def> &def) {
    if (!def || !def->code)
        return nullptr;
    function_vm_cache &cache = *cache_for(def->code.get());
    return cache.ir;
}

ski::bc::BytecodeIrPtr ski_vm_cached_code_ir(
    const std::shared_ptr<function_code> &code) {
    if (!code)
        return nullptr;
    function_vm_cache &cache = *cache_for(code.get());
    return cache.ir;
}

const ski::bc::BytecodeIr *ski_vm_cached_code_ir_raw(
    const function_code *code) {
    if (!code)
        return nullptr;
    function_vm_cache &cache =
        *cache_for(const_cast<function_code *>(code));
    return cache.ir.get();
}

bool ski_vm_prepare_generator_body(
    const ski::intrusive_ptr<function_def> &def) {
    if (!def || !def->code || !ski_vm_enabled())
        return true;
    prepare_function_body(def);
    return !ski_vm_function_had_semantic_error(def->code.get());
}

static void populate_ast_upvalues(const ski::intrusive_ptr<function_def> &def) {
    if (!def || !def->code || !def->code->upvalues.empty() || !def->closure)
        return;
    /* The AST backend does not pre-populate function_code::upvalues.
     * Recover the visible non-global names before compiling so the body
     * binds them as upvalues and captured locals shadow globals. */
    std::unordered_set<std::string> seen;
    bool changed = false;
    for (scope_t *scope = def->closure.get();
         scope && !scope->is_global; scope = scope->parent.get()) {
        for (struct symbol *sym : scope->syms.small) {
            if (!sym || !sym->name || !*sym->name)
                continue;
            if (seen.insert(sym->name).second) {
                def->code->upvalues.emplace_back(sym->name);
                changed = true;
            }
        }
    }
    if (changed)
        def->code->scalar_signature_cache.reset();
}

static void recover_ast_ir_upvalues(
    const ski::intrusive_ptr<function_def> &def, ski::bc::BytecodeIr &copy) {
    if (!copy.upvalues.empty() || !def->closure)
        return;
    /* A cached BytecodeIr may have been compiled before the AST backend
     * populated function_code::upvalues.  Recover the free names referenced
     * by the body so the child can rebuild a closure scope for them. */
    auto find_closure_symbol = [&](const std::string &name) {
        std::string_view key(name);
        for (scope_t *scope = def->closure.get();
             scope && !scope->is_global; scope = scope->parent.get()) {
            if (struct symbol *sym = scope->syms.find(key))
                return sym;
        }
        return (struct symbol *)nullptr;
    };
    std::unordered_set<std::string> seen;
    auto add_upvalue = [&](const std::string &name) {
        if (name.empty() || name == "std")
            return;
        if (!seen.insert(name).second)
            return;
        if (!find_closure_symbol(name))
            return;
        copy.upvalues.push_back(name);
    };
    for (const ski::bc::Instr &ins : copy.code) {
        switch ((ski::bc::Op)ins.op) {
            case ski::bc::Op::LoadName:
            case ski::bc::Op::StoreName:
            case ski::bc::Op::CompoundName:
            case ski::bc::Op::IncDecName:
                if (ins.b < copy.consts.size()) {
                    const ski::bc::Constant &constant = copy.consts[ins.b];
                    if (constant.kind == ski::bc::ConstantKind::Name)
                        add_upvalue(constant.name);
                }
                break;
            default:
                break;
        }
    }
    for (const ski::bc::IndexDesc &index : copy.index_ops) {
        if (index.base_kind == ski::bc::IndexBaseKind::Name)
            add_upvalue(index.base_name);
    }
}

static std::shared_ptr<ski::bc::BytecodeIr> clone_thread_ir(
    const ski::bc::BytecodeIrPtr &source) {
    std::shared_ptr<ski::bc::BytecodeIr> copy =
        std::make_shared<ski::bc::BytecodeIr>(*source);
    copy->name_ic.clear();
    copy->member_ic.clear();
    copy->index_read_ic.clear();
    copy->index_write_ic.clear();
    copy->global_ic.clear();
    copy->call_ic.clear();
    copy->call_method_ic.clear();
    return copy;
}

/*
 * Nested function bodies are stored in a thread-local AST map on the sender.
 * A worker thread creating such a closure has neither the AST nor a compiled
 * ir, so compile nested function constants on the sender and cache their
 * irs before the transfer.  cache_for() then clones those irs in the
 * worker thread.
 */
static void prepare_nested_thread_function_irs(
    const ski::bc::BytecodeIr &ir,
    std::unordered_set<const function_code *> &visiting) {
    for (const ski::bc::Constant &constant : ir.consts) {
        if (constant.kind != ski::bc::ConstantKind::Function ||
            !constant.function)
            continue;
        const function_code *raw = constant.function.get();
        if (!visiting.insert(raw).second)
            continue;
        ski::intrusive_ptr<function_def> nested = ski::make_intrusive<function_def>();
        nested->code = constant.function;
        ski::bc::BytecodeIrPtr compiled = prepare_function_body(nested);
        if (compiled)
            prepare_nested_thread_function_irs(*compiled, visiting);
        visiting.erase(raw);
    }
}

static bool validate_transferable_body(
    const ski::bc::BytecodeIrPtr &source, const char *what,
    std::string &error) {
    (void)source;
    (void)what;
    (void)error;
    return true;
}

bool ski_vm_prepare_thread_ir(
    const struct value_t *function, ski::bc::BytecodeIrPtr &ir,
    std::string &error) {
    if (!function || function->type != T_func) {
        error = "entry must be a function";
        return false;
    }
    const func_value_t *value = (const func_value_t *)function;
    if (!value->def || !value->def->code) {
        error = "thread entry has no function code";
        return false;
    }
    const ski::intrusive_ptr<function_def> &def = value->def;
    if (def->code->nparams != 1 ||
        def->code->required_params != 1 ||
        def->code->variadic ||
        def->code->is_generator ||
        def->code->is_method) {
        error = "entry must be a non-generator function with one parameter";
        return false;
    }
    populate_ast_upvalues(def);
    ski::bc::BytecodeIrPtr source = ski_vm_prepare_function_body(def);
    if (!source) {
        error = "cannot compile thread entry";
        return false;
    }
    if (!validate_transferable_body(source, "thread entry", error))
        return false;
    {
        std::unordered_set<const function_code *> visiting;
        prepare_nested_thread_function_irs(*source, visiting);
    }
    std::shared_ptr<ski::bc::BytecodeIr> copy = clone_thread_ir(source);
    recover_ast_ir_upvalues(def, *copy);
    ir = std::move(copy);
    return true;
}

bool ski_vm_prepare_thread_helper(
    const struct value_t *function, ski::bc::BytecodeIrPtr &ir,
    std::string &error) {
    if (!function || function->type != T_func) {
        error = "entry function value is not callable";
        return false;
    }
    const func_value_t *value = (const func_value_t *)function;
    if (!value->def || !value->def->code) {
        error = "entry function value has no function code";
        return false;
    }
    const ski::intrusive_ptr<function_def> &def = value->def;
    if (def->code->is_method) {
        error = "cannot transfer a method value";
        return false;
    }
    if (def->code->variadic) {
        error = "cannot transfer a variadic function";
        return false;
    }
    populate_ast_upvalues(def);
    ski::bc::BytecodeIrPtr source = ski_vm_prepare_function_body(def);
    if (!source) {
        error = "cannot compile entry function value";
        return false;
    }
    if (!validate_transferable_body(source, "entry function value", error))
        return false;
    {
        std::unordered_set<const function_code *> visiting;
        prepare_nested_thread_function_irs(*source, visiting);
    }
    std::shared_ptr<ski::bc::BytecodeIr> copy = clone_thread_ir(source);
    recover_ast_ir_upvalues(def, *copy);
    ir = std::move(copy);
    return true;
}

struct thread_transfer_context {
    std::unordered_map<const thread_transfer_function *, struct value_t *>
        functions;
    std::unordered_map<const thread_transfer_container *, struct value_t *>
        containers;

    ~thread_transfer_context() {
        /* Break capture cycles before dropping the materialized functions. */
        for (auto &entry : functions) {
            struct func_value_t *function = (struct func_value_t *)entry.second;
            if (!function->def)
                continue;
            for (const ski::intrusive_ptr<upvalue_cell> &cell :
                 function->def->upvalues) {
                if (cell && cell->value) {
                    freeval(cell->value);
                    cell->value = nullptr;
                }
            }
        }
        for (auto &entry : containers)
            freeval(entry.second);
        containers.clear();
        for (auto &entry : functions)
            freeval(entry.second);
    }
};

namespace {

void install_transferred_defaults(
    const std::shared_ptr<function_code> &code,
    const std::vector<ski::bc::BytecodeIrPtr> &defaults);

std::shared_ptr<function_code> make_transfer_code(
    const thread_transfer_function &payload) {
    const ski::bc::BytecodeIr &ir = *payload.ir;
    std::shared_ptr<function_code> code(
        new function_code(), free_function_code);
    code->nparams = (int)ir.nparams;
    code->required_params = (int)ir.required_params;
    code->name = ir.name.empty() ? payload.name : ir.name;
    code->package = ir.package;
    code->is_generator = ir.is_generator;
    code->is_method = ir.is_method || payload.is_method_hint;
    code->variadic = ir.variadic;
    code->def_line = ir.def_line;
    code->def_column = ir.def_column;
    code->upvalues = ir.upvalues;
    code->upvalue_slots = payload.upvalue_slots;
    code->generic_params = ir.generic_params;
    code->generic_constraints = ir.generic_constraints;
    if (ir.checks_return_type)
        code->ret_type = std::make_shared<const type_constraint>(
            ir.return_type);

    struct symlist *head = nullptr;
    struct symlist *tail = nullptr;
    for (uint32_t i = 0; i < ir.param_names.size(); ++i) {
        std::string name = ir.param_names[i];
        struct symbol *sym = newsym(name.empty() ? "arg" : name.c_str());
        struct type_constraint *param_type = nullptr;
        const bool inout_receiver = i == 0 && ir.inout_receiver;
        /* `&self` never carries a declared type in its parameter list. */
        if (!inout_receiver && i < ir.param_types.size()) {
            param_type = new_type_constraint(TYPE_ANY);
            *param_type = copy_type_constraint(&ir.param_types[i]);
        }
        struct symlist *node = newsymlist(sym, param_type, nullptr);
        /* The receiver's &self marker is function-level in the BytecodeIr, not a
         * per-parameter record: restore it so decoded image methods keep the
         * inout call protocol. */
        if (inout_receiver)
            node->inout_receiver = true;
        if (ir.variadic && i + 1 == ir.param_names.size())
            node->variadic = true;
        if (i < payload.pattern_roots.size() &&
            payload.pattern_roots[i] != UINT32_MAX)
            node->has_pattern = true;
        if (tail)
            tail->next = node;
        else
            head = node;
        tail = node;
    }
    code->sl = head;

    function_vm_cache &cache = *cache_for(code.get());
    cache.ir = payload.ir;
    cache.failure = CompileFailure::None;
    if (ir.has_native_code_id)
        code->retained_ir = payload.ir;
    if (payload.pattern_ir && !payload.pattern_roots.empty()) {
        std::shared_ptr<compiled_pattern_set> compiled =
            std::make_shared<compiled_pattern_set>();
        compiled->ir = payload.pattern_ir;
        compiled->roots = payload.pattern_roots;
        cache.param_patterns = compiled;
    }
    install_transferred_defaults(code, payload.defaults);
    return code;
}

bool materialize_thread_function(
    const std::shared_ptr<thread_transfer_context> &context,
    const std::shared_ptr<thread_transfer_function> &payload,
    struct value_t *&out, std::string &error);

/* Install transferred default expressions as compiled Protos: they run in
 * the callee's context the first time a default is needed. */
void install_transferred_defaults(
    const std::shared_ptr<function_code> &code,
    const std::vector<ski::bc::BytecodeIrPtr> &defaults) {
    if (!code || defaults.empty())
        return;
    {
        std::lock_guard<std::mutex> lock(default_cache_state().mutex);
        default_cache_entry &entry = default_cache_state().map[code.get()];
        if (entry.irs.size() < (std::size_t)code->nparams)
            entry.irs.resize((std::size_t)code->nparams);
        struct symlist *param = code->sl;
        for (std::size_t i = 0;
             i < defaults.size() && param && (int)i < code->nparams;
             ++i, param = param->next) {
            if (!defaults[i])
                continue;
            param->has_default = true;
            entry.irs[i] = defaults[i];
            if (std::getenv("SKI_DEBUG_DEFAULT"))
                std::fprintf(stderr,
                             "DBG install code=%p index=%zu name=%s\n",
                             (void *)code.get(), i, code->name.c_str());
        }
    }
    code->identity_cache.reset();
}

bool materialize_thread_value(
    const std::shared_ptr<thread_transfer_context> &context,
    const thread_transfer_value &value, struct value_t *&out,
    std::string &error) {
    switch (value.kind) {
        case thread_transfer_value::Kind::Null:
            out = newnull();
            return true;
        case thread_transfer_value::Kind::Data:
            if (!value.data) {
                error = "invalid transferred data value";
                return false;
            }
            out = dupval(value.data.get());
            return true;
        case thread_transfer_value::Kind::Namespace: {
            struct dict_value_t *dict = newdictval();
            dict->payload->is_namespace = true;
            for (const auto &field : value.fields) {
                if (!field.value) {
                    error = "thread payload namespace field is null";
                    freeval((struct value_t *)dict);
                    return false;
                }
                struct value_t *field_value = nullptr;
                if (!materialize_thread_value(context, *field.value,
                                              field_value, error)) {
                    freeval((struct value_t *)dict);
                    return false;
                }
                dict_append_item(dict, newstrval(field.name.c_str()),
                                 field_value);
            }
            out = (struct value_t *)dict;
            return true;
        }
        case thread_transfer_value::Kind::Heap: {
            if (!value.heap) {
                error = "invalid transferred heap";
                return false;
            }
            struct value_t *less = nullptr;
            if (!materialize_thread_value(context, value.heap->less, less,
                                          error))
                return false;
            struct heap_less_deleter {
                void operator()(struct value_t *item) const {
                    freeval(item);
                }
            };
            std::unique_ptr<struct value_t, heap_less_deleter> less_owner(
                less);
            std::vector<std::shared_ptr<heap_node>> nodes;            nodes.reserve(value.heap->nodes.size());
            for (const thread_transfer_heap_node &record :
                 value.heap->nodes) {
                std::shared_ptr<heap_node> node = std::make_shared<heap_node>();
                node->rank = (int)record.rank;
                if (!materialize_thread_value(context, record.value,
                                              node->value, error))
                    return false;
                nodes.push_back(std::move(node));
            }
            if (nodes.empty()) {
                if (value.heap->root != UINT32_MAX) {
                    error = "transferred heap root is out of range";
                    return false;
                }
            } else if (value.heap->root >= nodes.size()) {
                error = "transferred heap root is out of range";
                return false;
            }
            for (std::size_t i = 0; i < nodes.size(); ++i) {
                const thread_transfer_heap_node &record =
                    value.heap->nodes[i];
                if (record.left != UINT32_MAX) {
                    if (record.left >= nodes.size()) {
                        error = "transferred heap child is out of range";
                        return false;
                    }
                    nodes[i]->left = nodes[record.left];
                }
                if (record.right != UINT32_MAX) {
                    if (record.right >= nodes.size()) {
                        error = "transferred heap child is out of range";
                        return false;
                    }
                    nodes[i]->right = nodes[record.right];
                }
            }
            struct heap_value_t *heap =
                newheapval(less_owner.release());
            if (!nodes.empty())
                heap->payload->root = nodes[value.heap->root];
            heap->payload->size = (std::size_t)value.heap->size;
            out = (struct value_t *)heap;
            return true;
        }
        case thread_transfer_value::Kind::Container: {
            if (!value.container) {
                error = "invalid transferred container";
                return false;
            }
            const thread_transfer_container &source = *value.container;
            auto cached = context->containers.find(&source);
            if (cached != context->containers.end()) {
                out = dupval(cached->second);
                return true;
            }
            switch (source.kind) {
            case thread_transfer_container::Kind::List: {
                struct list_value_t *list = newlistval();
                for (const thread_transfer_value &item : source.items) {
                    struct value_t *child = nullptr;
                    if (!materialize_thread_value(context, item, child,
                                                  error)) {
                        freeval((struct value_t *)list);
                        return false;
                    }
                    list->payload->items.push_back(child);
                }
                context->containers.emplace(&source, (struct value_t *)list);
                out = dupval((struct value_t *)list);
                return true;
            }
            case thread_transfer_container::Kind::Dict: {
                struct dict_value_t *dict = newdictval();
                for (const auto &entry : source.entries) {
                    struct value_t *key = nullptr;
                    struct value_t *item = nullptr;
                    if (!materialize_thread_value(context, entry.first, key,
                                                  error)) {
                        freeval((struct value_t *)dict);
                        return false;
                    }
                    if (!materialize_thread_value(context, entry.second, item,
                                                  error)) {
                        freeval(key);
                        freeval((struct value_t *)dict);
                        return false;
                    }
                    dict_append_item(dict, key, item);
                }
                context->containers.emplace(&source, (struct value_t *)dict);
                out = dupval((struct value_t *)dict);
                return true;
            }
            case thread_transfer_container::Kind::Set: {
                struct set_value_t *set = newsetval();
                for (const thread_transfer_value &item : source.items) {
                    struct value_t *key = nullptr;
                    if (!materialize_thread_value(context, item, key,
                                                  error)) {
                        freeval((struct value_t *)set);
                        return false;
                    }
                    bool added = false;
                    std::shared_ptr<set_node> root =
                        set_insert(set->payload->root, key, added);
                    if (added) {
                        set->payload->root = std::move(root);
                        set->payload->order = deque_push_back_payload(
                            set->payload->order, key);
                        ++set->payload->size;
                    }
                    freeval(key);
                }
                context->containers.emplace(&source, (struct value_t *)set);
                out = dupval((struct value_t *)set);
                return true;
            }
            case thread_transfer_container::Kind::Deque: {
                struct deque_value_t *deque = newdequeval();
                for (const thread_transfer_value &item : source.items) {
                    struct value_t *child = nullptr;
                    if (!materialize_thread_value(context, item, child,
                                                  error)) {
                        freeval((struct value_t *)deque);
                        return false;
                    }
                    deque->payload = deque_push_back_payload(
                        deque->payload, child);
                    freeval(child);
                }
                context->containers.emplace(&source, (struct value_t *)deque);
                out = dupval((struct value_t *)deque);
                return true;
            }
            }
            error = "invalid transferred container kind";
            return false;
        }
        case thread_transfer_value::Kind::Function:
            if (!value.function) {
                error = "invalid transferred function value";
                return false;
            }
            return materialize_thread_function(context, value.function, out,
                                                error);
    }
    error = "invalid transferred value";
    return false;
}

bool materialize_thread_function(
    const std::shared_ptr<thread_transfer_context> &context,
    const std::shared_ptr<thread_transfer_function> &payload,
    struct value_t *&out, std::string &error) {
    if (!payload || !payload->ir) {
        error = "invalid transferred function";
        return false;
    }
    auto found = context->functions.find(payload.get());
    if (found != context->functions.end()) {
        out = dupval(found->second);
        return true;
    }

    ensure_vm_host();
    std::shared_ptr<function_code> code = make_transfer_code(*payload);
    ski::intrusive_ptr<function_def> def = ski::make_intrusive<function_def>();
    def->code = code;
    def->upvalues.assign(payload->ir->upvalues.size(), nullptr);
    struct func_value_t *function =
        (struct func_value_t *)newfuncval(code, nullptr, {});
    function->def = std::move(def);
    context->functions.emplace(payload.get(), (struct value_t *)function);

    for (std::size_t i = 0;
         i < payload->captures.size() && i < function->def->upvalues.size();
         ++i) {
        const bool bind_std =
            payload->captures[i].kind == thread_transfer_value::Kind::Null &&
            i < payload->ir->upvalues.size() &&
            payload->ir->upvalues[i] == "std";
        if (bind_std) {
            /*
             * AST-compiled packages capture `std` as an upvalue.  The worker
             * VM installs its own std namespace; leaving the cell unset lets
             * upvalue lookup fall back to the worker global instead of
             * transferring the whole namespace (which can contain cycles and
             * live stream handles).
             */
            continue;
        }
        struct value_t *capture = nullptr;
        if (!materialize_thread_value(context, payload->captures[i], capture,
                                      error)) {
            return false;
        }
        ski::intrusive_ptr<upvalue_cell> cell =
            ski::make_intrusive<upvalue_cell>();
        cell->value = capture;
        if (i < payload->ir->upvalues.size())
            cell->name = payload->ir->upvalues[i];
        function->def->upvalues[i] = std::move(cell);
    }

    install_transferred_defaults(code, payload->defaults);
    out = dupval((struct value_t *)function);
    return true;
}

} // namespace

std::shared_ptr<function_code> ski_vm_make_transferred_function_code(
    const struct thread_transfer_function &payload, std::string &error) {
    ensure_vm_host();
    if (!payload.ir) {
        error = "invalid transferred declaration function";
        return nullptr;
    }
    std::shared_ptr<function_code> code = make_transfer_code(payload);
    install_transferred_defaults(code, payload.defaults);
    return code;
}

std::shared_ptr<thread_transfer_context>
ski_vm_thread_transfer_context_create() {
    return std::make_shared<thread_transfer_context>();
}

bool ski_vm_materialize_thread_value(
    const std::shared_ptr<thread_transfer_context> &context,
    const struct thread_transfer_value &value, struct value_t *&out,
    std::string &error) {
    if (!context) {
        error = "missing thread transfer context";
        out = nullptr;
        return false;
    }
    out = nullptr;
    return materialize_thread_value(context, value, out, error);
}

bool ski_vm_apply_thread_types(
    const std::shared_ptr<thread_transfer_context> &context,
    const std::vector<struct thread_transfer_type> &types,
    std::string &error) {
    if (!context) {
        error = "missing thread transfer context";
        return false;
    }
    for (const thread_transfer_type &type : types) {
        struct struct_def *structure = nullptr;
        struct enum_def *enumeration = nullptr;
        if (type.is_enum)
            enumeration =
                structtype_find_enum(type.source.c_str(), type.name.c_str());
        else
            structure =
                structtype_find_struct(type.source.c_str(), type.name.c_str());
        if (!structure && !enumeration) {
            error = "thread payload type is not registered: " + type.source +
                    "." + type.name;
            return false;
        }
        struct type_def *definition =
            structure ? (struct type_def *)structure
                      : (struct type_def *)enumeration;
        for (const auto &method : type.methods) {
            if (!method.second) {
                error = "thread payload method is missing: " + method.first;
                return false;
            }
            struct value_t *function_value = nullptr;
            thread_transfer_value transfer;
            transfer.kind = thread_transfer_value::Kind::Function;
            transfer.function = method.second;
            if (!materialize_thread_value(context, transfer, function_value,
                                          error))
                return false;
            if (!function_value || function_value->type != T_func) {
                freeval(function_value);
                error = "thread payload method is not callable";
                return false;
            }
            const func_value_t *function =
                (const func_value_t *)function_value;
            ski::intrusive_ptr<function_def> method_def = function->def;
            freeval(function_value);
            if (!method_def) {
                error = "thread payload method has no function definition";
                return false;
            }
            structtype_set_thread_method(definition, method.first,
                                         std::move(method_def));
        }
        auto attach_default = [&](struct field_def &field,
                                  const thread_transfer_type_field &source) {
            field.has_default = source.has_default;
            field.implicit_default = source.implicit_default;
            field.type_omitted = source.type_omitted;
            if (!source.has_default || !source.default_function)
                return true;
            if (field.default_value)
                return true;
            struct value_t *function_value = nullptr;
            thread_transfer_value transfer;
            transfer.kind = thread_transfer_value::Kind::Function;
            transfer.function = source.default_function;
            if (!materialize_thread_value(context, transfer, function_value,
                                          error))
                return false;
            if (!function_value || function_value->type != T_func) {
                freeval(function_value);
                error = "thread payload field default is not callable";
                return false;
            }
            const func_value_t *function =
                (const func_value_t *)function_value;
            field.default_value = function->def;
            field.has_default = true;
            freeval(function_value);
            return true;
        };
        if (structure) {
            for (const thread_transfer_type_field &field : type.fields) {
                for (struct field_def &declared : structure->fields) {
                    if (declared.name == field.name) {
                        if (!attach_default(declared, field))
                            return false;
                        break;
                    }
                }
            }
        } else {
            for (const thread_transfer_type_variant &variant : type.variants) {
                for (struct variant_def &declared : enumeration->variants) {
                    if (declared.name != variant.name)
                        continue;
                    for (const thread_transfer_type_field &field :
                         variant.fields) {
                        for (struct field_def &declared_field :
                             declared.fields) {
                            if (declared_field.name == field.name) {
                                if (!attach_default(declared_field, field))
                                    return false;
                                break;
                            }
                        }
                    }
                    break;
                }
            }
        }
    }
    return true;
}

void ski_vm_forget_function_code(function_code *code) {
    if (!code)
        return;
    /*
     * The default cache is process-wide and shared by concurrently executing
     * worker requests, while function_code objects are thread-owned.  Always
     * erase only this code's defaults; never clear entries belonging to
     * another in-flight request during this thread's shutdown.
     */
    {
        default_cache_entry removed;
        std::lock_guard<std::mutex> lock(default_cache_state().mutex);
        auto found = default_cache_state().map.find(code);
        if (found != default_cache_state().map.end()) {
            removed = std::move(found->second);
            default_cache_state().map.erase(found);
        }
    }
    code->identity_cache.reset();
    code->scalar_signature_cache.reset();
    if (cache_clearing || vm_bridge_teardown)
        return;
    auto it = vm_caches.find(code);
    if (it != vm_caches.end()) {
        release_vm_cache(it->second.get());
        vm_caches.erase(it);
    }
}

void ski_vm_shutdown() {
    if (cache_clearing)
        return;
    cache_clearing = true;
    vm_bridge_teardown = true;
    for (auto &entry : vm_caches) {
        release_vm_cache(entry.second.get());
    }
    vm_caches.clear();
    cache_clearing = false;
}

void ski_vm_ensure_host() {
    ensure_vm_host();
}

namespace {

SKI_THREAD_LOCAL std::vector<std::string> *g_statement_record = nullptr;
SKI_THREAD_LOCAL int g_statement_record_suspend = 0;

#ifndef SKI_NO_SOURCE_FALLBACK
SKI_THREAD_LOCAL std::unordered_map<const struct ast *, std::size_t>
    g_statement_positions;

bool encode_statement_ir(const ski::bc::BytecodeIr &ir,
                            std::string &encoded) {
    if (g_package_loading != 0)
        return false;
    std::string error;
    return ski_vm_encode_ir_payload(ir, encoded, error);
}

bool record_statement_ir(const ski::bc::BytecodeIr &ir) {
    if (!g_statement_record || g_statement_record_suspend > 0)
        return false;
    std::string encoded;
    if (!encode_statement_ir(ir, encoded))
        return false;
    g_statement_record->push_back(std::move(encoded));
    return true;
}

/* The deferred type checker rewrites statements after they were recorded;
 * recompile the checked AST so the image keeps the rewritten call shape. */
void forget_ir_functions_recursive(
    const ski::bc::BytecodeIr &ir,
    std::unordered_set<const ski::bc::BytecodeIr *> &visited,
    std::unordered_set<function_code *> &seen_codes) {
    if (!visited.insert(&ir).second)
        return;
    auto forget_code = [&](function_code *code) {
        if (!code || !seen_codes.insert(code).second)
            return;
        function_vm_cache &cache = *cache_for(code);
        if (cache.ir) {
            ski::bc::BytecodeIrPtr cached = cache.ir;
            forget_ir_functions_recursive(*cached, visited, seen_codes);
        }
        ski_vm_forget_function_code(code);
    };
    for (const ski::bc::Constant &constant : ir.consts) {
        if (constant.kind == ski::bc::ConstantKind::Function)
            forget_code(constant.function.get());
    }
    for (const ski::bc::StructDeclMeta &decl : ir.struct_decls) {
        for (const ski::bc::DeclFieldMeta &field : decl.fields)
            forget_code(field.default_code.get());
    }
    for (const ski::bc::EnumDeclMeta &decl : ir.enum_decls) {
        for (const ski::bc::EnumVariantMeta &variant : decl.variants) {
            for (const ski::bc::DeclFieldMeta &field : variant.fields)
                forget_code(field.default_code.get());
        }
    }
    for (const ski::bc::ProtocolDeclMeta &decl : ir.protocol_decls) {
        for (const ski::bc::ProtocolMethodMeta &method : decl.methods)
            forget_code(method.code.get());
    }
    for (const ski::bc::ImplDeclMeta &decl : ir.impl_decls) {
        for (const ski::bc::DeclMethodMeta &method : decl.methods)
            forget_code(method.code.get());
    }
}

void rerecord_statement(struct ast *statement) {
    if (!g_statement_record || !statement || g_package_loading != 0)
        return;
    auto found = g_statement_positions.find(statement);
    if (found == g_statement_positions.end() ||
        found->second >= g_statement_record->size())
        return;
    const ski::source_compile::hooks &source_hooks =
        ski::source_compile::current();
    if (!source_hooks.compile_statement)
        return;
    std::string error;
    ski::bc::BytecodeIrPtr ir = source_hooks.compile_statement(
        statement, diag_current_package_name(), error);
    if (!ir)
        return;
    /* Deferred checks may have populated static-only AST facts (inferred
     * generic literal arguments and call shapes).  Drop cached body Protos
     * so the re-encoded image compiles nested functions from the checked AST
     * instead of reusing the pre-check snapshot. */
    {
        std::unordered_set<const ski::bc::BytecodeIr *> visited;
        std::unordered_set<function_code *> seen_codes;
        forget_ir_functions_recursive(*ir, visited, seen_codes);
    }
    std::string encoded;
    if (encode_statement_ir(*ir, encoded))
        (*g_statement_record)[found->second] = std::move(encoded);
}
#endif

} // namespace

void ski_vm_begin_statement_record(std::vector<std::string> &records) {
    records.clear();
    g_statement_record = &records;
#ifndef SKI_NO_SOURCE_FALLBACK
    g_statement_positions.clear();
    ski::typecheck::set_statement_recheck_hook(&rerecord_statement);
#endif
}

void ski_vm_end_statement_record() {
#ifndef SKI_NO_SOURCE_FALLBACK
    ski::typecheck::set_statement_recheck_hook(nullptr);
    g_statement_positions.clear();
#endif
    g_statement_record = nullptr;
}

bool ski_vm_statement_record_active() {
    return g_statement_record != nullptr;
}

void ski_vm_statement_record_suspend() { ++g_statement_record_suspend; }

void ski_vm_statement_record_resume() {
    if (g_statement_record_suspend > 0)
        --g_statement_record_suspend;
}

bool ski_vm_record_statement(struct ast *statement) {
#ifdef SKI_NO_SOURCE_FALLBACK
    (void)statement;
    return false;
#else
    if (!g_statement_record || g_package_loading != 0 || !statement)
        return false;
    if (!ski_vm_enabled())
        return false;
    std::string error;
    const ski::source_compile::hooks &source_hooks =
        ski::source_compile::current();
    if (!source_hooks.compile_statement)
        return false;
    ski::bc::BytecodeIrPtr ir = source_hooks.compile_statement(
        statement, diag_current_package_name(), error);
    if (!ir)
        return false;
    const std::size_t position = g_statement_record->size();
    if (!record_statement_ir(*ir))
        return false;
    g_statement_positions[statement] = position;
    return true;
#endif
}

struct value_t *ski_vm_eval_statement(struct ast *statement) {
    ensure_vm_host();
    if (statement && statement->nodetype == NODE_INCLUDE) {
#ifdef SKI_NO_SOURCE_FALLBACK
        yyerror("include is not available in this runtime");
        return NULL;
#else
        return eval(statement);
#endif
    }
    if (statement && statement->nodetype == 'K') {
        const struct ast *body = ((struct package_node *)statement)->body;
        std::vector<const struct ast *> pending;
        pending.push_back(body);
        while (!pending.empty()) {
            const struct ast *node = pending.back();
            pending.pop_back();
            if (!node)
                continue;
            if (node->nodetype == NODE_INCLUDE) {
#ifdef SKI_NO_SOURCE_FALLBACK
                yyerror("include is not available in this runtime");
                return NULL;
#else
                return eval(statement);
#endif
            }
            if (node->nodetype == 'L') {
                pending.push_back(node->l);
                pending.push_back(node->r);
            }
        }
    }
    std::string defer_error;
    int defer_line = 0;
    int defer_column = 0;
    const ski::source_compile::hooks &source_hooks =
        ski::source_compile::current();
    if (source_hooks.validate_defer_references &&
        !source_hooks.validate_defer_references(
            statement, defer_error, &defer_line, &defer_column)) {
        if (defer_line > 0)
            diag_set_location(defer_line, defer_column);
        yyerror("%s", defer_error.c_str());
        return NULL;
    }
    if (!ski_vm_enabled()) {
#ifdef SKI_NO_SOURCE_FALLBACK
        yyerror("this runtime requires the VM");
        return NULL;
#else
        return eval(statement);
#endif
    }

#ifdef SKI_NO_SOURCE_FALLBACK
    yyerror("source statement evaluation is not available in this runtime");
    return NULL;
#else
    ski_vm_ensure_stats_flags();
    const auto compile_start = std::chrono::steady_clock::now();
    std::string error;
    int errors_before = active_eval_context().runtime_error_count;
    if (!source_hooks.compile_statement) {
        yyerror("source statement evaluation is not available in this runtime");
        return NULL;
    }
    ski::bc::BytecodeIrPtr ir = source_hooks.compile_statement(
        statement, diag_current_package_name(), error);
    if (vm_stats_enabled)
        vm_stats.compile_ns += elapsed_ns(compile_start);
    if (!ir) {
        if (active_eval_context().runtime_error_count != errors_before) {
            /* The compiler already reported a source error.  Falling back
             * would execute part of an invalid statement and can emit a
             * second, less precise diagnostic. */
            if (read_bool_env("SKI_VM_DEBUG", false) && !error.empty())
                std::fprintf(stderr, "[vm] compile error statement: %s\n",
                             error.c_str());
            return NULL;
        }
        if (vm_stats_enabled)
            ++vm_stats.statements_fallback;
        record_fallback_reason(
            error, "statement @" +
                       std::to_string(statement ? statement->line : 0) + ":" +
                       std::to_string(statement ? statement->column : 0));
        if (read_bool_env("SKI_VM_DEBUG", false) && !error.empty())
            std::fprintf(stderr, "[vm] fallback statement: %s\n",
                         error.c_str());
#ifdef SKI_NO_SOURCE_FALLBACK
        yyerror("statement could not be compiled: %s", error.c_str());
        return NULL;
#else
        if (vm_strict_fallback(
                "statement",
                "line " + std::to_string(statement ? statement->line : 0) +
                    ": " + error))
            return NULL;
        return eval(statement);
#endif
    }
    if (vm_stats_enabled)
        ++vm_stats.statements_compiled;
#ifndef SKI_NO_SOURCE_FALLBACK
    if (record_statement_ir(*ir) && statement &&
        statement->nodetype == 'Z' && g_statement_record &&
        g_statement_record_suspend == 0)
        g_statement_positions[statement] = g_statement_record->size() - 1;
#endif
#ifndef SKI_NO_SOURCE_FALLBACK
    if (statement && statement->nodetype == 'K') {
        if (ski::bc::store::cache_slot *slot =
                ski::bc::store::active_cache_slot()) {
            if (slot->write) {
                std::string encoded;
                std::string cache_error;
                if (ski_vm_encode_ir_payload(*ir, encoded,
                                                cache_error))
                    slot->pending = std::move(encoded);
            }
        }
    }
#endif
#ifdef SKI_ENABLE_JIT
    static const bool top_level_jit =
        read_bool_env("SKI_JIT_TOP_LEVEL", true);
    if (top_level_jit && ski::jit::available() &&
        ski::jit::can_compile(*ir, true)) {
        const auto jit_compile_start = std::chrono::steady_clock::now();
        ski::jit::JitCode *code = ski::jit::compile(*ir, true);
        if (vm_stats_enabled)
            vm_stats.jit_compile_ns += elapsed_ns(jit_compile_start);
        if (code) {
            if (read_bool_env("SKI_JIT_DEBUG", false))
                std::fprintf(stderr, "[jit] top-level\n");
            const auto jit_start = std::chrono::steady_clock::now();
            ski::jit::thread_state ts;
            ts.ctx = &active_eval_context();
            ts.max_depth = ski_vm_max_depth();
            ts.top_level = true;
            value_t *result =
                ski::jit::enter(code, &ts, nullptr, nullptr, 0);
            ski::jit::release(code);
            if (vm_stats_enabled)
                vm_stats.execute_ns += elapsed_ns(jit_start);
            if (active_eval_context().control != EVAL_CONTROL_NONE)
                diag_set_location(0, 0);
            return result;
        }
    }
#endif
    const auto execute_start = std::chrono::steady_clock::now();
    value_t *result = ski_vm_execute_ir(*ir);
    if (vm_stats_enabled)
        vm_stats.execute_ns += elapsed_ns(execute_start);
    if (active_eval_context().control != EVAL_CONTROL_NONE)
        diag_set_location(0, 0);
    return result;
#endif
}

std::vector<ski::bc::BytecodeIrPtr> ski_vm_default_irs(
    const function_code *code) {
    std::vector<ski::bc::BytecodeIrPtr> out;
    if (!code)
        return out;
    std::lock_guard<std::mutex> lock(default_cache_state().mutex);
    auto it = default_cache_state().map.find(const_cast<function_code *>(code));
    if (it != default_cache_state().map.end())
        out = it->second.irs;
    return out;
}

bool ski_vm_cached_param_pattern_ir(
    const function_code *code, ski::bc::BytecodeIrPtr &ir,
    std::vector<std::uint32_t> &roots) {
    ir.reset();
    roots.clear();
    if (!code)
        return false;
    function_vm_cache *cache = cache_for(const_cast<function_code *>(code));
    if (!cache || !cache->param_patterns || !cache->param_patterns->ir)
        return false;
    ir = cache->param_patterns->ir;
    roots = cache->param_patterns->roots;
    return true;
}

bool ski_vm_try_eval_default(const ski::intrusive_ptr<function_def> &def,
                               int index,
                               const std::vector<struct value_t *> &args,
                               struct value_t *&out) {
    ensure_vm_host();
    out = NULL;
    if (!def || !def->code || index < 0)
        return false;
    if (!ski_vm_enabled())
        return false;

    function_code *code = def->code.get();
    ski::bc::BytecodeIrPtr compiled;
    {
        std::lock_guard<std::mutex> lock(default_cache_state().mutex);
        auto it = default_cache_state().map.find(code);
        if (it != default_cache_state().map.end() &&
            (std::size_t)index < it->second.irs.size())
            compiled = it->second.irs[(std::size_t)index];
    }
    if (!compiled) {
#ifdef SKI_NO_SOURCE_FALLBACK
        return false;
#else
        default_cache_entry entry;
        entry.irs.resize(code->nparams);
        int i = 0;
        for (struct symlist *param = code->sl;
             param && i < code->nparams; param = param->next, ++i) {
            struct ast *default_ast = symlist_default_ast(param);
            if (!param->has_default || !default_ast)
                continue;
            std::string error;
            const ski::source_compile::hooks &source_hooks =
                ski::source_compile::current();
            if (!source_hooks.compile_default_expression)
                break;
            ski::bc::BytecodeIrPtr ir = source_hooks.compile_default_expression(
                code, default_ast, i, code->package, error);
            if (!ir) {
                if (read_bool_env("SKI_VM_DEBUG", false) &&
                    !error.empty()) {
                    std::fprintf(stderr,
                                 "[vm] fallback default %s[%d]: %s\n",
                                 code->name.c_str(), i, error.c_str());
                }
                continue;
            }
            entry.irs[(size_t)i] = std::move(ir);
        }
        {
            std::lock_guard<std::mutex> lock(default_cache_state().mutex);
            auto it = default_cache_state().map.find(code);
            if (it == default_cache_state().map.end())
                it = default_cache_state().map.emplace(code, std::move(entry)).first;
            if ((std::size_t)index < it->second.irs.size())
                compiled = it->second.irs[(std::size_t)index];
        }
        code->identity_cache.reset();
#endif
    }
    if (!compiled)
        return false;
    bool native_handled = false;
    out = ski::aot::execute_native_ir(
        *compiled,
        (std::size_t)index <= args.size()
            ? const_cast<struct value_t **>(args.data())
            : nullptr,
        args.size(), false, native_handled);
    if (!native_handled) {
#ifdef SKI_NATIVE_AOT_RUNTIME
        freeval(out);
        out = nullptr;
        yyerror("native-AOT runtime cannot execute a non-native default "
                "parameter");
        return false;
#else
        out = ski_vm_execute_ir(*compiled);
#endif
    }
    return true;
}

ParamPatternResult ski_vm_match_parameter_pattern(
    const ski::intrusive_ptr<function_def> &def, int index,
    struct value_t *value, std::vector<pattern_binding> &bindings) {
    ensure_vm_host();
    if (!def || !def->code || index < 0 || !value)
        return ParamPatternResult::Unsupported;
    if (!ski_vm_enabled())
        return ParamPatternResult::Unsupported;

    function_code *code = def->code.get();
    function_vm_cache &cache = *cache_for(code);
    if (!cache.param_patterns) {
        if (!ski_vm_enabled())
            return ParamPatternResult::Unsupported;
        std::string error;
        const ski::source_compile::hooks &source_hooks =
            ski::source_compile::current();
        if (!source_hooks.compile_parameter_patterns)
            return ParamPatternResult::Unsupported;
        std::shared_ptr<const compiled_pattern_set> compiled =
            source_hooks.compile_parameter_patterns(code, code->package,
                                                    error);
        if (!compiled) {
            std::shared_ptr<compiled_pattern_set> failed =
                std::make_shared<compiled_pattern_set>();
            failed->failed = true;
            cache.param_patterns = failed;
            code->identity_cache.reset();
            if (read_bool_env("SKI_VM_DEBUG", false) && !error.empty()) {
                std::fprintf(stderr,
                             "[vm] fallback parameter pattern %s: %s\n",
                             code->name.c_str(), error.c_str());
            }
            return ParamPatternResult::Unsupported;
        }
        cache.param_patterns = compiled;
        code->identity_cache.reset();
        if (read_bool_env("SKI_VM_DEBUG", false)) {
            std::fprintf(stderr,
                         "[vm] compiled parameter patterns for %s\n",
                         code->name.empty() ? "<anonymous>"
                                            : code->name.c_str());
        }
        /* Keep the parameter pattern ASTs: the function body ir binds
         * destructuring parameters into slots at frame entry, so it still
         * needs them after this pattern set has been compiled. */
    }

    std::shared_ptr<const compiled_pattern_set> compiled =
        cache.param_patterns;
    if (compiled->failed || !compiled->ir ||
        (size_t)index >= compiled->roots.size())
        return ParamPatternResult::Unsupported;

    uint32_t root = compiled->roots[(size_t)index];
    if (root == UINT32_MAX)
        return ParamPatternResult::Unsupported;

#ifdef SKI_NATIVE_AOT_RUNTIME
    bool matched = match_pattern_ir_native(
        *compiled->ir, root, value, bindings);
#else
    bool matched = ski_vm_match_pattern_ir(
        *compiled->ir, root, value, bindings);
#endif
    return matched ? ParamPatternResult::Matched
                   : ParamPatternResult::NotMatched;
}

static bool prepare_value_methods_inner(
    const struct value_t *value, std::unordered_set<const type_def *> &types,
    std::unordered_set<const void *> &visiting) {
    if (!value)
        return true;
    const struct type_def *def = nullptr;
    if (value->type == T_struct)
        def = ((const struct struct_value_t *)value)->def;
    else if (value->type == T_enum)
        def = ((const struct enum_value_t *)value)->def;
    if (def && types.insert(def).second) {
        for (const std::string &name : structtype_method_names(def)) {
            ski::intrusive_ptr<function_def> method =
                structtype_method(def, name);
            if (!method)
                continue;
            bool prepared = prepare_function_body(method) != nullptr;
            if (!prepared && (name == "dict_hash" || name == "key_eq"))
                return false;
        }
    }

    const void *identity = value_payload(value);
    if (identity && !visiting.insert(identity).second)
        return true;
    bool ok = true;
    for_each_value_child(value, [&](const struct value_t *child) {
        if (ok)
            ok = prepare_value_methods_inner(child, types, visiting);
    });
    return ok;
}

bool ski_vm_prepare_value_methods(const struct value_t *value) {
    std::unordered_set<const type_def *> types;
    std::unordered_set<const void *> visiting;
    return prepare_value_methods_inner(value, types, visiting);
}

bool ski_vm_try_execute_function_body(
    const ski::intrusive_ptr<function_def> &def, struct value_t *&out) {
    ensure_vm_host();
    out = NULL;
    if (!def || !def->code)
        return false;
#ifdef SKI_NATIVE_AOT_RUNTIME
    (void)def;
    yyerror("native-AOT runtime cannot execute a non-native function body");
    return true;
#endif

    function_code *code = def->code.get();
    function_vm_cache *cached = cache_for(code);
    /*
     * Transferred functions carry precompiled bytecode instead of an AST.
     * They must remain executable even when the surrounding worker uses the
     * AST backend, otherwise transferred methods and callbacks fail with
     * "function body is unavailable".
     */
    if (!ski_vm_enabled() && !cached->ir)
        return false;

    ski::bc::BytecodeIrPtr ir = prepare_function_body(def);
    if (!ir)
        return false;

    eval_context &context = active_eval_context();
    int limit = ski_vm_max_depth();
    if (context.vm_call_depth >= limit) {
        yyerror("maximum recursion depth (%d) exceeded", limit);
        out = NULL;
        return true;
    }

    bridge_depth_guard guard(context);
    if (vm_stats_enabled &&
        (uint64_t)context.vm_call_depth > vm_stats.max_depth)
        vm_stats.max_depth = context.vm_call_depth;
#ifndef SKI_NATIVE_AOT_RUNTIME
    out = ski_vm_execute_ir(*ir, def);
#endif
    return true;
}

bool ski_vm_function_had_semantic_error(const function_code *code) {
    if (!code)
        return false;
    function_vm_cache *cache = cache_for(const_cast<function_code *>(code));
    return cache && cache->failure == CompileFailure::Semantic;
}

static void collect_nested_upvalue_names_inner(
    const std::shared_ptr<function_code> &code,
    std::vector<std::string> &names,
    std::unordered_set<const function_code *> &seen) {
    if (!code || !seen.insert(code.get()).second)
        return;
    ski::intrusive_ptr<function_def> def = ski::make_intrusive<function_def>();
    def->code = code;
    ski::bc::BytecodeIrPtr ir = prepare_function_body(def);
    if (!ir)
        return;
    for (const ski::bc::Instr &ins : ir->code) {
        switch ((ski::bc::Op)ins.op) {
            case ski::bc::Op::LoadUpvalue:
            case ski::bc::Op::StoreUpvalue:
            case ski::bc::Op::CompoundUpvalue:
            case ski::bc::Op::IncDecUpvalue:
                if (ins.b < ir->upvalues.size())
                    names.push_back(ir->upvalues[ins.b]);
                break;
            default:
                break;
        }
    }
    for (const ski::bc::IndexDesc &index : ir->index_ops) {
        if (index.base_kind == ski::bc::IndexBaseKind::Upvalue &&
            index.base_index < ir->upvalues.size())
            names.push_back(ir->upvalues[index.base_index]);
    }
    for (const ski::bc::Constant &constant : ir->consts) {
        if (constant.kind == ski::bc::ConstantKind::Function &&
            constant.function)
            collect_nested_upvalue_names_inner(constant.function, names, seen);
    }
}

void ski_vm_collect_nested_upvalue_names(
    const std::shared_ptr<struct function_code> &code,
    std::vector<std::string> &names) {
    std::unordered_set<const function_code *> seen;
    collect_nested_upvalue_names_inner(code, names, seen);
}

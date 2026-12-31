#include "compiler.h"

#include "ast.h"
#include "ast_analysis.h"
#include "compiler_analysis.h"
#include "compiler_optimize.h"
#include "diagnostics.h"
#include "label_analysis.h"
#include "source_compile.h"
#include "verifier.h"
#include "eval_context.h"
#include "eval_internal.h"
#include "scopestack.h"
#include "static_type.h"
#include "structeval.h"
#include "refvalue.h"
#include "structtype.h"
#include "typecheck_state.h"
#include "value_ops.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>


namespace {

SKI_THREAD_LOCAL std::unordered_map<std::uint64_t, std::shared_ptr<function_code>>
    g_decl_field_default_cache;

} // namespace

void clear_decl_field_default_cache() {
    g_decl_field_default_cache.clear();
}

namespace {

using ski::bc::Constant;
using ski::bc::ConstantKind;
using ski::bc::Instr;
using ski::bc::Op;
using ski::bc::BytecodeIr;
using ski::bc::BytecodeIrPtr;
using ski::bc::SourceLoc;
using ski::typecheck::TypeNode;
using ski::typecheck::type_element;
using ski::typecheck::type_from_constraint;
using ski::typecheck::type_named;

std::string resolve_selective_type_source(const char *source,
                                          const char *name) {
    if (!source)
        return std::string();
    const auto source_it =
        ski::typecheck::detail::g_selective_imports.find(source);
    if (source_it == ski::typecheck::detail::g_selective_imports.end() ||
        !name)
        return source;
    const auto alias_it = source_it->second.find(name);
    return alias_it == source_it->second.end() ? source : alias_it->second;
}

struct value_deleter {
    void operator()(value_t *value) const { freeval(value); }
};

std::shared_ptr<value_t> own_value(value_t *value) {
    return std::shared_ptr<value_t>(value, value_deleter());
}

bool type_node_mentions_var(const TypeNode *node) {
    if (!node)
        return false;
    if (node->kind == TYPE_VAR)
        return true;
    for (const TypeNode *arg : node->args) {
        if (type_node_mentions_var(arg))
            return true;
    }
    return type_node_mentions_var(node->rest);
}

bool type_constraint_mentions_var(const struct type_constraint *type) {
    return type && type_node_mentions_var(type_from_constraint(type));
}

/* A JIT frame only needs a TypeEnv entry when its own types can mention a
 * type parameter; methods always do (the receiver supplies them). */
bool bytecode_ir_may_need_type_env(const function_code *code,
                             const BytecodeIr &ir) {
    if (!code)
        return true;
    if (!code->generic_params.empty())
        return true;
    if (type_constraint_mentions_var(code->ret_type.get()))
        return true;
    for (const struct type_constraint &type : ir.param_types) {
        if (type_constraint_mentions_var(&type))
            return true;
    }
    for (const struct type_constraint &type : ir.upvalue_types) {
        if (type_constraint_mentions_var(&type))
            return true;
    }
    for (const ski::bc::SlotDesc &slot : ir.slots) {
        if (type_constraint_mentions_var(&slot.type))
            return true;
    }
    for (const ski::bc::DeclDesc &decl : ir.decls) {
        if (type_constraint_mentions_var(&decl.type))
            return true;
    }
    return false;
}

bool scalar_signature_from_plan(const ski::bc::ScalarPlan &plan,
                                uint32_t nparams,
                                function_scalar_signature &out) {
    out = function_scalar_signature{};
    if (!plan.eligible || plan.version != 1 ||
        plan.return_kind == ski::bc::ScalarKind::None ||
        plan.params.size() != nparams)
        return false;
    const std::uint8_t return_kind =
        static_cast<std::uint8_t>(plan.return_kind);
    if (return_kind == 0 || return_kind > 5)
        return false;
    std::vector<std::uint8_t> param_kinds;
    param_kinds.reserve(nparams);
    for (uint32_t i = 0; i < nparams; ++i) {
        const ski::bc::ScalarParamInfo &param = plan.params[i];
        const std::uint8_t kind =
            static_cast<std::uint8_t>(param.kind);
        if (param.index != i || kind == 0 || kind > 5)
            return false;
        param_kinds.push_back(kind);
    }
    out.valid = true;
    out.return_kind = return_kind;
    out.param_kinds = std::move(param_kinds);
    return true;
}

void store_function_scalar_signature(function_code *code,
                                     const function_scalar_signature &sig) {
    if (!code)
        return;
    auto stored = std::make_shared<function_scalar_signature>(sig);
    std::lock_guard<std::mutex> lock(code->scalar_signature_cache.mutex);
    code->scalar_signature_cache.value = std::move(stored);
}

bool load_function_scalar_signature(const function_code *code,
                                    function_scalar_signature &out,
                                    bool &known) {
    known = false;
    if (!code)
        return false;
    std::shared_ptr<function_scalar_signature> stored;
    {
        std::lock_guard<std::mutex> lock(
            code->scalar_signature_cache.mutex);
        if (!code->scalar_signature_cache.value)
            return false;
        known = true;
        stored = std::static_pointer_cast<function_scalar_signature>(
            code->scalar_signature_cache.value);
    }
    if (!stored || !stored->valid)
        return false;
    out = *stored;
    return true;
}

bool query_function_scalar_signature(const function_code *target,
                                     const std::string &caller_source,
                                     const std::string &caller_package,
                                     std::uint8_t &return_kind,
                                     std::vector<std::uint8_t> &param_kinds) {
    if (!target)
        return false;
    function_scalar_signature sig;
    bool known = false;
    if (load_function_scalar_signature(target, sig, known)) {
        return_kind = sig.return_kind;
        param_kinds = std::move(sig.param_kinds);
        return true;
    }
    if (known)
        return false;
    if (target->retained_ir) {
        scalar_signature_from_plan(target->retained_ir->scalar_plan,
                                   static_cast<uint32_t>(target->nparams),
                                   sig);
        store_function_scalar_signature(const_cast<function_code *>(target),
                                        sig);
        if (!sig.valid)
            return false;
        return_kind = sig.return_kind;
        param_kinds = std::move(sig.param_kinds);
        return true;
    }
    if (!function_body_ast(const_cast<function_code *>(target)))
        return false;
    if (target->package != caller_package ||
        target->source != caller_source ||
        target->package != diag_current_package_name() ||
        target->source != diag_current_source_name()) {
        /* Only compile a cross-context probe when the target cannot observe
         * package globals; otherwise defer until the function is compiled in
         * its owning package context. */
        struct ast *body =
            function_body_ast(const_cast<function_code *>(target));
        std::unordered_set<std::string> bound;
        for (struct symlist *item = target->sl; item; item = item->next) {
            const char *name =
                item->sym && item->sym->name ? item->sym->name : "";
            if (*name)
                bound.insert(name);
        }
        ski::compiler_analysis::collect_local_declared_names(body, bound);
        bool has_free_name = false;
        ski::ast_analysis::walk_ast(
            body, [&](const struct ast *node) {
                if (!node)
                    return ski::ast_analysis::AstWalkAction::Continue;
                if (node->nodetype == 'N') {
                    const struct symref *ref =
                        (const struct symref *)node;
                    if (ref->name && *ref->name &&
                        !bound.contains(ref->name)) {
                        has_free_name = true;
                        return ski::ast_analysis::AstWalkAction::Stop;
                    }
                }
                return ski::ast_analysis::AstWalkAction::Continue;
            });
        if (has_free_name)
            return false;
    }
    {
        std::size_t nodes = 0;
        bool small = true;
        ski::ast_analysis::walk_ast(
            function_body_ast(const_cast<function_code *>(target)),
            [&](const struct ast *node) {
                if (!node)
                    return ski::ast_analysis::AstWalkAction::Continue;
                if (++nodes > 128) {
                    small = false;
                    return ski::ast_analysis::AstWalkAction::Stop;
                }
                return ski::ast_analysis::AstWalkAction::Continue;
            });
        if (!small) {
            function_scalar_signature unavailable;
            store_function_scalar_signature(
                const_cast<function_code *>(target), unavailable);
            return false;
        }
    }
    static SKI_THREAD_LOCAL std::unordered_set<const function_code *>
        probing;
    if (!probing.insert(target).second)
        return false;
    struct probe_suppress_guard {
        bool saved_yyerror;
        probe_suppress_guard() : saved_yyerror(yyerror_is_suppressed()) {
            yyerror_set_suppressed(true);
            diag_suppress_push();
        }
        ~probe_suppress_guard() {
            diag_suppress_pop();
            yyerror_set_suppressed(saved_yyerror);
        }
    };
    ski::bc::BytecodeIrPtr ir;
    {
        probe_suppress_guard suppress;
        std::string probe_error;
        ir = ski_compile_function_body(
            const_cast<function_code *>(target), target->package,
            probe_error);
    }
    probing.erase(target);
    function_scalar_signature produced;
    if (ir) {
        scalar_signature_from_plan(ir->scalar_plan,
                                   static_cast<uint32_t>(target->nparams),
                                   produced);
        produced.probe_ir = ir;
    }
    store_function_scalar_signature(const_cast<function_code *>(target),
                                    produced);
    if (!produced.valid)
        return false;
    return_kind = produced.return_kind;
    param_kinds = std::move(produced.param_kinds);
    return true;
}

struct LoopContext {
    std::string label;
    std::vector<size_t> break_patches;
    std::vector<size_t> continue_patches;
    int scope_depth = 0;
    int iter_depth = 0;
    int call_depth = 0;
    int stack_cleanup = 0;
    int handler_body_depth = 0;
    int handler_stack_depth = 0;
    bool accepts_continue = true;
    bool accepts_break = true;
};

struct LabelTarget {
    size_t pc = static_cast<size_t>(-1);
    std::vector<size_t> patches;
    int scope_depth = 0;
    int iter_depth = 0;
    int loop_depth = 0;
    int call_depth = 0;
    int handler_stack_depth = 0;
    int handler_body_depth = 0;
    int decl_index = 0;
};


struct StmtListContext {
    std::unordered_map<std::string, LabelTarget> labels;
    int scope_depth = 0;
    int iter_depth = 0;
    int loop_depth = 0;
    int call_depth = 0;
    int handler_stack_depth = 0;
    int handler_body_depth = 0;
};

struct Compiler {
    BytecodeIr ir;
    std::string error;
    std::vector<LoopContext> loops;
    std::vector<StmtListContext> stmt_lists;
    std::vector<int> call_cleanup;
    std::unordered_map<std::string, ski::labels::LabelInfo> function_labels;
    std::unordered_set<std::string> used_function_labels;
    std::vector<int> iter_stack;
    struct SlotScope {
        std::unordered_map<std::string, int> names;
        std::vector<int> declared;
        std::unordered_map<std::string, std::shared_ptr<value_t>> constants;
    };

    std::string pending_label;
    /* Source file of the code being compiled.  Function bodies keep the
     * defining file so import aliases resolve even when the compiler runs
     * lazily from a caller in another file (for example an included helper). */
    std::string source;
    std::vector<std::string> param_names;
    std::vector<const struct type_constraint *> param_types;
    /* Owned named constraints for `&self` receiver parameters. */
    std::vector<struct type_constraint> receiver_param_types;
    /* Compile-time-only declaration types for receiver resolution.  They are
     * deliberately not installed on slots/decls, so runtime type checks are
     * unchanged. */
    std::unordered_map<uint32_t, struct type_constraint> slot_static_types;
    uint32_t hidden_slot_counter = 0;
    std::unordered_map<std::string, struct type_constraint> decl_static_types;
    std::vector<std::string> upvalue_names;
    std::unordered_set<std::string> declared_names;
    std::unordered_set<std::string> selective_bindings;
    std::vector<SlotScope> slot_scopes;
    int scope_depth = 0;
    bool slot_fast_path = false;
    int handler_body_depth = 0;
    int handler_stack_depth = 0;
    bool forbid_control_exit = false;
    bool inside_function = false;
    bool inout_receiver = false;
    bool param_fast_path = false;
    uint8_t scalar_callee_flag = 0;
    bool scalar_callee_emitted = false;
    bool ok = true;

    explicit Compiler(const std::string &package) {
        ir.package = package;
    }

    std::string lookup_package() const {
        return ir.package.empty() ? diag_current_package_name()
                                     : ir.package;
    }

    /* Resolve a qualified name with the current diagnostic source first (the
     * historical behavior) and fall back to the defining function's source.
     * Lazy VM compilation can happen while a helper from another file is
     * executing, so neither source alone is always the right importer. */
    structtype_lookup_status lookup_qualified(
        const std::string &path, structtype_lookup_result &lookup,
        std::string &error, std::string &used_source) {
        const std::string diag_source = diag_current_source_name();
        const std::string diag_package = diag_current_package_name();
        structtype_lookup_status status = structtype_lookup_type(
            diag_source.c_str(), diag_package.c_str(), path.c_str(), lookup,
            error);
        used_source = diag_source;
        if (status == STRUCTTYPE_LOOKUP_FOUND || source.empty() ||
            source == diag_source)
            return status;
        structtype_lookup_result alternate;
        std::string alternate_error;
        structtype_lookup_status alternate_status = structtype_lookup_type(
            source.c_str(), lookup_package().c_str(), path.c_str(),
            alternate, alternate_error);
        if (alternate_status == STRUCTTYPE_LOOKUP_FOUND) {
            lookup = std::move(alternate);
            used_source = source;
            return alternate_status;
        }
        return status;
    }

    SourceLoc loc_of(const ast *node) const {
        SourceLoc loc;
        if (node) {
            loc.line = node->line > 0 ? node->line : 1;
            loc.column = node->column > 0 ? node->column : 1;
        }
        return loc;
    }

    size_t emit(Op op, uint8_t flags, uint16_t a, uint32_t b,
                SourceLoc loc) {
        switch (op) {
            case Op::LoadName:
            case Op::StoreName:
            case Op::CompoundName:
            case Op::IncDecName:
            /* A name-based definition also lives in the current scope, so
             * the frame still needs one. */
            case Op::DefineName:
                ir.uses_names = true;
                if (scope_depth > 0)
                    ir.uses_block_scope_names = true;
                break;
            case Op::LoadParam:
            case Op::StoreParam:
            case Op::CompoundParam:
            case Op::IncDecParam:
                ir.uses_params = true;
                break;
            case Op::DeferPush:
                ir.uses_defers = true;
                break;
            case Op::Closure:
                ir.has_closures = true;
                if (scope_depth > 0)
                    ir.uses_block_scope_names = true;
                break;
            case Op::PushFailHandler:
            case Op::PushRecoverHandler:
                ir.uses_handlers = true;
                break;
            case Op::Yield:
            case Op::ControlBreak:
            case Op::ControlContinue:
                ir.fast_frame_blocked = true;
                break;
            /* These resolve a base name through the live scope chain. */
            case Op::GetFieldOrEnum:
            case Op::Import:
                ir.uses_names = true;
                if (scope_depth > 0)
                    ir.uses_block_scope_names = true;
                break;
            /* These define or capture symbols in the current block scope. */
            case Op::BindFunc:
            case Op::ExportName:
            case Op::DeclareStruct:
            case Op::DeclareEnum:
            case Op::DeclareProtocol:
            case Op::DeclareImpl:
                ir.uses_names = true;
                if (scope_depth > 0)
                    ir.uses_block_scope_names = true;
                break;
            case Op::DefineSlot:
            case Op::LoadSlot:
            case Op::StoreSlot:
            case Op::CompoundSlot:
            case Op::IncDecSlot:
            case Op::ClearSlot:
                ir.uses_slots = true;
                break;
            default:
                break;
        }
        Instr ins;
        ins.op = static_cast<uint8_t>(op);
        ins.flags = flags;
        ins.a = a;
        ins.b = b;
        ir.code.push_back(ins);
        ir.locs.push_back(loc);
        return ir.code.size() - 1;
    }

    size_t emit_jump(Op op, SourceLoc loc) {
        return emit(op, 0, 0, 0, loc);
    }

    size_t compile_condition(ast *condition, bool jump_if_true,
                             SourceLoc loc) {
        if (value_t *folded = fold_node(condition)) {
            const bool truth = truthy(folded);
            freeval(folded);
            value_t *constant = newboolval(truth);
            uint32_t index = add_value(constant);
            freeval(constant);
            emit(Op::LoadConst, 0, 0, index, loc);
            return emit_jump(jump_if_true ? Op::JumpIfTrue
                                          : Op::JumpIfFalse,
                             loc);
        }
        if (condition && condition->nodetype >= '1' &&
            condition->nodetype <= '6') {
            compile(condition->l);
            if (!ok) return static_cast<size_t>(-1);
            compile(condition->r);
            if (!ok) return static_cast<size_t>(-1);
            uint8_t flags = static_cast<uint8_t>(
                condition->nodetype - '0');
            if (jump_if_true)
                flags |= 0x80;
            return emit(Op::CmpJump, flags, 0, 0, loc);
        }
        compile(condition);
        if (!ok) return static_cast<size_t>(-1);
        return emit_jump(jump_if_true ? Op::JumpIfTrue
                                      : Op::JumpIfFalse,
                         loc);
    }

    void patch(size_t at, size_t target) {
        if (at < ir.code.size())
            ir.code[at].b = static_cast<uint32_t>(target);
    }

    uint32_t add_value(value_t *value) {
        Constant c;
        c.kind = ConstantKind::Value;
        if (value)
            c.value = own_value(dupval(value));
        ir.consts.push_back(std::move(c));
        return static_cast<uint32_t>(ir.consts.size() - 1);
    }

    uint32_t add_builtin_value(int functype) {
        struct value_t *value = newbuiltinval(functype);
        uint32_t index = add_value(value);
        freeval(value);
        return index;
    }

    uint32_t add_name(const std::string &name) {
        Constant c;
        c.kind = ConstantKind::Name;
        c.name = name;
        ir.consts.push_back(std::move(c));
        return static_cast<uint32_t>(ir.consts.size() - 1);
    }


    /* Best-effort static type for a `let` initializer.  Only used to decide
     * whether a method receiver is an `&self` call; unknown expressions stay
     * untyped. */
    static ast *new_symref_for_type(const std::string &name) {
        struct symref *node =
            (struct symref *)ast_node_alloc(sizeof(struct symref));
        node->nodetype = 'N';
        node->line = 0;
        node->column = 0;
        node->name = const_cast<char *>(name.c_str());
        node->static_result = {};
        return (ast *)node;
    }

    static struct type_constraint *clone_constraint(
        const struct type_constraint *source) {
        struct type_constraint *copy = new_type_constraint(source->kind);
        *copy = copy_type_constraint(source);
        return copy;
    }

    static const struct type_constraint *resolved_call_return_type(
        const struct ufncall *call) {
        if (!call || !call->scalar_direct_code)
            return nullptr;
        const function_code *callee = call->scalar_direct_code;
        const struct type_constraint *type =
            callee->ret_type ? callee->ret_type.get()
                             : callee->inferred_ret_type.get();
        if (!type || type->kind == TYPE_ANY ||
            type_constraint_mentions_var(type))
            return nullptr;
        return type;
    }

    static bool constraint_from_type_node(const TypeNode *type,
                                          struct type_constraint &out) {
        if (!type || type->kind == TYPE_ANY || type->kind == TYPE_INVALID)
            return false;
        struct type_constraint *constraint =
            ski::typecheck::type_constraint_from_node(type);
        if (!constraint)
            return false;
        out = *constraint;
        free_type_constraint(constraint);
        return true;
    }

    static bool scalar_constraint_kind(const struct type_constraint &type,
                                       ski::bc::ScalarKind &out) {
        if (type.nullable)
            return false;
        out = ski::bc::scalar_kind_from_constraint(&type);
        return out != ski::bc::ScalarKind::None;
    }

    static bool scalar_binary_constraint(
        int op_node, const struct type_constraint &left,
        const struct type_constraint &right, struct type_constraint &out) {
        ski::bc::ScalarKind lhs = ski::bc::ScalarKind::None;
        ski::bc::ScalarKind rhs = ski::bc::ScalarKind::None;
        if (!scalar_constraint_kind(left, lhs) ||
            !scalar_constraint_kind(right, rhs))
            return false;
        using K = ski::bc::ScalarKind;
        auto is_integer = [](K k) {
            return k == K::Int || k == K::Byte;
        };
        auto is_numeric = [](K k) {
            return k == K::Int || k == K::Float || k == K::Byte;
        };
        K result = K::None;
        const char op = static_cast<char>(op_node);
        if (op == '&' || op == '|' || op == '^' || op == '%' ||
            op == 's' || op == 'r' || op == 'z') {
            if (!is_integer(lhs) || !is_integer(rhs))
                return false;
            result = (lhs == K::Byte && rhs == K::Byte) ? K::Byte : K::Int;
        } else if (op == '+' || op == '-' || op == '*' || op == '/') {
            if (!is_numeric(lhs) || !is_numeric(rhs))
                return false;
            if (lhs == K::Float || rhs == K::Float)
                result = K::Float;
            else if (lhs == K::Byte && rhs == K::Byte)
                result = K::Byte;
            else
                result = K::Int;
        } else {
            return false;
        }
        out = type_constraint();
        out.kind = result == K::Int ? TYPE_INT
                   : result == K::Float ? TYPE_FLOAT
                   : result == K::Byte ? TYPE_BYTE
                   : TYPE_ANY;
        return out.kind != TYPE_ANY;
    }

    static bool merge_constraint(struct type_constraint &acc,
                                 const struct type_constraint &next) {
        if (type_equal(type_from_constraint(&acc),
                       type_from_constraint(&next)))
            return true;
        struct type_constraint *merged =
            ski::typecheck::type_make_union(
                clone_constraint(&acc), clone_constraint(&next));
        if (!merged)
            return false;
        acc = *merged;
        free_type_constraint(merged);
        return true;
    }

    static const ast_type_fact *stored_type_fact(const ast *node) {
        if (!node)
            return nullptr;
        switch (node->nodetype) {
            case 'N':
                return &((const struct symref *)node)->static_result;
            case 'C':
            case '+':
            case '-':
            case '*':
            case '/':
            case '%':
            case '&':
            case '|':
            case '^':
            case 's':
            case 'r':
            case NODE_BINARY_USHR:
            case '1':
            case '2':
            case '3':
            case '4':
            case '5':
            case '6':
                return &((const struct ufncall *)node)->static_result;
            case 'G':
                return &((const struct index_node *)node)->static_result;
            default:
                return nullptr;
        }
    }

    static const TypeNode *recorded_type_fact(const ast *node) {
        const ast_type_fact *fact = stored_type_fact(node);
        /* Only closed exact (Proven) facts may influence compiler control
         * decisions such as receiver writeback/method resolution.  Hint
         * facts are recorded for guarded consumers but never treated as
         * static guarantees here. */
        if (!fact || !fact->type ||
            fact->confidence != AST_TYPE_FACT_PROVEN)
            return nullptr;
        return static_cast<const TypeNode *>(fact->type);
    }

    static bool recorded_type_constraint(const ast *node,
                                         struct type_constraint &out) {
        const TypeNode *fact = recorded_type_fact(node);
        if (!fact || type_node_mentions_var(fact))
            return false;
        return constraint_from_type_node(fact, out);
    }

    bool infer_decl_type(ast *value, struct type_constraint &out) {
        if (!value)
            return false;
        if (recorded_type_constraint(value, out))
            return true;
        if (value->nodetype == 'N' || value->nodetype == NODE_CAST ||
            value->nodetype == 'G' || value->nodetype == 'j' ||
            value->nodetype == NODE_REF_TARGET) {
            if (constraint_from_type_node(receiver_type(value), out))
                return true;
        }
        if (value->nodetype == 'V') {
            const struct value_t *literal = ((struct val *)value)->val;
            if (!literal)
                return false;
            out = type_constraint();
            switch (literal->type) {
                case T_int: out.kind = TYPE_INT; return true;
                case T_float: out.kind = TYPE_FLOAT; return true;
                case T_bool: out.kind = TYPE_BOOL; return true;
                case T_string: out.kind = TYPE_STRING; return true;
                case T_char: out.kind = TYPE_CHAR; return true;
                case T_byte: out.kind = TYPE_BYTE; return true;
                case T_bytes: out.kind = TYPE_BYTES; return true;
                case T_null: out.kind = TYPE_NULL; return true;
                default: return false;
            }
        }
        if (value->nodetype == 'l') {
            struct list_node *item = (struct list_node *)value;
            struct type_constraint element{};
            if (!item || !item->value) {
                element = type_constraint();
                element.kind = TYPE_ANY;
            } else {
                if (!infer_decl_type(item->value, element))
                    return false;
                for (item = (struct list_node *)item->next; item;
                     item = (struct list_node *)item->next) {
                    if (!item->value)
                        continue;
                    struct type_constraint next{};
                    if (!infer_decl_type(item->value, next) ||
                        !merge_constraint(element, next))
                        return false;
                }
            }
            struct type_constraint *combined =
                ski::typecheck::type_apply_generic(
                    new_type_constraint(TYPE_LIST),
                    clone_constraint(&element),
                    nullptr);
            if (!combined)
                return false;
            out = *combined;
            free_type_constraint(combined);
            return true;
        }
        if (value->nodetype == 'd') {
            struct dict_node *entry = (struct dict_node *)value;
            struct type_constraint key{};
            struct type_constraint element{};
            if (!entry || !entry->key || !entry->value) {
                key = type_constraint();
                key.kind = TYPE_ANY;
                element = type_constraint();
                element.kind = TYPE_ANY;
            } else {
                if (!infer_decl_type(entry->key, key) ||
                    !infer_decl_type(entry->value, element))
                    return false;
                for (entry = (struct dict_node *)entry->next; entry;
                     entry = (struct dict_node *)entry->next) {
                    if (!entry->key || !entry->value)
                        continue;
                    struct type_constraint next_key{};
                    struct type_constraint next_value{};
                    if (!infer_decl_type(entry->key, next_key) ||
                        !infer_decl_type(entry->value, next_value) ||
                        !merge_constraint(key, next_key) ||
                        !merge_constraint(element, next_value))
                        return false;
                }
            }
            struct type_constraint *combined =
                ski::typecheck::type_apply_generic(
                    new_type_constraint(TYPE_DICT),
                    clone_constraint(&key),
                    clone_constraint(&element));
            if (!combined)
                return false;
            out = *combined;
            free_type_constraint(combined);
            return true;
        }
        if (value->nodetype == NODE_TUPLE) {
            std::vector<struct type_constraint *> args;
            for (struct list_node *item = (struct list_node *)value; item;
                 item = (struct list_node *)item->next) {
                if (!item->value)
                    continue;
                struct type_constraint element{};
                if (!infer_decl_type(item->value, element)) {
                    for (struct type_constraint *arg : args)
                        free_type_constraint(arg);
                    return false;
                }
                args.push_back(clone_constraint(&element));
            }
            struct type_constraint *combined = NULL;
            if (args.size() == 2) {
                combined = ski::typecheck::type_apply_generic(
                    new_type_constraint(TYPE_PAIR), args[0], args[1]);
            } else {
                combined = ski::typecheck::type_apply_generic_list(
                    new_type_constraint(TYPE_TUPLE), args);
            }
            if (!combined)
                return false;
            out = *combined;
            free_type_constraint(combined);
            return true;
        }
        if (value->nodetype == 'M' || value->nodetype == '~' ||
            value->nodetype == '!') {
            if (value->nodetype == '!') {
                out = type_constraint();
                out.kind = TYPE_BOOL;
                return true;
            }
            struct type_constraint operand{};
            if (!infer_decl_type(value->l, operand))
                return false;
            ski::bc::ScalarKind kind = ski::bc::ScalarKind::None;
            if (!scalar_constraint_kind(operand, kind))
                return false;
            if (value->nodetype == '~' &&
                kind != ski::bc::ScalarKind::Int &&
                kind != ski::bc::ScalarKind::Byte)
                return false;
            if (value->nodetype == 'M' &&
                kind != ski::bc::ScalarKind::Int &&
                kind != ski::bc::ScalarKind::Float &&
                kind != ski::bc::ScalarKind::Byte)
                return false;
            out = type_constraint();
            out.kind = operand.kind;
            return true;
        }
        if ((value->nodetype >= '1' && value->nodetype <= '6') ||
            value->nodetype == 'A' || value->nodetype == 'Q' ||
            value->nodetype == 'k') {
            out = type_constraint();
            out.kind = TYPE_BOOL;
            return true;
        }
        if (value->nodetype == '+' || value->nodetype == '-' ||
            value->nodetype == '*' || value->nodetype == '/' ||
            value->nodetype == '%' || value->nodetype == '&' ||
            value->nodetype == '|' || value->nodetype == '^' ||
            value->nodetype == 's' || value->nodetype == 'r' ||
            value->nodetype == NODE_BINARY_USHR) {
            struct type_constraint left{};
            struct type_constraint right{};
            if (!value->r || !infer_decl_type(value->l, left) ||
                !infer_decl_type(value->r, right))
                return false;
            if (value->nodetype == '+') {
                const TypeNode *left_node =
                    type_from_constraint(&left);
                const TypeNode *right_node =
                    type_from_constraint(&right);
                if (left_node && right_node &&
                    left_node->kind == TYPE_STRING &&
                    right_node->kind == TYPE_STRING) {
                    out = type_constraint();
                    out.kind = TYPE_STRING;
                    return true;
                }
                if (left_node && right_node &&
                    left_node->kind == TYPE_LIST &&
                    right_node->kind == TYPE_LIST) {
                    const TypeNode *left_elem = type_element(left_node, 0);
                    const TypeNode *right_elem = type_element(right_node, 0);
                    struct type_constraint elem_left{};
                    struct type_constraint elem_right{};
                    if (left_elem &&
                        right_elem &&
                        constraint_from_type_node(left_elem, elem_left) &&
                        constraint_from_type_node(right_elem, elem_right) &&
                        merge_constraint(elem_left, elem_right)) {
                        struct type_constraint *combined =
                            ski::typecheck::type_apply_generic(
                                new_type_constraint(TYPE_LIST),
                                clone_constraint(&elem_left), nullptr);
                        if (!combined)
                            return false;
                        out = *combined;
                        free_type_constraint(combined);
                        return true;
                    }
                }
            }
            char op = value->nodetype == NODE_BINARY_USHR
                          ? 'z'
                          : static_cast<char>(value->nodetype);
            return scalar_binary_constraint(op, left, right, out);
        }
        if (value->nodetype == 'T') {
            struct flow *flow = (struct flow *)value;
            struct type_constraint then_type{};
            struct type_constraint else_type{};
            if (!flow->tl || !flow->el ||
                !infer_decl_type(flow->tl, then_type) ||
                !infer_decl_type(flow->el, else_type))
                return false;
            if (!type_equal(type_from_constraint(&then_type),
                            type_from_constraint(&else_type)))
                return false;
            out = then_type;
            return true;
        }
        if (value->nodetype == 'y') {
            struct struct_lit_node *lit = (struct struct_lit_node *)value;
            if (!lit->name || lit->qualified)
                return false;
            /* Enum variants are also struct literals but their name is
             * Enum.Variant, not a type. */
            struct_def *def =
                structtype_find_struct_by_name(NULL, lit->name, NULL);
            if (!def)
                return false;
            /* Intern the name: the AST may be freed after compilation while
             * the slot/decl descriptor keeps the type. */
            struct type_constraint *named =
                new_named_type_constraint(def->name.c_str(),
                                          def->source.c_str());
            out = type_constraint();
            out.kind = lit->is_ref ? TYPE_REF : TYPE_NAMED;
            out.name = named->name;
            out.source = named->source;
            free_type_constraint(named);
            return true;
        }
        if (value->nodetype != 'C')
            return false;
        struct ufncall *call = (struct ufncall *)value;
        if (const struct type_constraint *ret =
                resolved_call_return_type(call)) {
            out = *ret;
            return true;
        }
        if (call->callee && call->callee->nodetype == 'V') {
            const struct value_t *callee =
                ((const struct val *)call->callee)->val;
            if (callee && callee->type == T_builtin) {
                const int builtin = ((const struct builtin_value_t *)callee)
                                        ->functype;
                enum type_constraint_kind kind = TYPE_INVALID;
                switch (builtin) {
                    case B_int: kind = TYPE_INT; break;
                    case B_float: kind = TYPE_FLOAT; break;
                    case B_str: kind = TYPE_STRING; break;
                    case B_bool: kind = TYPE_BOOL; break;
                    case B_char: kind = TYPE_CHAR; break;
                    case B_byte: kind = TYPE_BYTE; break;
                    default: break;
                }
                if (kind != TYPE_INVALID) {
                    out = type_constraint();
                    out.kind = kind;
                    return true;
                }
            }
        }
        std::string path;
        if (!ski::ast_analysis::ast_name_path(call->callee, path))
            return false;
        if ((path == "ref" || path == "weak") && call->args &&
            call->args->nodetype == 'L' && !call->args->r &&
            call->args->l) {
            struct type_constraint inner{};
            if (!infer_decl_type(call->args->l, inner))
                return false;
            if (path == "ref") {
                if (inner.kind == TYPE_REF)
                    return false;
                out = inner;
                out.kind = TYPE_REF;
            } else {
                if (inner.kind == TYPE_WEAK)
                    return false;
                out = inner;
                out.kind = TYPE_WEAK;
            }
            return true;
        }
        static const char kNewSuffix[] = ".new";
        constexpr std::size_t suffix_len = sizeof(kNewSuffix) - 1;
        if (path.size() <= suffix_len ||
            path.compare(path.size() - suffix_len, suffix_len,
                         kNewSuffix) != 0)
            return false;
        std::string type_path = path.substr(0, path.size() - suffix_len);
        const std::size_t dot = type_path.rfind('.');
        const std::string simple =
            dot == std::string::npos ? type_path
                                    : type_path.substr(dot + 1);
        struct_def *def =
            structtype_find_struct_by_name(NULL, simple.c_str(), NULL);
        if (!def)
            return false;
        struct type_constraint *named =
            new_named_type_constraint(def->name.c_str(),
                                      def->source.c_str());
        out = type_constraint();
        out.kind = TYPE_NAMED;
        out.name = named->name;
        out.source = named->source;
        free_type_constraint(named);
        return true;
    }

    static bool infer_type_is_runtime_safe(ast *value) {
        /* Struct/ref literals and constructors were already installed as
         * runtime slot types before the static-hint maps existed.  Scalars,
         * container literals and ordinary call return types stay hints so
         * runtime type checks do not change. */
        if (!value)
            return false;
        if (value->nodetype == 'y')
            return true;
        if (value->nodetype != 'C')
            return false;
        const struct ufncall *call = (const struct ufncall *)value;
        std::string path;
        if (!ski::ast_analysis::ast_name_path(call->callee, path))
            return false;
        if (path == "ref" || path == "weak")
            return true;
        static const char kNewSuffix[] = ".new";
        constexpr std::size_t suffix_len = sizeof(kNewSuffix) - 1;
        return path.size() > suffix_len &&
               path.compare(path.size() - suffix_len, suffix_len,
                            kNewSuffix) == 0;
    }

    uint32_t add_decl(struct symdef *decl) {
        ski::bc::DeclDesc desc;
        desc.name = decl && decl->name ? decl->name : "";
        struct type_constraint inferred{};
        bool inferred_ok =
            decl && !decl->type && decl->name &&
            infer_decl_type(decl->v, inferred);
        bool runtime_safe =
            inferred_ok && infer_type_is_runtime_safe(decl->v);
        if (inferred_ok && !runtime_safe)
            decl_static_types[decl->name] = inferred;
        desc.type = decl && decl->type
                        ? copy_type_constraint(decl->type)
                        : (runtime_safe
                               ? copy_type_constraint(&inferred)
                               : any_type_constraint());
        desc.exported = decl && decl->exported != 0;
        desc.is_const = decl && decl->is_const != 0;
        ir.decls.push_back(std::move(desc));
        return static_cast<uint32_t>(ir.decls.size() - 1);
    }

    uint32_t add_type(const struct type_constraint *type) {
        Constant c;
        c.kind = ConstantKind::Type;
        c.type_storage =
            std::make_shared<type_constraint>(
                type ? *type : any_type_constraint());
        c.type = c.type_storage.get();
        ir.consts.push_back(std::move(c));
        return static_cast<uint32_t>(ir.consts.size() - 1);
    }

    uint32_t add_iter(const char *key_name, const char *value_name,
                      uint32_t key_slot, uint32_t value_slot) {
        ski::bc::IterDesc desc;
        desc.key_name = key_name ? key_name : "";
        desc.value_name = value_name ? value_name : "";
        desc.two_vars = value_name != NULL;
        desc.key_slot = key_slot;
        desc.value_slot = value_slot;
        ir.iters.push_back(std::move(desc));
        return static_cast<uint32_t>(ir.iters.size() - 1);
    }

    uint32_t add_index(const char *base_name,
                       const std::vector<bool> &fields,
                       ski::bc::IndexBaseKind base_kind,
                       uint32_t base_index,
                       const std::vector<bool> &slices = {}) {
        ski::bc::IndexDesc desc;
        desc.base_name = base_name ? base_name : "";
        desc.fields = fields;
        desc.slices = slices;
        desc.base_kind = base_kind;
        desc.base_index = base_index;
        ir.index_ops.push_back(std::move(desc));
        return static_cast<uint32_t>(ir.index_ops.size() - 1);
    }

    ski::bc::IndexBaseKind classify_index_base(const char *base_name,
                                                 uint32_t &index) {
        using ski::bc::IndexBaseKind;
        IndexBaseKind kind = IndexBaseKind::Name;
        index = UINT32_MAX;
        int slot = slot_fast_path ? find_slot(base_name) : -1;
        if (slot >= 0) {
            kind = IndexBaseKind::Slot;
            index = static_cast<uint32_t>(slot);
            ir.uses_slots = true;
        } else {
            slot = param_fast_path ? param_index(base_name) : -1;
            if (slot >= 0) {
                kind = IndexBaseKind::Param;
                index = static_cast<uint32_t>(slot);
                ir.uses_params = true;
            } else {
                int upvalue = upvalue_index(base_name);
                if (upvalue >= 0) {
                    kind = IndexBaseKind::Upvalue;
                    index = static_cast<uint32_t>(upvalue);
                } else {
                    int global = global_index(base_name);
                    if (global >= 0) {
                        kind = IndexBaseKind::Global;
                        index = static_cast<uint32_t>(global);
                    }
                }
            }
        }
        if (kind == ski::bc::IndexBaseKind::Name) {
            ir.uses_names = true;
            if (scope_depth > 0)
                ir.uses_block_scope_names = true;
        }
        return kind;
    }

    uint32_t add_index_for_base(const char *base_name,
                                const std::vector<bool> &fields,
                                const std::vector<bool> &slices = {}) {
        uint32_t index = UINT32_MAX;
        ski::bc::IndexBaseKind kind =
            classify_index_base(base_name, index);
        return add_index(base_name, fields, kind, index, slices);
    }

    uint32_t add_index_read_cache() {
        ir.index_read_ic.emplace_back();
        return static_cast<uint32_t>(ir.index_read_ic.size() - 1);
    }

    void fill_generic_meta(struct generic_param *params,
                           std::vector<std::string> &names,
                           std::vector<std::string> &defaults,
                           std::vector<std::string> &constraints) {
        for (struct generic_param *param = params; param;
             param = param->next) {
            if (!param->name || !*param->name)
                continue;
            names.push_back(param->name);
            defaults.push_back(
                param->default_type
                    ? type_constraint_name(param->default_type)
                    : std::string());
            constraints.push_back(
                generic_constraint_text(param->constraint));
        }
    }

    uint32_t add_struct_decl(struct struct_node *node) {
        ski::bc::StructDeclMeta meta;
        meta.source = node->source ? node->source : "";
        meta.module = node->module ? node->module : "";
        meta.name = node->name ? node->name : "";
        meta.exported = node->exported != 0;
        fill_generic_meta(node->generic_params, meta.generic_params,
                          meta.generic_defaults, meta.generic_constraints);
        std::vector<std::string> forbidden;
        forbidden.push_back("self");
        for (struct struct_member *member = node->members; member;
             member = member->next) {
            if (member->nodetype == 'f' && member->name)
                forbidden.push_back(member->name);
        }
        for (struct struct_member *member = node->members; member;
             member = member->next) {
            if (member->nodetype == 'f') {
                ski::bc::DeclFieldMeta field;
                field.name = member->name ? member->name : "";
                field.type = member->type
                                 ? copy_type_constraint(member->type)
                                 : any_type_constraint();
                field.type_omitted = member->type_omitted;
                field.implicit_default = member->implicit_default;
                if (member->default_value) {
                    if (!check_field_default(member->default_value,
                                             member->name, forbidden))
                        return 0;
                    field.default_code = add_field_default(
                        member->default_value, node->name, member->name);
                    if (member->default_cache_id != 0 &&
                        field.default_code)
                        g_decl_field_default_cache[member->default_cache_id] =
                            field.default_code;
                    member->default_value = NULL;
                } else if (member->default_cache_id != 0) {
                    auto cached = g_decl_field_default_cache.find(
                        member->default_cache_id);
                    if (cached != g_decl_field_default_cache.end())
                        field.default_code = cached->second;
                }
                meta.fields.push_back(std::move(field));
            } else if (member->nodetype == 'm') {
                yyerror("methods must be declared in impl");
                ok = false;
                return 0;
            }
        }
        ir.struct_decls.push_back(std::move(meta));
        return static_cast<uint32_t>(ir.struct_decls.size() - 1);
    }

    uint32_t add_enum_decl(struct enum_node *node) {
        ski::bc::EnumDeclMeta meta;
        meta.source = node->source ? node->source : "";
        meta.module = node->module ? node->module : "";
        meta.name = node->name ? node->name : "";
        meta.exported = node->exported != 0;
        fill_generic_meta(node->generic_params, meta.generic_params,
                          meta.generic_defaults, meta.generic_constraints);
        std::vector<std::string> forbidden;
        forbidden.push_back("self");
        for (struct enum_variant *variant = node->variants; variant;
             variant = variant->next) {
            for (struct struct_member *member = variant->fields; member;
                 member = member->next) {
                if (member->nodetype == 'f' && member->name)
                    forbidden.push_back(member->name);
            }
        }
        for (struct enum_variant *variant = node->variants; variant;
             variant = variant->next) {
            ski::bc::EnumVariantMeta variant_meta;
            variant_meta.name = variant->name ? variant->name : "";
            for (struct struct_member *member = variant->fields; member;
                 member = member->next) {
                if (member->nodetype != 'f')
                    continue;
                ski::bc::DeclFieldMeta field;
                field.name = member->name ? member->name : "";
                field.type = member->type
                                 ? copy_type_constraint(member->type)
                                 : any_type_constraint();
                field.type_omitted = member->type_omitted;
                field.implicit_default = member->implicit_default;
                if (member->default_value) {
                    if (!check_field_default(member->default_value,
                                             member->name, forbidden))
                        return 0;
                    field.default_code = add_field_default(
                        member->default_value, node->name, member->name);
                    if (member->default_cache_id != 0 &&
                        field.default_code)
                        g_decl_field_default_cache[member->default_cache_id] =
                            field.default_code;
                    member->default_value = NULL;
                } else if (member->default_cache_id != 0) {
                    auto cached = g_decl_field_default_cache.find(
                        member->default_cache_id);
                    if (cached != g_decl_field_default_cache.end())
                        field.default_code = cached->second;
                }
                variant_meta.fields.push_back(std::move(field));
            }
            meta.variants.push_back(std::move(variant_meta));
        }
        ir.enum_decls.push_back(std::move(meta));
        return static_cast<uint32_t>(ir.enum_decls.size() - 1);
    }

    uint32_t add_package(struct package_node *node) {
        Compiler child(ir.package);
        child.ir.name = node->name
                               ? std::string("package ") + node->name
                               : std::string("package");
        child.compile(node->body);
        if (!child.ok) {
            fail(child.error.empty() ? "cannot compile package body"
                                     : child.error.c_str());
            return 0;
        }
        if (!finalize_ir(child.ir, child.error)) {
            fail(child.error.c_str());
            return 0;
        }
        ski::bc::PackageDesc desc;
        desc.name = node->name ? node->name : "";
        desc.body =
            std::make_shared<const BytecodeIr>(std::move(child.ir));
        ir.packages.push_back(std::move(desc));
        return static_cast<uint32_t>(ir.packages.size() - 1);
    }

    uint32_t add_protocol_decl(struct protocol_node *node) {
        ski::bc::ProtocolDeclMeta meta;
        meta.source = node->source ? node->source : "";
        meta.module = node->module ? node->module : "";
        meta.name = node->name ? node->name : "";
        meta.exported = node->exported != 0;
        for (struct generic_param *param = node->generic_params; param;
             param = param->next) {
            if (param->name && *param->name)
                meta.generic_params.push_back(param->name);
            meta.generic_constraints.push_back(
                generic_constraint_text(param->constraint));
        }
        for (struct protocol_method *method = node->methods; method;
             method = method->next) {
            ski::bc::ProtocolMethodMeta method_meta;
            method_meta.name = method->name ? method->name : "";
            struct symlist *params =
                method->func
                    ? ((struct funcdef *)method->func)->sl
                    : method->params;
            for (struct symlist *param = params; param;
                 param = param->next) {
                ski::bc::ProtocolParamMeta param_meta;
                param_meta.name =
                    param->sym && param->sym->name ? param->sym->name : "";
                param_meta.type =
                    param->type ? copy_type_constraint(param->type)
                                : any_type_constraint();
                param_meta.variadic = param->variadic;
                param_meta.has_default = param->has_default;
                param_meta.inout_receiver = param->inout_receiver;
                method_meta.params.push_back(std::move(param_meta));
            }
            struct funcdef *default_func =
                method->func ? (struct funcdef *)method->func : NULL;
            struct type_constraint *declared_return =
                default_func && default_func->ret_type
                    ? default_func->ret_type
                    : method->ret_type;
            if (declared_return)
                method_meta.return_type =
                    std::make_shared<type_constraint>(*declared_return);
            if (method->has_default) {
                uint32_t function =
                    add_function((struct funcdef *)method->func);
                if (!ok)
                    return 0;
                method_meta.code = ir.consts[function].function;
            }
            meta.methods.push_back(std::move(method_meta));
        }
        ir.protocol_decls.push_back(std::move(meta));
        return static_cast<uint32_t>(ir.protocol_decls.size() - 1);
    }

    uint32_t add_impl_decl(struct impl_node *node) {
        ski::bc::ImplDeclMeta meta;
        meta.source = node->source ? node->source : "";
        meta.type_name = node->type_name ? node->type_name : "";
        for (struct struct_member *member = node->methods; member;
             member = member->next) {
            if (member->nodetype != 'm')
                continue;
            ski::bc::DeclMethodMeta method;
            method.name = member->name ? member->name : "";
            uint32_t function =
                add_function((struct funcdef *)member->func);
            if (!ok) return 0;
            method.code = ir.consts[function].function;
            meta.methods.push_back(std::move(method));
        }
        ir.impl_decls.push_back(std::move(meta));
        return static_cast<uint32_t>(ir.impl_decls.size() - 1);
    }

    bool check_field_default(
        struct ast *expr, const char *field,
        const std::vector<std::string> &forbidden) {
        if (!expr)
            return true;
        struct function_code code;
        code.sl = NULL;
        code.nparams = 0;
        code.required_params = 0;
        code.name = std::string("<default ") + (field ? field : "?") + ">";
        code.package = ir.package;
        std::string error;
        if (!ski_check_default_references(&code, expr, forbidden,
                                            ir.package, error)) {
            std::string message = "field ";
            message += field ? field : "?";
            message += " default: ";
            message += error;
            fail(message.c_str());
            diag_set_location(expr->line, expr->column);
            yyerror("%s", message.c_str());
            return false;
        }
        return true;
    }

    std::shared_ptr<function_code> add_field_default(
        struct ast *expr, const char *owner, const char *field) {        if (!expr)
            return NULL;
        std::shared_ptr<function_code> code(
            new function_code(), free_function_code);
        code->sl = NULL;
        code->nparams = 0;
        code->required_params = 0;
        code->name = std::string("<default ") +
                     (owner ? owner : "?") + "." +
                     (field ? field : "?") + ">";
        code->is_method = false;
        code->variadic = false;
        code->is_generator = false;
        code->def_line = expr->line;
        code->def_column = expr->column;
        code->package = ir.package;
        set_function_body_ast(code.get(), newret(expr));
        return code;
    }

    uint32_t add_function(struct funcdef *node) {
        std::shared_ptr<function_code> code = get_function_code(node);
        if (code) {
            code->scalar_signature_cache.reset();
            code->package = ir.package;
            if (inside_function || !slot_scopes.empty()) {
                /* Slot layouts can change between an early compile and the
                 * checked recompile (hidden call slots come and go), so
                 * nested functions must rebuild their capture layout from
                 * the current parent slots. */
                code->identity_cache.reset();
                code->scalar_signature_cache.reset();
                code->upvalues.clear();
                code->upvalue_slots.clear();
                code->upvalue_types.clear();
                std::unordered_set<std::string> seen;
                auto add = [&](const std::string &name, uint32_t slot) {
                    if (name.empty() || !seen.insert(name).second)
                        return;
                    code->upvalues.push_back(name);
                    code->upvalue_slots.push_back(slot);
                    const TypeNode *type = receiver_type(
                        new_symref_for_type(name));
                    if (!type) {
                        code->upvalue_types.push_back(any_type_constraint());
                    } else {
                        struct type_constraint *constraint =
                            type_constraint_from_node(type);
                        code->upvalue_types.push_back(*constraint);
                        free_type_constraint(constraint);
                    }
                };
                /* Innermost slot scopes first: a shadowed name must capture
                 * the live slot, not an older same-named one. */
                for (size_t depth = slot_scopes.size(); depth > 0; --depth) {
                    const SlotScope &scope = slot_scopes[depth - 1];
                    std::vector<std::pair<std::string, int>> names(
                        scope.names.begin(), scope.names.end());
                    std::sort(names.begin(), names.end(),
                              [](const std::pair<std::string, int> &left,
                                 const std::pair<std::string, int> &right) {
                                  return left.first < right.first;
                              });
                    for (const auto &entry : names)
                        add(entry.first,
                            static_cast<uint32_t>(entry.second));
                }
                for (const std::string &name : param_names)
                    add(name, UINT32_MAX);
                for (const std::string &name : upvalue_names)
                    add(name, UINT32_MAX);
                std::vector<std::string> locals(declared_names.begin(),
                                                declared_names.end());
                std::sort(locals.begin(), locals.end());
                for (const std::string &name : locals)
                    add(name, UINT32_MAX);
            }
        }
        if (node)
            node->moved = 1;
        Constant c;
        c.kind = ConstantKind::Function;
        c.function = std::move(code);
        ir.consts.push_back(std::move(c));
        return static_cast<uint32_t>(ir.consts.size() - 1);
    }

    uint32_t add_call_desc(
        std::vector<bool> spread,
        std::vector<std::shared_ptr<const struct type_constraint>>
            type_args = {},
        std::string method_name = {},
        bool method_write_back = false,
        std::uint64_t static_args = 0) {
        ski::bc::CallDesc desc;
        desc.spread = std::move(spread);
        desc.type_args = std::move(type_args);
        desc.method_name = std::move(method_name);
        desc.method_write_back = method_write_back;
        desc.static_args = static_args;
        ir.call_descs.push_back(std::move(desc));
        return static_cast<uint32_t>(ir.call_descs.size() - 1);
    }

    std::vector<std::shared_ptr<const struct type_constraint>>
    collect_type_args(struct generic_type_arg *type_args) {
        std::vector<std::shared_ptr<const struct type_constraint>> out;
        for (struct generic_type_arg *arg = type_args; arg;
             arg = arg->next) {
            out.push_back(std::make_shared<const struct type_constraint>(
                arg->type ? *arg->type : any_type_constraint()));
        }
        return out;
    }

    uint32_t add_construct(const char *source, const char *name,
                           const char *variant,
                           std::vector<std::string> fields,
                           std::vector<bool> spread,
                           bool is_ref = false,
                           struct generic_type_arg *type_args = nullptr) {
        ski::bc::ConstructDesc desc;
        desc.source = source ? source : "";
        desc.name = name ? name : "";
        desc.variant = variant ? variant : "";
        desc.is_ref = is_ref;
        desc.fields = std::move(fields);
        desc.spread = std::move(spread);
        for (struct generic_type_arg *arg = type_args; arg;
             arg = arg->next) {
            desc.type_args.push_back(
                std::make_shared<const struct type_constraint>(
                    arg->type ? *arg->type : any_type_constraint()));
        }
        ir.constructs.push_back(std::move(desc));
        return static_cast<uint32_t>(ir.constructs.size() - 1);
    }

    uint32_t add_field_or_enum(const char *source, const char *base,
                               const char *field) {
        ski::bc::FieldOrEnumDesc desc;
        desc.source = source ? source : "";
        desc.base = base ? base : "";
        desc.field = field ? field : "";
        ir.field_or_enum.push_back(std::move(desc));
        return static_cast<uint32_t>(ir.field_or_enum.size() - 1);
    }

    std::vector<ski::bc::DeferCapture> collect_defer_captures(
        const struct ast *expression) const {
        std::vector<ski::bc::DeferCapture> captures;
        std::unordered_set<std::string> referenced;
        ski::ast_analysis::collect_referenced_names(expression, referenced);
        std::unordered_set<std::string> seen;
        auto add = [&](const std::string &name,
                       ski::bc::DeferCaptureKind kind, uint32_t index) {
            if (name.empty() || !referenced.contains(name) ||
                !seen.insert(name).second)
                return;
            ski::bc::DeferCapture capture;
            capture.name = name;
            capture.kind = kind;
            capture.index = index;
            captures.push_back(std::move(capture));
        };
        for (size_t depth = slot_scopes.size(); depth > 0; --depth) {
            const SlotScope &scope = slot_scopes[depth - 1];
            std::vector<std::pair<std::string, int>> names(
                scope.names.begin(), scope.names.end());
            std::sort(names.begin(), names.end(),
                      [](const std::pair<std::string, int> &left,
                         const std::pair<std::string, int> &right) {
                          return left.first < right.first;
                      });
            for (const auto &entry : names)
                add(entry.first, ski::bc::DeferCaptureKind::Slot,
                    static_cast<uint32_t>(entry.second));
        }
        for (size_t i = 0; i < param_names.size(); ++i)
            add(param_names[i], ski::bc::DeferCaptureKind::Param,
                static_cast<uint32_t>(i));
        for (size_t i = 0; i < upvalue_names.size(); ++i)
            add(upvalue_names[i], ski::bc::DeferCaptureKind::Upvalue,
                static_cast<uint32_t>(i));
        return captures;
    }

    uint32_t add_expression_ir(
        struct ast *expression, const std::string &suffix,
        const std::vector<ski::bc::DeferCapture> *captures = nullptr,
        bool forbid_control_exit = false) {
        Compiler child(ir.package);
        child.inside_function = captures ? true : inside_function;
        child.handler_body_depth = handler_body_depth;
        child.forbid_control_exit = forbid_control_exit;
        child.ir.name =
            (ir.name.empty() ? std::string("<anonymous>") : ir.name) +
            suffix;
        if (captures) {
            for (const ski::bc::DeferCapture &capture : *captures) {
                child.upvalue_names.push_back(capture.name);
                child.ir.upvalues.push_back(capture.name);
            }
        }
        child.compile(expression);
        if (!child.ok) {
            fail(child.error.empty() ? "cannot compile expression"
                                     : child.error.c_str());
            return 0;
        }
        if (!finalize_ir(child.ir, child.error)) {
            fail(child.error.c_str());
            return 0;
        }
        ir.defer_irs.push_back(
            std::make_shared<const BytecodeIr>(std::move(child.ir)));
        ir.defer_captures.push_back(
            captures ? *captures
                     : std::vector<ski::bc::DeferCapture>());
        return static_cast<uint32_t>(ir.defer_irs.size() - 1);
    }

    uint32_t add_defer_ir(struct ast *expression) {
        std::vector<ski::bc::DeferCapture> captures =
            collect_defer_captures(expression);
        return add_expression_ir(expression, "$defer", &captures, true);
    }

    uint32_t add_import(const struct import_node *node,
                        const std::vector<uint32_t> &selection_slots = {}) {
        ski::bc::ImportDesc desc;
        desc.path = node && node->path ? node->path : "";
        desc.alias = node && node->alias ? node->alias : "";
        desc.base = node && node->base ? node->base : "";
        size_t index = 0;
        for (const struct import_selection *sel =
                 node ? node->selections : NULL;
             sel; sel = sel->next, ++index) {
            ski::bc::ImportSelectionDesc item;
            item.name = sel->name ? sel->name : "";
            item.alias = sel->alias ? sel->alias
                                    : (sel->name ? sel->name : "");
            item.slot = index < selection_slots.size()
                            ? selection_slots[index]
                            : UINT32_MAX;
            desc.selections.push_back(std::move(item));
        }
        ir.imports.push_back(std::move(desc));
        return static_cast<uint32_t>(ir.imports.size() - 1);
    }

    static bool collect_index_chain(ast *target,
                                    std::vector<ast *> &indices,
                                    std::vector<bool> &fields,
                                    ast *&base) {
        if (!target)
            return false;
        if (target->nodetype == 'G' || target->nodetype == 'j') {
            if (!collect_index_chain(target->l, indices, fields, base))
                return false;
            indices.push_back(target->r);
            fields.push_back(target->nodetype == 'j');
            return true;
        }
        base = target;
        return target->nodetype == 'N';
    }

    uint32_t add_label(const char *label) {
        if (!label || !*label)
            return UINT32_MAX;
        return add_name(label);
    }

    uint32_t add_bool(bool value) {
        Constant c;
        c.kind = ConstantKind::Value;
        c.value = std::shared_ptr<value_t>(newboolval(value), value_deleter());
        ir.consts.push_back(std::move(c));
        return static_cast<uint32_t>(ir.consts.size() - 1);
    }

    void fail(const char *message) {
        if (ok)
            error = message ? message : "cannot compile";
        ok = false;
    }

    void compile_runtime_error(const char *message, SourceLoc loc) {
        uint32_t index = add_name(message ? message : "runtime error");
        emit(Op::RuntimeError, 0, 0, index, loc);
    }


    int param_index(const char *name) const {
        if (!name)
            return -1;
        for (size_t i = 0; i < param_names.size(); ++i) {
            if (param_names[i] == name)
                return static_cast<int>(i);
        }
        return -1;
    }

    int upvalue_index(const char *name) const {
        if (!name)
            return -1;
        for (size_t i = 0; i < upvalue_names.size(); ++i) {
            if (upvalue_names[i] == name)
                return static_cast<int>(i);
        }
        return -1;
    }

    int global_index(const char *name) const {
        if (!slot_fast_path || !name)
            return -1;
        int slot = global_symbol_slot(name);
        if (slot < 0 || slot > UINT16_MAX)
            return -1;
        return slot;
    }


    int find_slot(const char *name) const {
        if (!name)
            return -1;
        for (size_t i = slot_scopes.size(); i > 0; --i) {
            auto it = slot_scopes[i - 1].names.find(name);
            if (it != slot_scopes[i - 1].names.end())
                return it->second;
        }
        return -1;
    }

    /* Names resolved by the compiler can use the normal field-access path.
     * Unresolved simple names may be enum types in dot syntax (Enum.Variant),
     * so those use GetFieldOrEnum and decide at runtime. */
    bool name_is_resolved(const char *name) const {
        if (!name)
            return false;
        if (find_slot(name) >= 0)
            return true;
        if (param_index(name) >= 0)
            return true;
        if (upvalue_index(name) >= 0)
            return true;
        if (global_index(name) >= 0)
            return true;
        return lookupsym(name) != NULL;
    }

    /* True when `name` denotes a declared type rather than a value, as in the
     * `Type.Variant` dot syntax.  Such a base is read through GetFieldOrEnum
     * and is not an assignable place. */
    bool unresolved_type_path_root(const std::string &type_path) const {
        const std::size_t dot = type_path.find('.');
        if (dot == std::string::npos || dot == 0)
            return false;
        const std::size_t last_dot = type_path.rfind('.');
        const std::string leaf =
            type_path.substr(last_dot + 1);
        if (leaf.empty() || !name_is_type(leaf.c_str()))
            return false;
        const std::string root = type_path.substr(0, dot);
        if (!name_is_resolved(root.c_str()))
            return true;
        struct symbol *sym = lookupsym(root.c_str());
        if (!sym)
            return true;
        return sym->val && sym->val->type == T_dict &&
               ((const struct dict_value_t *)sym->val)->payload &&
               ((const struct dict_value_t *)sym->val)->payload->is_namespace;
    }

    bool name_is_type(const char *name) const {
        if (!name || !*name)
            return false;
        bool ambiguous = false;
        if (structtype_find_struct_by_name(nullptr, name, &ambiguous))
            return true;
        if (structtype_find_enum_by_name(nullptr, name, &ambiguous))
            return true;
        if (structtype_find_protocol_by_name(nullptr, name, &ambiguous))
            return true;
        return false;
    }

    static bool const_prop_enabled() {
        static const bool enabled = []() {
            const char *disabled = std::getenv("SKI_NO_CONST_PROP");
            return !(disabled && *disabled &&
                     std::strcmp(disabled, "0") != 0);
        }();
        return enabled;
    }

    static bool is_const_scalar(const value_t *value) {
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

    value_t *find_const(const char *name) const {
        if (!name || !const_prop_enabled() || !slot_fast_path)
            return NULL;
        for (size_t i = slot_scopes.size(); i > 0; --i) {
            const SlotScope &scope = slot_scopes[i - 1];
            auto it = scope.names.find(name);
            if (it == scope.names.end())
                continue;
            auto constant = scope.constants.find(name);
            return constant == scope.constants.end()
                       ? NULL
                       : constant->second.get();
        }
        return NULL;
    }

    void remember_const(const char *name, value_t *value) {
        if (!name || !value || !slot_fast_path || slot_scopes.empty() ||
            !is_const_scalar(value)) {
            freeval(value);
            return;
        }
        slot_scopes.back().constants[name] = own_value(value);
    }

    void push_slot_scope() {
        if (slot_fast_path)
            slot_scopes.emplace_back();
    }

    void emit_clear_current_slots(SourceLoc loc) {
        if (!slot_fast_path || slot_scopes.empty())
            return;
        for (int index : slot_scopes.back().declared) {
            emit(Op::ClearSlot, 0, 0,
                 static_cast<uint32_t>(index), loc);
        }
    }

    void pop_slot_scope(bool clear, SourceLoc loc) {
        if (!slot_fast_path || slot_scopes.empty())
            return;
        if (clear)
            emit_clear_current_slots(loc);
        slot_scopes.pop_back();
    }




    void attach_pattern_slots(uint32_t pattern_index,
                              const std::vector<std::string> &names,
                              bool is_const) {
        if (!slot_fast_path || slot_scopes.empty() ||
            pattern_index >= ir.patterns.size())
            return;
        for (const std::string &name : names) {
            uint32_t slot = add_slot(name.c_str(), NULL, is_const);
            slot_scopes.back().names[name] = static_cast<int>(slot);
            slot_scopes.back().declared.push_back(
                static_cast<int>(slot));
            ski::bc::PatternSlotDesc binding;
            binding.name = name;
            binding.slot = slot;
            ir.patterns[pattern_index].binding_slots.push_back(
                std::move(binding));
        }
    }

    uint32_t add_slot(const char *name,
                      const struct type_constraint *type, bool is_const) {
        ski::bc::SlotDesc slot;
        slot.name = name ? name : "";
        slot.type = type ? copy_type_constraint(type)
                         : any_type_constraint();
        slot.is_const = is_const;
        ir.slots.push_back(std::move(slot));
        ski::bc::ScalarSlotInfo scalar_info;
        scalar_info.index = static_cast<uint32_t>(ir.slots.size() - 1);
        scalar_info.kind = ski::bc::scalar_kind_from_constraint(
            &ir.slots.back().type);
        scalar_info.immutable = is_const;
        ir.scalar_plan.slots.push_back(scalar_info);
        ir.uses_slots = true;
        return static_cast<uint32_t>(ir.slots.size() - 1);
    }

    void emit_null(SourceLoc loc) {
        emit(Op::LoadNull, 0, 0, 0, loc);
    }

    static bool is_numeric_value(const value_t *value) {
        return value && (value->type == T_int || value->type == T_float);
    }

    static double numeric_value(const value_t *value) {
        if (value->type == T_int)
            return (double)((const struct int_value_t *)value)->value;
        return ((const struct float_value_t *)value)->value;
    }

    static bool ll_in_range(__int128 value) {
        return value >= (__int128)std::numeric_limits<long long>::min() &&
               value <= (__int128)std::numeric_limits<long long>::max();
    }

    static value_t *fold_binary(int op, value_t *left, value_t *right) {
        if (!left || !right)
            return NULL;
        if (left->type == T_int && right->type == T_int) {
            const long long x = ((struct int_value_t *)left)->value;
            const long long y = ((struct int_value_t *)right)->value;
            switch (op) {
                case '+':
                case '-':
                case '*': {
                    __int128 n = op == '+' ? (__int128)x + y
                                : op == '-' ? (__int128)x - y
                                            : (__int128)x * y;
                    return ll_in_range(n) ? newintval((long long)n) : NULL;
                }
                case '/':
                    if (y == 0 ||
                        (x == std::numeric_limits<long long>::min() &&
                         y == -1))
                        return NULL;
                    return newintval(x / y);
                case '%':
                    if (y == 0)
                        return NULL;
                    return newintval(y == -1 ? 0 : x % y);
                case '&': return newintval(x & y);
                case '|': return newintval(x | y);
                case '^': return newintval(x ^ y);
                case 's':
                    if (y < 0 || y >= 64)
                        return NULL;
                    return newintval(
                        (long long)((unsigned long long)x << y));
                case 'r':
                    if (y < 0 || y >= 64)
                        return NULL;
                    return newintval(x >> y);
                case NODE_BINARY_USHR:
                    if (y < 0 || y >= 64)
                        return NULL;
                    return newintval(
                        (long long)((unsigned long long)x >> y));
                default:
                    return NULL;
            }
        }

        if (op == '+' && left->type == T_string &&
            right->type == T_string) {
            std::string text = ((struct string_value_t *)left)->value;
            text += ((struct string_value_t *)right)->value;
            return newstrval(text.c_str());
        }

        if (is_numeric_value(left) && is_numeric_value(right)) {
            const double x = numeric_value(left);
            const double y = numeric_value(right);
            switch (op) {
                case '+': return newfloatval(x + y);
                case '-': return newfloatval(x - y);
                case '*': return newfloatval(x * y);
                case '/':
                    return y == 0.0 ? NULL : newfloatval(x / y);
                case '%':
                    return y == 0.0 ? NULL
                                    : newfloatval(std::fmod(x, y));
                default:
                    return NULL;
            }
        }
        return NULL;
    }

    static value_t *fold_compare(char op, value_t *left, value_t *right) {
        int cmp = 0;
        if (left->type == T_int && right->type == T_int) {
            const long long x = ((struct int_value_t *)left)->value;
            const long long y = ((struct int_value_t *)right)->value;
            cmp = x < y ? -1 : (x > y ? 1 : 0);
        } else if (left->type == T_float && right->type == T_float) {
            const double x = ((struct float_value_t *)left)->value;
            const double y = ((struct float_value_t *)right)->value;
            if (std::isnan(x) || std::isnan(y))
                return newboolval(op == '3');
            cmp = x < y ? -1 : (x > y ? 1 : 0);
        } else {
            return NULL;
        }
        switch (op) {
            case '1': return newboolval(cmp > 0);
            case '2': return newboolval(cmp < 0);
            case '3': return newboolval(cmp != 0);
            case '4': return newboolval(cmp == 0);
            case '5': return newboolval(cmp >= 0);
            case '6': return newboolval(cmp <= 0);
            default: return NULL;
        }
    }

    static const char *literal_string(ast *node) {
        if (!node || node->nodetype != 'V')
            return NULL;
        struct val *literal = (struct val *)node;
        if (!literal->val || literal->val->type != T_string)
            return NULL;
        return ((struct string_value_t *)literal->val)->value;
    }

    static bool literal_text(ast *node) {
        if (!node || node->nodetype != 'V')
            return false;
        struct val *literal = (struct val *)node;
        return literal->val &&
               (literal->val->type == T_string ||
                literal->val->type == T_char);
    }

    /* Conservative purity check for the extra expression in
     * `xs = std.list.append(xs, expr)`: it must not be able to reassign
     * or free `xs` while the receiver is still on the stack. */
    static bool grow_pure(ast *node) {
        if (!node)
            return true;
        switch (node->nodetype) {
            case 'V':
            case 'N':
                return true;
            case 'l': {
                for (ast *item = node; item;
                     item = ((struct list_node *)item)->next) {
                    if (!grow_pure(((struct list_node *)item)->value))
                        return false;
                }
                return true;
            }
            case 'G':
            case 'j':
                return grow_pure(node->l) && grow_pure(node->r);
            case NODE_GENERIC_APPLY:
                return grow_pure(node->l);
            default:
                return false;
        }
    }

    static bool is_std_list_append(ast *callee) {
        if (!callee || callee->nodetype != 'j')
            return false;
        const char *field = literal_string(callee->r);
        if (!field || std::strcmp(field, "append") != 0)
            return false;
        ast *module = callee->l;
        if (!module || module->nodetype != 'j')
            return false;
        const char *module_name = literal_string(module->r);
        if (!module_name || std::strcmp(module_name, "list") != 0)
            return false;
        ast *root = module->l;
        if (!root || root->nodetype != 'N')
            return false;
        const char *root_name = ((struct symref *)root)->name;
        return root_name && std::strcmp(root_name, "std") == 0;
    }

    value_t *fold_node(ast *node) {
        if (!node)
            return NULL;
        if (node->nodetype == 'V') {
            struct val *literal = (struct val *)node;
            return literal->val ? dupval(literal->val) : NULL;
        }
        if (node->nodetype == 'N') {
            value_t *constant = find_const(((struct symref *)node)->name);
            return constant ? dupval(constant) : NULL;
        }
        if (node->nodetype == 'M' || node->nodetype == '~') {
            value_t *value = fold_node(node->l);
            if (!value)
                return NULL;
            value_t *result = NULL;
            if (node->nodetype == 'M') {
                if (value->type == T_int) {
                    long long n = ((struct int_value_t *)value)->value;
                    if (n != std::numeric_limits<long long>::min())
                        result = newintval(-n);
                } else if (value->type == T_float) {
                    result = newfloatval(
                        -((struct float_value_t *)value)->value);
                }
            } else if (value->type == T_int) {
                result = newintval(
                    ~((struct int_value_t *)value)->value);
            }
            freeval(value);
            return result;
        }
        if (node->nodetype >= '1' && node->nodetype <= '6') {
            value_t *left = fold_node(node->l);
            value_t *right = fold_node(node->r);
            value_t *result =
                left && right ? fold_compare(node->nodetype, left, right)
                              : NULL;
            freeval(left);
            freeval(right);
            return result;
        }
        switch (node->nodetype) {
            case '+':
            case '-':
            case '*':
            case '/':
            case '%':
            case '&':
            case '|':
            case '^':
            case 's':
            case 'r':
            case NODE_BINARY_USHR: {
                value_t *left = fold_node(node->l);
                value_t *right = fold_node(node->r);
                value_t *result =
                    left && right
                        ? fold_binary(node->nodetype, left, right)
                        : NULL;
                freeval(left);
                freeval(right);
                return result;
            }
            default:
                return NULL;
        }
    }

    static bool compound_op_char_for_ast(int nodetype, uint8_t &out) {
        switch (nodetype) {
            case '+': out = '+'; return true;
            case '-': out = '-'; return true;
            case '*': out = '*'; return true;
            case '/': out = '/'; return true;
            case '%': out = '%'; return true;
            case '&': out = '&'; return true;
            case '|': out = '|'; return true;
            case '^': out = '^'; return true;
            case 's': out = 's'; return true;
            case 'r': out = 'r'; return true;
            case NODE_BINARY_USHR: out = 'z'; return true;
            default: return false;
        }
    }

    /*
     * The right operand of a fused `obj[key] = obj[key] op rhs` assignment
     * is evaluated before the combined index read/write.  Only allow values
     * that cannot fail or mutate `obj` while that order is observable.
     */
    bool compound_index_rhs_safe(ast *node) {
        if (!node)
            return false;
        if (value_t *folded = fold_node(node)) {
            freeval(folded);
            return true;
        }
        if (node->nodetype != 'N')
            return false;
        const char *name = ((struct symref *)node)->name;
        if (!name)
            return false;
        if (slot_fast_path && find_slot(name) >= 0)
            return true;
        return param_fast_path && param_index(name) >= 0;
    }

    void compile(ast *node) {
        if (!ok)
            return;
        if (!node) {
            emit(Op::LoadNull, 0, 0, 0, SourceLoc());
            return;
        }

        SourceLoc here = loc_of(node);
        if (value_t *folded = fold_node(node)) {
            uint32_t index = add_value(folded);
            freeval(folded);
            emit(Op::LoadConst, 0, 0, index, here);
            return;
        }
        switch (node->nodetype) {
            case 'V': {
                struct val *literal = (struct val *)node;
                if (!literal->val) {
                    emit_null(here);
                } else {
                    uint32_t index = add_value(literal->val);
                    emit(Op::LoadConst, 0, 0, index, here);
                }
                return;
            }

            case 'N': {
                struct symref *ref = (struct symref *)node;
                if (value_t *constant = find_const(ref->name)) {
                    uint32_t index = add_value(dupval(constant));
                    emit(Op::LoadConst, 0, 0, index, here);
                    return;
                }
                int slot = slot_fast_path ? find_slot(ref->name) : -1;
                if (slot >= 0) {
                    emit(Op::LoadSlot, 0, 0,
                         static_cast<uint32_t>(slot), here);
                } else {
                    slot = param_fast_path ? param_index(ref->name) : -1;
                    if (slot >= 0) {
                        emit(Op::LoadParam, 0, 0,
                             static_cast<uint32_t>(slot), here);
                    } else {
                        int upvalue = upvalue_index(ref->name);
                        if (upvalue >= 0) {
                            emit(Op::LoadUpvalue, 0, 0,
                                 static_cast<uint32_t>(upvalue), here);
                        } else {
                            int global = global_index(ref->name);
                            uint32_t index =
                                add_name(ref->name ? ref->name : "");
                            const uint8_t callee_flag = scalar_callee_flag;
                            if (global >= 0) {
                                emit(Op::LoadGlobal, callee_flag,
                                     static_cast<uint16_t>(global),
                                     index, here);
                                if (callee_flag)
                                    scalar_callee_emitted = true;
                            } else {
                                emit(Op::LoadName, callee_flag, 0, index,
                                     here);
                                if (callee_flag)
                                    scalar_callee_emitted = true;
                            }
                        }
                    }
                }
                return;
            }

            case 'D': {
                struct symdef *def = (struct symdef *)node;
                if (slot_fast_path && !slot_scopes.empty() &&
                    def->name) {
                    SlotScope &scope = slot_scopes.back();
                    if (scope.names.contains(def->name)) {
                        uint32_t message = add_name(
                            std::string("symbol repeated ") + def->name);
                        emit(Op::RuntimeError, 0, 0, message, here);
                        return;
                    }
                    struct type_constraint inferred{};
                    bool inferred_ok =
                        !def->type && def->name &&
                        infer_decl_type(def->v, inferred);
                    bool runtime_safe =
                        inferred_ok && infer_type_is_runtime_safe(def->v);
                    uint32_t slot = add_slot(
                        def->name,
                        runtime_safe ? &inferred : def->type,
                        def->is_const != 0);
                    if (inferred_ok && !runtime_safe) {
                        slot_static_types[slot] = inferred;
                        const ski::bc::ScalarKind kind =
                            ski::bc::scalar_kind_from_constraint(&inferred);
                        if (kind != ski::bc::ScalarKind::None &&
                            slot < ir.scalar_plan.slots.size())
                            ir.scalar_plan.slots[slot].kind = kind;
                    }
                    scope.names[def->name] = static_cast<int>(slot);
                    scope.declared.push_back(static_cast<int>(slot));
                    value_t *constant = NULL;
                    if (def->is_const && def->v && const_prop_enabled())
                        constant = fold_node(def->v);
                    if (def->v) {
                        compile(def->v);
                        if (!ok) {
                            freeval(constant);
                            return;
                        }
                    }
                    if (constant)
                        remember_const(def->name, constant);
                    emit(Op::DefineSlot,
                         static_cast<uint8_t>(
                             (def->v ? 1 : 0) |
                             ((def->static_exact ||
                               def->static_enforced_exact)
                                  ? ski::bc::kInstrFlagStoreExact
                                  : 0)),
                         0, slot, here);
                    return;
                }
                if (def->v) {
                    uint32_t name = add_name(def->name ? def->name : "");
                    emit(Op::CheckRedefine, 0, 0, name, here);
                    compile(def->v);
                    if (!ok) return;
                }
                uint32_t index = add_decl(def);
                emit(Op::DefineName,
                     static_cast<uint8_t>(
                         (def->v ? 1 : 0) |
                         ((def->static_exact ||
                           def->static_enforced_exact)
                              ? ski::bc::kInstrFlagStoreExact
                              : 0)),
                     0, index, here);
                return;
            }

            case '=': {
                struct symasgn *asgn = (struct symasgn *)node;
                if (asgn->target && asgn->target->nodetype == 'N') {
                    struct symref *ref = (struct symref *)asgn->target;
                    bool grown = false;
                    if (asgn->v && asgn->v->nodetype == '+' &&
                        asgn->v->l && asgn->v->l->nodetype == 'N' &&
                        asgn->v->r && asgn->v->r->nodetype == 'l' &&
                        ref->name &&
                        ((struct symref *)asgn->v->l)->name &&
                        std::strcmp(((struct symref *)asgn->v->l)->name,
                                    ref->name) == 0 &&
                        grow_pure(asgn->v->r)) {
                        compile(asgn->v->l);
                        if (!ok) return;
                        compile(asgn->v->r);
                        if (!ok) return;
                        emit(Op::ListConcatSelf, 0, 0, 0, loc_of(asgn->v));
                        grown = true;
                    } else if (asgn->v && asgn->v->nodetype == '+' &&
                               asgn->v->l &&
                               asgn->v->l->nodetype == 'N' && ref->name &&
                               ((struct symref *)asgn->v->l)->name &&
                               std::strcmp(
                                   ((struct symref *)asgn->v->l)->name,
                                   ref->name) == 0 &&
                               literal_text(asgn->v->r)) {
                        compile(asgn->v->l);
                        if (!ok) return;
                        compile(asgn->v->r);
                        if (!ok) return;
                        emit(Op::StringAppendSelf, 0, 0, 0,
                             loc_of(asgn->v));
                        grown = true;
                    } else if (asgn->v && asgn->v->nodetype == 'C') {
                        struct ufncall *call = (struct ufncall *)asgn->v;
                        std::vector<ast *> grow_args;
                        collect_chain(call->args, grow_args);
                        if (!call->launch && grow_args.size() == 2 &&
                            is_std_list_append(call->callee) &&
                            grow_args[0] &&
                            grow_args[0]->nodetype == 'N' && ref->name &&
                            ((struct symref *)grow_args[0])->name &&
                            std::strcmp(((struct symref *)grow_args[0])->name,
                                        ref->name) == 0 &&
                            grow_pure(grow_args[1])) {
                            compile(call->callee);
                            if (!ok) return;
                            compile(grow_args[0]);
                            if (!ok) return;
                            compile(grow_args[1]);
                            if (!ok) return;
                            emit(Op::ListAppendSelf, 0, 1, 0, loc_of(asgn->v));
                            grown = true;
                        }
                    }
                    if (!grown) {
                        compile(asgn->v);
                        if (!ok) return;
                    }
                    const uint8_t store_flags =
                        (asgn->static_exact ||
                         asgn->static_enforced_exact)
                            ? ski::bc::kInstrFlagStoreExact
                            : 0;
                    int slot = slot_fast_path ? find_slot(ref->name) : -1;
                    if (slot >= 0) {
                        emit(Op::StoreSlot, store_flags, 0,
                             static_cast<uint32_t>(slot), here);
                    } else {
                        slot = param_fast_path ? param_index(ref->name) : -1;
                        if (slot >= 0) {
                            emit(Op::StoreParam, store_flags, 0,
                                 static_cast<uint32_t>(slot), here);
                        } else {
                            int upvalue = upvalue_index(ref->name);
                            if (upvalue >= 0) {
                                emit(Op::StoreUpvalue, store_flags, 0,
                                     static_cast<uint32_t>(upvalue), here);
                            } else {
                                int global = global_index(ref->name);
                                uint32_t index =
                                    add_name(ref->name ? ref->name : "");
                                if (global >= 0) {
                                    emit(Op::StoreGlobal, store_flags,
                                         static_cast<uint16_t>(global),
                                         index, here);
                                } else {
                                    emit(Op::StoreName, store_flags, 0,
                                         index, here);
                                }
                            }
                        }
                    }
                    return;
                }
                if (asgn->target &&
                    asgn->target->nodetype == NODE_REF_TARGET) {
                    compile(asgn->target->l);
                    if (!ok) return;
                    emit(Op::LoadConst, 0, 0,
                         add_builtin_value(B_ref_set), here);
                    emit(Op::Swap, 0, 0, 0, here);
                    compile(asgn->v);
                    if (!ok) return;
                    emit(Op::Call, 0, 2, 2, here);
                    return;
                }
                if (asgn->target &&
                    (asgn->target->nodetype == 'G' ||
                     asgn->target->nodetype == 'j' ||
                     ast_is_slice_call(asgn->target))) {
                    std::vector<ast_lvalue_step> steps;
                    std::vector<bool> fields;
                    std::vector<bool> slices;
                    ast *base = NULL;
                    if (!ast_decompose_lvalue(asgn->target, steps, base) ||
                        !base || base->nodetype != 'N' || steps.empty()) {
                        compile_runtime_error(
                            "cannot assign through this expression", here);
                        return;
                    }
                    const char *base_name =
                        ((struct symref *)base)->name;
                    if (steps.size() == 1 &&
                        steps[0].kind != AST_LVALUE_SLICE && base_name &&
                        asgn->v) {
                        uint8_t opch = 0;
                        ast *read = asgn->v->l;
                        if (compound_op_char_for_ast(asgn->v->nodetype,
                                                     opch) &&
                            read &&
                            (read->nodetype == 'G' ||
                             read->nodetype == 'j') &&
                            read->nodetype == asgn->target->nodetype &&
                            read->l && read->l->nodetype == 'N' &&
                            ((struct symref *)read->l)->name &&
                            std::strcmp(
                                ((struct symref *)read->l)->name,
                                base_name) == 0 &&
                            compound_index_rhs_safe(asgn->v->r)) {
                            value_t *key = fold_node(steps[0].expr);
                            value_t *read_key =
                                key ? fold_node(read->r) : NULL;
                            const bool same_key =
                                key && read_key &&
                                key->type == read_key->type &&
                                value_equals(key, read_key);
                            freeval(read_key);
                            if (same_key) {
                                uint32_t base_index = UINT32_MAX;
                                ski::bc::IndexBaseKind kind =
                                    classify_index_base(base_name,
                                                        base_index);
                                if (kind ==
                                        ski::bc::IndexBaseKind::Slot ||
                                    kind ==
                                        ski::bc::IndexBaseKind::Param ||
                                    kind ==
                                        ski::bc::IndexBaseKind::Global) {
                                    std::vector<bool> fused_fields(1,
                                        steps[0].kind ==
                                            AST_LVALUE_FIELD);
                                    std::vector<bool> fused_slices(1,
                                                                   false);
                                    uint32_t desc = add_index(
                                        base_name, fused_fields, kind,
                                        base_index, fused_slices);
                                    ir.index_ops[desc].const_key =
                                        add_value(key);
                                    ir.index_ops[desc].read_loc =
                                        loc_of(asgn->v);
                                    ir.index_ops[desc].has_read_loc =
                                        true;
                                    freeval(key);
                                    compile(asgn->v->r);
                                    if (!ok) return;
                                    emit(Op::CompoundIndex, opch, 0, desc,
                                         here);
                                    return;
                                }
                            }
                            freeval(key);
                        }
                    }
                    uint32_t desc = UINT32_MAX;
                    bool fused_key = false;
                    if (steps.size() == 1 &&
                        steps[0].kind != AST_LVALUE_SLICE && base_name) {
                        uint32_t base_index = UINT32_MAX;
                        ski::bc::IndexBaseKind kind =
                            classify_index_base(base_name, base_index);
                        if (kind == ski::bc::IndexBaseKind::Slot ||
                            kind == ski::bc::IndexBaseKind::Param ||
                            kind == ski::bc::IndexBaseKind::Global) {
                            if (value_t *key = fold_node(steps[0].expr)) {
                                fields.push_back(
                                    steps[0].kind == AST_LVALUE_FIELD);
                                slices.push_back(false);
                                desc = add_index(base_name, fields, kind,
                                                 base_index);
                                ir.index_ops[desc].const_key =
                                    add_value(key);
                                freeval(key);
                                fused_key = true;
                            }
                        }
                    }
                    compile(asgn->v);
                    if (!ok) return;
                    if (!fused_key) {
                        for (const ast_lvalue_step &step : steps) {
                            if (step.kind == AST_LVALUE_SLICE) {
                                struct ast *bounds[3] = {step.start,
                                                         step.stop,
                                                         step.step};
                                for (struct ast *bound : bounds) {
                                    if (bound) {
                                        compile(bound);
                                        if (!ok) return;
                                    } else {
                                        emit(Op::LoadNull, 0, 0, 0, here);
                                    }
                                }
                                emit(Op::NewList, 0, 3, 3, here);
                                fields.push_back(false);
                                slices.push_back(true);
                            } else {
                                compile(step.expr);
                                if (!ok) return;
                                fields.push_back(step.kind ==
                                                 AST_LVALUE_FIELD);
                                slices.push_back(false);
                            }
                        }
                        desc = add_index_for_base(base_name, fields, slices);
                    }
                    emit(Op::AssignIndex,
                         (asgn->static_exact ||
                          asgn->static_enforced_exact)
                             ? ski::bc::kInstrFlagStoreExact
                             : 0,
                         0, desc, here);
                    return;
                }
                compile_runtime_error("cannot assign to this expression",
                                      here);
                return;
            }

            case 'a': {
                struct compound_asgn *asgn = (struct compound_asgn *)node;
                if (asgn->target && asgn->target->nodetype == 'N') {
                    struct symref *ref = (struct symref *)asgn->target;
                    compile(asgn->v);
                    if (!ok) return;
                    int slot = slot_fast_path ? find_slot(ref->name) : -1;
                    if (slot >= 0) {
                        emit(Op::CompoundSlot,
                             static_cast<uint8_t>(asgn->op), 0,
                             static_cast<uint32_t>(slot), here);
                    } else {
                        slot = param_fast_path ? param_index(ref->name) : -1;
                        if (slot >= 0) {
                            emit(Op::CompoundParam,
                                 static_cast<uint8_t>(asgn->op), 0,
                                 static_cast<uint32_t>(slot), here);
                        } else {
                            int upvalue = upvalue_index(ref->name);
                            if (upvalue >= 0) {
                                emit(Op::CompoundUpvalue,
                                     static_cast<uint8_t>(asgn->op), 0,
                                     static_cast<uint32_t>(upvalue), here);
                            } else {
                                int global = global_index(ref->name);
                                uint32_t index =
                                    add_name(ref->name ? ref->name : "");
                                if (global >= 0) {
                                    emit(Op::CompoundGlobal,
                                         static_cast<uint8_t>(asgn->op),
                                         static_cast<uint16_t>(global),
                                         index, here);
                                } else {
                                    emit(Op::CompoundName,
                                         static_cast<uint8_t>(asgn->op), 0,
                                         index, here);
                                }
                            }
                        }
                    }
                    return;
                }
                if (asgn->target &&
                    (asgn->target->nodetype == 'G' ||
                     asgn->target->nodetype == 'j')) {
                    std::vector<ast *> indices;
                    std::vector<bool> fields;
                    ast *base = NULL;
                    if (!collect_index_chain(asgn->target, indices, fields,
                                             base) ||
                        !base || base->nodetype != 'N') {
                        compile_runtime_error(
                            "cannot assign through this expression", here);
                        return;
                    }
                    const char *base_name =
                        ((struct symref *)base)->name;
                    uint32_t desc = UINT32_MAX;
                    bool fused_key = false;
                    if (indices.size() == 1 && base_name) {
                        uint32_t base_index = UINT32_MAX;
                        ski::bc::IndexBaseKind kind =
                            classify_index_base(base_name, base_index);
                        if (kind == ski::bc::IndexBaseKind::Slot ||
                            kind == ski::bc::IndexBaseKind::Param ||
                            kind == ski::bc::IndexBaseKind::Global) {
                            if (value_t *key = fold_node(indices[0])) {
                                desc = add_index(base_name, fields, kind,
                                                 base_index);
                                ir.index_ops[desc].const_key =
                                    add_value(key);
                                freeval(key);
                                fused_key = true;
                            }
                        }
                    }
                    compile(asgn->v);
                    if (!ok) return;
                    if (!fused_key) {
                        for (ast *idx_ast : indices) {
                            compile(idx_ast);
                            if (!ok) return;
                        }
                    }
                    if (desc == UINT32_MAX)
                        desc = add_index_for_base(base_name, fields);
                    emit(Op::CompoundIndex,
                         static_cast<uint8_t>(asgn->op), 0, desc, here);
                    return;
                }
                compile_runtime_error("cannot assign to this expression",
                                      here);
                return;
            }

            case 'U': {
                struct incdec_node *inc = (struct incdec_node *)node;
                if (inc->target && inc->target->nodetype == 'N') {
                    struct symref *ref = (struct symref *)inc->target;
                    int slot = slot_fast_path ? find_slot(ref->name) : -1;
                    if (slot >= 0) {
                        emit(Op::IncDecSlot, inc->prefix ? 1 : 0,
                             inc->delta > 0 ? 1 : 0,
                             static_cast<uint32_t>(slot), here);
                    } else {
                        slot = param_fast_path ? param_index(ref->name) : -1;
                        if (slot >= 0) {
                            emit(Op::IncDecParam, inc->prefix ? 1 : 0,
                                 inc->delta > 0 ? 1 : 0,
                                 static_cast<uint32_t>(slot), here);
                        } else {
                            int upvalue = upvalue_index(ref->name);
                            if (upvalue >= 0) {
                                emit(Op::IncDecUpvalue,
                                     inc->prefix ? 1 : 0,
                                     inc->delta > 0 ? 1 : 0,
                                     static_cast<uint32_t>(upvalue), here);
                            } else {
                                int global = global_index(ref->name);
                                uint32_t index =
                                    add_name(ref->name ? ref->name : "");
                                if (global >= 0) {
                                    emit(Op::IncDecGlobal,
                                         static_cast<uint8_t>(
                                             (inc->prefix ? 1 : 0) |
                                             (inc->delta > 0 ? 2 : 0)),
                                         static_cast<uint16_t>(global),
                                         index, here);
                                } else {
                                    emit(Op::IncDecName,
                                         inc->prefix ? 1 : 0,
                                         inc->delta > 0 ? 1 : 0,
                                         index, here);
                                }
                            }
                        }
                    }
                    return;
                }
                if (inc->target &&
                    (inc->target->nodetype == 'G' ||
                     inc->target->nodetype == 'j')) {
                    std::vector<ast *> indices;
                    std::vector<bool> fields;
                    ast *base = NULL;
                    if (!collect_index_chain(inc->target, indices, fields,
                                             base) ||
                        !base || base->nodetype != 'N') {
                        compile_runtime_error(
                            "cannot assign through this expression", here);
                        return;
                    }
                    const char *base_name =
                        ((struct symref *)base)->name;
                    uint32_t desc = UINT32_MAX;
                    bool fused_key = false;
                    if (indices.size() == 1 && base_name) {
                        uint32_t base_index = UINT32_MAX;
                        ski::bc::IndexBaseKind kind =
                            classify_index_base(base_name, base_index);
                        if (kind == ski::bc::IndexBaseKind::Slot ||
                            kind == ski::bc::IndexBaseKind::Param ||
                            kind == ski::bc::IndexBaseKind::Global) {
                            if (value_t *key = fold_node(indices[0])) {
                                desc = add_index(base_name, fields, kind,
                                                 base_index);
                                ir.index_ops[desc].const_key =
                                    add_value(key);
                                freeval(key);
                                fused_key = true;
                            }
                        }
                    }
                    if (!fused_key) {
                        for (ast *idx_ast : indices) {
                            compile(idx_ast);
                            if (!ok) return;
                        }
                    }
                    if (desc == UINT32_MAX)
                        desc = add_index_for_base(base_name, fields);
                    emit(Op::IncDecIndex, inc->prefix ? 1 : 0,
                         inc->delta > 0 ? 1 : 0, desc, here);
                    return;
                }
                compile_runtime_error(
                    inc->delta > 0 ? "cannot increment this expression"
                                   : "cannot decrement this expression",
                    here);
                return;
            }

            case 'M':
                compile(node->l);
                if (!ok) return;
                emit(Op::Neg, 0, 0, 0, here);
                return;

            case '!':
                compile(node->l);
                if (!ok) return;
                emit(Op::Not, 0, 0, 0, here);
                return;

            case '~':
                compile(node->l);
                if (!ok) return;
                emit(Op::BitNot, 0, 0, 0, here);
                return;

            case '+':
            case '-':
            case '*':
            case '/':
            case '%':
            case '&':
            case '|':
            case '^':
            case 's':
            case 'r':
            case NODE_BINARY_USHR: {
                compile(node->l);
                compile(node->r);
                if (!ok) return;
                Op op = Op::Nop;
                switch (node->nodetype) {
                    case '+': op = Op::Add; break;
                    case '-': op = Op::Sub; break;
                    case '*': op = Op::Mul; break;
                    case '/': op = Op::Div; break;
                    case '%': op = Op::Mod; break;
                    case '&': op = Op::BitAnd; break;
                    case '|': op = Op::BitOr; break;
                    case '^': op = Op::BitXor; break;
                    case 's': op = Op::Shl; break;
                    case 'r': op = Op::Shr; break;
                    case NODE_BINARY_USHR: op = Op::Ushr; break;
                }
                emit(op, 0, 0, 0, here);
                return;
            }

            case 'A':
                compile_logical(node, true);
                return;

            case 'Q':
                compile_logical(node, false);
                return;

            case '1':
            case '2':
            case '3':
            case '4':
            case '5':
            case '6': {
                compile(node->l);
                compile(node->r);
                if (!ok) return;
                Op op = Op::CmpEq;
                switch (node->nodetype) {
                    case '1': op = Op::CmpGt; break;
                    case '2': op = Op::CmpLt; break;
                    case '3': op = Op::CmpNe; break;
                    case '4': op = Op::CmpEq; break;
                    case '5': op = Op::CmpGe; break;
                    case '6': op = Op::CmpLe; break;
                }
                emit(op, 0, 0, 0, here);
                return;
            }

            case 'T': {
                struct flow *f = (struct flow *)node;
                size_t jf = compile_condition(f->cond, false, here);
                if (!ok) return;
                compile(f->tl);
                if (!ok) return;
                size_t jend = emit_jump(Op::Jump, here);
                patch(jf, ir.code.size());
                compile(f->el);
                if (!ok) return;
                patch(jend, ir.code.size());
                return;
            }

            case 'I': {
                struct flow *f = (struct flow *)node;
                size_t jf = compile_condition(f->cond, false, here);
                if (!ok) return;
                compile(f->tl);
                if (!ok) return;
                size_t jend = emit_jump(Op::Jump, here);
                patch(jf, ir.code.size());
                if (f->el)
                    compile(f->el);
                else
                    emit_null(here);
                if (!ok) return;
                patch(jend, ir.code.size());
                return;
            }

            case 'W':
                compile_while(node);
                return;

            case 'E':
                compile_do(node);
                return;

            case 'P':
                compile_for(node);
                return;

            case 'B': {
                struct nbreak *brk = (struct nbreak *)node;
                compile_break_continue(true, brk->label, here);
                return;
            }

            case 'O': {
                struct ncontinue *ctn = (struct ncontinue *)node;
                compile_break_continue(false, ctn->label, here);
                return;
            }

            case 'R': {
                struct fnret *ret = (struct fnret *)node;
                if (forbid_control_exit) {
                    uint32_t message = add_name(
                        "defer expression cannot return, break, or continue");
                    emit(Op::RuntimeError, 0, 0, message, here);
                    return;
                }
                if (ret->v && ret->v->nodetype == 'C' && !inout_receiver) {
                    compile_call(ret->v, true);
                    return;
                }
                if (ret->v)
                    compile(ret->v);
                else
                    emit_null(here);
                if (!ok) return;
                emit(Op::Return,
                     (ret->v && (ret->static_exact ||
                                 ret->static_enforced_exact))
                         ? ski::bc::kInstrFlagReturnExact
                         : 0,
                     0, 0, here);
                return;
            }

            case 'g': {
                struct label_node *lab = (struct label_node *)node;
                ast *child = lab->stmt;
                if (child && (child->nodetype == 'W' || child->nodetype == 'E' ||
                              child->nodetype == 'P' || child->nodetype == 'F' ||
                              child->nodetype == 'S')) {
                    std::string saved = pending_label;
                    pending_label = lab->name ? lab->name : "";
                    compile(child);
                    pending_label = saved;
                } else {
                    compile(child);
                }
                return;
            }

            case NODE_GOTO: {
                struct goto_node *jump = (struct goto_node *)node;
                std::string name = jump->name ? jump->name : "";
                LabelTarget *target = find_label(name);
                if (!target) {
                    yyerror("goto target %s not found in this block",
                            name.c_str());
                    ok = false;
                } else {
                    used_function_labels.insert(name);
                    if (ir.is_generator) {
                        yyerror("goto is not allowed in generator functions");
                        ok = false;
                    }
                    emit_goto_cleanup(*target, here);
                    if (!ok) return;
                    if (target->pc != static_cast<size_t>(-1)) {
                        emit(Op::Jump, 0, 0,
                             static_cast<uint32_t>(target->pc), here);
                    } else {
                        target->patches.push_back(emit_jump(Op::Jump, here));
                    }
                }
                return;
            }

            case NODE_EXPORT_NAME: {
                struct export_name_node *exp = (struct export_name_node *)node;
                uint32_t name = add_name(exp->name);
                emit(Op::ExportName, 0, 0, name, here);
                emit_null(here);
                return;
            }

            case 'l':
                compile_list(node, false);
                return;

            case NODE_TUPLE:
                compile_list(node, true);
                return;

            case 'd':
                compile_dict(node);
                return;

            case NODE_GENERIC_APPLY: {
                struct generic_apply_node *generic =
                    (struct generic_apply_node *)node;
                compile(node->l);
                /* Keep the type arguments on the function value so a stored
                 * `f<T>` still knows them at call time. */
                if (generic->type_args) {
                    uint32_t desc = add_call_desc(
                        {}, collect_type_args(generic->type_args));
                    emit(Op::BindTypeArgs, 0, 0, desc, loc_of(node));
                }
                return;
            }

            case 'G': {
                /*
                 * `name[key]` with a compile-time key avoids reloading and
                 * duplicating both the container and the key on every
                 * evaluation.  Only direct frame/global bases are fused; the
                 * key must be side-effect free, which folding guarantees.
                 */
                if (node->l && node->l->nodetype == 'N') {
                    const char *base_name =
                        ((struct symref *)node->l)->name;
                    if (base_name && !find_const(base_name)) {
                        uint32_t base_index = UINT32_MAX;
                        ski::bc::IndexBaseKind kind =
                            classify_index_base(base_name, base_index);
                        if (kind == ski::bc::IndexBaseKind::Slot ||
                            kind == ski::bc::IndexBaseKind::Param ||
                            kind == ski::bc::IndexBaseKind::Global) {
                            value_t *key = fold_node(node->r);
                            if (key) {
                                std::vector<bool> fields;
                                fields.push_back(false);
                                uint32_t desc =
                                    add_index(base_name, fields, kind,
                                              base_index);
                                ir.index_ops[desc].read_cache =
                                    add_index_read_cache();
                                ir.index_ops[desc].const_key =
                                    add_value(key);
                                if (kind == ski::bc::IndexBaseKind::Global) {
                                    struct type_constraint hint{};
                                    if (recorded_type_constraint(node, hint)) {
                                        const ski::bc::ScalarKind scalar =
                                            ski::bc::scalar_kind_from_constraint(
                                                &hint);
                                        const bool scalar_key =
                                            key->type == T_int ||
                                            key->type == T_float ||
                                            key->type == T_bool ||
                                            key->type == T_char ||
                                            key->type == T_byte ||
                                            key->type == T_string;
                                        if (scalar !=
                                                ski::bc::ScalarKind::None &&
                                            scalar_key)
                                            ir.index_ops[desc]
                                                .scalar_result_kind =
                                                static_cast<uint8_t>(scalar);
                                    }
                                }
                                freeval(key);
                                emit(Op::GetIndexBaseCached, 0, 0, desc,
                                     here);
                                return;
                            }
                        }
                    }
                }
                compile(node->l);
                compile(node->r);
                if (!ok) return;
                emit(Op::GetIndexCached, 0, 0, add_index_read_cache(),
                     here);
                return;
            }

            case NODE_REF_TARGET: {
                compile(node->l);
                if (!ok) return;
                emit(Op::LoadConst, 0, 0,
                     add_builtin_value(B_ref_snapshot), here);
                emit(Op::Swap, 0, 0, 0, here);
                emit(Op::Call, 0, 1, 1, here);
                return;
            }

            case NODE_OPTIONAL_CHAIN: {
                struct optional_chain_node *chain =
                    (struct optional_chain_node *)node;
                compile(chain->l);
                if (!ok) return;
                /* Weak handles only expose upgrade(); refs unwrap in
                 * GetFieldName, so no implicit upgrade is emitted here. */
                struct type_constraint null_type = any_type_constraint();
                null_type.kind = TYPE_NULL;
                uint32_t null_constant = add_type(&null_type);
                emit(Op::Dup, 0, 0, 0, here);
                emit(Op::IsType, 0, 0, null_constant, here);
                size_t jump_null = emit_jump(Op::JumpIfTrue, here);
                const char *field = literal_string(chain->r);
                uint32_t name = add_name(field ? field : "");
                uint32_t hint = field_index_hint(chain->l, field);
                emit(Op::GetFieldName, 0, static_cast<uint16_t>(hint),
                     name, here);
                size_t jump_end = emit_jump(Op::Jump, here);
                patch(jump_null, ir.code.size());
                emit(Op::Pop, 0, 0, 0, here);
                emit_null(here);
                patch(jump_end, ir.code.size());
                return;
            }

            case 'j': {
                const char *field = literal_string(node->r);
                std::string type_path;
                if (field &&
                    ski::ast_analysis::ast_name_path(node->l, type_path) &&
                    type_path.find('.') != std::string::npos) {
                    const std::string root =
                        type_path.substr(0, type_path.find('.'));
                    struct symbol *root_sym = lookupsym(root.c_str());
                    const bool allow_type_path =
                        !root_sym || !root_sym->val ||
                        root_sym->val->type == T_null ||
                        (root_sym->val->type == T_dict &&
                         ((struct dict_value_t *)root_sym->val)
                             ->payload->is_namespace);
                    structtype_lookup_result lookup;
                    std::string error;
                    std::string used_source;
                    structtype_lookup_status status =
                        allow_type_path
                            ? lookup_qualified(type_path, lookup, error,
                                               used_source)
                            : STRUCTTYPE_LOOKUP_NOT_FOUND;
                    if (status == STRUCTTYPE_LOOKUP_FOUND &&
                        ((lookup.kind == STRUCTTYPE_LOOKUP_ENUM) ||
                         (lookup.kind == STRUCTTYPE_LOOKUP_STRUCT &&
                          std::strcmp(field, "new") == 0))) {
                        uint32_t desc = add_field_or_enum(
                            used_source.c_str(), type_path.c_str(), field);
                        emit(Op::GetFieldOrEnum, 0, 0, desc, here);
                        return;
                    }
                    if (status != STRUCTTYPE_LOOKUP_FOUND &&
                        status != STRUCTTYPE_LOOKUP_AMBIGUOUS &&
                        status != STRUCTTYPE_LOOKUP_ERROR &&
                        std::strcmp(field, "new") == 0 &&
                        unresolved_type_path_root(type_path)) {
                        uint32_t desc = add_field_or_enum(
                            diag_current_source_name().c_str(),
                            type_path.c_str(), field);
                        emit(Op::GetFieldOrEnum, 0, 0, desc, here);
                        return;
                    }
                    if (status == STRUCTTYPE_LOOKUP_AMBIGUOUS ||
                        status == STRUCTTYPE_LOOKUP_NOT_VISIBLE ||
                        status == STRUCTTYPE_LOOKUP_ERROR) {
                        yyerror("%s", error.c_str());
                        ok = false;
                        return;
                    }
                }
                if (field && node->l && node->l->nodetype == 'N') {
                    const char *base = ((struct symref *)node->l)->name;
                    if (base && (!name_is_resolved(base) ||
                                 selective_bindings.contains(base))) {
                        uint32_t desc = add_field_or_enum(
                            diag_current_source_name().c_str(), base, field);
                        emit(Op::GetFieldOrEnum, 0, 0, desc, here);
                        return;
                    }
                    if (base && !find_const(base)) {
                        uint32_t base_index = UINT32_MAX;
                        ski::bc::IndexBaseKind kind =
                            classify_index_base(base, base_index);
                        if (kind == ski::bc::IndexBaseKind::Slot ||
                            kind == ski::bc::IndexBaseKind::Param ||
                            kind == ski::bc::IndexBaseKind::Global) {
                            std::vector<bool> fields(1, true);
                            uint32_t desc =
                                add_index(base, fields, kind, base_index);
                            ir.index_ops[desc].read_cache =
                                add_index_read_cache();
                            ir.index_ops[desc].field_hint =
                                static_cast<uint16_t>(
                                    field_index_hint(node->l, field));
                            value_t *key = newstrval(field);
                            ir.index_ops[desc].const_key =
                                add_value(key);
                            freeval(key);
                            emit(Op::GetIndexBaseCached, 0, 0, desc, here);
                            return;
                        }
                    }
                }
                compile(node->l);
                if (!ok) return;
                if (field) {
                    uint32_t name = add_name(field);
                    uint32_t hint = field_index_hint(node->l, field);
                    emit(Op::GetFieldName, 0, static_cast<uint16_t>(hint),
                         name, here);
                    return;
                }
                compile(node->r);
                if (!ok) return;
                emit(Op::GetField, 0, 0, 0, here);
                return;
            }

            case 'C':
                compile_call(node);
                return;

            case 'X': {
                struct nscope *scope = (struct nscope *)node;
                emit(Op::PushScope, 0, 0, 0, here);
                ++scope_depth;
                push_slot_scope();
                compile(scope->ast);
                if (!ok) return;
                pop_slot_scope(true, here);
                emit(Op::PopScope, 0, 0, 0, here);
                --scope_depth;
                return;
            }

            case 'L':
                compile_statement_list(node);
                return;

            case NODE_FUNCTION_BODY:
                compile_statement_list(node->l);
                return;

            case '`': {
                struct destructure_node *d = (struct destructure_node *)node;
                compile(d->value);
                if (!ok) return;
                uint32_t pattern = add_pattern(d->pattern);
                if (!ok) return;
                std::vector<std::string> bindings;
                ski::ast_analysis::collect_pattern_bindings(d->pattern, bindings);
                attach_pattern_slots(pattern, bindings,
                                     d->is_const != 0);
                emit(Op::MatchBind, d->is_const ? 1 : 0, 0, pattern, here);
                return;
            }

            case 'k': {
                struct is_node *is = (struct is_node *)node;
                compile(is->value);
                if (!ok) return;
                const TypeNode *type = type_from_constraint(is->type);
                if (type && (type->kind == TYPE_UNION ||
                             type->kind == TYPE_INTERSECTION)) {
                    compile_type_check(type, here);
                    return;
                }
                uint32_t index = add_type(is->type);
                emit(Op::IsType, 0, 0, index, here);
                return;
            }

            case NODE_CAST: {
                struct cast_node *cast = (struct cast_node *)node;
                compile(cast->value);
                if (!ok) return;
                const TypeNode *target =
                    cast->type ? type_from_constraint(cast->type) : nullptr;
                bool container = false;
                if (target) {
                    switch (target->kind) {
                        case TYPE_LIST:
                        case TYPE_DICT:
                        case TYPE_SET:
                        case TYPE_DEQUE:
                        case TYPE_HEAP:
                            container = true;
                            break;
                        default:
                            break;
                    }
                }
                if (container) {
                    uint32_t index = add_type(cast->type);
                    emit(Op::CheckType, 0, 0, index, here);
                }
                return;
            }

            case 'Z': {
                struct funcdef *def = (struct funcdef *)node;
                uint32_t descriptor = add_function(def);
                emit(Op::Closure, 0, 0, descriptor, here);
                if (def->name) {
                    if (slot_fast_path && !def->exported &&
                        !slot_scopes.empty()) {
                        SlotScope &scope = slot_scopes.back();
                        if (scope.names.contains(def->name)) {
                            uint32_t message = add_name(
                                std::string("symbol repeated ") + def->name);
                            emit(Op::RuntimeError, 0, 0, message, here);
                            return;
                        }
                        uint32_t slot = add_slot(def->name, nullptr, false);
                        scope.names[def->name] = static_cast<int>(slot);
                        scope.declared.push_back(static_cast<int>(slot));
                        emit(Op::DefineSlot, 1, 0, slot, here);
                    } else {
                        uint32_t name = add_name(def->name);
                        emit(Op::BindFunc, def->exported ? 1 : 0, 0, name,
                             here);
                    }
                }
                return;
            }

            case 'Y': {
                uint32_t descriptor =
                    add_struct_decl((struct struct_node *)node);
                if (!ok) return;
                emit(Op::DeclareStruct, 0, 0, descriptor, here);
                emit_null(here);
                return;
            }

            case '<': {
                uint32_t descriptor =
                    add_enum_decl((struct enum_node *)node);
                if (!ok) return;
                emit(Op::DeclareEnum, 0, 0, descriptor, here);
                emit_null(here);
                return;
            }

            case 't': {
                uint32_t descriptor =
                    add_protocol_decl((struct protocol_node *)node);
                if (!ok) return;
                emit(Op::DeclareProtocol, 0, 0, descriptor, here);
                emit_null(here);
                return;
            }

            case 'H': {
                uint32_t descriptor =
                    add_impl_decl((struct impl_node *)node);
                if (!ok) return;
                emit(Op::DeclareImpl, 0, 0, descriptor, here);
                emit_null(here);
                return;
            }

            case 'K': {
                uint32_t descriptor =
                    add_package((struct package_node *)node);
                if (!ok) return;
                emit(Op::DeclarePackage, 0, 0, descriptor, here);
                emit_null(here);
                return;
            }

            case 'y': {
                struct struct_lit_node *lit = (struct struct_lit_node *)node;
                std::vector<std::string> fields;
                std::vector<bool> spread;
                for (struct struct_init *init = lit->fields; init;
                     init = init->next) {
                    compile(init->value);
                    if (!ok) return;
                    fields.push_back(init->name ? init->name : "");
                    spread.push_back(init->name == NULL);
                }
                if (lit->qualified) {
                    uint32_t descriptor = add_construct(
                        lit->source, lit->name, "", std::move(fields),
                        std::move(spread), lit->is_ref,
                        lit->type_args ? lit->type_args
                                       : lit->inferred_type_args);
                    emit(Op::NewStruct, 0, 0, descriptor, here);
                    return;
                }
                const std::string source = resolve_selective_type_source(
                    lit->source, lit->name);
                uint32_t descriptor = add_construct(
                    source.c_str(), lit->name, "", std::move(fields),
                    std::move(spread), lit->is_ref,
                    lit->type_args ? lit->type_args
                                   : lit->inferred_type_args);
                emit(Op::NewStruct, 0, 0, descriptor, here);
                return;
            }

            case '?': {
                struct enum_lit_node *lit = (struct enum_lit_node *)node;
                std::vector<std::string> fields;
                std::vector<bool> spread;
                for (struct struct_init *init = lit->fields; init;
                     init = init->next) {
                    if (init->name == NULL) {
                        yyerror("copy-with is only supported for structs");
                        return;
                    }
                    compile(init->value);
                    if (!ok) return;
                    fields.push_back(init->name);
                    spread.push_back(false);
                }
                const std::string source = resolve_selective_type_source(
                    lit->source, lit->name);
                uint32_t descriptor = add_construct(
                    source.c_str(), lit->name, lit->variant,
                    std::move(fields), std::move(spread), false,
                    lit->type_args ? lit->type_args
                                   : lit->inferred_type_args);
                emit(Op::NewEnum, 0, 0, descriptor, here);
                return;
            }

            case 'w':
                compile(node->l);
                if (!ok) return;
                emit(Op::Yield, 0, 0, 0, here);
                return;

            case 'u': {
                struct control_stmt *stmt = (struct control_stmt *)node;
                if (stmt->value)
                    compile(stmt->value);
                else
                    emit_null(here);
                if (!ok) return;
                emit(Op::Fail, 0, 0, 0, here);
                return;
            }

            case 'J': {
                struct import_node *imp = (struct import_node *)node;
                uint32_t name_slot = UINT32_MAX;
                std::vector<uint32_t> selection_slots;
                if (imp->selections) {
                    for (const struct import_selection *sel = imp->selections;
                         sel; sel = sel->next) {
                        const char *binding =
                            sel->alias ? sel->alias : sel->name;
                        if (binding && *binding)
                            selective_bindings.insert(binding);
                    }
                    if (slot_fast_path && !slot_scopes.empty()) {
                        SlotScope &scope = slot_scopes.back();
                        for (const struct import_selection *sel =
                                 imp->selections;
                             sel; sel = sel->next) {
                            const char *binding =
                                sel->alias ? sel->alias : sel->name;
                            if (binding && scope.names.contains(binding)) {
                                uint32_t message = add_name(
                                    std::string("symbol repeated ") + binding);
                                emit(Op::RuntimeError, 0, 0, message, here);
                                return;
                            }
                            uint32_t slot = add_slot(binding, NULL, false);
                            if (binding && *binding) {
                                scope.names[binding] =
                                    static_cast<int>(slot);
                            }
                            scope.declared.push_back(static_cast<int>(slot));
                            selection_slots.push_back(slot);
                        }
                    }
                    uint32_t desc = add_import(imp, selection_slots);
                    emit(Op::Import, 0, static_cast<uint16_t>(desc),
                         UINT32_MAX, here);
                    return;
                }
                if (slot_fast_path && !slot_scopes.empty()) {
                    const char *binding =
                        imp->alias ? imp->alias
                                   : import_binding_name(imp->path);
                    if (binding && *binding) {
                        uint32_t slot = add_slot(binding, NULL, false);
                        slot_scopes.back().names[binding] =
                            static_cast<int>(slot);
                        slot_scopes.back().declared.push_back(
                            static_cast<int>(slot));
                        name_slot = slot;
                    }
                }
                uint32_t desc = add_import(imp);
                emit(Op::Import, 0, static_cast<uint16_t>(desc),
                     name_slot, here);
                return;
            }

            case 'F':
                compile_forin(node);
                return;

            case 'S':
                compile_switch(node);
                return;

            case '7':
                compile_match(node);
                return;

            case 'o':
                compile_on_error(node);
                return;

            case 'v': {
                struct control_stmt *stmt = (struct control_stmt *)node;
                if (stmt->value)
                    compile(stmt->value);
                else
                    emit_null(here);
                if (!ok) return;
                emit(Op::Recover, 0, 0, 0, here);
                return;
            }

            case 'p': {
                struct control_stmt *stmt = (struct control_stmt *)node;
                if (stmt->value)
                    compile(stmt->value);
                else
                    emit_null(here);
                if (!ok) return;
                emit(Op::Pass, 0, 0, 0, here);
                return;
            }

            case 'n': {
                if (!inside_function && scope_depth == 0) {
                    uint32_t message = add_name(
                        "defer is only allowed inside a function or block");
                    emit(Op::RuntimeError, 0, 0, message, here);
                    return;
                }
                uint32_t descriptor = add_defer_ir(node->l);
                if (!ok) return;
                emit(Op::DeferPush, 0, 0, descriptor, here);
                emit_null(here);
                return;
            }

            default:
                fail("unsupported expression");
                return;
        }
    }

    void compile_logical(ast *node, bool is_and) {
        SourceLoc here = loc_of(node);
        compile(node->l);
        if (!ok) return;
        emit(Op::Dup, 0, 0, 0, here);
        size_t branch =
            emit_jump(is_and ? Op::JumpIfFalse : Op::JumpIfTrue, here);
        emit(Op::Pop, 0, 0, 0, here);
        compile(node->r);
        if (!ok) return;
        emit(Op::Not, 0, 0, 0, here);
        emit(Op::Not, 0, 0, 0, here); // normalize to bool
        size_t jend = emit_jump(Op::Jump, here);
        patch(branch, ir.code.size());
        emit(Op::Pop, 0, 0, 0, here);
        uint32_t bool_index = add_bool(!is_and);
        emit(Op::LoadConst, 0, 0, bool_index, here);
        patch(jend, ir.code.size());
    }

    /* Subject is on the stack; leaves one bool.  Union / intersection
     * `is` checks are lowered to per-member IsType tests so the VM and JIT
     * do not need runtime member metadata. */
    void compile_type_check(const TypeNode *type, SourceLoc here) {
        if (!type) {
            emit(Op::LoadConst, 0, 0, add_bool(true), here);
            return;
        }
        if (type->kind == TYPE_UNION && type->args.size() > 1) {
            std::vector<size_t> true_jumps;
            for (const TypeNode *member : type->args) {
                emit(Op::Dup, 0, 0, 0, here);
                compile_type_check(member, here);
                if (!ok) return;
                true_jumps.push_back(emit_jump(Op::JumpIfTrue, here));
            }
            emit(Op::Pop, 0, 0, 0, here);
            emit(Op::LoadConst, 0, 0, add_bool(false), here);
            size_t end = emit_jump(Op::Jump, here);
            for (size_t jump : true_jumps)
                patch(jump, ir.code.size());
            emit(Op::Pop, 0, 0, 0, here);
            emit(Op::LoadConst, 0, 0, add_bool(true), here);
            patch(end, ir.code.size());
            return;
        }
        if (type->kind == TYPE_INTERSECTION && type->args.size() > 1) {
            std::vector<size_t> false_jumps;
            for (const TypeNode *member : type->args) {
                emit(Op::Dup, 0, 0, 0, here);
                compile_type_check(member, here);
                if (!ok) return;
                false_jumps.push_back(emit_jump(Op::JumpIfFalse, here));
            }
            emit(Op::Pop, 0, 0, 0, here);
            emit(Op::LoadConst, 0, 0, add_bool(true), here);
            size_t end = emit_jump(Op::Jump, here);
            for (size_t jump : false_jumps)
                patch(jump, ir.code.size());
            emit(Op::Pop, 0, 0, 0, here);
            emit(Op::LoadConst, 0, 0, add_bool(false), here);
            patch(end, ir.code.size());
            return;
        }
        struct type_constraint *leaf =
            ski::typecheck::type_constraint_from_node(type);
        uint32_t index = add_type(leaf);
        free_type_constraint(leaf);
        emit(Op::IsType, 0, 0, index, here);
    }

    LabelTarget *find_label(const std::string &name) {
        for (size_t depth = stmt_lists.size(); depth > 0; --depth) {
            auto it = stmt_lists[depth - 1].labels.find(name);
            if (it != stmt_lists[depth - 1].labels.end())
                return &it->second;
        }
        return NULL;
    }

    void emit_goto_cleanup(const LabelTarget &target, SourceLoc loc) {
        if (handler_stack_depth > target.handler_stack_depth) {
            if (target.handler_body_depth > 255) {
                yyerror("error handler nesting is too deep");
                ok = false;
                return;
            }
            emit(Op::PopHandlers,
                 static_cast<uint8_t>(target.handler_body_depth),
                 static_cast<uint16_t>(target.handler_stack_depth), 0, loc);
        }
        for (size_t i = iter_stack.size();
             i > static_cast<size_t>(target.iter_depth); --i) {
            emit(Op::IterEnd, 0, static_cast<uint16_t>(iter_stack[i - 1]), 0,
                 loc);
        }
        for (size_t i = loops.size();
             i > static_cast<size_t>(target.loop_depth); --i) {
            for (int n = 0; n < loops[i - 1].stack_cleanup; ++n)
                emit(Op::Pop, 0, 0, 0, loc);
        }
        size_t call_base = static_cast<size_t>(target.call_depth) <
                                   call_cleanup.size()
                               ? static_cast<size_t>(target.call_depth)
                               : call_cleanup.size();
        for (size_t i = call_base; i < call_cleanup.size(); ++i) {
            for (int n = 0; n < call_cleanup[i]; ++n)
                emit(Op::Pop, 0, 0, 0, loc);
        }
        for (int depth = scope_depth; depth > target.scope_depth; --depth)
            emit(Op::PopScope, 0, 0, 0, loc);
    }

    void compile_statement_list(ast *node) {
        std::vector<ast *> items;
        collect_chain(node, items);
        if (items.empty()) {
            emit(Op::LoadNull, 0, 0, 0, loc_of(node));
            return;
        }

        StmtListContext ctx;
        ctx.scope_depth = scope_depth;
        ctx.iter_depth = static_cast<int>(iter_stack.size());
        ctx.loop_depth = static_cast<int>(loops.size());
        ctx.call_depth = static_cast<int>(call_cleanup.size());
        ctx.handler_stack_depth = handler_stack_depth;
        ctx.handler_body_depth = handler_body_depth;
        std::vector<int> decl_before(items.size() + 1, 0);
        for (size_t i = 0; i < items.size(); ++i) {
            decl_before[i + 1] =
                decl_before[i] + (ski::compiler_analysis::statement_declares_local(items[i]) ? 1 : 0);
        }
        for (size_t i = 0; i < items.size(); ++i) {
            ast *item = items[i];
            if (item->nodetype != 'g')
                continue;
            struct label_node *lab = (struct label_node *)item;
            std::string name = lab->name ? lab->name : "";
            if (function_labels.count(name)) {
                yyerror("duplicate label %s", name.c_str());
                ok = false;
                return;
            }
            function_labels[name] = ski::labels::label_info(item);
            LabelTarget target;
            target.scope_depth = ctx.scope_depth;
            target.iter_depth = ctx.iter_depth;
            target.loop_depth = ctx.loop_depth;
            target.call_depth = ctx.call_depth;
            target.handler_stack_depth = ctx.handler_stack_depth;
            target.handler_body_depth = ctx.handler_body_depth;
            target.decl_index = decl_before[i];
            ctx.labels[name] = target;
        }
        stmt_lists.push_back(std::move(ctx));
        const size_t ctx_index = stmt_lists.size() - 1;

        for (size_t i = 0; i < items.size(); ++i) {
            if (!ok) {
                stmt_lists.pop_back();
                return;
            }
            ast *item = items[i];
            if (item->nodetype == 'g') {
                struct label_node *lab = (struct label_node *)item;
                std::string name = lab->name ? lab->name : "";
                stmt_lists[ctx_index].labels[name].pc = ir.code.size();
                ast *child = lab->stmt;
                if (child && (child->nodetype == 'W' ||
                              child->nodetype == 'E' ||
                              child->nodetype == 'P' ||
                              child->nodetype == 'F' ||
                              child->nodetype == 'S')) {
                    std::string saved = pending_label;
                    pending_label = name;
                    compile(child);
                    pending_label = saved;
                } else {
                    compile(child);
                }
                if (!ok) {
                    stmt_lists.pop_back();
                    return;
                }
                LabelTarget &target = stmt_lists[ctx_index].labels[name];
                for (size_t at : target.patches)
                    patch(at, target.pc);
                target.patches.clear();
            } else if (item->nodetype == NODE_GOTO) {
                std::string name = ((struct goto_node *)item)->name
                                       ? ((struct goto_node *)item)->name
                                       : "";
                LabelTarget *target = find_label(name);
                if (target) {
                    std::unordered_map<std::string, LabelTarget>::iterator
                        local = stmt_lists[ctx_index].labels.find(name);
                    if (local != stmt_lists[ctx_index].labels.end() &&
                        local->second.decl_index != decl_before[i]) {
                        yyerror("goto cannot cross a let or const declaration");
                        ok = false;
                    }
                }
                if (!target) {
                    yyerror("goto target %s not found in this block",
                            name.c_str());
                    ok = false;
                } else if (ok) {
                    used_function_labels.insert(name);
                    if (ir.is_generator) {
                        yyerror("goto is not allowed in generator functions");
                        ok = false;
                    }
                    emit_goto_cleanup(*target, loc_of(item));
                    if (!ok) {
                        stmt_lists.pop_back();
                        return;
                    }
                    if (target->pc != static_cast<size_t>(-1)) {
                        emit(Op::Jump, 0, 0,
                             static_cast<uint32_t>(target->pc),
                             loc_of(item));
                    } else {
                        target->patches.push_back(
                            emit_jump(Op::Jump, loc_of(item)));
                    }
                }
                continue;
            } else {
                compile(item);
            }
            if (!ok) {
                stmt_lists.pop_back();
                return;
            }
            if (i + 1 < items.size())
                emit(Op::Pop, 0, 0, 0, loc_of(item));
        }

        stmt_lists.pop_back();
    }

    static void collect_chain(ast *node, std::vector<ast *> &out) {
        if (!node) return;
        if (node->nodetype == 'L') {
            collect_chain(node->l, out);
            collect_chain(node->r, out);
        } else {
            out.push_back(node);
        }
    }

    void compile_while(ast *node) {
        struct flow *f = (struct flow *)node;
        SourceLoc here = loc_of(node);
        size_t start = ir.code.size();

        LoopContext ctx;
        ctx.label = take_pending_label();
        ctx.scope_depth = scope_depth;
        ctx.handler_body_depth = handler_body_depth;
        ctx.handler_stack_depth = handler_stack_depth;
        ctx.iter_depth = static_cast<int>(iter_stack.size());
        ctx.call_depth = static_cast<int>(call_cleanup.size());
        loops.push_back(ctx);
        size_t ctx_index = loops.size() - 1;

        size_t jf = static_cast<size_t>(-1);
        if (f->cond) {
            jf = compile_condition(f->cond, false, here);
            if (!ok) return;
        }

        compile(f->tl);
        if (!ok) return;
        emit(Op::Pop, 0, 0, 0, here);

        for (size_t p : loops[ctx_index].continue_patches)
            patch(p, start);

        emit(Op::Jump, 0, 0, static_cast<uint32_t>(start), here);

        size_t end = ir.code.size();
        for (size_t p : loops[ctx_index].break_patches)
            patch(p, end);
        if (jf != static_cast<size_t>(-1))
            patch(jf, end);
        loops.pop_back();
        emit(Op::LoadNull, 0, 0, 0, here);
    }

    void compile_do(ast *node) {
        struct flow *f = (struct flow *)node;
        SourceLoc here = loc_of(node);
        size_t start = ir.code.size();

        LoopContext ctx;
        ctx.label = take_pending_label();
        ctx.scope_depth = scope_depth;
        ctx.handler_body_depth = handler_body_depth;
        ctx.handler_stack_depth = handler_stack_depth;
        ctx.iter_depth = static_cast<int>(iter_stack.size());
        ctx.call_depth = static_cast<int>(call_cleanup.size());
        loops.push_back(ctx);
        size_t ctx_index = loops.size() - 1;

        compile(f->tl);
        if (!ok) return;
        emit(Op::Pop, 0, 0, 0, here);

        size_t cond_start = ir.code.size();
        for (size_t p : loops[ctx_index].continue_patches)
            patch(p, cond_start);

        size_t jt = compile_condition(f->cond, true, here);
        if (!ok) return;
        patch(jt, start);

        size_t end = ir.code.size();
        for (size_t p : loops[ctx_index].break_patches)
            patch(p, end);
        loops.pop_back();
        emit(Op::LoadNull, 0, 0, 0, here);
    }

    void compile_for(ast *node) {
        struct forloop *f = (struct forloop *)node;
        SourceLoc here = loc_of(node);

        emit(Op::PushScope, 0, 0, 0, here);
        ++scope_depth;
        push_slot_scope();
        if (f->init) {
            compile(f->init);
            if (!ok) return;
            emit(Op::Pop, 0, 0, 0, here);
        }

        size_t start = ir.code.size();
        size_t jf = static_cast<size_t>(-1);
        if (f->cond) {
            jf = compile_condition(f->cond, false, here);
            if (!ok) return;
        }

        LoopContext ctx;
        ctx.label = take_pending_label();
        ctx.scope_depth = scope_depth;
        ctx.handler_body_depth = handler_body_depth;
        ctx.handler_stack_depth = handler_stack_depth;
        ctx.iter_depth = static_cast<int>(iter_stack.size());
        ctx.call_depth = static_cast<int>(call_cleanup.size());
        loops.push_back(ctx);
        size_t ctx_index = loops.size() - 1;

        compile(f->body);
        if (!ok) return;
        emit(Op::Pop, 0, 0, 0, here);

        size_t step_start = ir.code.size();
        for (size_t p : loops[ctx_index].continue_patches)
            patch(p, step_start);

        if (f->step) {
            compile(f->step);
            if (!ok) return;
            emit(Op::Pop, 0, 0, 0, here);
        }

        emit(Op::Jump, 0, 0, static_cast<uint32_t>(start), here);

        size_t end = ir.code.size();
        for (size_t p : loops[ctx_index].break_patches)
            patch(p, end);
        loops.pop_back();
        if (jf != static_cast<size_t>(-1))
            patch(jf, end);

        pop_slot_scope(true, here);
        emit(Op::PopScope, 0, 0, 0, here);
        --scope_depth;
        emit(Op::LoadNull, 0, 0, 0, here);
    }

    void compile_range_forin(ast *node) {
        struct forinloop *src = (struct forinloop *)node;
        SourceLoc here = loc_of(node);

        auto place = [&here](struct ast *n) {
            n->line = here.line;
            n->column = here.column;
            return n;
        };
        auto copy_name = [](const char *text) {
            const char *source = text ? text : "";
            std::size_t size = std::strlen(source) + 1;
            char *copy = (char *)std::malloc(size);
            if (!copy) {
                yyerror("out of space");
                std::exit(0);
            }
            std::memcpy(copy, source, size);
            return copy;
        };

        long long start = src->range_start;
        long long length = src->range_length;
        long long step = src->range_step;
        static int range_counter = 0;
        std::string counter_name =
            "#range" + std::to_string(++range_counter);
        auto counter_ref = [&]() {
            return place(newref(copy_name(counter_name.c_str())));
        };
        auto value_ref = [&]() {
            return place(newref(copy_name(src->name)));
        };

        struct ast *init = place(newast(
            'L',
            place(newvar(copy_name(src->name), place(newint(start)))),
            place(newvar(copy_name(counter_name.c_str()),
                         place(newint(0))))));

        struct ast *cond = place(newcmp(2, counter_ref(),
                                        place(newint(length))));

        /* Guard the final increment so a range ending at LLONG_MAX never
         * computes an out-of-range value. */
        struct ast *at_end = place(newcmp(
            4, counter_ref(), place(newint(length - 1))));
        struct ast *same = value_ref();
        struct ast *advance = place(
            newast('+', value_ref(), place(newint(step))));
        struct ast *picked = place(newflow('T', at_end, same, advance));
        struct ast *step_expr = place(newast(
            'L', place(newasgn(value_ref(), picked)),
            place(newasgn(counter_ref(), place(newast(
                              '+', counter_ref(), place(newint(1))))))));

        struct forloop loop;
        loop.nodetype = 'P';
        loop.line = here.line;
        loop.column = here.column;
        loop.init = init;
        loop.cond = cond;
        loop.step = step_expr;
        loop.body = src->body;
        compile_for((struct ast *)&loop);

        treefree(init);
        treefree(cond);
        treefree(step_expr);
    }

    void compile_forin(ast *node) {
        struct forinloop *f = (struct forinloop *)node;
        SourceLoc here = loc_of(node);
        if (f->range_fast) {
            compile_range_forin(node);
            return;
        }

        compile(f->iterable);
        if (!ok) return;

        emit(Op::PushScope, 0, 0, 0, here);
        ++scope_depth;
        push_slot_scope();

        uint32_t key_slot = UINT32_MAX;
        uint32_t value_slot = UINT32_MAX;
        if (slot_fast_path && !slot_scopes.empty()) {
            key_slot = add_slot(f->name, NULL, false);
            slot_scopes.back().names[f->name] =
                static_cast<int>(key_slot);
            slot_scopes.back().declared.push_back(
                static_cast<int>(key_slot));
            if (f->value_name &&
                std::strcmp(f->name, f->value_name) != 0) {
                value_slot = add_slot(f->value_name, NULL, false);
                slot_scopes.back().names[f->value_name] =
                    static_cast<int>(value_slot);
                slot_scopes.back().declared.push_back(
                    static_cast<int>(value_slot));
            }
        }

        uint32_t desc = add_iter(f->name, f->value_name, key_slot,
                                 value_slot);
        emit(Op::IterNew, 0, static_cast<uint16_t>(desc), 0, here);

        size_t next_pc = ir.code.size();
        size_t jend = emit(Op::IterNext, 0, static_cast<uint16_t>(desc),
                           0, here);

        LoopContext ctx;
        ctx.label = take_pending_label();
        ctx.scope_depth = scope_depth;
        ctx.handler_body_depth = handler_body_depth;
        ctx.handler_stack_depth = handler_stack_depth;
        ctx.call_depth = static_cast<int>(call_cleanup.size());
        loops.push_back(ctx);
        iter_stack.push_back(static_cast<int>(desc));
        loops.back().iter_depth = static_cast<int>(iter_stack.size());
        size_t ctx_index = loops.size() - 1;

        compile(f->body);
        if (!ok) return;
        emit(Op::Pop, 0, 0, 0, here);

        emit(Op::Jump, 0, 0, static_cast<uint32_t>(next_pc), here);

        size_t end = ir.code.size();
        patch(jend, end);
        for (size_t p : loops[ctx_index].continue_patches)
            patch(p, next_pc);
        for (size_t p : loops[ctx_index].break_patches)
            patch(p, end);
        loops.pop_back();
        iter_stack.pop_back();

        emit(Op::IterEnd, 0, static_cast<uint16_t>(desc), 0, here);
        pop_slot_scope(true, here);
        emit(Op::PopScope, 0, 0, 0, here);
        --scope_depth;
        emit(Op::LoadNull, 0, 0, 0, here);
    }

    void compile_switch(ast *node) {
        struct switch_node *sw = (struct switch_node *)node;
        SourceLoc here = loc_of(node);

        compile(sw->expr);
        if (!ok) return;
        emit(Op::SwitchCheck, 0, 0, 0, here);

        LoopContext ctx;
        ctx.label = take_pending_label();
        ctx.scope_depth = scope_depth;
        ctx.handler_body_depth = handler_body_depth;
        ctx.handler_stack_depth = handler_stack_depth;
        ctx.iter_depth = static_cast<int>(iter_stack.size());
        ctx.stack_cleanup = 1; // the subject stays on the operand stack
        ctx.accepts_continue = false;
        ctx.call_depth = static_cast<int>(call_cleanup.size());
        loops.push_back(ctx);
        size_t ctx_index = loops.size() - 1;

        std::vector<size_t> end_jumps;
        struct case_node *default_case = NULL;

        for (struct case_node *c = (struct case_node *)sw->cases; c;
             c = (struct case_node *)c->next) {
            if (!c->values) {
                default_case = c;
                continue;
            }
            SourceLoc case_loc = loc_of((struct ast *)c);
            if (case_values_have_condition(c->values)) {
                diag_set_location(case_loc.line, case_loc.column);
                yyerror("logical or comparison expressions are not allowed "
                        "in case values");
                ok = false;
                return;
            }

            compile(c->values);
            if (!ok) return;
            emit(Op::CaseMatch, 0, 0, 0, here);
            size_t jf = emit_jump(Op::JumpIfFalse, case_loc);

            emit(Op::PushScope, 0, 0, 0, case_loc);
            ++scope_depth;
            push_slot_scope();
            compile(c->body);
            if (!ok) return;
            pop_slot_scope(true, case_loc);
            emit(Op::PopScope, 0, 0, 0, case_loc);
            --scope_depth;
            emit(Op::Pop, 0, 0, 0, case_loc);
            end_jumps.push_back(emit_jump(Op::Jump, case_loc));
            patch(jf, ir.code.size());
        }

        if (default_case) {
            SourceLoc case_loc = loc_of((struct ast *)default_case);
            emit(Op::PushScope, 0, 0, 0, case_loc);
            ++scope_depth;
            push_slot_scope();
            compile(default_case->body);
            if (!ok) return;
            pop_slot_scope(true, case_loc);
            emit(Op::PopScope, 0, 0, 0, case_loc);
            --scope_depth;
            emit(Op::Pop, 0, 0, 0, case_loc);
        }

        size_t end_cleanup = ir.code.size();
        for (size_t patch_at : end_jumps)
            patch(patch_at, end_cleanup);
        for (size_t patch_at : loops[ctx_index].break_patches)
            patch(patch_at, end_cleanup);
        loops.pop_back();

        emit(Op::Pop, 0, 0, 0, here); // discard the switch subject
        emit(Op::LoadNull, 0, 0, 0, here);
    }

    uint32_t add_type_pattern(const TypeNode *type) {
        ski::bc::PatternDesc desc;
        if (type && type->kind == TYPE_UNION && type->args.size() > 1) {
            desc.kind = ski::bc::PatternDesc::Kind::Or;
            for (const TypeNode *member : type->args)
                desc.items.push_back(add_type_pattern(member));
        } else if (type && type->kind == TYPE_INTERSECTION &&
                   type->args.size() > 1) {
            desc.kind = ski::bc::PatternDesc::Kind::And;
            for (const TypeNode *member : type->args)
                desc.items.push_back(add_type_pattern(member));
        } else {
            desc.kind = ski::bc::PatternDesc::Kind::Type;
            if (type) {
                struct type_constraint *leaf =
                    ski::typecheck::type_constraint_from_node(type);
                desc.type = *leaf;
                free_type_constraint(leaf);
            } else {
                desc.type = any_type_constraint();
            }
        }
        ir.patterns.push_back(std::move(desc));
        return static_cast<uint32_t>(ir.patterns.size() - 1);
    }

    uint32_t add_pattern(struct ast *node) {
        if (!node || !ok) {
            fail("invalid pattern");
            return UINT32_MAX;
        }
        struct pattern_node *pattern = (struct pattern_node *)node;
        ski::bc::PatternDesc desc;

        switch (pattern->nodetype) {
            case NODE_PATTERN_LITERAL: {
                desc.kind = ski::bc::PatternDesc::Kind::Literal;
                struct ast *literal = pattern->literal;
                if (literal && literal->nodetype == 'V') {
                    struct val *value = (struct val *)literal;
                    if (value->val)
                        desc.literal_value = own_value(dupval(value->val));
                } else if (literal &&
                           literal->nodetype == NODE_ENUM_LITERAL) {
                    struct enum_lit_node *enum_literal =
                        (struct enum_lit_node *)literal;
                    desc.source = enum_literal->source
                                      ? enum_literal->source
                                      : "";
                    desc.type_name = enum_literal->name
                                         ? enum_literal->name
                                         : "";
                    desc.variant = enum_literal->variant
                                       ? enum_literal->variant
                                       : "";
                }
                if (!desc.literal_value) {
                    uint32_t ir_index =
                        add_expression_ir(literal, "$pattern");
                    if (!ok)
                        return UINT32_MAX;
                    desc.literal_expr = ir.defer_irs[ir_index];
                }
                break;
            }
            case NODE_PATTERN_BINDING:
                desc.kind = ski::bc::PatternDesc::Kind::Binding;
                desc.name = pattern->name ? pattern->name : "";
                break;
            case NODE_PATTERN_TYPE: {
                const TypeNode *type =
                    type_from_constraint(pattern->type);
                if (type && (type->kind == TYPE_UNION ||
                             type->kind == TYPE_INTERSECTION) &&
                    type->args.size() > 1)
                    return add_type_pattern(type);
                desc.kind = ski::bc::PatternDesc::Kind::Type;
                desc.type = pattern->type
                                ? copy_type_constraint(pattern->type)
                                : any_type_constraint();
                break;
            }
            case NODE_PATTERN_OR:
                desc.kind = ski::bc::PatternDesc::Kind::Or;
                for (struct pattern_node *item =
                         (struct pattern_node *)pattern->items;
                     item; item = (struct pattern_node *)item->next) {
                    uint32_t child = add_pattern((struct ast *)item);
                    if (!ok)
                        return UINT32_MAX;
                    desc.items.push_back(child);
                }
                break;
            case NODE_PATTERN_RANGE:
                desc.kind = ski::bc::PatternDesc::Kind::Range;
                desc.range_start = pattern->range_start;
                desc.range_end = pattern->range_end;
                break;
            case NODE_PATTERN_REST:
                desc.kind = ski::bc::PatternDesc::Kind::Rest;
                desc.name = pattern->name ? pattern->name : "";
                break;
            case NODE_PATTERN_AS: {
                desc.kind = ski::bc::PatternDesc::Kind::As;
                desc.name = pattern->name ? pattern->name : "";
                desc.child = add_pattern(pattern->items);
                if (!ok)
                    return UINT32_MAX;
                break;
            }
            case NODE_PATTERN_NEVER:
                desc.kind = ski::bc::PatternDesc::Kind::Never;
                break;
            case NODE_PATTERN_LIST:
                desc.kind = ski::bc::PatternDesc::Kind::List;
                for (struct pattern_node *item =
                         (struct pattern_node *)pattern->items;
                     item; item = (struct pattern_node *)item->next) {
                    uint32_t child = add_pattern((struct ast *)item);
                    if (!ok)
                        return UINT32_MAX;
                    desc.items.push_back(child);
                }
                break;
            case NODE_PATTERN_TUPLE:
                desc.kind = ski::bc::PatternDesc::Kind::Tuple;
                for (struct pattern_node *item =
                         (struct pattern_node *)pattern->items;
                     item; item = (struct pattern_node *)item->next) {
                    uint32_t child = add_pattern((struct ast *)item);
                    if (!ok)
                        return UINT32_MAX;
                    desc.items.push_back(child);
                }
                break;
            case NODE_PATTERN_CONTAINER:
                desc.kind = ski::bc::PatternDesc::Kind::Container;
                desc.source = pattern->source ? pattern->source : "";
                desc.type_name = pattern->name ? pattern->name : "";
                desc.variant = pattern->variant ? pattern->variant : "";
                desc.is_dict = pattern->name == NULL &&
                               pattern->variant == NULL;
                desc.qualified = pattern->qualified;
                for (struct pattern_field *field = pattern->fields; field;
                     field = field->next) {
                    ski::bc::PatternFieldDesc field_desc;
                    if (field->key) {
                        field_desc.key = field->key;
                        field_desc.pattern = add_pattern(field->pattern);
                        if (!ok)
                            return UINT32_MAX;
                    } else {
                        field_desc.rest = true;
                        field_desc.rest_name =
                            field->rest_name ? field->rest_name : "";
                    }
                    desc.fields.push_back(std::move(field_desc));
                }
                break;
            default:
                fail("unsupported pattern");
                return UINT32_MAX;
        }

        ir.patterns.push_back(std::move(desc));
        return static_cast<uint32_t>(ir.patterns.size() - 1);
    }

    void compile_match(ast *node) {
        struct match_node *m = (struct match_node *)node;
        SourceLoc here = loc_of(node);

        compile(m->expr);
        if (!ok) return;

        std::vector<uint32_t> pattern_indices;
        std::vector<std::vector<std::string>> arm_bindings;
        std::vector<ski::bc::MatchArmDesc> arm_descs;
        for (struct match_arm *arm = (struct match_arm *)m->arms; arm;
             arm = (struct match_arm *)arm->next) {
            ski::bc::MatchArmDesc desc;
            std::vector<std::string> bindings;
            if (arm->pattern) {
                ski::ast_analysis::collect_pattern_bindings(arm->pattern, bindings);
                desc.pattern = add_pattern(arm->pattern);
                if (!ok) return;
            }
            desc.has_guard = arm->guard != NULL;
            pattern_indices.push_back(desc.pattern);
            arm_bindings.push_back(std::move(bindings));
            arm_descs.push_back(desc);
        }
        uint32_t arms = static_cast<uint32_t>(ir.match_arms.size());
        ir.match_arms.push_back(std::move(arm_descs));
        emit(Op::MatchBegin, 0, 0, arms, here);

        LoopContext ctx;
        ctx.label = take_pending_label();
        ctx.scope_depth = scope_depth;
        ctx.handler_body_depth = handler_body_depth;
        ctx.handler_stack_depth = handler_stack_depth;
        ctx.iter_depth = static_cast<int>(iter_stack.size());
        ctx.stack_cleanup = 1; // the subject stays on the operand stack
        ctx.accepts_continue = false;
        ctx.accepts_break = false;
        ctx.call_depth = static_cast<int>(call_cleanup.size());
        loops.push_back(ctx);

        std::vector<size_t> end_jumps;
        size_t arm_index = 0;

        for (struct match_arm *arm = (struct match_arm *)m->arms; arm;
             arm = (struct match_arm *)arm->next, ++arm_index) {
            SourceLoc arm_loc = loc_of((struct ast *)arm);
            bool is_default = arm->pattern == NULL;

            emit(Op::PushScope, 0, 0, 0, arm_loc);
            ++scope_depth;
            push_slot_scope();

            size_t fail_jump = static_cast<size_t>(-1);
            size_t guard_jump = static_cast<size_t>(-1);

            if (!is_default) {
                attach_pattern_slots(pattern_indices[arm_index],
                                     arm_bindings[arm_index], true);
                emit(Op::Dup, 0, 0, 0, arm_loc);
                emit(Op::MatchTest, 0, 0, pattern_indices[arm_index],
                     here);
                fail_jump = emit_jump(Op::JumpIfFalse, arm_loc);
            }

            if (arm->guard) {
                guard_jump = compile_condition(arm->guard, false,
                                               arm_loc);
                if (!ok) return;
            }

            compile(arm->body);
            if (!ok) return;

            emit_clear_current_slots(arm_loc);
            emit(Op::PopScope, 0, 0, 0, arm_loc);
            --scope_depth;
            emit(Op::Swap, 0, 0, 0, arm_loc);
            emit(Op::Pop, 0, 0, 0, arm_loc);
            end_jumps.push_back(emit_jump(Op::Jump, arm_loc));

            if (is_default) {
                // A default arm always matches; later arms are unreachable.
                pop_slot_scope(false, arm_loc);
                break;
            }

            size_t fail_target = ir.code.size();
            if (fail_jump != static_cast<size_t>(-1))
                patch(fail_jump, fail_target);
            if (guard_jump != static_cast<size_t>(-1))
                patch(guard_jump, fail_target);

            // Failure path: discard the arm scope, then try the next arm.
            emit_clear_current_slots(arm_loc);
            emit(Op::PopScope, 0, 0, 0, arm_loc);
            pop_slot_scope(false, arm_loc);
        }

        uint32_t message = add_name("match: no arm matched");
        emit(Op::RuntimeError, 0, 0, message, here);

        size_t end = ir.code.size();
        for (size_t patch_at : end_jumps)
            patch(patch_at, end);
        loops.pop_back();
    }

    void compile_on_error(ast *node) {
        struct on_error_node *handler = (struct on_error_node *)node;
        SourceLoc here = loc_of(node);

        size_t fail_handler =
            emit(Op::PushFailHandler, 1, 0, 0, here); // capture errors
        ++handler_stack_depth;

        compile(handler->call);
        if (!ok) return;
        emit(Op::CheckResult, 0, 0, 0, here);
        emit(Op::PopHandler, 0, 0, 0, here);
        --handler_stack_depth;
        size_t done_jump = emit_jump(Op::Jump, here);

        size_t handler_entry = ir.code.size();
        patch(fail_handler, handler_entry);

        emit(Op::PushScope, 0, 0, 0, here);
        ++scope_depth;
        push_slot_scope();
        uint16_t error_slot = UINT16_MAX;
        if (slot_fast_path && !slot_scopes.empty() && handler->name) {
            uint32_t slot = add_slot(handler->name, NULL, true);
            slot_scopes.back().names[handler->name] =
                static_cast<int>(slot);
            slot_scopes.back().declared.push_back(
                static_cast<int>(slot));
            error_slot = static_cast<uint16_t>(slot);
        }
        uint32_t error_name =
            add_name(handler->name ? handler->name : "");
        emit(Op::BindName, 1, error_slot, error_name, here);

        /*
         * The recover handler is pushed inside the handler scope but must
         * unwind to the outer scope.  flags bit 0 tells the VM to record
         * (current scope depth - 1).
         */
        size_t recover_handler =
            emit(Op::PushRecoverHandler, 1, 0, 0, here);
        ++handler_stack_depth;
        emit(Op::EnterHandlerBody, 0, 0, 0, here);
        ++handler_body_depth;

        compile(handler->body);
        if (!ok) return;

        emit(Op::LeaveHandlerBody, 0, 0, 0, here);
        --handler_body_depth;
        emit(Op::PopHandler, 0, 0, 0, here);
        --handler_stack_depth;
        pop_slot_scope(true, here);
        emit(Op::PopScope, 0, 0, 0, here);
        --scope_depth;

        uint32_t message = add_name(
            "error handler must end with recover, pass, or fail");
        emit(Op::RuntimeError, 0, 0, message, here);

        size_t recover_entry = ir.code.size();
        patch(recover_handler, recover_entry);
        patch(done_jump, recover_entry);
    }

    std::string take_pending_label() {
        std::string label = pending_label;
        pending_label.clear();
        return label;
    }

    void compile_break_continue(bool is_break, const char *label,
                                SourceLoc loc) {
        LoopContext *target = NULL;
        if (label && *label) {
            for (size_t i = loops.size(); i > 0; --i) {
                if (loops[i - 1].label != label)
                    continue;
                if (is_break && !loops[i - 1].accepts_break)
                    continue;
                if (!is_break && !loops[i - 1].accepts_continue)
                    continue;
                target = &loops[i - 1];
                break;
            }
        } else if (is_break) {
            for (size_t i = loops.size(); i > 0; --i) {
                if (loops[i - 1].accepts_break) {
                    target = &loops[i - 1];
                    break;
                }
            }
        } else {
            for (size_t i = loops.size(); i > 0; --i) {
                if (loops[i - 1].accepts_continue) {
                    target = &loops[i - 1];
                    break;
                }
            }
        }

        if (forbid_control_exit && !target) {
            uint32_t message = add_name(
                "defer expression cannot return, break, or continue");
            emit(Op::RuntimeError, 0, 0, message, loc);
            return;
        }

        if (!target) {
            if (label && *label) {
                diag_set_location(loc.line, loc.column);
                bool exists =
                    function_labels.contains(label);
                if (exists)
                    used_function_labels.insert(label);
                std::string message = ski::labels::target_error(
                    is_break, label, exists);
                yyerror("%s", message.c_str());
                ok = false;
                return;
            }
            uint32_t index = add_label(label);
            emit(is_break ? Op::ControlBreak : Op::ControlContinue, 0, 0,
                 index, loc);
            return;
        }

        size_t target_index =
            static_cast<size_t>(target - loops.data());
        if (label && *label)
            used_function_labels.insert(label);

        if (handler_stack_depth > target->handler_stack_depth) {
            if (target->handler_body_depth > 255) {
                yyerror("error handler nesting is too deep");
                return;
            }
            emit(Op::PopHandlers,
                 static_cast<uint8_t>(target->handler_body_depth),
                 static_cast<uint16_t>(target->handler_stack_depth), 0,
                 loc);
        }

        /*
         * A break/continue may leave lexical blocks inside the loop body.
         * Pop those scopes before jumping so defers run and symbols do not
         * leak past their block.
         *
         * If the jump leaves one or more for-in loops, release their
         * iterator state as well.  The target loop's own iterator (if any)
         * is not included; its normal exit path emits the matching IterEnd.
         */
        for (size_t i = iter_stack.size();
             i > static_cast<size_t>(target->iter_depth); --i) {
            emit(Op::IterEnd, 0,
                 static_cast<uint16_t>(iter_stack[i - 1]), 0, loc);
        }

        /*
         * A switch keeps its subject value on the operand stack.  When a
         * break/continue jumps past a switch (for example to an outer loop),
         * discard that subject first.
         */
        for (size_t i = loops.size(); i > target_index + 1; --i) {
            for (int n = 0; n < loops[i - 1].stack_cleanup; ++n)
                emit(Op::Pop, 0, 0, 0, loc);
        }

        size_t call_base = static_cast<size_t>(target->call_depth) <
                                   call_cleanup.size()
                               ? static_cast<size_t>(target->call_depth)
                               : call_cleanup.size();
        for (size_t i = call_base; i < call_cleanup.size(); ++i) {
            for (int n = 0; n < call_cleanup[i]; ++n)
                emit(Op::Pop, 0, 0, 0, loc);
        }

        for (int depth = scope_depth; depth > target->scope_depth; --depth)
            emit(Op::PopScope, 0, 0, 0, loc);

        size_t patch_at = emit_jump(Op::Jump, loc);
        if (is_break)
            target->break_patches.push_back(patch_at);
        else
            target->continue_patches.push_back(patch_at);
    }

    void compile_list(ast *node, bool frozen) {
        struct list_node *item = (struct list_node *)node;
        std::vector<ast *> values;
        for (; item; item = (struct list_node *)item->next) {
            if (!item->value) continue;
            if (item->value->nodetype == 'x') {
                fail("spread is not allowed in a list literal");
                return;
            }
            values.push_back(item->value);
        }
        for (ast *value : values) {
            compile(value);
            if (!ok) return;
        }
        emit(Op::NewList, frozen ? 1 : 0,
             static_cast<uint16_t>(values.size()),
             static_cast<uint32_t>(values.size()), loc_of(node));
    }

    void compile_dict(ast *node) {
        struct dict_node *entry = (struct dict_node *)node;
        std::vector<ast *> keys;
        std::vector<ast *> values;
        for (; entry; entry = (struct dict_node *)entry->next) {
            if (!entry->key || !entry->value) continue;
            keys.push_back(entry->key);
            values.push_back(entry->value);
        }
        for (size_t i = 0; i < keys.size(); ++i) {
            compile(keys[i]);
            compile(values[i]);
            if (!ok) return;
        }
        emit(Op::NewDict, 0, static_cast<uint16_t>(keys.size()),
             static_cast<uint32_t>(keys.size()), loc_of(node));
    }

    static struct_def *resolve_named_struct(const TypeNode *type) {
        if (!type || type->kind != TYPE_NAMED)
            return nullptr;
        std::string name = type->name;
        std::string module;
        const std::size_t dot = name.rfind('.');
        if (dot != std::string::npos) {
            module = name.substr(0, dot);
            name = name.substr(dot + 1);
        }
        struct_def *def = nullptr;
        if (!module.empty()) {
            def = structtype_find_struct(module.c_str(), name.c_str());
            if (!def)
                def = structtype_find_struct_by_name(
                    module.c_str(), name.c_str(), nullptr);
        }
        if (!def)
            def = structtype_find_struct(type->source.c_str(),
                                         type->name.c_str());
        if (!def)
            def = structtype_find_struct_by_name(NULL, name.c_str(), nullptr);
        return def;
    }

    const TypeNode *unwrap_ref_node(const TypeNode *type) {
        while (type && type->kind == TYPE_REF) {
            if (!type->args.empty()) {
                type = type->args[0];
                continue;
            }
            if (!type->name.empty())
                return type_named(type->source.c_str(),
                                  type->name.c_str());
            return nullptr;
        }
        return type;
    }

    /* Static type of a receiver expression.  Supports the lvalue chains the
     * compiler can describe without running user code. */
    const TypeNode *receiver_type(ast *node) {
        if (!node)
            return nullptr;
        if (const TypeNode *fact = recorded_type_fact(node))
            return fact;
        if (node->nodetype == 'N') {
            const char *name = ((struct symref *)node)->name;
            const struct type_constraint *type = nullptr;
            int slot = slot_fast_path ? find_slot(name) : -1;
            if (slot >= 0) {
                auto inferred = slot_static_types.find(
                    static_cast<uint32_t>(slot));
                if (inferred != slot_static_types.end())
                    type = &inferred->second;
            }
            if (!type && slot >= 0 && (size_t)slot < ir.slots.size())
                type = &ir.slots[(size_t)slot].type;
            if (!type) {
                int upvalue = upvalue_index(name);
                if (upvalue >= 0 &&
                    (size_t)upvalue < ir.upvalue_types.size())
                    type = &ir.upvalue_types[(size_t)upvalue];
            }
            if (!type) {
                slot = param_fast_path ? param_index(name) : -1;
                if (slot >= 0 && (size_t)slot < param_types.size())
                    type = param_types[(size_t)slot];
                else {
                    auto inferred = decl_static_types.find(name);
                    if (inferred != decl_static_types.end())
                        type = &inferred->second;
                    if (!type) {
                        for (const ski::bc::DeclDesc &decl : ir.decls)
                            if (decl.name == name) {
                                type = &decl.type;
                                break;
                            }
                    }
                    /* Statements compile one at a time, so a global declared
                     * by an earlier statement is only visible through the
                     * runtime scope. */
                    if (!type) {
                        if (struct symbol *sym = lookupsym(name)) {
                            if (sym->type.kind != TYPE_ANY)
                                type = &sym->type;
                        }
                    }
                }
            }
            return type ? type_from_constraint(type) : nullptr;
        }
        if (node->nodetype == 'j') {
            const TypeNode *base =
                unwrap_ref_node(receiver_type(node->l));
            const char *field = literal_string(node->r);
            if (!base || base->kind != TYPE_NAMED || !field)
                return nullptr;
            struct_def *def = resolve_named_struct(base);
            if (!def)
                return nullptr;
            int index = structtype_field_index(def, field);
            if (index < 0 || (size_t)index >= def->fields.size())
                return nullptr;
            return type_from_constraint(&def->fields[(size_t)index].type);
        }
        if (node->nodetype == 'C') {
            const struct type_constraint *ret =
                resolved_call_return_type((const struct ufncall *)node);
            return ret ? type_from_constraint(ret) : nullptr;
        }
        if (node->nodetype == NODE_REF_TARGET) {
            /* `r.*` keeps the ref type here; method lookup unwraps it. */
            return receiver_type(node->l);
        }
        if (node->nodetype == NODE_CAST) {
            struct cast_node *cast = (struct cast_node *)node;
            return cast->type ? type_from_constraint(cast->type) : nullptr;
        }
        if (node->nodetype == 'G') {
            const TypeNode *base = receiver_type(node->l);
            if (!base)
                return nullptr;
            switch (base->kind) {
                case TYPE_LIST:
                case TYPE_DEQUE:
                case TYPE_SET:
                case TYPE_HEAP:
                    return type_element(base, 0);
                case TYPE_DICT:
                    return type_element(base, 1);
                case TYPE_STRING:
                    return ski::typecheck::type_builtin(TYPE_CHAR);
                case TYPE_BYTES:
                    return ski::typecheck::type_builtin(TYPE_BYTE);
                default:
                    return nullptr;
            }
        }
        return nullptr;
    }

    /* Optional guarded field index hint for GET_FIELD_NAME.  The runtime
     * verifies the struct field name at this index and falls back to the
     * full lookup on any mismatch, so stale inference stays safe. */
    uint32_t field_index_hint(ast *base, const char *field) {
        if (!base || !field || !*field)
            return 0;
        const TypeNode *type = unwrap_ref_node(receiver_type(base));
        if (!type || type->kind != TYPE_NAMED)
            return 0;
        struct_def *def = resolve_named_struct(type);
        if (!def)
            return 0;
        int index = structtype_field_index(def, field);
        if (index < 0 || index >= 0xFFFF)
            return 0;
        return static_cast<uint32_t>(index + 1);
    }

    /* Borrow the runtime value of a simple field chain for compile-time
     * method resolution.  Never duplicates. */
    value_t *borrow_receiver_value(ast *node) {
        if (!node)
            return nullptr;
        if (node->nodetype == 'N') {
            struct symbol *sym = lookupsym(((struct symref *)node)->name);
            return sym ? sym->val : nullptr;
        }
        if (node->nodetype != 'j')
            return nullptr;
        value_t *base = borrow_receiver_value(node->l);
        if (!base)
            return nullptr;
        const char *field = literal_string(node->r);
        if (!field)
            return nullptr;
        struct_def *def = nullptr;
        struct_payload *payload = nullptr;
        if (base->type == T_struct) {
            struct struct_value_t *sv = (struct struct_value_t *)base;
            def = sv->def;
            payload = sv->payload.get();
        } else if (is_ref_value(base)) {
            ref_object *object = ref_target(base);
            if (object && object->def) {
                def = object->def;
                payload = object->payload.get();
            }
        }
        if (!def || !payload)
            return nullptr;
        int index = structtype_field_index(def, field);
        if (index < 0 || (size_t)index >= payload->fields.size())
            return nullptr;
        return payload->fields[(size_t)index];
    }

    bool inout_method_call(ast *receiver, const char *method_name) {
        if (!method_name)
            return false;
        const TypeNode *type = unwrap_ref_node(receiver_type(receiver));
        if (!type || type->kind != TYPE_NAMED)
            return false;
        struct_def *def = resolve_named_struct(type);
        if (!def) {
            if (enum_def *ed = structtype_find_enum(
                    type->source.c_str(), type->name.c_str())) {
                ski::intrusive_ptr<function_def> method =
                    structtype_method(ed, method_name);
                return method &&
                       structtype_method_self_is_inout(method.get());
            }
            value_t *runtime = borrow_receiver_value(receiver);
            if (runtime && runtime->type == T_struct) {
                def = ((struct struct_value_t *)runtime)->def;
            } else if (runtime && runtime->type == T_enum) {
                enum_def *ed = ((struct enum_value_t *)runtime)->def;
                ski::intrusive_ptr<function_def> method =
                    structtype_method(ed, method_name);
                return method &&
                       structtype_method_self_is_inout(method.get());
            }
            if (!def)
                return false;
        }
        ski::intrusive_ptr<function_def> method =
            structtype_method(def, method_name);
        return method && structtype_method_self_is_inout(method.get());
    }

    bool receiver_is_protocol(ast *receiver) {
        const TypeNode *type = unwrap_ref_node(receiver_type(receiver));
        return type && type->kind == TYPE_NAMED &&
               structtype_find_protocol(type->source.c_str(),
                                        type->name.c_str()) != nullptr;
    }

    void compile_place_store(Op op, struct symref *ref, SourceLoc here) {
        const char *name = ref->name;
        int slot = slot_fast_path ? find_slot(name) : -1;
        if (slot >= 0) {
            emit(op, 0, 0, static_cast<uint32_t>(slot), here);
            return;
        }
        slot = param_fast_path ? param_index(name) : -1;
        if (slot >= 0) {
            emit(op, 1, 0, static_cast<uint32_t>(slot), here);
            return;
        }
        int upvalue = upvalue_index(name);
        if (upvalue >= 0) {
            emit(op, 2, 0, static_cast<uint32_t>(upvalue), here);
            return;
        }
        int global = global_index(name);
        uint32_t index = add_name(name ? name : "");
        if (global >= 0)
            emit(op, 3, static_cast<uint16_t>(global), index, here);
        else
            emit(op, 4, 0, index, here);
    }

    void compile_store_back(struct symref *ref, SourceLoc here) {
        compile_place_store(Op::StoreBack, ref, here);
    }

    void compile_store_result_back(struct symref *ref, SourceLoc here) {
        compile_place_store(Op::StoreResultBack, ref, here);
    }

    static bool inplace_method_name(const char *name) {
        if (!name)
            return false;
        constexpr const char suffix[] = "_in_place";
        const std::size_t suffix_len = sizeof(suffix) - 1;
        const std::size_t len = std::strlen(name);
        return len > suffix_len &&
               std::strcmp(name + len - suffix_len, suffix) == 0;
    }

    /* Store the call result back only when it is not null: a builtin
     * in-place method returns the updated container, while an `&self`
     * mutator usually returns null after the token already wrote back. */
    void compile_guarded_store_result_back(struct symref *ref, SourceLoc here) {
        emit(Op::Dup, 0, 0, 0, here);
        struct type_constraint null_type = any_type_constraint();
        null_type.kind = TYPE_NULL;
        const uint32_t null_constant = add_type(&null_type);
        emit(Op::IsType, 0, 0, null_constant, here);
        const size_t skip = emit_jump(Op::JumpIfTrue, here);
        compile_store_result_back(ref, here);
        patch(skip, ir.code.size());
        /* Keep the merge target a real instruction. */
        emit(Op::Dup, 0, 0, 0, here);
        emit(Op::Pop, 0, 0, 0, here);
    }

    void compile_guarded_store_result_back_place(uint32_t descriptor,
                                                 SourceLoc here) {
        emit(Op::Dup, 0, 0, 0, here);
        struct type_constraint null_type = any_type_constraint();
        null_type.kind = TYPE_NULL;
        const uint32_t null_constant = add_type(&null_type);
        emit(Op::IsType, 0, 0, null_constant, here);
        const size_t skip = emit_jump(Op::JumpIfTrue, here);
        emit(Op::StoreResultBackPlace, 0, 0, descriptor, here);
        patch(skip, ir.code.size());
        emit(Op::Dup, 0, 0, 0, here);
        emit(Op::Pop, 0, 0, 0, here);
    }

    uint32_t hidden_slot(const std::string &name) {
        uint32_t slot = add_slot(name.c_str(), nullptr, false);
        if (!slot_scopes.empty()) {
            slot_scopes.back().names[name] = static_cast<int>(slot);
            slot_scopes.back().declared.push_back(static_cast<int>(slot));
        }
        return slot;
    }

    /* `place.method(args)` where place is a field/index chain: evaluate the
     * place once into hidden slots, call the method, then write the final
     * receiver back through the saved place. */
    bool compile_inout_place(ufncall *call, const std::vector<ast *> &args,
                             const char *method_name, SourceLoc here,
                             bool required) {
        if (!slot_fast_path) {
            if (required)
                fail("&self receiver requires slots");
            return false;
        }
        std::vector<ast_lvalue_step> steps;
        ast *base = nullptr;
        if (!ast_decompose_lvalue(call->callee->l, steps, base) ||
            !base || base->nodetype != 'N' || steps.empty()) {
            if (required)
                fail("&self receiver is not an assignable place");
            return false;
        }
        std::vector<bool> fields;
        std::vector<bool> slices;
        fields.reserve(steps.size());
        slices.reserve(steps.size());
        for (const ast_lvalue_step &step : steps) {
            fields.push_back(step.kind == AST_LVALUE_FIELD);
            slices.push_back(step.kind == AST_LVALUE_SLICE);
        }
        /* An unresolved base is still a usable place: image entry statements
         * compile one at a time, before the runtime scope of earlier
         * statements is visible here.  The StoreBackPlace below is a no-op
         * unless the method turns out to be `&self`, and then the base is
         * resolved by name when it executes.  Type names (`Enum.Variant`) are
         * not places: those reads go through GetFieldOrEnum. */
        if (!required && !name_is_resolved(((struct symref *)base)->name) &&
            name_is_type(((struct symref *)base)->name))
            return false;
        /* A namespace member (`std.dict.has`) is not a writable place: the
         * call result must never be stored into the module namespace. */
        if (!required) {
            struct value_t *base_value = borrow_receiver_value(base);
            if (base_value && base_value->type == T_dict &&
                ((struct dict_value_t *)base_value)->payload->is_namespace)
                return false;
        }
        uint32_t const_key = UINT32_MAX;
        bool const_single = false;
        if (steps.size() == 1 && steps[0].kind != AST_LVALUE_SLICE) {
            if (steps[0].kind == AST_LVALUE_FIELD) {
                const char *field = literal_string(steps[0].expr);
                if (field) {
                    value_t *key = newstrval(field);
                    const_key = add_value(key);
                    freeval(key);
                    const_single = true;
                }
            } else if (value_t *key = fold_node(steps[0].expr)) {
                const_key = add_value(key);
                freeval(key);
                const_single = true;
            }
        }
        /* Only the index values need to be saved: the base symbol is
         * re-resolved when writing back.  A single foldable constant key is
         * carried in the descriptor and reloaded for the read, so no hidden
         * slot is needed. */
        std::vector<uint32_t> index_slots;
        if (!const_single) {
            index_slots.reserve(steps.size());
            for (size_t i = 0; i < steps.size(); ++i) {
                const std::string index_name =
                    "$inout_index" + std::to_string(hidden_slot_counter++);
                index_slots.push_back(hidden_slot(index_name));
            }
            for (uint32_t slot : index_slots) {
                emit_null(here);
                emit(Op::DefineSlot, 1, 0, slot, here);
                emit(Op::Pop, 0, 0, 0, here);
            }
            for (size_t i = 0; i < steps.size(); ++i) {
                if (steps[i].kind == AST_LVALUE_SLICE) {
                    /* A slice step's index value is the [start, stop, step]
                     * descriptor used by the read and write paths. */
                    struct ast *bounds[3] = {steps[i].start, steps[i].stop,
                                             steps[i].step};
                    for (struct ast *bound : bounds) {
                        if (bound)
                            compile(bound);
                        else
                            emit_null(here);
                        if (!ok) return false;
                    }
                    emit(Op::NewList, 0, 3, 3, here);
                } else {
                    compile(steps[i].expr);
                    if (!ok) return false;
                }
                emit(Op::StoreSlot, 0, 0, index_slots[i], here);
                emit(Op::Pop, 0, 0, 0, here);
            }
        }

        compile(base);
        if (!ok) return false;
        for (size_t i = 0; i < steps.size(); ++i) {
            if (fields[i]) {
                const char *field = literal_string(steps[i].expr);
                uint32_t name = add_name(field ? field : "");
                emit(Op::GetFieldName, 0, 0, name, here);
            } else if (slices[i]) {
                /* Rebuild the slice read from the saved bounds. */
                emit(Op::LoadConst, 0, 0, add_builtin_value(B_slice), here);
                emit(Op::Swap, 0, 0, 0, here);
                for (int bound = 0; bound < 3; ++bound) {
                    emit(Op::LoadSlot, 0, 0, index_slots[i], here);
                    value_t *offset = newintval(bound);
                    uint32_t offset_index = add_value(offset);
                    freeval(offset);
                    emit(Op::LoadConst, 0, 0, offset_index, here);
                    emit(Op::GetIndex, 0, 0, 0, here);
                }
                emit(Op::Call, 0, 4, 4, here);
            } else {
                if (const_single)
                    emit(Op::LoadConst, 0, 0, const_key, here);
                else
                    emit(Op::LoadSlot, 0, 0, index_slots[i], here);
                emit(Op::GetIndex, 0, 0, 0, here);
            }
        }

        for (ast *arg : args) {
            compile(arg);
            if (!ok) return false;
            ++call_cleanup.back();
        }
        const uint32_t method_index = add_name(method_name);
        emit(Op::CallMethod, 1, static_cast<uint16_t>(args.size()),
             method_index, here);

        ski::bc::StoreBackDesc desc;
        desc.index_desc = add_index_for_base(
            ((struct symref *)base)->name, fields, slices);
        if (const_single)
            ir.index_ops[desc.index_desc].const_key = const_key;
        desc.index_slots = index_slots;
        ir.store_back_descs.push_back(std::move(desc));
        const uint32_t descriptor =
            static_cast<uint32_t>(ir.store_back_descs.size() - 1);
        emit(Op::StoreBackPlace, 0, 0, descriptor, here);
        if (inplace_method_name(method_name))
            compile_guarded_store_result_back_place(descriptor, here);
        return true;
    }

    /* `place.in_place_method(...)`: save the index values, read the
     * receiver, call, then write the result back through the saved place. */
    void compile_inplace_place_call(ufncall *call,
                                    const std::vector<ast *> &args,
                                    SourceLoc here) {
        (void)call;
        if (!slot_fast_path) {
            fail("in-place receiver requires slots");
            return;
        }
        std::vector<ast_lvalue_step> steps;
        ast *base = nullptr;
        if (!ast_decompose_lvalue(args[0], steps, base) || !base ||
            base->nodetype != 'N' || steps.empty()) {
            fail("in-place receiver is not an assignable place");
            return;
        }
        std::vector<bool> fields;
        std::vector<bool> slices;
        fields.reserve(steps.size());
        slices.reserve(steps.size());
        for (const ast_lvalue_step &step : steps) {
            fields.push_back(step.kind == AST_LVALUE_FIELD);
            slices.push_back(step.kind == AST_LVALUE_SLICE);
        }
        uint32_t const_key = UINT32_MAX;
        bool const_single = false;
        if (steps.size() == 1 && steps[0].kind != AST_LVALUE_SLICE) {
            if (steps[0].kind == AST_LVALUE_FIELD) {
                const char *field = literal_string(steps[0].expr);
                if (field) {
                    value_t *key = newstrval(field);
                    const_key = add_value(key);
                    freeval(key);
                    const_single = true;
                }
            } else if (value_t *key = fold_node(steps[0].expr)) {
                const_key = add_value(key);
                freeval(key);
                const_single = true;
            }
        }
        std::vector<uint32_t> index_slots;
        if (!const_single) {
            index_slots.reserve(steps.size());
            for (size_t i = 0; i < steps.size(); ++i) {
                const std::string index_name =
                    "$inplace_index" + std::to_string(hidden_slot_counter++);
                index_slots.push_back(hidden_slot(index_name));
            }
            for (uint32_t slot : index_slots) {
                emit_null(here);
                emit(Op::DefineSlot, 1, 0, slot, here);
                emit(Op::Pop, 0, 0, 0, here);
            }
            for (size_t i = 0; i < steps.size(); ++i) {
                if (steps[i].kind == AST_LVALUE_SLICE) {
                    struct ast *bounds[3] = {steps[i].start, steps[i].stop,
                                             steps[i].step};
                    for (struct ast *bound : bounds) {
                        if (bound)
                            compile(bound);
                        else
                            emit_null(here);
                        if (!ok) return;
                    }
                    emit(Op::NewList, 0, 3, 3, here);
                } else {
                    compile(steps[i].expr);
                    if (!ok) return;
                }
                emit(Op::StoreSlot, 0, 0, index_slots[i], here);
                emit(Op::Pop, 0, 0, 0, here);
            }
        }
        compile(base);
        if (!ok) return;
        for (size_t i = 0; i < steps.size(); ++i) {
            if (fields[i]) {
                const char *field = literal_string(steps[i].expr);
                uint32_t name = add_name(field ? field : "");
                emit(Op::GetFieldName, 0, 0, name, here);
            } else if (slices[i]) {
                emit(Op::LoadConst, 0, 0, add_builtin_value(B_slice), here);
                emit(Op::Swap, 0, 0, 0, here);
                for (int bound = 0; bound < 3; ++bound) {
                    emit(Op::LoadSlot, 0, 0, index_slots[i], here);
                    value_t *offset = newintval(bound);
                    uint32_t offset_index = add_value(offset);
                    freeval(offset);
                    emit(Op::LoadConst, 0, 0, offset_index, here);
                    emit(Op::GetIndex, 0, 0, 0, here);
                }
                emit(Op::Call, 0, 4, 4, here);
            } else {
                if (const_single)
                    emit(Op::LoadConst, 0, 0, const_key, here);
                else
                    emit(Op::LoadSlot, 0, 0, index_slots[i], here);
                emit(Op::GetIndex, 0, 0, 0, here);
            }
        }
        for (size_t i = 1; i < args.size(); ++i) {
            compile(args[i]);
            if (!ok) return;
            ++call_cleanup.back();
        }
        emit(Op::Call, 0, static_cast<uint16_t>(args.size()),
             static_cast<uint32_t>(args.size()), here);

        ski::bc::StoreBackDesc desc;
        desc.index_desc = add_index_for_base(
            ((struct symref *)base)->name, fields, slices);
        if (const_single)
            ir.index_ops[desc.index_desc].const_key = const_key;
        desc.index_slots = index_slots;
        ir.store_back_descs.push_back(std::move(desc));
        emit(Op::StoreResultBackPlace, 0, 0,
             static_cast<uint32_t>(ir.store_back_descs.size() - 1),
             here);
    }

    void compile_call(ast *node, bool tail = false) {
        struct ufncall *call = (struct ufncall *)node;
        /* `a?.b()` short-circuits the whole call: a null base skips the
         * argument evaluation and yields null.  Only the plain call form is
         * handled here; spread and launch calls keep the generic path. */
        if (!call->launch && !call->raw_async && !call->inplace_method &&
            call->callee && call->callee->nodetype == NODE_OPTIONAL_CHAIN) {
            std::vector<ast *> chain_args;
            collect_chain(call->args, chain_args);
            bool chain_spread = false;
            for (ast *arg : chain_args) {
                if (arg && arg->nodetype == 'x') {
                    chain_spread = true;
                    break;
                }
            }
            if (!chain_spread) {
                const bool chain_return = tail;
                compile(call->callee);
                if (!ok) return;
                emit(Op::Dup, 0, 0, 0, loc_of(node));
                struct type_constraint null_type = any_type_constraint();
                null_type.kind = TYPE_NULL;
                uint32_t null_constant = add_type(&null_type);
                emit(Op::IsType, 0, 0, null_constant, loc_of(node));
                size_t jump_null = emit_jump(Op::JumpIfTrue, loc_of(node));
                for (ast *arg : chain_args) {
                    compile(arg);
                    if (!ok) return;
                }
                uint32_t descriptor = add_call_desc(
                    std::vector<bool>(chain_args.size(), false),
                    std::vector<std::shared_ptr<
                        const struct type_constraint>>());
                const uint8_t chain_flags =
                    static_cast<uint8_t>((call->launch ? 1 : 0) |
                                         (call->awaited ? 2 : 0));
                emit(Op::CallSpread, chain_flags, 0, descriptor,
                     loc_of(node));
                size_t jump_end = emit_jump(Op::Jump, loc_of(node));
                patch(jump_null, ir.code.size());
                emit(Op::Pop, 0, 0, 0, loc_of(node));
                emit_null(loc_of(node));
                patch(jump_end, ir.code.size());
                if (chain_return)
                    emit(Op::Return, 0, 0, 0, loc_of(node));
                return;
            }
        }
        /* `return launch f()` still needs the Return after the launch Call. */
        bool return_value = tail;
        if (call->launch)
            tail = false;
        /* An `&self` method must keep its frame until Return publishes the
         * final receiver, so tail-call elimination is disabled. */
        if (inout_receiver)
            tail = false;
        if (call->inplace_method)
            tail = false;
        std::vector<ast *> args;
        collect_chain(call->args, args);
        call_cleanup.push_back(0);

        /* Bit 4 marks a compiler-resolved raw async builtin call.  It must not
         * also carry the launch bit: the builtin itself returns the inner
         * task, so no outer fiber is started. */
        const uint8_t call_flags =
            call->raw_async ? 4
                            : static_cast<uint8_t>(
                                  (call->launch ? 1 : 0) |
                                  (call->awaited ? 2 : 0));

        bool has_spread = false;
        for (ast *arg : args) {
            if (arg && arg->nodetype == 'x') {
                has_spread = true;
                break;
            }
        }

        /* Explicit type arguments of a generic call (f[int](...)).  The
         * checker erases them from the callee expression but keeps them on
         * the call node so the callee frame can bind them.  Spread calls are
         * not rewritten by the checker, so fall back to the bracket node. */
        struct generic_type_arg *call_type_args = call->type_args;
        if (!call_type_args && call->callee &&
            call->callee->nodetype == NODE_GENERIC_APPLY) {
            struct generic_apply_node *generic =
                (struct generic_apply_node *)call->callee;
            call_type_args = generic->type_args;
        }

        /* `obj.method(args)` avoids materializing a bound method value.
         * Spread and launch calls keep the generic path.  Tail calls normally
         * do too, except for `length`/`iter`: a generic field lookup cannot
         * turn those names into built-in methods on container values. */
        const char *method_name = nullptr;
        bool member_call = false;
        bool method_was_tail = false;
        const bool simple_spread_receiver =
            !has_spread || (call->callee && call->callee->nodetype == 'j' &&
                            call->callee->l &&
                            call->callee->l->nodetype == 'N');
        if (!call->launch && simple_spread_receiver && call->callee &&
            call->callee->nodetype == 'j' && args.size() <= 0xFFFF) {
            method_name = literal_string(call->callee->r);
            if (method_name) {
                const bool builtin_fallback =
                    std::strcmp(method_name, "length") == 0 ||
                    std::strcmp(method_name, "iter") == 0;
                ast *base = call->callee->l;
                bool qualified_constructor = false;
                if (std::strcmp(method_name, "new") == 0) {
                    std::string type_path;
                    if (ski::ast_analysis::ast_name_path(base, type_path)) {
                        if (type_path.find('.') != std::string::npos) {
                            structtype_lookup_result lookup;
                            std::string error;
                            std::string used_source;
                            qualified_constructor =
                                lookup_qualified(type_path, lookup, error,
                                                 used_source) ==
                                    STRUCTTYPE_LOOKUP_FOUND &&
                                lookup.kind == STRUCTTYPE_LOOKUP_STRUCT;
                        } else if (structtype_find_struct_by_name(
                                       NULL, type_path.c_str(), NULL)) {
                            qualified_constructor = true;
                        }
                    }
                }
                bool tail_member = false;
                if (tail) {
                    const TypeNode *rt = receiver_type(base);
                    if (rt) {
                        const TypeNode *inner = unwrap_ref_node(rt);
                        if (inner && inner->kind == TYPE_NAMED &&
                            structtype_find_protocol(
                                inner->source.c_str(),
                                inner->name.c_str()))
                            tail_member = true;
                    }
                    if (!tail_member)
                        tail_member = inout_method_call(base, method_name);
                    /* In-place methods need the member-call form so their
                     * result can be stored back to the receiver place. */
                    if (!tail_member && inplace_method_name(method_name))
                        tail_member = true;
                }
                if (builtin_fallback) {
                    member_call = true;
                    method_was_tail = tail;
                } else if (!tail || tail_member) {
                    /* Keep unresolved names on the member-call path: the VM
                     * resolves them at runtime, and a StoreBack after the call
                     * can then write an `&self` receiver back.  `Type.new`
                     * may be compiled before the type registry knows the
                     * declaration (for example while serializing a module
                     * body); unresolved simple bases go through
                     * GET_FIELD_OR_ENUM so runtime can resolve either a value
                     * or a constructor. */
                    bool unresolved_new_type = false;
                    if (std::strcmp(method_name, "new") == 0 && base) {
                        if (base->nodetype == 'N') {
                            const char *base_name =
                                ((struct symref *)base)->name;
                            if (base_name && !name_is_resolved(base_name))
                                unresolved_new_type = true;
                        } else {
                            std::string path;
                            if (ski::ast_analysis::ast_name_path(base, path) &&
                                unresolved_type_path_root(path))
                                unresolved_new_type = true;
                        }
                    }
                    member_call =
                        !qualified_constructor && !unresolved_new_type;
                    method_was_tail = tail;
                }
            }
        }
        if (member_call) {
            const bool inout_call =
                inout_method_call(call->callee->l, method_name);
            const TypeNode *receiver_static =
                receiver_type(call->callee->l);
            /* A protocol receiver can dispatch to an `&self` method at
             * runtime, so keep a conditional StoreBack for it.  An `any`
             * receiver is equally uncertain: the chain may hide an inout
             * method behind an imprecise element type. */
            if (!has_spread && call->callee->l &&
                call->callee->l->nodetype != 'N' &&
                call->callee->l->nodetype != NODE_REF_TARGET) {
                const bool known =
                    receiver_static != nullptr &&
                    receiver_static->kind != TYPE_ANY;
                if (inout_call || !known ||
                    receiver_is_protocol(call->callee->l)) {
                    if (compile_inout_place(call, args, method_name,
                                            loc_of(node), inout_call)) {
                        if (tail)
                            emit(Op::Return, 0, 0, 0, loc_of(node));
                        call_cleanup.pop_back();
                        return;
                    }
                }
            }
            const bool storable_receiver =
                call->callee->l && call->callee->l->nodetype == 'N';
            const TypeNode *storable_type =
                storable_receiver
                    ? unwrap_ref_node(receiver_type(call->callee->l))
                    : nullptr;
            const bool resolved =
                storable_type != nullptr &&
                storable_type->kind != TYPE_ANY;
            /* An unresolved receiver keeps a runtime StoreBack: it is a
             * no-op unless the method turns out to be `&self`. */
            const bool write_back =
                storable_receiver &&
                (inout_call || !resolved ||
                 receiver_is_protocol(call->callee->l));
            const bool ref_receiver =
                receiver_static && receiver_static->kind == TYPE_REF;
            /* `r.*.method()` reads a snapshot.  For an `&self` method the
             * updated receiver must be written back through the ref, exactly
             * like the AST backend's assign_ref_target path. */
            const bool ref_target_receiver =
                slot_fast_path && call->callee->l &&
                call->callee->l->nodetype == NODE_REF_TARGET;
            if (has_spread) {
                /* Spread method calls keep the receiver expression on the
                 * value stack and acquire a caller-owned write-back token for
                 * `&self`, exactly like the fixed-arity CallMethod path. */
                compile(call->callee->l);
                if (!ok)
                    return;
                ++call_cleanup.back();
                std::vector<bool> spread_flags;
                spread_flags.reserve(args.size());
                for (ast *arg : args) {
                    if (arg && arg->nodetype == 'x') {
                        compile(((struct spread_node *)arg)->value);
                        spread_flags.push_back(true);
                    } else {
                        compile(arg);
                        spread_flags.push_back(false);
                    }
                    if (!ok)
                        return;
                    ++call_cleanup.back();
                }
                uint32_t descriptor = add_call_desc(
                    std::move(spread_flags),
                    call_type_args
                        ? collect_type_args(call_type_args)
                        : std::vector<std::shared_ptr<
                              const struct type_constraint>>(),
                    method_name ? method_name : "", write_back);
                emit(Op::CallSpread, call_flags, 0, descriptor,
                     loc_of(node));
                if (write_back && !(inout_call && ref_receiver))
                    compile_store_back((struct symref *)call->callee->l,
                                       loc_of(node));
                call_cleanup.pop_back();
                if (tail || (!tail && return_value))
                    emit(Op::Return, 0, 0, 0, loc_of(node));
                return;
            }
            uint32_t ref_target_slot = UINT32_MAX;
            uint32_t ref_result_slot = UINT32_MAX;
            if (ref_target_receiver) {
                /* Keep the ref and the call's write-back value in hidden
                 * slots, then read the receiver through a snapshot. */
                ref_target_slot = hidden_slot(
                    "$inout_ref_target" +
                    std::to_string(hidden_slot_counter++));
                ref_result_slot = hidden_slot(
                    "$inout_ref_result" +
                    std::to_string(hidden_slot_counter++));
                const uint32_t slots[2] = {ref_target_slot, ref_result_slot};
                for (uint32_t slot : slots) {
                    emit_null(loc_of(node));
                    emit(Op::DefineSlot, 1, 0, slot, loc_of(node));
                    emit(Op::Pop, 0, 0, 0, loc_of(node));
                }
                compile(call->callee->l->l);
                if (!ok) return;
                emit(Op::StoreSlot, 0, 0, ref_target_slot, loc_of(node));
                emit(Op::Pop, 0, 0, 0, loc_of(node));
                emit(Op::LoadSlot, 0, 0, ref_target_slot, loc_of(node));
                emit(Op::LoadConst, 0, 0,
                     add_builtin_value(B_ref_snapshot), loc_of(node));
                emit(Op::Swap, 0, 0, 0, loc_of(node));
                emit(Op::Call, 0, 1, 1, loc_of(node));
            } else {
                compile(call->callee->l);
            }
            if (!ok) return;
            ++call_cleanup.back();
            for (ast *arg : args) {
                compile(arg);
                if (!ok) return;
                ++call_cleanup.back();
            }
            const uint32_t method_index = add_name(method_name);
            emit(Op::CallMethod,
                 (write_back || ref_target_receiver) ? 1 : 0,
                 static_cast<uint16_t>(args.size()), method_index,
                 loc_of(node));
            if (ref_target_receiver) {
                /* Drain the token into the result slot, then write it back
                 * through the ref when the method really was `&self`. */
                emit(Op::StoreBack, 0, 0, ref_result_slot, loc_of(node));
                emit(Op::LoadSlot, 0, 0, ref_result_slot, loc_of(node));
                struct type_constraint null_type = any_type_constraint();
                null_type.kind = TYPE_NULL;
                const uint32_t null_constant = add_type(&null_type);
                emit(Op::IsType, 0, 0, null_constant, loc_of(node));
                const size_t skip = emit_jump(Op::JumpIfTrue, loc_of(node));
                emit(Op::LoadSlot, 0, 0, ref_target_slot, loc_of(node));
                emit(Op::LoadConst, 0, 0, add_builtin_value(B_ref_set),
                     loc_of(node));
                emit(Op::Swap, 0, 0, 0, loc_of(node));
                emit(Op::LoadSlot, 0, 0, ref_result_slot, loc_of(node));
                emit(Op::Call, 0, 2, 2, loc_of(node));
                emit(Op::Pop, 0, 0, 0, loc_of(node));
                patch(skip, ir.code.size());
                /* Keep the merge target a real instruction even when the
                 * call ends the BytecodeIr. */
                emit(Op::Dup, 0, 0, 0, loc_of(node));
                emit(Op::Pop, 0, 0, 0, loc_of(node));
            } else if (write_back && !(inout_call && ref_receiver)) {
                compile_store_back((struct symref *)call->callee->l,
                                   loc_of(node));
            }
            if (inplace_method_name(method_name) &&
                call->callee->l->nodetype == 'N')
                compile_guarded_store_result_back(
                    (struct symref *)call->callee->l, loc_of(node));
            call_cleanup.pop_back();
            if (method_was_tail && return_value)
                emit(Op::Return, 0, 0, 0, loc_of(node));
            return;
        }

        const bool simple_scalar_callee =
            call->callee && call->callee->nodetype == 'N' &&
            !has_spread && call_flags == 0 && !call->inplace_method &&
            call_type_args == nullptr;
        const bool maybe_scalar_self_call =
            call->scalar_self_call && simple_scalar_callee;
        bool maybe_scalar_direct_call = false;
        uint8_t direct_return_kind = 0;
        std::vector<uint8_t> direct_param_kinds;
        if (!maybe_scalar_self_call && simple_scalar_callee &&
            call->scalar_direct_code) {
            const function_code *target = call->scalar_direct_code;
            const bool target_shape =
                !target->variadic && !target->is_generator &&
                !target->is_method && target->generic_params.empty() &&
                target->nparams == target->required_params &&
                static_cast<uint32_t>(target->nparams) == args.size();
            if (target_shape) {
                const struct type_constraint *target_ret =
                    target->ret_type ? target->ret_type.get()
                                     : target->inferred_ret_type.get();
                const ski::bc::ScalarKind ret =
                    ski::bc::scalar_kind_from_constraint(target_ret);
                bool kinds_ok = ret != ski::bc::ScalarKind::None;
                if (kinds_ok) {
                    struct symlist *target_param = target->sl;
                    for (std::size_t i = 0; i < args.size(); ++i) {
                        if (!target_param) {
                            kinds_ok = false;
                            break;
                        }
                        const ski::bc::ScalarKind param_kind =
                            ski::bc::scalar_kind_from_constraint(
                                target_param->type);
                        if (param_kind == ski::bc::ScalarKind::None) {
                            kinds_ok = false;
                            break;
                        }
                        direct_param_kinds.push_back(
                            static_cast<uint8_t>(param_kind));
                        target_param = target_param->next;
                    }
                    if (target_param)
                        kinds_ok = false;
                }
                if (kinds_ok) {
                    direct_return_kind = static_cast<uint8_t>(ret);
                    maybe_scalar_direct_call = true;
                } else {
                    direct_param_kinds.clear();
                    std::uint8_t inferred_return = 0;
                    std::vector<std::uint8_t> inferred_params;
                    if (query_function_scalar_signature(
                            target, source, ir.package,
                            inferred_return, inferred_params) &&
                        inferred_params.size() == args.size()) {
                        direct_return_kind = inferred_return;
                        direct_param_kinds = std::move(inferred_params);
                        maybe_scalar_direct_call = true;
                    }
                }
            }
        }
        bool maybe_boxed_direct_call = false;
        if (!tail && !maybe_scalar_self_call && !maybe_scalar_direct_call &&
            simple_scalar_callee && call->scalar_direct_code) {
            const function_code *target = call->scalar_direct_code;
            if (!target->variadic && !target->is_generator &&
                !target->is_method && target->generic_params.empty() &&
                target->nparams == target->required_params &&
                static_cast<uint32_t>(target->nparams) == args.size()) {
                maybe_boxed_direct_call = true;
            }
        }
        if (maybe_scalar_self_call) {
            direct_param_kinds.clear();
        }
        scalar_callee_flag =
            maybe_scalar_self_call
                ? ski::bc::kInstrFlagScalarSelfCall
                : ((maybe_scalar_direct_call || maybe_boxed_direct_call)
                       ? ski::bc::kInstrFlagScalarDirectCall
                       : 0);
        scalar_callee_emitted = false;
        compile(call->callee);
        const bool scalar_self_call_ok =
            maybe_scalar_self_call && scalar_callee_emitted;
        const bool scalar_direct_call_ok =
            maybe_scalar_direct_call && scalar_callee_emitted;
        const bool boxed_direct_call_ok =
            maybe_boxed_direct_call && scalar_callee_emitted;
        scalar_callee_flag = 0;
        scalar_callee_emitted = false;
        if (!ok) return;
        ++call_cleanup.back();

        if (!has_spread) {
            if (call->inplace_method && !args.empty() && args[0] &&
                args[0]->nodetype != 'N') {
                compile_inplace_place_call(call, args, loc_of(node));
                call_cleanup.pop_back();
                if (return_value)
                    emit(Op::Return, 0, 0, 0, loc_of(node));
                return;
            }
            for (ast *arg : args) {
                compile(arg);
                if (!ok) return;
                ++call_cleanup.back();
            }
            if (!ok) return;
            uint32_t call_operand = static_cast<uint32_t>(args.size());
            uint16_t call_desc = 0;
            uint8_t flags = call_flags;
            const std::uint64_t exact_args =
                call->static_args | call->static_enforced_args;
            const bool has_call_desc =
                call_type_args != nullptr ||
                (exact_args != 0 && !tail);
            const bool need_call_desc =
                has_call_desc || scalar_direct_call_ok ||
                boxed_direct_call_ok;
            if (need_call_desc) {
                /* Keep the descriptor reachable: no tail call when the callee
                 * frame needs the type arguments or the exact-argument mask.
                 * ins.a carries the descriptor index. */
                if (call_type_args) {
                    tail = false;
                    flags |= 8;
                }
                if (exact_args != 0 && !tail)
                    flags |= 16;
                const uint32_t desc_index = add_call_desc(
                    {},
                    call_type_args ? collect_type_args(call_type_args)
                                   : std::vector<std::shared_ptr<
                                         const struct type_constraint>>(),
                    {}, false,
                    (flags & 16) ? exact_args : 0);
                call_desc = static_cast<uint16_t>(desc_index);
                if (boxed_direct_call_ok) {
                    ski::bc::CallDesc &desc = ir.call_descs[desc_index];
                    /* Marker for a statically resolved boxed direct call:
                     * scalar_return_kind == 0 keeps scalar backends out of
                     * the unboxed ABI while generic AOT uses the guarded
                     * named-call wrapper. */
                    desc.scalar_direct = true;
                    desc.scalar_return_kind = 0;
                    desc.scalar_param_kinds.clear();
                    flags |= ski::bc::kInstrFlagScalarDirectCall;
                } else if (scalar_direct_call_ok) {
                    ski::bc::CallDesc &desc = ir.call_descs[desc_index];
                    desc.scalar_direct = true;
                    desc.scalar_return_kind = direct_return_kind;
                    desc.scalar_param_kinds = direct_param_kinds;
                    flags |= ski::bc::kInstrFlagScalarDirectCall;
                }
            }
            if (scalar_self_call_ok)
                flags |= ski::bc::kInstrFlagScalarSelfCall;
            emit(tail ? Op::TailCall : Op::Call, flags,
                 need_call_desc ? call_desc
                                : static_cast<uint16_t>(args.size()),
                 call_operand, loc_of(node));
            if (call->inplace_method) {
                if (args.empty() || !args[0] || args[0]->nodetype != 'N') {
                    fail("in-place method requires a simple variable receiver");
                    return;
                }
                compile_store_result_back(
                    (struct symref *)args[0], loc_of(node));
            }
            call_cleanup.pop_back();
            if (!tail && return_value)
                emit(Op::Return, 0, 0, 0, loc_of(node));
            return;
        }

        std::vector<bool> spread;
        spread.reserve(args.size());
        for (ast *arg : args) {
            if (arg && arg->nodetype == 'x') {
                compile(((struct spread_node *)arg)->value);
                spread.push_back(true);
            } else {
                compile(arg);
                spread.push_back(false);
            }
            if (!ok) return;
            ++call_cleanup.back();
        }
        uint32_t descriptor = add_call_desc(
            std::move(spread), call_type_args
                                   ? collect_type_args(call_type_args)
                                   : std::vector<std::shared_ptr<
                                         const struct type_constraint>>());
        emit(Op::CallSpread, call_flags, 0, descriptor, loc_of(node));
        call_cleanup.pop_back();
        if (tail || (!tail && return_value))
            emit(Op::Return, 0, 0, 0, loc_of(node));
    }
};

} // namespace

BytecodeIrPtr ski_compile_statement(struct ast *statement,
                                 const std::string &package,
                                 std::string &error) {
    Compiler compiler(package);
    compiler.ir.name = "<top>";
    compiler.slot_fast_path = ski::compiler_analysis::can_use_slots(statement);
    compiler.compile(statement);
    if (!compiler.ok) {
        error = compiler.error.empty() ? "cannot compile statement"
                                       : compiler.error;
        return nullptr;
    }
    if (!finalize_ir(compiler.ir, error))
        return nullptr;
    return std::make_shared<const BytecodeIr>(std::move(compiler.ir));
}

BytecodeIrPtr ski_compile_default_expression(
    struct function_code *code, struct ast *expression, int index,
    const std::string &package, std::string &error) {
    if (!code || !expression) {
        error = "invalid default expression";
        return nullptr;
    }

    Compiler compiler(package);
    compiler.ir.name =
        (code->name.empty() ? std::string("<anonymous>") : code->name) +
        "$default" + std::to_string(index);
    for (struct symlist *param = code->sl; param; param = param->next) {
        compiler.param_names.push_back(
            param->sym && param->sym->name ? param->sym->name : "");
    }
    compiler.param_fast_path =
        !ski::compiler_analysis::has_local_declarations(expression);
    compiler.ir.param_names = compiler.param_names;
    /* Only parameters before this default are visible; the default BytecodeIr is
     * evaluated with the earlier argument values as its parameter frame. */
    compiler.ir.nparams = static_cast<std::uint32_t>(index);
    compiler.compile(expression);
    if (!compiler.ok) {
        error = compiler.error.empty() ? "cannot compile default expression"
                                       : compiler.error;
        return nullptr;
    }
    if (!finalize_ir(compiler.ir, error))
        return nullptr;
    return std::make_shared<const BytecodeIr>(std::move(compiler.ir));
}

static bool check_bytecode_ir_default_references(
    const ski::bc::BytecodeIr &ir,
    const std::vector<std::string> &forbidden,
    std::unordered_set<const struct function_code *> &visited,
    std::string &error) {
    for (const ski::bc::Instr &ins : ir.code) {
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        if (op != ski::bc::Op::LoadName &&
            op != ski::bc::Op::LoadGlobal)
            continue;
        if (ins.b >= ir.consts.size())
            continue;
        const ski::bc::Constant &constant = ir.consts[ins.b];
        if (constant.kind != ski::bc::ConstantKind::Name)
            continue;
        for (const std::string &name : forbidden) {
            if (constant.name == name) {
                error = "default value cannot reference " + name;
                return false;
            }
        }
    }

    for (const ski::bc::Constant &constant : ir.consts) {
        if (constant.kind != ski::bc::ConstantKind::Function ||
            !constant.function)
            continue;
        const struct function_code *code = constant.function.get();
        if (!visited.insert(code).second)
            continue;
        std::string compile_error;
        ski::bc::BytecodeIrPtr nested = ski_compile_function_body(
            const_cast<struct function_code *>(code), code->package,
            compile_error);
        if (!nested)
            continue;
        if (!check_bytecode_ir_default_references(*nested, forbidden, visited,
                                            error))
            return false;
    }
    return true;
}

bool ski_check_default_references(
    struct function_code *code, struct ast *expression,
    const std::vector<std::string> &forbidden,
    const std::string &package, std::string &error) {
    if (!code || !expression || forbidden.empty())
        return true;

    Compiler compiler(package);
    compiler.ir.name =
        (code->name.empty() ? std::string("<anonymous>") : code->name) +
        "$defaultcheck";
    for (struct symlist *param = code->sl; param; param = param->next) {
        compiler.param_names.push_back(
            param->sym && param->sym->name ? param->sym->name : "");
    }
    compiler.param_fast_path =
        !ski::compiler_analysis::has_local_declarations(expression);
    compiler.ir.param_names = compiler.param_names;
    compiler.inside_function = true;
    compiler.slot_fast_path = ski::compiler_analysis::can_use_slots(expression);
    if (compiler.slot_fast_path)
        compiler.slot_scopes.emplace_back();
    compiler.compile(expression);
    if (!compiler.ok)
        return true;

    std::unordered_set<const struct function_code *> visited;
    return check_bytecode_ir_default_references(compiler.ir, forbidden, visited,
                                          error);
}

std::shared_ptr<const compiled_pattern_set>
ski_compile_parameter_patterns(struct function_code *code,
                                 const std::string &package,
                                 std::string &error) {
    if (!code) {
        error = "invalid parameter pattern owner";
        return nullptr;
    }

    Compiler compiler(package);
    compiler.inside_function = true;
    compiler.source = code->source;
    compiler.ir.name =
        (code->name.empty() ? std::string("<anonymous>") : code->name) +
        "$patterns";

    std::shared_ptr<compiled_pattern_set> compiled =
        std::make_shared<compiled_pattern_set>();
    for (struct symlist *param = code->sl; param; param = param->next) {
        struct ast *pattern = symlist_pattern_ast(param);
        if (!pattern) {
            compiled->roots.push_back(UINT32_MAX);
            continue;
        }
        uint32_t index = compiler.add_pattern(pattern);
        if (!compiler.ok || index == UINT32_MAX) {
            error = compiler.error.empty() ? "cannot compile parameter pattern"
                                           : compiler.error;
            return nullptr;
        }
        compiled->roots.push_back(index);
    }

    if (!finalize_ir(compiler.ir, error))
        return nullptr;
    compiled->ir =
        std::make_shared<const BytecodeIr>(std::move(compiler.ir));
    return compiled;
}

namespace {

/*
 * Compile a function body into a VM ir.
 *
 * When `bind_param_patterns` is set, destructuring parameters are compiled
 * into the ir and their bindings get slots that the VM fills at frame
 * entry.  That keeps the call in the VM fast path instead of falling back to
 * the AST call sequence.  Returns NULL with `pattern_abort` set when the
 * parameter patterns cannot be represented, so the caller can retry without
 * them.
 */
BytecodeIrPtr compile_function_body_impl(struct function_code *code,
                                    const std::string &package,
                                    bool bind_param_patterns,
                                    bool &pattern_abort,
                                    std::string &error) {
    struct ast *body = function_body_ast(code);
    if (!code || !body) {
        error = "function has no body";
        return nullptr;
    }

    Compiler compiler(package);
    compiler.inside_function = true;
    compiler.source = code->source;
    compiler.ir.name = code->name;
    compiler.inout_receiver =
        code->sl && code->sl->inout_receiver;
    compiler.receiver_param_types.reserve(
        static_cast<std::size_t>(code->nparams));
    for (struct symlist *param = code->sl; param; param = param->next) {
        compiler.param_names.push_back(
            param->sym && param->sym->name ? param->sym->name : "");
        compiler.ir.param_types.push_back(
            param->type ? copy_type_constraint(param->type)
                        : any_type_constraint());
        compiler.ir.param_unannotated.push_back(param->type ? 0 : 1);
        if (param->inout_receiver && param->receiver_type_name) {
            struct type_constraint named{};
            named.kind = TYPE_NAMED;
            named.name = param->receiver_type_name;
            named.source = param->receiver_type_source;
            compiler.receiver_param_types.push_back(named);
            compiler.param_types.push_back(
                &compiler.receiver_param_types.back());
        } else {
            compiler.param_types.push_back(param->type);
        }
    }
    compiler.upvalue_names = code->upvalues;
    compiler.ir.upvalues = code->upvalues;
    compiler.ir.upvalue_types = code->upvalue_types;
    ski::compiler_analysis::collect_local_declared_names(body,
                                            compiler.declared_names);
    compiler.param_fast_path = true;
    compiler.slot_fast_path = ski::compiler_analysis::can_use_slots(body);
    if (compiler.slot_fast_path)
        compiler.slot_scopes.emplace_back();
    compiler.ir.inout_receiver =
        code->sl && code->sl->inout_receiver;
    compiler.ir.suppress_inout_capture =
        code->suppress_inout_capture;
    compiler.ir.params_direct = compiler.slot_fast_path;
    for (const std::string &name : compiler.param_names) {
        if (compiler.declared_names.contains(name)) {
            compiler.ir.params_direct = false;
            break;
        }
    }
    compiler.ir.nparams = static_cast<uint32_t>(code->nparams);
    compiler.ir.required_params =
        static_cast<uint32_t>(code->required_params);
    compiler.ir.variadic = code->variadic;
    compiler.ir.is_generator = code->is_generator;
    compiler.ir.is_method = code->is_method;
    if (code->is_method && code->sl && !code->sl->inout_receiver &&
        !code->method_owner_name.empty()) {
        structtype_lookup_result owner_lookup;
        std::string owner_error;
        if (structtype_lookup_type(
                code->method_owner_source.c_str(),
                code->method_owner_package.c_str(),
                code->method_owner_name.c_str(), owner_lookup,
                owner_error) == STRUCTTYPE_LOOKUP_FOUND &&
            owner_lookup.kind == STRUCTTYPE_LOOKUP_STRUCT &&
            owner_lookup.structure &&
            owner_lookup.structure->generic_params.empty() &&
            !owner_lookup.structure->fields.empty()) {
            std::vector<std::pair<std::string, ski::bc::ScalarKind>> fields;
            bool scalar_ok = true;
            for (const field_def &field : owner_lookup.structure->fields) {
                const ski::bc::ScalarKind kind =
                    ski::bc::scalar_kind_from_constraint(&field.type);
                if (field.name.empty() ||
                    kind == ski::bc::ScalarKind::None) {
                    scalar_ok = false;
                    break;
                }
                fields.emplace_back(field.name, kind);
            }
            if (scalar_ok)
                compiler.ir.scalar_method_receiver_fields =
                    std::move(fields);
        }
    }
    compiler.ir.def_line = body->line;
    compiler.ir.def_column = body->column;
    compiler.ir.param_names = compiler.param_names;
    compiler.ir.generic_params = code->generic_params;
    compiler.ir.generic_constraints = code->generic_constraints;
    compiler.ir.checks_return_type = code->ret_type != nullptr;
    if (code->ret_type)
        compiler.ir.return_type = *code->ret_type;

    if (bind_param_patterns) {
        bool any_pattern = false;
        for (struct symlist *param = code->sl; param;
             param = param->next) {
            if (param->has_pattern) {
                any_pattern = true;
                break;
            }
        }
        if (any_pattern && !compiler.slot_fast_path) {
            pattern_abort = true;
            return nullptr;
        }
        if (any_pattern) {
            std::vector<uint32_t> roots((size_t)code->nparams, UINT32_MAX);
            int index = 0;
            for (struct symlist *param = code->sl; param;
                 param = param->next, ++index) {
                if (!param->has_pattern)
                    continue;
                struct ast *pattern = symlist_pattern_ast(param);
                if (!pattern) {
                    /* The AST matcher already released this pattern. */
                    pattern_abort = true;
                    return nullptr;
                }
                uint32_t root = compiler.add_pattern(pattern);
                if (!compiler.ok || root == UINT32_MAX) {
                    pattern_abort = true;
                    return nullptr;
                }
                std::vector<std::string> bindings;
                ski::ast_analysis::collect_pattern_bindings(pattern, bindings);
                compiler.attach_pattern_slots(root, bindings, false);
                if ((size_t)index < roots.size())
                    roots[(size_t)index] = root;
            }
            compiler.ir.param_patterns = std::move(roots);
            compiler.ir.param_patterns_bound = true;
        }
    }

    compiler.compile(body);
    if (!compiler.ok) {
        error = compiler.error.empty() ? "cannot compile function"
                                       : compiler.error;
        return nullptr;
    }
    compiler.ir.may_need_type_env =
        bytecode_ir_may_need_type_env(code, compiler.ir);
    if (compiler.inout_receiver &&
        (compiler.ir.code.empty() ||
         static_cast<Op>(compiler.ir.code.back().op) != Op::Return)) {
        const SourceLoc here{body->line, body->column};
        compiler.emit_null(here);
        compiler.emit(Op::Return, 0, 0, 0, here);
    }
    for (const auto &entry : compiler.function_labels) {
        if (compiler.used_function_labels.contains(entry.first))
            continue;
        std::string message = "label " + entry.first + " is never used";
        diag_report_warning(entry.second.line, entry.second.column,
                            "warning", message.c_str());
    }
    if (!finalize_ir(compiler.ir, error))
        return nullptr;
    function_scalar_signature scalar_signature;
    if (!compiler.ir.is_method &&
        scalar_signature_from_plan(compiler.ir.scalar_plan,
                                   compiler.ir.nparams,
                                   scalar_signature))
        store_function_scalar_signature(code, scalar_signature);
    else
        store_function_scalar_signature(code,
                                        function_scalar_signature{});
    return std::make_shared<const BytecodeIr>(std::move(compiler.ir));
}

} // namespace

BytecodeIrPtr ski_compile_function_body(struct function_code *code,
                                     const std::string &package,
                                     std::string &error) {
    bool pattern_abort = false;
    std::string pattern_error;
    BytecodeIrPtr ir = compile_function_body_impl(
        code, package, true, pattern_abort, pattern_error);
    if (ir)
        return ir;
    if (!pattern_abort) {
        error = pattern_error;
        return nullptr;
    }
    return compile_function_body_impl(code, package, false, pattern_abort,
                                      error);
}

void install_frontend_source_hooks() {
    ski::source_compile::hooks hooks;
    hooks.compile_statement = ski_compile_statement;
    hooks.compile_default_expression = ski_compile_default_expression;
    hooks.compile_function_body = ski_compile_function_body;
    hooks.compile_parameter_patterns = ski_compile_parameter_patterns;
    hooks.validate_defer_references = ski_validate_defer_references;
    hooks.check_default_references = ski_check_default_references;
    hooks.check_function_labels = ski_check_function_labels;
    hooks.match_type = ski::typecheck::detail::match_type;
    ski::source_compile::install(hooks);
}

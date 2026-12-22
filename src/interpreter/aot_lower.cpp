#include "aot_lower.h"

#include "native_provider.h"
#include "valuetype.h"

#include <string>
#include <unordered_set>
#include <vector>

namespace ski {
namespace aot {

namespace {

bool fail(std::string &error, const char *message) {
    error = message;
    return false;
}

/* One entry of the lowered operand stack.  `owned` values must be released
 * by the generated code; borrowed values belong to the caller. */
struct stack_item {
    std::string reg;
    bool owned = false;
};


} // namespace

namespace {

bool lower_function(const ski::bc::Proto &proto, const std::string &symbol,
                    std::string &function_out, std::string &error) {
    function_out.clear();
    error.clear();

    /* Every branch target, plus the fall-through edge of a conditional. */
    std::unordered_set<std::uint32_t> targets;
    for (std::size_t pc = 0; pc < proto.code.size(); ++pc) {
        const ski::bc::Op op = (ski::bc::Op)proto.code[pc].op;
        if (op == ski::bc::Op::CmpJump) {
            targets.insert(proto.code[pc].b);
            targets.insert((std::uint32_t)pc + 1);
        } else if (op == ski::bc::Op::Jump) {
            targets.insert(proto.code[pc].b);
        }
    }

    std::string body;
    std::vector<stack_item> stack;
    int next = 0;
    bool reachable = true;
    for (std::size_t pc = 0; pc < proto.code.size(); ++pc) {
        const ski::bc::Instr &instruction = proto.code[pc];
        const bool is_target = targets.count((std::uint32_t)pc) != 0;
        if (is_target) {
            body += "L" + std::to_string(pc) + ":\n";
            stack.clear();
            reachable = true;
        } else if (!reachable) {
            continue;
        }
        const ski::bc::Op op = (ski::bc::Op)instruction.op;
        switch (op) {
            case ski::bc::Op::LoadParam: {
                if (instruction.b >= proto.nparams)
                    return fail(error, "parameter index out of range");
                const std::string slot = "%p" + std::to_string(next++);
                const std::string value = "%p" + std::to_string(next++);
                body += "  " + slot + " = getelementptr ptr, ptr %args, i64 " +
                        std::to_string(instruction.b) + "\n";
                body += "  " + value + " = load ptr, ptr " + slot + "\n";
                stack.push_back({value, false});
                break;
            }
            case ski::bc::Op::LoadConst: {
                if (instruction.b >= proto.consts.size())
                    return fail(error, "constant index out of range");
                const ski::bc::Constant &constant =
                    proto.consts[instruction.b];
                if (constant.kind != ski::bc::ConstantKind::Value ||
                    !constant.value || constant.value->type != T_int)
                    return fail(error, "only integer constants are supported");
                const long long value =
                    ((const struct int_value_t *)constant.value.get())->value;
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %make_int(i64 " +
                        std::to_string(value) + ")\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::LoadNull: {
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %null_value()\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::Pop: {
                if (stack.empty())
                    return fail(error, "pop on an empty stack");
                if (stack.back().owned)
                    body += "  call void %release_value(ptr " +
                            stack.back().reg + ")\n";
                stack.pop_back();
                break;
            }
            case ski::bc::Op::Neg: {
                if (stack.empty())
                    return fail(error, "stack underflow");
                const stack_item operand = stack.back();
                stack.pop_back();
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %unary_op(i64 45, ptr " +
                        operand.reg + ")\n";
                if (operand.owned)
                    body += "  call void %release_value(ptr " +
                            operand.reg + ")\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::Add:
            case ski::bc::Op::Sub:
            case ski::bc::Op::Mul:
            case ski::bc::Op::Div:
            case ski::bc::Op::Mod: {
                if (stack.size() < 2)
                    return fail(error, "stack underflow");
                const stack_item rhs = stack.back();
                stack.pop_back();
                const stack_item lhs = stack.back();
                stack.pop_back();
                const char source_op =
                    op == ski::bc::Op::Add ? '+'
                    : op == ski::bc::Op::Sub ? '-'
                    : op == ski::bc::Op::Mul ? '*'
                    : op == ski::bc::Op::Div ? '/' : '%';
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %binary_op(i64 " +
                        std::to_string((int)source_op) + ", ptr " + lhs.reg +
                        ", ptr " + rhs.reg + ")\n";
                if (rhs.owned)
                    body += "  call void %release_value(ptr " + rhs.reg +
                            ")\n";
                if (lhs.owned)
                    body += "  call void %release_value(ptr " + lhs.reg +
                            ")\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::CmpJump: {
                if (stack.size() < 2)
                    return fail(error, "stack underflow");
                const stack_item rhs = stack.back();
                stack.pop_back();
                const stack_item lhs = stack.back();
                stack.pop_back();
                const std::string cmp = "%cmp" + std::to_string(next++);
                const int compare_op = instruction.flags & 0x7f;
                body += "  " + cmp + " = call i64 %compare_values(i64 " +
                        std::to_string(compare_op) + ", ptr " + lhs.reg +
                        ", ptr " + rhs.reg + ")\n";
                if (rhs.owned)
                    body += "  call void %release_value(ptr " + rhs.reg +
                            ")\n";
                if (lhs.owned)
                    body += "  call void %release_value(ptr " + lhs.reg +
                            "\n";
                if (!stack.empty())
                    return fail(error,
                                "branch merge with a non-empty stack is "
                                "unsupported");
                const bool jump_true = (instruction.flags & 0x80) != 0;
                const std::string cond = "%cond" + std::to_string(next++);
                body += "  " + cond + " = icmp " +
                        (jump_true ? "ne" : "eq") + " i64 " + cmp + ", 0\n";
                body += "  br i1 " + cond + ", label %L" +
                        std::to_string(instruction.b) + ", label %L" +
                        std::to_string(pc + 1) + "\n";
                reachable = false;
                break;
            }
            case ski::bc::Op::Jump: {
                if (!stack.empty())
                    return fail(error,
                                "jump with a non-empty stack is unsupported");
                body += "  br label %L" + std::to_string(instruction.b) +
                        "\n";
                reachable = false;
                break;
            }
            case ski::bc::Op::PushScope:
            case ski::bc::Op::PopScope:
                /* Scopes are a runtime concern; the native subset only
                 * models the operand stack. */
                break;
            case ski::bc::Op::Return: {
                if (stack.empty())
                    return fail(error, "return without a value");
                const stack_item top = stack.back();
                if (top.owned) {
                    body += "  ret ptr " + top.reg + "\n";
                } else {
                    const std::string reg = "%d" + std::to_string(next++);
                    body += "  " + reg + " = call ptr %dup_value(ptr " +
                            top.reg + ")\n";
                    body += "  ret ptr " + reg + "\n";
                }
                reachable = false;
                break;
            }
            default:
                return fail(error,
                            "unsupported opcode in the AOT lowering");
        }
    }

    struct helper_field {
        const char *name;
        int index;
    };
    /* Keep the order in sync with ski_aot_helpers. */
    const helper_field fields[] = {
        {"make_int", 1},  {"binary_op", 3},
        {"release_value", 4}, {"dup_value", 5},
        {"unary_op", 6}, {"compare_values", 7},
        {"null_value", 8},
    };
    const std::string helper_type =
        "{ i64, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr }";
    function_out = "define ptr @" + symbol + "(ptr %table, ptr %args) {\n";
    function_out += "entry:\n";
    for (const helper_field &field : fields) {
        const std::string name = field.name;
        function_out += "  %" + name + "_slot = getelementptr " + helper_type +
                        ", ptr %table, i32 0, i32 " +
                        std::to_string(field.index) + "\n";
        function_out += "  %" + name + " = load ptr, ptr %" + name +
                        "_slot\n";
    }
    function_out += body;
    if (reachable)
        function_out += "  ret ptr null\n";
    function_out += "}\n";
    return true;
}

} // namespace

bool lower_proto_to_llvm(const ski::bc::Proto &proto, std::string &ir,
                         std::string &error) {
    return lower_function(proto, "native_entry", ir, error);
}

bool native_module_builder::add(const ski::bc::Proto &proto,
                                std::uint64_t &hash, std::string &error) {
    hash = proto_fingerprint(proto);
    for (const entry &existing : entries_) {
        if (existing.hash == hash)
            return true;
    }
    entry item;
    item.hash = hash;
    item.symbol = "ski_native_" + std::to_string(entries_.size());
    std::string function;
    if (!lower_function(proto, item.symbol, function, error))
        return false;
    functions_ += function;
    functions_ += '\n';
    entries_.push_back(std::move(item));
    return true;
}

std::string native_module_builder::text() const {
    std::string ir;
    ir += "%aot_entry = type { i64, ptr, ptr }\n";
    ir += "%aot_table = type { i64, i64, ptr }\n";
    ir += functions_;
    if (entries_.empty()) {
        ir += "@ski_aot_entry_table = global %aot_table "
              "{ i64 1, i64 0, ptr null }\n";
        return ir;
    }
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        ir += "@ski_native_" + std::to_string(i) +
              "_name = private unnamed_addr constant [" +
              std::to_string(entries_[i].symbol.size() + 1) + " x i8] c\"" +
              entries_[i].symbol + "\\00\"\n";
    }
    ir += "@ski_native_entries = global [" +
          std::to_string(entries_.size()) + " x %aot_entry] [";
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        ir += std::string(i == 0 ? "" : ", ") + "%aot_entry { i64 " +
              std::to_string(entries_[i].hash) + ", ptr @ski_native_" +
              std::to_string(i) + "_name, ptr @" + entries_[i].symbol + " }";
    }
    ir += "]\n";
    ir += "@ski_aot_entry_table = global %aot_table { i64 1, i64 " +
          std::to_string(entries_.size()) + ", ptr @ski_native_entries }\n";
    return ir;
}

} // namespace aot
} // namespace ski

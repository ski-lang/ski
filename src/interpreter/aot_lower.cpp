#include "aot_lower.h"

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

bool is_terminator(ski::bc::Op op) {
    return op == ski::bc::Op::Return || op == ski::bc::Op::CmpJump ||
           op == ski::bc::Op::Jump;
}

} // namespace

bool lower_proto_to_llvm(const ski::bc::Proto &proto, std::string &ir,
                         std::string &error) {
    ir.clear();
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
    ir = "%helpers = type { i64, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr }\n\n";
    ir += "declare void @llvm.trap()\n\n";
    ir += "define ptr @native_entry(ptr %table, ptr %args) {\n";
    ir += "entry:\n";
    for (const helper_field &field : fields) {
        const std::string name = field.name;
        ir += "  %" + name + "_slot = getelementptr %helpers, ptr %table, "
              "i32 0, i32 " + std::to_string(field.index) + "\n";
        ir += "  %" + name + " = load ptr, ptr %" + name + "_slot\n";
    }
    ir += body;
    if (reachable)
        ir += "  ret ptr null\n";
    ir += "}\n";
    return true;
}

} // namespace aot
} // namespace ski

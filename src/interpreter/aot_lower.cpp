#include "aot_lower.h"

#include "valuetype.h"

#include <string>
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

bool lower_proto_to_llvm(const ski::bc::Proto &proto, std::string &ir,
                         std::string &error) {
    ir.clear();
    error.clear();
    std::string body;
    std::vector<stack_item> stack;
    int next = 0;
    bool terminated = false;
    for (const ski::bc::Instr &instruction : proto.code) {
        if (terminated)
            break;
        switch ((ski::bc::Op)instruction.op) {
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
            case ski::bc::Op::Add: {
                if (stack.size() < 2)
                    return fail(error, "stack underflow");
                const stack_item rhs = stack.back();
                stack.pop_back();
                const stack_item lhs = stack.back();
                stack.pop_back();
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %add_values(ptr " + lhs.reg +
                        ", ptr " + rhs.reg + ")\n";
                if (rhs.owned)
                    body += "  call void %release_value(ptr " + rhs.reg +
                            ")\n";
                if (lhs.owned)
                    body += "  call void %release_value(ptr " + lhs.reg +
                            "\n";
                stack.push_back({reg, true});
                break;
            }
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
                terminated = true;
                break;
            }
            default:
                return fail(error,
                            "unsupported opcode in the AOT lowering");
        }
    }
    if (!terminated)
        return fail(error, "the native subset requires a return");
    ir = "define ptr @native_entry(ptr %table, ptr %args) {\n";
    ir += "entry:\n";
    ir += "  %mk_slot = getelementptr { i64, ptr, ptr, ptr, ptr, ptr }, "
          "ptr %table, i32 0, i32 1\n";
    ir += "  %make_int = load ptr, ptr %mk_slot\n";
    ir += "  %add_slot = getelementptr { i64, ptr, ptr, ptr, ptr, ptr }, "
          "ptr %table, i32 0, i32 3\n";
    ir += "  %add_values = load ptr, ptr %add_slot\n";
    ir += "  %rel_slot = getelementptr { i64, ptr, ptr, ptr, ptr, ptr }, "
          "ptr %table, i32 0, i32 4\n";
    ir += "  %release_value = load ptr, ptr %rel_slot\n";
    ir += "  %dup_slot = getelementptr { i64, ptr, ptr, ptr, ptr, ptr }, "
          "ptr %table, i32 0, i32 5\n";
    ir += "  %dup_value = load ptr, ptr %dup_slot\n";
    ir += body;
    ir += "}\n";
    return true;
}

} // namespace aot
} // namespace ski

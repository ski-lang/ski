#include "vm_executor.h"

namespace ski {
namespace vm_exec {

Executor::OpResult Executor::run_jump_op(Op op, const Instr &ins) {
        switch (op) {
            case Op::CmpJump: {
                value_t *right = pop_checked();
                value_t *left = pop_checked();
                if (!left || !right) {
                    freeval(left);
                    freeval(right);
                    return OpResult::Abort;
                }
                const int cmp = ins.flags & 0x7f;
                const bool jump_true = (ins.flags & 0x80) != 0;
                bool value = false;
                const bool valid = compare_values(cmp, left, right, value);
                freeval(left);
                freeval(right);
                if (!valid)
                    return OpResult::Abort;
                if (jump_true ? value : !value)
                    pc_ = ins.b;
                return OpResult::Continue;
            }

            case Op::Jump:
                pc_ = ins.b;
                return OpResult::Continue;

            case Op::JumpIfFalse: {
                value_t *value = pop_checked();
                if (!value)
                    return OpResult::Abort;
                bool truth = truthy(value);
                freeval(value);
                if (!truth)
                    pc_ = ins.b;
                return OpResult::Continue;
            }

            case Op::JumpIfTrue: {
                value_t *value = pop_checked();
                if (!value)
                    return OpResult::Abort;
                bool truth = truthy(value);
                freeval(value);
                if (truth)
                    pc_ = ins.b;
                return OpResult::Continue;
            }

            default:
                return OpResult::Continue;
        }
    }

} // namespace vm_exec
} // namespace ski

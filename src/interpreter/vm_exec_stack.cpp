#include "vm_executor.h"

namespace ski {
namespace vm_exec {

Executor::OpResult Executor::run_stack_op(Op op, const Instr &ins) {
        switch (op) {
            case Op::Nop:
                return OpResult::Continue;

            case Op::LoadNull:
                push(newnull());
                return OpResult::Continue;

            case Op::LoadConst: {
                const Constant *c = constant_at(proto(), ins.b);
                if (!c) {
                    yyerror("invalid bytecode constant");
                    return OpResult::Abort;
                }
                if (c->kind == ConstantKind::Value && c->value)
                    push(dupval(c->value.get()));
                else
                    push(newnull());
                return OpResult::Continue;
            }

            case Op::Pop: {
                value_t *value = pop_checked();
                if (!value)
                    return OpResult::Abort;
                freeval(value);
                return OpResult::Continue;
            }

            case Op::Dup: {
                if (stack_.empty()) {
                    yyerror("internal bytecode stack underflow");
                    return OpResult::Abort;
                }
                push(dupval(stack_.back()));
                return OpResult::Continue;
            }

            case Op::Swap: {
                if (stack_.size() < 2) {
                    yyerror("internal bytecode stack underflow");
                    return OpResult::Abort;
                }
                std::swap(stack_[stack_.size() - 1],
                          stack_[stack_.size() - 2]);
                return OpResult::Continue;
            }

            case Op::NewList: {
                uint32_t count = ins.b;
                const size_t available =
                    stack_.size() > frame_stack_base_
                        ? stack_.size() - frame_stack_base_
                        : 0;
                if ((size_t)count > available) {
                    while (stack_.size() > frame_stack_base_) {
                        freeval(stack_.back());
                        stack_.pop_back();
                    }
                    yyerror("internal bytecode stack underflow");
                    return OpResult::Abort;
                }
                const size_t base = stack_.size() - count;
                value_t **items = count ? stack_.data() + base : NULL;
                struct list_value_t *list =
                    (ins.flags & 1) ? newtupleval() : newlistval();
                if (count)
                    list->payload->items.reserve(count);
                for (uint32_t i = 0; i < count; ++i) {
                    value_t *item = items[i];
                    value_thaw_for_store(item);
                    list->payload->items.push_back(item);
                }
                stack_.resize(base);
                push((value_t *)list);
                return OpResult::Continue;
            }

            case Op::NewDict: {
                uint32_t count = ins.b;
                const size_t entry_count = (size_t)count * 2;
                const size_t available =
                    stack_.size() > frame_stack_base_
                        ? stack_.size() - frame_stack_base_
                        : 0;
                if (entry_count > available) {
                    while (stack_.size() > frame_stack_base_) {
                        freeval(stack_.back());
                        stack_.pop_back();
                    }
                    yyerror("internal bytecode stack underflow");
                    return OpResult::Abort;
                }
                const size_t base = stack_.size() - entry_count;
                value_t **items =
                    entry_count ? stack_.data() + base : NULL;
                struct dict_value_t *dict = newdictval();
                if (count)
                    dict->payload->items.reserve(count);
                for (uint32_t i = 0; i < count; ++i) {
                    value_t *key = items[(size_t)i * 2];
                    value_t *value = items[(size_t)i * 2 + 1];
                    if (!dict_key_allowed(key)) {
                        yyerror("%s, got %s", dict_key_error(),
                                typename_of(key));
                        freeval(key);
                        freeval(value);
                        for (uint32_t j = i + 1; j < count; ++j) {
                            freeval(items[(size_t)j * 2]);
                            freeval(items[(size_t)j * 2 + 1]);
                        }
                        freeval((value_t *)dict);
                        stack_.resize(base);
                        return OpResult::Abort;
                    }
                    value_thaw_for_store(key);
                    value_thaw_for_store(value);
                    int found = dict_find_index(dict, key);
                    if (found >= 0) {
                        freeval(dict->payload->items[(size_t)found].second);
                        dict->payload->items[(size_t)found].second = value;
                        freeval(key);
                    } else {
                        dict_append_item(dict, key, value);
                    }
                }
                stack_.resize(base);
                push((value_t *)dict);
                return OpResult::Continue;
            }

            default:
                return OpResult::Continue;
        }
    }

Executor::OpResult Executor::run_unary_op(Op op, const Instr &ins) {
        switch (op) {
            case Op::Neg: {
                value_t *value = pop_checked();
                if (!value)
                    return OpResult::Abort;
                value_t *result = apply_unary_negate(value);
                freeval(value);
                if (!result)
                    return OpResult::Abort;
                push(result);
                return OpResult::Continue;
            }

            case Op::Not: {
                value_t *value = pop_checked();
                if (!value)
                    return OpResult::Abort;
                value_t *result = newboolval(!truthy(value));
                freeval(value);
                push(result);
                return OpResult::Continue;
            }

            case Op::BitNot: {
                value_t *value = pop_checked();
                if (!value)
                    return OpResult::Abort;
                value_t *result = NULL;
                if (value->type == T_byte) {
                    unsigned int n = ((struct byte_value_t *)value)->value;
                    result = newbyteval((~n) & 0xFFu);
                } else if (value->type != T_int) {
                    yyerror("bitwise not expects an int, got %s",
                            typename_of(value));
                } else {
                    result =
                        newintval(~((struct int_value_t *)value)->value);
                }
                freeval(value);
                if (!result)
                    return OpResult::Abort;
                push(result);
                return OpResult::Continue;
            }

            default:
                return OpResult::Continue;
        }
    }


} // namespace vm_exec
} // namespace ski

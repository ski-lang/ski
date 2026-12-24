#include "aot_scalar_lower.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace ski {
namespace aot {

using ski::bc::ScalarKind;
using ski::bc::ScalarOpInfo;
using ski::bc::ScalarParamInfo;
using ski::bc::ScalarSlotInfo;

namespace {

const char *scalar_type(ScalarKind kind) {
    return kind == ScalarKind::Float ? "double" : "i64";
}

std::string scalar_zero(ScalarKind kind) {
    return kind == ScalarKind::Float ? "0.0" : "0";
}

std::string float_literal(double value) {
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.17g", value);
    std::string text = buffer;
    const std::size_t exponent = text.find_first_of("eE");
    const std::size_t dot = text.find('.');
    if (dot == std::string::npos ||
        (exponent != std::string::npos && dot > exponent)) {
        if (exponent == std::string::npos)
            text += ".0";
        else
            text.insert(exponent, ".0");
    }
    return text;
}

bool const_scalar_literal(const ski::bc::Constant &constant, ScalarKind kind,
                          std::string &literal) {
    if (constant.kind != ski::bc::ConstantKind::Value || !constant.value)
        return false;
    const value_t *value = constant.value.get();
    switch (kind) {
        case ScalarKind::Int:
            if (value->type != T_int)
                return false;
            literal = std::to_string(
                ((const struct int_value_t *)value)->value);
            return true;
        case ScalarKind::Bool:
            if (value->type != T_bool)
                return false;
            literal = ((const struct bool_value_t *)value)->value ? "1" : "0";
            return true;
        case ScalarKind::Float: {
            if (value->type != T_float)
                return false;
            const double number =
                ((const struct float_value_t *)value)->value;
            if (!std::isfinite(number))
                return false;
            literal = float_literal(number);
            return true;
        }
        case ScalarKind::Char:
            if (value->type != T_char)
                return false;
            literal = std::to_string(
                ((const struct char_value_t *)value)->value);
            return true;
        case ScalarKind::Byte:
            if (value->type != T_byte)
                return false;
            literal = std::to_string(
                ((const struct byte_value_t *)value)->value);
            return true;
        case ScalarKind::None:
        default:
            return false;
    }
}

bool binary_op_char(ski::bc::Op op, char &out) {
    switch (op) {
        case ski::bc::Op::Add: out = '+'; return true;
        case ski::bc::Op::Sub: out = '-'; return true;
        case ski::bc::Op::Mul: out = '*'; return true;
        case ski::bc::Op::Div: out = '/'; return true;
        case ski::bc::Op::Mod: out = '%'; return true;
        case ski::bc::Op::BitAnd: out = '&'; return true;
        case ski::bc::Op::BitOr: out = '|'; return true;
        case ski::bc::Op::BitXor: out = '^'; return true;
        case ski::bc::Op::Shl: out = 's'; return true;
        case ski::bc::Op::Shr: out = 'r'; return true;
        case ski::bc::Op::Ushr: out = 'z'; return true;
        default: return false;
    }
}

bool slot_binary_char(uint8_t flags, char &out) {
    switch ((ski::bc::Op)flags) {
        case ski::bc::Op::Add: out = '+'; return true;
        case ski::bc::Op::Sub: out = '-'; return true;
        case ski::bc::Op::Mul: out = '*'; return true;
        case ski::bc::Op::Div: out = '/'; return true;
        case ski::bc::Op::Mod: out = '%'; return true;
        case ski::bc::Op::BitAnd: out = '&'; return true;
        case ski::bc::Op::BitOr: out = '|'; return true;
        case ski::bc::Op::BitXor: out = '^'; return true;
        case ski::bc::Op::Shl: out = 's'; return true;
        case ski::bc::Op::Shr: out = 'r'; return true;
        case ski::bc::Op::Ushr: out = 'z'; return true;
        default: return false;
    }
}

int compare_code(ski::bc::Op op) {
    switch (op) {
        case ski::bc::Op::CmpGt: return 1;
        case ski::bc::Op::CmpLt: return 2;
        case ski::bc::Op::CmpNe: return 3;
        case ski::bc::Op::CmpEq: return 4;
        case ski::bc::Op::CmpGe: return 5;
        case ski::bc::Op::CmpLe: return 6;
        default: return 0;
    }
}

class scalar_lowerer {
  public:
    scalar_lowerer(const ski::bc::Proto &proto, const ski::bc::ScalarPlan &plan,
                   const std::string &symbol,
                   const std::string &generic_symbol)
        : proto_(proto), plan_(plan), symbol_(symbol),
          generic_symbol_(generic_symbol) {}

    bool emit(std::string &out) {
        if (!emit_header())
            return false;
        target_ = &body_;
        if (!emit_body())
            return false;
        out = header_ + body_ + "}\n";
        return true;
    }

  private:
    const ski::bc::Proto &proto_;
    const ski::bc::ScalarPlan &plan_;
    const std::string &symbol_;
    const std::string &generic_symbol_;
    std::string header_;
    std::string body_;
    std::string *target_ = &header_;
    int next_ = 0;

    std::string fresh(const char *prefix) {
        return std::string("%") + prefix + std::to_string(next_++);
    }

    std::string label(const char *prefix) {
        return std::string(prefix) + std::to_string(next_++);
    }

    void line(const std::string &text) {
        *target_ += "  " + text + "\n";
    }

    void label_line(const std::string &name) {
        *target_ += name + ":\n";
    }

    const ScalarSlotInfo *slot_info(uint32_t index) const {
        for (const ScalarSlotInfo &slot : plan_.slots) {
            if (slot.index == index)
                return &slot;
        }
        return nullptr;
    }

    const ScalarParamInfo *param_info(uint32_t index) const {
        for (const ScalarParamInfo &param : plan_.params) {
            if (param.index == index)
                return &param;
        }
        return nullptr;
    }

    bool store_stack(uint32_t index, ScalarKind kind,
                     const std::string &reg) {
        const std::string ptr = "%st_" + std::to_string(index);
        if (kind == ScalarKind::Float) {
            const std::string bits = fresh("bits");
            line(bits + " = bitcast double " + reg + " to i64");
            line("store i64 " + bits + ", ptr " + ptr);
        } else {
            line("store i64 " + reg + ", ptr " + ptr);
        }
        return true;
    }

    std::string load_stack(uint32_t index, ScalarKind kind) {
        const std::string bits = fresh("bits");
        line(bits + " = load i64, ptr %st_" + std::to_string(index));
        if (kind != ScalarKind::Float)
            return bits;
        const std::string value = fresh("f");
        line(value + " = bitcast i64 " + bits + " to double");
        return value;
    }

    std::string box(ScalarKind kind, const std::string &reg) {
        const std::string out = fresh("box");
        if (kind == ScalarKind::Float)
            line(out + " = call ptr %h_make_float(double " + reg + ")");
        else if (kind == ScalarKind::Int)
            line(out + " = call ptr %h_make_int(i64 " + reg + ")");
        else if (kind == ScalarKind::Bool)
            line(out + " = call ptr %h_make_bool(i64 " + reg + ")");
        else if (kind == ScalarKind::Char)
            line(out + " = call ptr %h_make_char(i64 " + reg + ")");
        else
            line(out + " = call ptr %h_make_byte(i64 " + reg + ")");
        return out;
    }

    std::string unbox(ScalarKind kind, const std::string &reg) {
        const std::string out = fresh("u");
        if (kind == ScalarKind::Float)
            line(out + " = call double %h_float_value(ptr " + reg + ")");
        else if (kind == ScalarKind::Int)
            line(out + " = call i64 %h_int_value(ptr " + reg + ")");
        else if (kind == ScalarKind::Bool)
            line(out + " = call i64 %h_bool_value(ptr " + reg + ")");
        else if (kind == ScalarKind::Char)
            line(out + " = call i64 %h_char_value(ptr " + reg + ")");
        else
            line(out + " = call i64 %h_byte_value(ptr " + reg + ")");
        return out;
    }

    void store_slot(uint32_t index, ScalarKind kind,
                    const std::string &reg) {
        line("store " + std::string(scalar_type(kind)) + " " + reg +
             ", ptr %slot_" + std::to_string(index));
    }

    std::string load_slot(uint32_t index, ScalarKind kind) {
        const std::string out = fresh("slotv");
        line(out + " = load " + std::string(scalar_type(kind)) +
             ", ptr %slot_" + std::to_string(index));
        return out;
    }

    void store_param(uint32_t index, ScalarKind kind,
                     const std::string &reg) {
        line("store " + std::string(scalar_type(kind)) + " " + reg +
             ", ptr %param_" + std::to_string(index));
    }

    std::string load_param(uint32_t index, ScalarKind kind) {
        const std::string out = fresh("paramv");
        line(out + " = load " + std::string(scalar_type(kind)) +
             ", ptr %param_" + std::to_string(index));
        return out;
    }

    void set_location(const ski::bc::SourceLoc &loc) {
        if (loc.line <= 0)
            return;
        line("call void %h_set_location(i64 " + std::to_string(loc.line) +
             ", i64 " + std::to_string(loc.column) + ")");
    }

    std::string to_double(ScalarKind kind, const std::string &reg) {
        if (kind == ScalarKind::Float)
            return reg;
        const std::string out = fresh("fd");
        line(out + " = sitofp i64 " + reg + " to double");
        return out;
    }

    std::string truth_i1(ScalarKind kind, const std::string &reg) {
        const std::string out = fresh("truth");
        if (kind == ScalarKind::Float)
            line(out + " = fcmp une double " + reg + ", 0.0");
        else if (kind == ScalarKind::Char)
            line(out + " = icmp eq i64 0, 0");
        else
            line(out + " = icmp ne i64 " + reg + ", 0");
        return out;
    }

    std::string compare_i1(int code, ScalarKind kind, const std::string &lhs,
                           const std::string &rhs) {
        const std::string out = fresh("cmp");
        if (kind == ScalarKind::Float) {
            const char *pred = "oeq";
            switch (code) {
                case 1: pred = "ogt"; break;
                case 2: pred = "olt"; break;
                case 3: pred = "une"; break;
                case 4: pred = "oeq"; break;
                case 5: pred = "oge"; break;
                case 6: pred = "ole"; break;
                default: return "";
            }
            line(out + " = fcmp " + pred + " double " + lhs + ", " + rhs);
        } else {
            const char *pred = "eq";
            switch (code) {
                case 1: pred = "sgt"; break;
                case 2: pred = "slt"; break;
                case 3: pred = "ne"; break;
                case 4: pred = "eq"; break;
                case 5: pred = "sge"; break;
                case 6: pred = "sle"; break;
                default: return "";
            }
            line(out + " = icmp " + pred + " i64 " + lhs + ", " + rhs);
        }
        return out;
    }

    bool emit_slow_binary(char op, ScalarKind lhs_kind,
                          const std::string &lhs, ScalarKind rhs_kind,
                          const std::string &rhs, ScalarKind result_kind,
                          uint32_t dest_stack, const ski::bc::SourceLoc &loc,
                          const std::string &slow_label,
                          const std::string &cont_label) {
        label_line(slow_label);
        set_location(loc);
        const std::string result = fresh("bres");
        const std::string op_value =
            std::to_string((int)(unsigned char)op);
        if (result_kind == ScalarKind::Float) {
            const std::string left = to_double(lhs_kind, lhs);
            const std::string right = to_double(rhs_kind, rhs);
            line(result + " = call ptr %h_scalar_float_binary(i64 " +
                 op_value + ", double " + left + ", double " + right + ")");
        } else if (result_kind == ScalarKind::Byte) {
            line(result + " = call ptr %h_scalar_byte_binary(i64 " +
                 op_value + ", i64 " + lhs + ", i64 " + rhs + ")");
        } else if (result_kind == ScalarKind::Int) {
            const bool mixed_shift =
                (op == 's' || op == 'r' || op == 'z') &&
                (lhs_kind == ScalarKind::Byte ||
                 rhs_kind == ScalarKind::Byte);
            if (mixed_shift) {
                line(result +
                     " = call ptr %h_scalar_byte_mixed_shift(i64 " +
                     op_value + ", i64 " + lhs + ", i64 " + rhs + ", i64 " +
                     (lhs_kind == ScalarKind::Byte ? "1" : "0") + ")");
            } else {
                line(result + " = call ptr %h_scalar_int_binary(i64 " +
                     op_value + ", i64 " + lhs + ", i64 " + rhs + ")");
            }
        } else {
            return false;
        }
        const std::string failed = fresh("bfail");
        line(failed + " = icmp eq ptr " + result + ", null");
        const std::string fail_label = label("Lbfail");
        const std::string ok_label = label("Lbok");
        line("br i1 " + failed + ", label %" + fail_label + ", label %" +
             ok_label);
        label_line(fail_label);
        line("ret ptr null");
        label_line(ok_label);
        const std::string unboxed = unbox(result_kind, result);
        line("call void %h_release_value(ptr " + result + ")");
        store_stack(dest_stack, result_kind, unboxed);
        line("br label %" + cont_label);
        label_line(cont_label);
        return true;
    }

    bool emit_binary_to_stack(char op, ScalarKind lhs_kind,
                              const std::string &lhs, ScalarKind rhs_kind,
                              const std::string &rhs, ScalarKind result_kind,
                              uint32_t dest_stack,
                              const ski::bc::SourceLoc &loc) {
        if (result_kind == ScalarKind::Float) {
            const std::string left = to_double(lhs_kind, lhs);
            const std::string right = to_double(rhs_kind, rhs);
            if (op == '/') {
                const std::string slow = label("Lslow");
                const std::string fast = label("Lfast");
                const std::string cont = label("Lcont");
                const std::string zero = fresh("fzero");
                line(zero + " = fcmp oeq double " + right + ", 0.0");
                line("br i1 " + zero + ", label %" + slow + ", label %" +
                     fast);
                label_line(fast);
                const std::string res = fresh("fres");
                line(res + " = fdiv double " + left + ", " + right);
                store_stack(dest_stack, result_kind, res);
                line("br label %" + cont);
                return emit_slow_binary(op, lhs_kind, lhs, rhs_kind, rhs,
                                        result_kind, dest_stack, loc, slow,
                                        cont);
            }
            const char *inst = nullptr;
            if (op == '+') inst = "fadd";
            else if (op == '-') inst = "fsub";
            else if (op == '*') inst = "fmul";
            else return false;
            const std::string res = fresh("fres");
            line(res + " = " + std::string(inst) + " double " + left + ", " +
                 right);
            store_stack(dest_stack, result_kind, res);
            return true;
        }
        if (result_kind == ScalarKind::Byte) {
            if (op == '+' || op == '-' || op == '*' || op == '&' ||
                op == '|' || op == '^') {
                const char *inst = nullptr;
                switch (op) {
                    case '+': inst = "add"; break;
                    case '-': inst = "sub"; break;
                    case '*': inst = "mul"; break;
                    case '&': inst = "and"; break;
                    case '|': inst = "or"; break;
                    case '^': inst = "xor"; break;
                    default: break;
                }
                const std::string res = fresh("bres");
                line(res + " = " + std::string(inst) + " i64 " + lhs + ", " +
                     rhs);
                const std::string masked = fresh("bmask");
                line(masked + " = and i64 " + res + ", 255");
                store_stack(dest_stack, ScalarKind::Byte, masked);
                return true;
            }
            if (op == '/' || op == '%') {
                const std::string slow = label("Lslow");
                const std::string fast = label("Lfast");
                const std::string cont = label("Lcont");
                const std::string zero = fresh("bzero");
                line(zero + " = icmp eq i64 " + rhs + ", 0");
                line("br i1 " + zero + ", label %" + slow + ", label %" +
                     fast);
                label_line(fast);
                const std::string res = fresh("bdiv");
                line(res + " = " + std::string(op == '/' ? "sdiv" : "srem") +
                     " i64 " + lhs + ", " + rhs);
                const std::string masked = fresh("bmask");
                line(masked + " = and i64 " + res + ", 255");
                store_stack(dest_stack, ScalarKind::Byte, masked);
                line("br label %" + cont);
                return emit_slow_binary(op, lhs_kind, lhs, rhs_kind, rhs,
                                        result_kind, dest_stack, loc, slow,
                                        cont);
            }
            if (op == 's' || op == 'r' || op == 'z') {
                const std::string slow = label("Lslow");
                const std::string fast = label("Lfast");
                const std::string cont = label("Lcont");
                const std::string neg = fresh("shneg");
                const std::string big = fresh("shbig");
                const std::string bad = fresh("shbad");
                line(neg + " = icmp slt i64 " + rhs + ", 0");
                line(big + " = icmp sge i64 " + rhs + ", 8");
                line(bad + " = or i1 " + neg + ", " + big);
                line("br i1 " + bad + ", label %" + slow + ", label %" +
                     fast);
                label_line(fast);
                const std::string res = fresh("shres");
                if (op == 's') {
                    const std::string raw = fresh("shraw");
                    line(raw + " = shl i64 " + lhs + ", " + rhs);
                    line(res + " = and i64 " + raw + ", 255");
                } else {
                    line(res + " = lshr i64 " + lhs + ", " + rhs);
                }
                store_stack(dest_stack, ScalarKind::Byte, res);
                line("br label %" + cont);
                return emit_slow_binary(op, lhs_kind, lhs, rhs_kind, rhs,
                                        result_kind, dest_stack, loc, slow,
                                        cont);
            }
            return false;
        }
        if (result_kind != ScalarKind::Int)
            return false;

        if (op == '&' || op == '|' || op == '^') {
            const char *inst = op == '&' ? "and" : (op == '|' ? "or" : "xor");
            const std::string res = fresh("ires");
            line(res + " = " + std::string(inst) + " i64 " + lhs + ", " + rhs);
            store_stack(dest_stack, ScalarKind::Int, res);
            return true;
        }
        if (op == '+' || op == '-' || op == '*') {
            const std::string slow = label("Lslow");
            const std::string fast = label("Lfast");
            const std::string cont = label("Lcont");
            std::string res;
            std::string overflow;
            if (op == '*') {
                const std::string lw = fresh("mulw_l");
                const std::string rw = fresh("mulw_r");
                const std::string wide = fresh("mulw");
                const std::string trunc = fresh("mulw_t");
                const std::string back = fresh("mulw_b");
                line(lw + " = sext i64 " + lhs + " to i128");
                line(rw + " = sext i64 " + rhs + " to i128");
                line(wide + " = mul i128 " + lw + ", " + rw);
                line(trunc + " = trunc i128 " + wide + " to i64");
                line(back + " = sext i64 " + trunc + " to i128");
                overflow = fresh("mulov");
                line(overflow + " = icmp ne i128 " + wide + ", " + back);
                res = trunc;
            } else {
                const char *inst = op == '+' ? "add" : "sub";
                const std::string sum = fresh("ires");
                line(sum + " = " + std::string(inst) + " i64 " + lhs + ", " +
                     rhs);
                const std::string xor_a = fresh("xora");
                const std::string xor_b = fresh("xorb");
                const std::string bits = fresh("ovbits");
                overflow = fresh("ov");
                if (op == '+') {
                    line(xor_a + " = xor i64 " + lhs + ", " + sum);
                    line(xor_b + " = xor i64 " + rhs + ", " + sum);
                } else {
                    line(xor_a + " = xor i64 " + lhs + ", " + rhs);
                    line(xor_b + " = xor i64 " + lhs + ", " + sum);
                }
                line(bits + " = and i64 " + xor_a + ", " + xor_b);
                line(overflow + " = icmp slt i64 " + bits + ", 0");
                res = sum;
            }
            line("br i1 " + overflow + ", label %" + slow + ", label %" +
                 fast);
            label_line(fast);
            store_stack(dest_stack, ScalarKind::Int, res);
            line("br label %" + cont);
            return emit_slow_binary(op, lhs_kind, lhs, rhs_kind, rhs,
                                    result_kind, dest_stack, loc, slow,
                                    cont);
        }
        if (op == 's' || op == 'r' || op == 'z') {
            const std::string slow = label("Lslow");
            const std::string fast = label("Lfast");
            const std::string cont = label("Lcont");
            const bool lhs_byte = lhs_kind == ScalarKind::Byte;
            const long long limit = lhs_byte ? 8 : 64;
            const std::string neg = fresh("shneg");
            const std::string big = fresh("shbig");
            const std::string bad = fresh("shbad");
            line(neg + " = icmp slt i64 " + rhs + ", 0");
            line(big + " = icmp sge i64 " + rhs + ", " +
                 std::to_string(limit));
            line(bad + " = or i1 " + neg + ", " + big);
            line("br i1 " + bad + ", label %" + slow + ", label %" + fast);
            label_line(fast);
            const char *inst = op == 's'
                                   ? "shl"
                                   : (lhs_byte ? "lshr"
                                               : (op == 'r' ? "ashr" : "lshr"));
            const std::string res = fresh("shres");
            line(res + " = " + std::string(inst) + " i64 " + lhs + ", " + rhs);
            store_stack(dest_stack, ScalarKind::Int, res);
            line("br label %" + cont);
            return emit_slow_binary(op, lhs_kind, lhs, rhs_kind, rhs,
                                    result_kind, dest_stack, loc, slow,
                                    cont);
        }
        if (op == '/' || op == '%') {
            const std::string slow = label("Lslow");
            const std::string cont = label("Lcont");
            const std::string zero = fresh("divzero");
            line(zero + " = icmp eq i64 " + rhs + ", 0");
            if (op == '/') {
                const std::string fast = label("Lfast");
                const std::string min = fresh("divmin");
                const std::string neg1 = fresh("divneg1");
                const std::string risky = fresh("divrisky");
                const std::string bad = fresh("divbad");
                line(min + " = icmp eq i64 " + lhs +
                     ", -9223372036854775808");
                line(neg1 + " = icmp eq i64 " + rhs + ", -1");
                line(risky + " = and i1 " + min + ", " + neg1);
                line(bad + " = or i1 " + zero + ", " + risky);
                line("br i1 " + bad + ", label %" + slow + ", label %" +
                     fast);
                label_line(fast);
                const std::string res = fresh("divres");
                line(res + " = sdiv i64 " + lhs + ", " + rhs);
                store_stack(dest_stack, ScalarKind::Int, res);
                line("br label %" + cont);
                return emit_slow_binary(op, lhs_kind, lhs, rhs_kind, rhs,
                                        result_kind, dest_stack, loc, slow,
                                        cont);
            }
            const std::string checkneg = label("Lmodcheck");
            const std::string zero_result = label("Lmodzero");
            const std::string compute = label("Lmodcompute");
            line("br i1 " + zero + ", label %" + slow + ", label %" +
                 checkneg);
            label_line(checkneg);
            const std::string neg1 = fresh("modneg1");
            line(neg1 + " = icmp eq i64 " + rhs + ", -1");
            line("br i1 " + neg1 + ", label %" + zero_result + ", label %" +
                 compute);
            label_line(zero_result);
            store_stack(dest_stack, ScalarKind::Int, "0");
            line("br label %" + cont);
            label_line(compute);
            const std::string res = fresh("modres");
            line(res + " = srem i64 " + lhs + ", " + rhs);
            store_stack(dest_stack, ScalarKind::Int, res);
            line("br label %" + cont);
            return emit_slow_binary(op, lhs_kind, lhs, rhs_kind, rhs,
                                    result_kind, dest_stack, loc, slow,
                                    cont);
        }
        return false;
    }

    bool emit_unary_neg_to_stack(ScalarKind kind, const std::string &operand,
                                 uint32_t dest_stack,
                                 const ski::bc::SourceLoc &loc) {
        if (kind == ScalarKind::Float) {
            const std::string res = fresh("fneg");
            line(res + " = fneg double " + operand);
            store_stack(dest_stack, ScalarKind::Float, res);
            return true;
        }
        if (kind == ScalarKind::Byte) {
            const std::string res = fresh("negres");
            const std::string masked = fresh("negmask");
            line(res + " = sub i64 0, " + operand);
            line(masked + " = and i64 " + res + ", 255");
            store_stack(dest_stack, ScalarKind::Byte, masked);
            return true;
        }
        if (kind != ScalarKind::Int)
            return false;
        const std::string slow = label("Lslow");
        const std::string fast = label("Lfast");
        const std::string cont = label("Lcont");
        const std::string res = fresh("negres");
        const std::string bits = fresh("negbits");
        const std::string ov = fresh("negov");
        line(res + " = sub i64 0, " + operand);
        line(bits + " = and i64 " + operand + ", " + res);
        line(ov + " = icmp slt i64 " + bits + ", 0");
        line("br i1 " + ov + ", label %" + slow + ", label %" + fast);
        label_line(fast);
        store_stack(dest_stack, ScalarKind::Int, res);
        line("br label %" + cont);
        label_line(slow);
        set_location(loc);
        const std::string result = fresh("negbox");
        line(result + " = call ptr %h_scalar_int_unary(i64 45, i64 " +
             operand + ")");
        const std::string failed = fresh("negfail");
        line(failed + " = icmp eq ptr " + result + ", null");
        const std::string fail_label = label("Lnegfail");
        const std::string ok_label = label("Lnegok");
        line("br i1 " + failed + ", label %" + fail_label + ", label %" +
             ok_label);
        label_line(fail_label);
        line("ret ptr null");
        label_line(ok_label);
        const std::string unboxed = unbox(ScalarKind::Int, result);
        line("call void %h_release_value(ptr " + result + ")");
        store_stack(dest_stack, ScalarKind::Int, unboxed);
        line("br label %" + cont);
        label_line(cont);
        return true;
    }

    bool emit_header() {
        header_ += "define ptr @" + symbol_ + "(ptr %table, ptr %args) {\n";
        header_ += "entry:\n";
        target_ = &header_;
        const char *helper_names[] = {
            "make_int", "int_value", "release_value", "make_float",
            "make_bool", "make_char", "make_byte", "set_location",
            "value_kind", "float_value", "bool_value", "char_value",
            "byte_value", "scalar_int_binary", "scalar_float_binary",
            "scalar_int_unary", "scalar_byte_binary",
            "scalar_byte_mixed_shift",
        };
        const int helper_indices[] = {1, 2, 4, 9, 10, 92, 93, 106, 111, 112,
                                      113, 117, 118, 114, 115, 116, 119, 120};
        std::string helper_type = "{ i64";
        for (int i = 0; i < 120; ++i)
            helper_type += ", ptr";
        helper_type += " }";
        for (std::size_t i = 0;
             i < sizeof(helper_names) / sizeof(helper_names[0]); ++i) {
            const std::string name = helper_names[i];
            header_ += "  %h_" + name + "_slot = getelementptr " +
                       helper_type + ", ptr %table, i32 0, i32 " +
                       std::to_string(helper_indices[i]) + "\n";
            header_ += "  %h_" + name + " = load ptr, ptr %h_" + name +
                       "_slot\n";
        }
        for (uint32_t i = 0; i < proto_.nparams; ++i) {
            const ScalarParamInfo *param = param_info(i);
            if (!param || param->kind == ScalarKind::None)
                return false;
            const std::string type = scalar_type(param->kind);
            header_ += "  %param_" + std::to_string(i) + " = alloca " + type +
                       "\n";
            header_ += "  store " + type + " " + scalar_zero(param->kind) +
                       ", ptr %param_" + std::to_string(i) + "\n";
        }
        for (const ScalarSlotInfo &slot : plan_.slots) {
            if (slot.kind == ScalarKind::None)
                continue;
            const std::string type = scalar_type(slot.kind);
            header_ += "  %slot_" + std::to_string(slot.index) + " = alloca " +
                       type + "\n";
            header_ += "  store " + type + " " + scalar_zero(slot.kind) +
                       ", ptr %slot_" + std::to_string(slot.index) + "\n";
        }
        const uint32_t stack_count =
            proto_.max_stack > 0 ? proto_.max_stack : 1;
        for (uint32_t i = 0; i < stack_count; ++i) {
            header_ += "  %st_" + std::to_string(i) +
                       " = alloca i64\n";
            header_ += "  store i64 0, ptr %st_" + std::to_string(i) + "\n";
        }
        if (proto_.nparams == 0) {
            header_ += "  br label %L0\n";
            return true;
        }
        for (uint32_t i = 0; i < proto_.nparams; ++i) {
            const ScalarParamInfo *param = param_info(i);
            const std::string argp = "%argp_" + std::to_string(i);
            const std::string raw = "%rawarg_" + std::to_string(i);
            const std::string kind = "%argkind_" + std::to_string(i);
            const std::string ok = "%argok_" + std::to_string(i);
            header_ += "  " + argp + " = getelementptr ptr, ptr %args, i64 " +
                       std::to_string(i) + "\n";
            header_ += "  " + raw + " = load ptr, ptr " + argp + "\n";
            header_ += "  " + kind + " = call i64 %h_value_kind(ptr " + raw +
                       ")\n";
            header_ += "  " + ok + " = icmp eq i64 " + kind + ", " +
                       std::to_string((int)param->kind) + "\n";
            const std::string next_label =
                i + 1 < proto_.nparams
                    ? "Lguard_" + std::to_string(i + 1)
                    : "Lbody";
            header_ += "  br i1 " + ok + ", label %" + next_label +
                       ", label %Lfallback\n";
            if (i + 1 < proto_.nparams)
                header_ += next_label + ":\n";
        }
        header_ += "Lbody:\n";
        for (uint32_t i = 0; i < proto_.nparams; ++i) {
            const ScalarParamInfo *param = param_info(i);
            const std::string raw = "%rawarg_" + std::to_string(i);
            const std::string value = fresh("unbox");
            if (param->kind == ScalarKind::Int) {
                line(value + " = call i64 %h_int_value(ptr " + raw + ")");
            } else if (param->kind == ScalarKind::Float) {
                line(value + " = call double %h_float_value(ptr " + raw + ")");
            } else if (param->kind == ScalarKind::Bool) {
                line(value + " = call i64 %h_bool_value(ptr " + raw + ")");
            } else if (param->kind == ScalarKind::Char) {
                line(value + " = call i64 %h_char_value(ptr " + raw + ")");
            } else {
                line(value + " = call i64 %h_byte_value(ptr " + raw + ")");
            }
            store_param(i, param->kind, value);
        }
        line("br label %L0");
        header_ += "Lfallback:\n";
        header_ += "  %fallback_result = call ptr @" + generic_symbol_ +
                   "(ptr %table, ptr %args)\n";
        header_ += "  ret ptr %fallback_result\n";
        (void)target_;
        return true;
    }

    bool emit_body() {
        const std::size_t count = proto_.code.size();
        for (std::size_t pc = 0; pc < count; ++pc) {
            const ski::bc::Instr &ins = proto_.code[pc];
            const ski::bc::ScalarOpInfo &info = plan_.ops[pc];
            const ski::bc::Op op = (ski::bc::Op)ins.op;
            const ski::bc::SourceLoc loc =
                pc < proto_.locs.size() ? proto_.locs[pc]
                                        : ski::bc::SourceLoc{};
            const int depth =
                pc < proto_.stack_depth.size() ? proto_.stack_depth[pc] : -1;
            if (depth < 0)
                return false;
            label_line("L" + std::to_string(pc));
            bool falls_through = true;
            switch (op) {
                case ski::bc::Op::Nop:
                case ski::bc::Op::PushScope:
                case ski::bc::Op::PopScope:
                    break;
                case ski::bc::Op::LoadNull:
                    line("store i64 0, ptr %st_" + std::to_string(depth));
                    break;
                case ski::bc::Op::LoadConst: {
                    if (ins.b >= proto_.consts.size())
                        return false;
                    const ski::bc::Constant &constant = proto_.consts[ins.b];
                    if (info.result_kind == ScalarKind::None) {
                        line("store i64 0, ptr %st_" +
                             std::to_string(depth));
                        break;
                    }
                    std::string literal;
                    if (!const_scalar_literal(constant, info.result_kind,
                                              literal))
                        return false;
                    store_stack((uint32_t)depth, info.result_kind, literal);
                    break;
                }
                case ski::bc::Op::LoadParam: {
                    if (ins.b >= proto_.nparams ||
                        !param_info(ins.b))
                        return false;
                    const ScalarParamInfo *param = param_info(ins.b);
                    const std::string value =
                        load_param(ins.b, param->kind);
                    store_stack((uint32_t)depth, param->kind, value);
                    break;
                }
                case ski::bc::Op::StoreParam: {
                    if (ins.b >= proto_.nparams || depth < 1 ||
                        !param_info(ins.b))
                        return false;
                    const ScalarParamInfo *param = param_info(ins.b);
                    const std::string value =
                        load_stack((uint32_t)(depth - 1), param->kind);
                    store_param(ins.b, param->kind, value);
                    break;
                }
                case ski::bc::Op::CompoundParam: {
                    if (ins.b >= proto_.nparams || depth < 1 ||
                        !param_info(ins.b))
                        return false;
                    const ScalarParamInfo *param = param_info(ins.b);
                    const ScalarKind rhs_kind = info.rhs_kind;
                    const std::string old_value =
                        load_param(ins.b, param->kind);
                    const std::string rhs =
                        load_stack((uint32_t)(depth - 1), rhs_kind);
                    const char source = (char)(ins.flags & 0x7fu);
                    if (!emit_binary_to_stack(source, param->kind, old_value,
                                              rhs_kind, rhs, param->kind,
                                              (uint32_t)(depth - 1), loc))
                        return false;
                    const std::string updated =
                        load_stack((uint32_t)(depth - 1), param->kind);
                    store_param(ins.b, param->kind, updated);
                    break;
                }
                case ski::bc::Op::IncDecParam: {
                    if (ins.b >= proto_.nparams || !param_info(ins.b))
                        return false;
                    const ScalarParamInfo *param = param_info(ins.b);
                    const std::string old_value =
                        load_param(ins.b, param->kind);
                    const char op_char = ins.a ? '+' : '-';
                    const std::string one =
                        param->kind == ScalarKind::Float ? "1.0" : "1";
                    if (!emit_binary_to_stack(op_char, param->kind, old_value,
                                              param->kind, one, param->kind,
                                              (uint32_t)depth, loc))
                        return false;
                    const std::string updated =
                        load_stack((uint32_t)depth, param->kind);
                    store_param(ins.b, param->kind, updated);
                    if ((ins.flags & 1) == 0)
                        store_stack((uint32_t)depth, param->kind, old_value);
                    break;
                }
                case ski::bc::Op::LoadSlot: {
                    if (ins.b >= proto_.slots.size())
                        return false;
                    const ScalarSlotInfo *slot = slot_info(ins.b);
                    if (!slot || slot->kind == ScalarKind::None)
                        return false;
                    const std::string value = load_slot(ins.b, slot->kind);
                    store_stack((uint32_t)depth, slot->kind, value);
                    break;
                }
                case ski::bc::Op::StoreSlot: {
                    if (ins.b >= proto_.slots.size() || depth < 1)
                        return false;
                    const ScalarSlotInfo *slot = slot_info(ins.b);
                    if (!slot || slot->kind == ScalarKind::None)
                        return false;
                    const std::string value =
                        load_stack((uint32_t)(depth - 1), slot->kind);
                    store_slot(ins.b, slot->kind, value);
                    break;
                }
                case ski::bc::Op::DefineSlot: {
                    if (ins.b >= proto_.slots.size() || depth < 1)
                        return false;
                    const ScalarSlotInfo *slot = slot_info(ins.b);
                    if (!slot || slot->kind == ScalarKind::None)
                        return false;
                    const std::string value =
                        load_stack((uint32_t)(depth - 1), slot->kind);
                    store_slot(ins.b, slot->kind, value);
                    line("store i64 0, ptr %st_" +
                         std::to_string(depth - 1));
                    break;
                }
                case ski::bc::Op::ClearSlot: {
                    if (ins.b >= proto_.slots.size())
                        return false;
                    const ScalarSlotInfo *slot = slot_info(ins.b);
                    if (!slot || slot->kind == ScalarKind::None)
                        return false;
                    line("store " + std::string(scalar_type(slot->kind)) +
                         " " + scalar_zero(slot->kind) + ", ptr %slot_" +
                         std::to_string(ins.b));
                    break;
                }
                case ski::bc::Op::CompoundSlot: {
                    if (ins.b >= proto_.slots.size() || depth < 1)
                        return false;
                    const ScalarSlotInfo *slot = slot_info(ins.b);
                    if (!slot || slot->kind == ScalarKind::None)
                        return false;
                    const std::string old_value =
                        load_slot(ins.b, slot->kind);
                    const ScalarKind rhs_kind = info.rhs_kind;
                    const std::string rhs =
                        load_stack((uint32_t)(depth - 1), rhs_kind);
                    const char source = (char)(ins.flags & 0x7fu);
                    if (!emit_binary_to_stack(source, slot->kind, old_value,
                                              rhs_kind, rhs, slot->kind,
                                              (uint32_t)(depth - 1), loc))
                        return false;
                    const std::string updated =
                        load_stack((uint32_t)(depth - 1), slot->kind);
                    store_slot(ins.b, slot->kind, updated);
                    break;
                }
                case ski::bc::Op::IncDecSlot: {
                    if (ins.b >= proto_.slots.size())
                        return false;
                    const ScalarSlotInfo *slot = slot_info(ins.b);
                    if (!slot || slot->kind == ScalarKind::None)
                        return false;
                    const std::string old_value =
                        load_slot(ins.b, slot->kind);
                    const char op_char = ins.a ? '+' : '-';
                    const std::string one =
                        slot->kind == ScalarKind::Float ? "1.0" : "1";
                    if (!emit_binary_to_stack(op_char, slot->kind, old_value,
                                              slot->kind, one, slot->kind,
                                              (uint32_t)depth, loc))
                        return false;
                    const std::string updated =
                        load_stack((uint32_t)depth, slot->kind);
                    store_slot(ins.b, slot->kind, updated);
                    if ((ins.flags & 1) == 0)
                        store_stack((uint32_t)depth, slot->kind, old_value);
                    break;
                }
                case ski::bc::Op::BinarySlots: {
                    const uint32_t left_index = ins.a;
                    const uint32_t right_index = ins.b & 0xffffu;
                    const uint32_t dest_index = ins.b >> 16;
                    const ScalarSlotInfo *left = slot_info(left_index);
                    const ScalarSlotInfo *right = slot_info(right_index);
                    const ScalarSlotInfo *dest = slot_info(dest_index);
                    if (!left || !right || !dest)
                        return false;
                    char source = 0;
                    if (!slot_binary_char(ins.flags, source))
                        return false;
                    const std::string lhs =
                        load_slot(left_index, info.lhs_kind);
                    const std::string rhs =
                        load_slot(right_index, info.rhs_kind);
                    if (!emit_binary_to_stack(source, info.lhs_kind, lhs,
                                              info.rhs_kind, rhs,
                                              info.result_kind,
                                              (uint32_t)depth, loc))
                        return false;
                    const std::string result =
                        load_stack((uint32_t)depth, info.result_kind);
                    store_slot(dest_index, dest->kind, result);
                    break;
                }
                case ski::bc::Op::BinarySlotConst: {
                    if (ins.a >= proto_.slots.size() ||
                        ins.b >= proto_.consts.size())
                        return false;
                    const ScalarSlotInfo *slot = slot_info(ins.a);
                    if (!slot || slot->kind == ScalarKind::None)
                        return false;
                    char source = 0;
                    if (!slot_binary_char(ins.flags, source))
                        return false;
                    std::string rhs_literal;
                    if (!const_scalar_literal(proto_.consts[ins.b],
                                              info.rhs_kind, rhs_literal))
                        return false;
                    const std::string lhs =
                        load_slot(ins.a, info.lhs_kind);
                    if (!emit_binary_to_stack(source, info.lhs_kind, lhs,
                                              info.rhs_kind, rhs_literal,
                                              info.result_kind,
                                              (uint32_t)depth, loc))
                        return false;
                    const std::string result =
                        load_stack((uint32_t)depth, info.result_kind);
                    store_slot(ins.a, slot->kind, result);
                    break;
                }
                case ski::bc::Op::Pop:
                    break;
                case ski::bc::Op::Dup: {
                    if (depth < 1)
                        return false;
                    const std::string value =
                        load_stack((uint32_t)(depth - 1), info.lhs_kind);
                    store_stack((uint32_t)depth, info.lhs_kind, value);
                    break;
                }
                case ski::bc::Op::Swap: {
                    if (depth < 2)
                        return false;
                    const std::string lower =
                        load_stack((uint32_t)(depth - 2), info.lhs_kind);
                    const std::string upper =
                        load_stack((uint32_t)(depth - 1), info.rhs_kind);
                    store_stack((uint32_t)(depth - 2), info.rhs_kind, upper);
                    store_stack((uint32_t)(depth - 1), info.lhs_kind, lower);
                    break;
                }
                case ski::bc::Op::Neg: {
                    if (depth < 1)
                        return false;
                    const std::string operand =
                        load_stack((uint32_t)(depth - 1), info.lhs_kind);
                    if (!emit_unary_neg_to_stack(info.lhs_kind, operand,
                                                 (uint32_t)(depth - 1), loc))
                        return false;
                    break;
                }
                case ski::bc::Op::BitNot: {
                    if (depth < 1)
                        return false;
                    const std::string operand =
                        load_stack((uint32_t)(depth - 1), info.lhs_kind);
                    const std::string raw = fresh("bitnot");
                    line(raw + " = xor i64 " + operand + ", -1");
                    if (info.result_kind == ScalarKind::Byte) {
                        const std::string result = fresh("bitnotb");
                        line(result + " = and i64 " + raw + ", 255");
                        store_stack((uint32_t)(depth - 1),
                                    ScalarKind::Byte, result);
                    } else {
                        store_stack((uint32_t)(depth - 1),
                                    ScalarKind::Int, raw);
                    }
                    break;
                }
                case ski::bc::Op::Not: {
                    if (depth < 1)
                        return false;
                    const std::string operand =
                        load_stack((uint32_t)(depth - 1), info.lhs_kind);
                    const std::string truth =
                        truth_i1(info.lhs_kind, operand);
                    const std::string inverted = fresh("not");
                    line(inverted + " = xor i1 " + truth + ", true");
                    const std::string wide = fresh("noti");
                    line(wide + " = zext i1 " + inverted + " to i64");
                    store_stack((uint32_t)(depth - 1), ScalarKind::Bool,
                                wide);
                    break;
                }
                case ski::bc::Op::Add:
                case ski::bc::Op::Sub:
                case ski::bc::Op::Mul:
                case ski::bc::Op::Div:
                case ski::bc::Op::Mod:
                case ski::bc::Op::BitAnd:
                case ski::bc::Op::BitOr:
                case ski::bc::Op::BitXor:
                case ski::bc::Op::Shl:
                case ski::bc::Op::Shr:
                case ski::bc::Op::Ushr: {
                    if (depth < 2)
                        return false;
                    char source = 0;
                    if (!binary_op_char(op, source))
                        return false;
                    const std::string lhs =
                        load_stack((uint32_t)(depth - 2), info.lhs_kind);
                    const std::string rhs =
                        load_stack((uint32_t)(depth - 1), info.rhs_kind);
                    if (!emit_binary_to_stack(source, info.lhs_kind, lhs,
                                              info.rhs_kind, rhs,
                                              info.result_kind,
                                              (uint32_t)(depth - 2), loc))
                        return false;
                    break;
                }
                case ski::bc::Op::CmpEq:
                case ski::bc::Op::CmpNe:
                case ski::bc::Op::CmpLt:
                case ski::bc::Op::CmpLe:
                case ski::bc::Op::CmpGt:
                case ski::bc::Op::CmpGe: {
                    if (depth < 2)
                        return false;
                    const std::string lhs =
                        load_stack((uint32_t)(depth - 2), info.lhs_kind);
                    const std::string rhs =
                        load_stack((uint32_t)(depth - 1), info.rhs_kind);
                    const std::string cmp = compare_i1(
                        compare_code(op), info.lhs_kind, lhs, rhs);
                    if (cmp.empty())
                        return false;
                    const std::string wide = fresh("cmpi");
                    line(wide + " = zext i1 " + cmp + " to i64");
                    store_stack((uint32_t)(depth - 2), ScalarKind::Bool,
                                wide);
                    break;
                }
                case ski::bc::Op::CmpJump: {
                    if (depth < 2)
                        return false;
                    const std::string lhs =
                        load_stack((uint32_t)(depth - 2), info.lhs_kind);
                    const std::string rhs =
                        load_stack((uint32_t)(depth - 1), info.rhs_kind);
                    const std::string cmp = compare_i1(
                        ins.flags & 0x7f, info.lhs_kind, lhs, rhs);
                    if (cmp.empty())
                        return false;
                    std::string cond = cmp;
                    if ((ins.flags & 0x80) == 0) {
                        cond = fresh("cmpnot");
                        line(cond + " = xor i1 " + cmp + ", true");
                    }
                    line("br i1 " + cond + ", label %L" +
                         std::to_string(ins.b) + ", label %L" +
                         std::to_string(pc + 1));
                    falls_through = false;
                    break;
                }
                case ski::bc::Op::JumpIfFalse:
                case ski::bc::Op::JumpIfTrue: {
                    if (depth < 1)
                        return false;
                    const std::string value =
                        load_stack((uint32_t)(depth - 1), info.lhs_kind);
                    const std::string truth =
                        truth_i1(info.lhs_kind, value);
                    std::string cond = truth;
                    if (op == ski::bc::Op::JumpIfFalse) {
                        cond = fresh("jnot");
                        line(cond + " = xor i1 " + truth + ", true");
                    }
                    line("br i1 " + cond + ", label %L" +
                         std::to_string(ins.b) + ", label %L" +
                         std::to_string(pc + 1));
                    falls_through = false;
                    break;
                }
                case ski::bc::Op::Jump: {
                    line("br label %L" + std::to_string(ins.b));
                    falls_through = false;
                    break;
                }
                case ski::bc::Op::Return: {
                    if (depth < 1)
                        return false;
                    const std::string value =
                        load_stack((uint32_t)(depth - 1),
                                   plan_.return_kind);
                    const std::string boxed =
                        box(plan_.return_kind, value);
                    line("ret ptr " + boxed);
                    falls_through = false;
                    break;
                }
                default:
                    return false;
            }
            if (falls_through) {
                if (pc + 1 >= count)
                    return false;
                line("br label %L" + std::to_string(pc + 1));
            }
        }
        return true;
    }
};

} // namespace

bool lower_scalar_function(const ski::bc::Proto &proto,
                           const std::string &symbol,
                           const std::string &generic_symbol,
                           std::string &out) {
    out.clear();
    const ski::bc::ScalarPlan &plan = proto.scalar_plan;
    if (!plan.eligible || plan.version != 1 ||
        plan.ops.size() != proto.code.size() ||
        proto.stack_depth.size() < proto.code.size() ||
        plan.return_kind == ScalarKind::None)
        return false;
    if (plan.params.size() != proto.nparams)
        return false;
    scalar_lowerer lowerer(proto, plan, symbol, generic_symbol);
    return lowerer.emit(out);
}

} // namespace aot
} // namespace ski

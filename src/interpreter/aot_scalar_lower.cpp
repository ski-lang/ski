#include "aot_scalar_lower.h"

#include "scalar_contract.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_set>
#include <vector>

namespace ski {
namespace aot {

using ski::bc::ScalarKind;
using ski::bc::ScalarOpInfo;
using ski::bc::ScalarParamInfo;
using ski::bc::ScalarSlotInfo;

namespace {

struct scalar_direct_site {
    uint32_t load_pc = 0;
    uint32_t call_pc = 0;
    const ski::bc::CallDesc *desc = nullptr;
    std::uint64_t signature = 0;
};

bool scalar_kind_valid(std::uint8_t raw) {
    const ScalarKind kind = static_cast<ScalarKind>(raw);
    return kind == ScalarKind::Int || kind == ScalarKind::Float ||
           kind == ScalarKind::Bool || kind == ScalarKind::Char ||
           kind == ScalarKind::Byte;
}

bool analyze_scalar_direct_sites(
    const ski::bc::BytecodeIr &ir,
    std::vector<scalar_direct_site> &out) {
    out.clear();
    std::vector<uint32_t> loads;
    for (std::size_t pc = 0; pc < ir.code.size(); ++pc) {
        const ski::bc::Instr &ins = ir.code[pc];
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        if (op == ski::bc::Op::LoadGlobal || op == ski::bc::Op::LoadName) {
            const bool self_load =
                (ins.flags & ski::bc::kInstrFlagScalarSelfCall) != 0;
            const bool direct_load =
                (ins.flags & ski::bc::kInstrFlagScalarDirectCall) != 0;
            if (!self_load && !direct_load)
                continue;
            if (self_load == direct_load)
                return false;
            if (direct_load)
                loads.push_back(static_cast<uint32_t>(pc));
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
        if (ins.a >= ir.call_descs.size() || loads.empty())
            return false;
        const ski::bc::CallDesc &desc = ir.call_descs[ins.a];
        if (!desc.scalar_direct ||
            !scalar_kind_valid(desc.scalar_return_kind))
            return false;
        for (std::uint8_t kind : desc.scalar_param_kinds) {
            if (!scalar_kind_valid(kind))
                return false;
        }
        const std::uint64_t signature =
            ski::scalar::pack_scalar_direct_signature(
                desc.scalar_return_kind, desc.scalar_param_kinds);
        if (signature == 0)
            return false;
        scalar_direct_site site;
        site.load_pc = loads.back();
        loads.pop_back();
        site.call_pc = static_cast<uint32_t>(pc);
        site.desc = &desc;
        site.signature = signature;
        out.push_back(site);
    }
    return loads.empty();
}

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

std::string scalar_llvm_string(const std::string &text) {
    std::string out;
    out.reserve(text.size() * 2);
    static const char hex[] = "0123456789ABCDEF";
    for (unsigned char c : text) {
        if (c >= 32 && c < 127 && c != '"' && c != '\\') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('\\');
            out.push_back(hex[(c >> 4) & 0xF]);
            out.push_back(hex[c & 0xF]);
        }
    }
    return out;
}

class scalar_lowerer {
  public:
    scalar_lowerer(const ski::bc::BytecodeIr &ir, const ski::bc::ScalarPlan &plan,
                   const std::string &symbol,
                   const std::string &generic_symbol, bool internal = false,
                   const std::vector<scalar_direct_site> *direct_sites = nullptr)
        : proto_(ir), plan_(plan), symbol_(symbol),
          generic_symbol_(generic_symbol), internal_(internal),
          direct_sites_(direct_sites) {
        flattened_method_ = ski::bc::scalar_plan_flattened_method(
            proto_, plan_, method_fields_);
    }

    bool emit(std::string &out) {
        globals_.clear();
        header_.clear();
        body_.clear();
        hoisted_allocas_.clear();
        if (internal_) {
            if (!emit_internal_header())
                return false;
        } else if (!emit_header()) {
            return false;
        }
        target_ = &body_;
        if (!emit_body())
            return false;
        std::string header = header_;
        if (!hoisted_allocas_.empty()) {
            const std::size_t entry = header.find("entry:\n");
            if (entry != std::string::npos)
                header.insert(entry + 7, hoisted_allocas_);
            else
                header = hoisted_allocas_ + header;
        }
        out = globals_ + header + body_ + "}\n";
        return true;
    }

  private:
    const ski::bc::BytecodeIr &proto_;
    const ski::bc::ScalarPlan &plan_;
    const std::string &symbol_;
    const std::string &generic_symbol_;
    bool internal_ = false;
    const std::vector<scalar_direct_site> *direct_sites_ = nullptr;
    uint32_t method_fields_ = 0;
    bool flattened_method_ = false;
    uint32_t scalar_param_count() const {
        return static_cast<uint32_t>(plan_.params.size());
    }
    uint32_t mapped_ir_param(uint32_t ir_index) const {
        if (!flattened_method_)
            return ir_index;
        if (ir_index == 0 || ir_index >= proto_.nparams)
            return UINT32_MAX;
        return method_fields_ + ir_index - 1;
    }
    int direct_site_index(std::uint32_t call_pc) const {
        if (!direct_sites_)
            return -1;
        for (std::size_t i = 0; i < direct_sites_->size(); ++i) {
            if ((*direct_sites_)[i].call_pc == call_pc)
                return static_cast<int>(i);
        }
        return -1;
    }
    std::string globals_;
    std::string header_;
    std::string body_;
    std::string hoisted_allocas_;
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

    void alloca_line(const std::string &text) {
        hoisted_allocas_ += "  " + text + "\n";
    }

    void emit_failure_return() {
        if (internal_)
            line("ret i32 0");
        else
            line("ret ptr null");
    }

    void load_helper_fields(const std::vector<std::pair<const char *, int>> &fields) {
        std::string helper_type = "{ i64";
        for (int i = 0; i < 168; ++i)
            helper_type += ", ptr";
        helper_type += " }";
        for (const auto &field : fields) {
            const std::string name = field.first;
            *target_ += "  %h_" + name + "_slot = getelementptr " +
                        helper_type + ", ptr %table, i32 0, i32 " +
                        std::to_string(field.second) + "\n";
            *target_ += "  %h_" + name + " = load ptr, ptr %h_" + name +
                        "_slot\n";
        }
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
        emit_failure_return();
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
            const char *intrinsic = op == '+'
                                        ? "llvm.sadd.with.overflow.i64"
                                        : (op == '-'
                                               ? "llvm.ssub.with.overflow.i64"
                                               : "llvm.smul.with.overflow.i64");
            const std::string pair = fresh("ovpair");
            const std::string res = fresh("ires");
            const std::string overflow = fresh("ov");
            line(pair + " = call { i64, i1 } @" + std::string(intrinsic) +
                 "(i64 " + lhs + ", i64 " + rhs + ")");
            line(res + " = extractvalue { i64, i1 } " + pair + ", 0");
            line(overflow + " = extractvalue { i64, i1 } " + pair + ", 1");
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
        const std::string pair = fresh("negpair");
        const std::string res = fresh("negres");
        const std::string ov = fresh("negov");
        line(pair + " = call { i64, i1 } @llvm.ssub.with.overflow.i64("
                     "i64 0, i64 " +
             operand + ")");
        line(res + " = extractvalue { i64, i1 } " + pair + ", 0");
        line(ov + " = extractvalue { i64, i1 } " + pair + ", 1");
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
        emit_failure_return();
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
        for (int i = 0; i < 168; ++i)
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

    bool emit_internal_header() {
        header_ += "define i32 @" + symbol_ + "(ptr %table, ptr %arg_raw, ptr %out) {\n";
        header_ += "entry:\n";
        target_ = &header_;
        load_helper_fields({
            {"int_value", 2}, {"release_value", 4},
            {"float_value", 112}, {"bool_value", 113},
            {"char_value", 117}, {"byte_value", 118},
            {"set_location", 106}, {"scalar_int_binary", 114},
            {"scalar_float_binary", 115}, {"scalar_int_unary", 116},
            {"scalar_byte_binary", 119}, {"scalar_byte_mixed_shift", 120},
            {"scalar_call_enter", 122}, {"scalar_call_leave", 123},
            {"scalar_direct_resolve", 124},
            {"scalar_direct_call_enter", 126},
            {"scalar_tail_request", 127},
            {"scalar_tail_take_entry", 128},
            {"scalar_tail_args", 129},
            {"scalar_index_global", 167},
        });
        for (uint32_t i = 0; i < scalar_param_count(); ++i) {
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
            header_ += "  %st_" + std::to_string(i) + " = alloca i64\n";
            header_ += "  store i64 0, ptr %st_" + std::to_string(i) + "\n";
        }
        for (uint32_t i = 0; i < scalar_param_count(); ++i) {
            const ScalarParamInfo *param = param_info(i);
            const std::string ptr = "%raw_param_ptr_" + std::to_string(i);
            const std::string bits = "%raw_param_bits_" + std::to_string(i);
            header_ += "  " + ptr + " = getelementptr i64, ptr %arg_raw, i64 " +
                       std::to_string(i) + "\n";
            header_ += "  " + bits + " = load i64, ptr " + ptr + "\n";
            if (param->kind == ScalarKind::Float) {
                const std::string value = "%raw_param_double_" +
                                          std::to_string(i);
                header_ += "  " + value + " = bitcast i64 " + bits +
                           " to double\n";
                header_ += "  store double " + value + ", ptr %param_" +
                           std::to_string(i) + "\n";
            } else {
                header_ += "  store i64 " + bits + ", ptr %param_" +
                           std::to_string(i) + "\n";
            }
        }
        if (direct_sites_ && !direct_sites_->empty()) {
            for (std::size_t i = 0; i < direct_sites_->size(); ++i) {
                const scalar_direct_site &site = (*direct_sites_)[i];
                if (site.load_pc >= proto_.code.size())
                    return false;
                const ski::bc::Instr &load_ins = proto_.code[site.load_pc];
                const ski::bc::Op load_op =
                    static_cast<ski::bc::Op>(load_ins.op);
                if ((load_op != ski::bc::Op::LoadGlobal &&
                     load_op != ski::bc::Op::LoadName) ||
                    load_ins.b >= proto_.consts.size())
                    return false;
                const std::string &name = proto_.consts[load_ins.b].name;
                if (name.empty())
                    return false;
                const std::string gname =
                    "@" + symbol_ + "_direct_name_" + std::to_string(i);
                globals_ += gname + " = private unnamed_addr constant [" +
                            std::to_string(name.size() + 1) + " x i8] c\"" +
                            scalar_llvm_string(name) + "\\00\"\n";
                if (i > 0)
                    header_ += "Ldirect_ok_" + std::to_string(i) + ":\n";
                const std::string fn = "%direct_fn_" + std::to_string(i);
                const std::string ok = "%direct_ok_" + std::to_string(i);
                const long long slot =
                    load_op == ski::bc::Op::LoadGlobal
                        ? static_cast<long long>(load_ins.a)
                        : -1LL;
                header_ += "  " + fn +
                           " = call ptr %h_scalar_direct_resolve(i64 " +
                           std::to_string(slot) + ", ptr " + gname +
                           ", i64 " + std::to_string(name.size()) +
                           ", i64 " + std::to_string(site.signature) + ")\n";
                header_ += "  " + ok + " = icmp ne ptr " + fn +
                           ", null\n";
                const std::string next_label =
                    i + 1 < direct_sites_->size()
                        ? "Ldirect_ok_" + std::to_string(i + 1)
                        : "Ldirect_done";
                header_ += "  br i1 " + ok + ", label %" + next_label +
                           ", label %Ldirect_fail\n";
            }
            header_ += "Ldirect_done:\n";
            header_ += "  br label %L0\n";
            header_ += "Ldirect_fail:\n";
            header_ += "  ret i32 0\n";
        } else {
            header_ += "  br label %L0\n";
        }
        (void)target_;
        return true;
    }

  public:
    bool emit_recursive_wrapper(const std::string &internal_symbol,
                                std::string &out) {
        globals_.clear();
        header_.clear();
        body_.clear();
        hoisted_allocas_.clear();
        target_ = &header_;
        header_ += "define ptr @" + symbol_ + "(ptr %table, ptr %args) {\n";
        header_ += "entry:\n";
        load_helper_fields({
            {"make_int", 1}, {"int_value", 2}, {"make_float", 9},
            {"make_bool", 10}, {"make_char", 92}, {"make_byte", 93},
            {"value_kind", 111}, {"float_value", 112},
            {"bool_value", 113}, {"char_value", 117},
            {"byte_value", 118}, {"scalar_self_guard", 121},
            {"scalar_call_leave", 123},
            {"scalar_direct_guard", 125},
            {"scalar_tail_take_entry", 128},
            {"scalar_tail_args", 129},
            {"scalar_diag_base", 166},
            {"scalar_receiver_field", 168},
        });

        struct self_guard_site {
            uint32_t slot = 0;
            std::string name;
        };
        std::vector<self_guard_site> guards;
        for (const ski::bc::Instr &ins : proto_.code) {
            const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
            if (op != ski::bc::Op::LoadGlobal &&
                op != ski::bc::Op::LoadName)
                continue;
            if ((ins.flags & ski::bc::kInstrFlagScalarSelfCall) == 0)
                continue;
            if (ins.b >= proto_.consts.size())
                return false;
            const std::string &name = proto_.consts[ins.b].name;
            if (name.empty())
                return false;
            bool duplicate = false;
            for (const self_guard_site &existing : guards) {
                if (existing.slot == ins.a && existing.name == name) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate)
                guards.push_back({ins.a, name});
        }

        const bool has_direct_sites =
            direct_sites_ && !direct_sites_->empty();
        const std::string after_params =
            !guards.empty()
                ? "Lselfguard_0"
                : (has_direct_sites ? "Ldirectguard_0" : "Lbody");
        struct method_field_temp {
            uint32_t field = 0;
            std::string bits;
        };
        std::vector<method_field_temp> method_fields;
        if (flattened_method_) {
            if (proto_.nparams == 0)
                return false;
            std::unordered_set<uint32_t> seen;
            header_ += "  br label %Lmethodcheck\n";
            header_ += "Lmethodcheck:\n";
            header_ += "  %method_receiver_ptr = load ptr, ptr %args\n";
            for (const ski::bc::IndexDesc &desc : proto_.index_ops) {
                if (desc.base_kind !=
                        ski::bc::IndexBaseKind::Param ||
                    desc.base_index != 0 || desc.fields.size() != 1 ||
                    !desc.fields[0] ||
                    (!desc.slices.empty() && desc.slices[0]))
                    continue;
                if (desc.const_key >= proto_.consts.size() ||
                    proto_.consts[desc.const_key].kind !=
                        ski::bc::ConstantKind::Value ||
                    !proto_.consts[desc.const_key].value ||
                    proto_.consts[desc.const_key].value->type !=
                        T_string)
                    return false;
                if (desc.field_hint < 1 ||
                    desc.field_hint > method_fields_)
                    return false;
                const uint32_t field = desc.field_hint - 1;
                if (!seen.insert(field).second)
                    continue;
                const ScalarParamInfo *param = param_info(field);
                if (!param || param->kind == ScalarKind::None)
                    return false;
                const std::string &name =
                    ((const struct string_value_t *)
                         proto_.consts[desc.const_key].value.get())
                        ->value;
                const std::string id = std::to_string(next_++);
                const std::string gname =
                    "@" + symbol_ + "_method_field_" + id;
                globals_ += gname + " = private unnamed_addr constant [" +
                            std::to_string(name.size() + 1) + " x i8] c\"" +
                            scalar_llvm_string(name) + "\\00\"\n";
                const std::string bits = "%method_bits_" + id;
                alloca_line(bits + " = alloca i64");
                const std::string ok = "%method_ok_" + id;
                line(ok + " = call i64 %h_scalar_receiver_field(ptr " +
                     "%method_receiver_ptr, i64 " +
                     std::to_string(field) + ", ptr " + gname + ", i64 " +
                     std::to_string(name.size()) + ", i64 " +
                     std::to_string(static_cast<int>(param->kind)) +
                     ", ptr " + bits + ")");
                const std::string passed = "%method_pass_" + id;
                line(passed + " = icmp ne i64 " + ok + ", 0");
                const std::string next_label =
                    "Lmethodfield_" + std::to_string(method_fields.size() + 1);
                line("br i1 " + passed + ", label %" + next_label +
                     ", label %Lfallback");
                label_line(next_label);
                method_fields.push_back({field, bits});
            }
            for (uint32_t i = 1; i < proto_.nparams; ++i) {
                const uint32_t flat = method_fields_ + i - 1;
                const ScalarParamInfo *param = param_info(flat);
                if (!param || param->kind == ScalarKind::None)
                    return false;
                const std::string argp =
                    "%argp_" + std::to_string(i);
                const std::string raw =
                    "%rawarg_" + std::to_string(i);
                const std::string kind =
                    "%argkind_" + std::to_string(i);
                const std::string ok =
                    "%argok_" + std::to_string(i);
                header_ += "  " + argp +
                           " = getelementptr ptr, ptr %args, i64 " +
                           std::to_string(i) + "\n";
                header_ += "  " + raw + " = load ptr, ptr " + argp +
                           "\n";
                header_ += "  " + kind +
                           " = call i64 %h_value_kind(ptr " + raw +
                           ")\n";
                header_ += "  " + ok + " = icmp eq i64 " + kind +
                           ", " + std::to_string((int)param->kind) +
                           "\n";
                const std::string next_label =
                    i + 1 < proto_.nparams
                        ? "Lguard_" + std::to_string(i + 1)
                        : after_params;
                header_ += "  br i1 " + ok + ", label %" +
                           next_label + ", label %Lfallback\n";
                if (i + 1 < proto_.nparams)
                    header_ += next_label + ":\n";
            }
            if (proto_.nparams == 1)
                header_ += "  br label %" + after_params + "\n";
        } else if (proto_.nparams == 0) {
            header_ += "  br label %" + after_params + "\n";
        } else {
            for (uint32_t i = 0; i < proto_.nparams; ++i) {
                const ScalarParamInfo *param = param_info(i);
                if (!param || param->kind == ScalarKind::None)
                    return false;
                const std::string argp = "%argp_" + std::to_string(i);
                const std::string raw = "%rawarg_" + std::to_string(i);
                const std::string kind = "%argkind_" + std::to_string(i);
                const std::string ok = "%argok_" + std::to_string(i);
                header_ += "  " + argp +
                           " = getelementptr ptr, ptr %args, i64 " +
                           std::to_string(i) + "\n";
                header_ += "  " + raw + " = load ptr, ptr " + argp + "\n";
                header_ += "  " + kind + " = call i64 %h_value_kind(ptr " +
                           raw + ")\n";
                header_ += "  " + ok + " = icmp eq i64 " + kind + ", " +
                           std::to_string((int)param->kind) + "\n";
                const std::string next_label =
                    i + 1 < proto_.nparams
                        ? "Lguard_" + std::to_string(i + 1)
                        : after_params;
                header_ += "  br i1 " + ok + ", label %" + next_label +
                           ", label %Lfallback\n";
                if (i + 1 < proto_.nparams)
                    header_ += next_label + ":\n";
            }
        }

        for (std::size_t j = 0; j < guards.size(); ++j) {
            header_ += "Lselfguard_" + std::to_string(j) + ":\n";
            const std::string gname =
                "@" + symbol_ + "_selfguard_name_" + std::to_string(j);
            const std::string &name = guards[j].name;
            globals_ += gname + " = private unnamed_addr constant [" +
                        std::to_string(name.size() + 1) + " x i8] c\"" +
                        scalar_llvm_string(name) + "\\00\"\n";
            const std::string passed = "%selfguard_" + std::to_string(j);
            const std::string ok = "%selfguard_ok_" + std::to_string(j);
            header_ += "  " + passed +
                       " = call i64 %h_scalar_self_guard(i64 " +
                       std::to_string(guards[j].slot) + ", ptr " + gname +
                       ", i64 " + std::to_string(name.size()) + ")\n";
            header_ += "  " + ok + " = icmp ne i64 " + passed + ", 0\n";
            const std::string next_label =
                j + 1 < guards.size()
                    ? "Lselfguard_" + std::to_string(j + 1)
                    : (has_direct_sites ? "Ldirectguard_0" : "Lbody");
            header_ += "  br i1 " + ok + ", label %" + next_label +
                       ", label %Lfallback\n";
        }

        if (has_direct_sites) {
            for (std::size_t j = 0; j < direct_sites_->size(); ++j) {
                const scalar_direct_site &site = (*direct_sites_)[j];
                if (site.load_pc >= proto_.code.size())
                    return false;
                const ski::bc::Instr &load_ins = proto_.code[site.load_pc];
                const ski::bc::Op load_op =
                    static_cast<ski::bc::Op>(load_ins.op);
                if ((load_op != ski::bc::Op::LoadGlobal &&
                     load_op != ski::bc::Op::LoadName) ||
                    load_ins.b >= proto_.consts.size())
                    return false;
                const std::string &name = proto_.consts[load_ins.b].name;
                if (name.empty())
                    return false;
                header_ += "Ldirectguard_" + std::to_string(j) + ":\n";
                const std::string gname =
                    "@" + symbol_ + "_direct_guard_name_" +
                    std::to_string(j);
                globals_ += gname +
                            " = private unnamed_addr constant [" +
                            std::to_string(name.size() + 1) + " x i8] c\"" +
                            scalar_llvm_string(name) + "\\00\"\n";
                const long long slot =
                    load_op == ski::bc::Op::LoadGlobal
                        ? static_cast<long long>(load_ins.a)
                        : -1LL;
                const std::string passed =
                    "%directguard_" + std::to_string(j);
                const std::string ok =
                    "%directguard_ok_" + std::to_string(j);
                header_ += "  " + passed +
                           " = call i64 %h_scalar_direct_guard(i64 " +
                           std::to_string(slot) + ", ptr " + gname +
                           ", i64 " + std::to_string(name.size()) +
                           ", i64 " + std::to_string(site.signature) + ")\n";
                header_ += "  " + ok + " = icmp ne i64 " + passed +
                           ", 0\n";
                const std::string next_label =
                    j + 1 < direct_sites_->size()
                        ? "Ldirectguard_" + std::to_string(j + 1)
                        : "Lbody";
                header_ += "  br i1 " + ok + ", label %" + next_label +
                           ", label %Lfallback\n";
            }
        }

        header_ += "Lbody:\n";
        const uint32_t scalar_count = scalar_param_count();
        const uint32_t raw_count = scalar_count > 0 ? scalar_count : 1;
        header_ += "  %raw_args = alloca [" + std::to_string(raw_count) +
                   " x i64]\n";
        if (flattened_method_) {
            for (const method_field_temp &entry : method_fields) {
                const std::string bits = fresh("mf_bits");
                line(bits + " = load i64, ptr " + entry.bits);
                const std::string slot =
                    "%raw_args_field_" + std::to_string(entry.field);
                line(slot + " = getelementptr [" +
                     std::to_string(raw_count) +
                     " x i64], ptr %raw_args, i64 0, i64 " +
                     std::to_string(entry.field));
                line("store i64 " + bits + ", ptr " + slot);
            }
        }
        for (uint32_t i = flattened_method_ ? 1u : 0u;
             i < proto_.nparams; ++i) {
            const uint32_t flat =
                flattened_method_ ? method_fields_ + i - 1 : i;
            const ScalarParamInfo *param = param_info(flat);
            const std::string raw = "%rawarg_" + std::to_string(i);
            const std::string value = "%unboxed_arg_" + std::to_string(i);
            if (param->kind == ScalarKind::Int)
                line(value + " = call i64 %h_int_value(ptr " + raw + ")");
            else if (param->kind == ScalarKind::Float)
                line(value + " = call double %h_float_value(ptr " + raw + ")");
            else if (param->kind == ScalarKind::Bool)
                line(value + " = call i64 %h_bool_value(ptr " + raw + ")");
            else if (param->kind == ScalarKind::Char)
                line(value + " = call i64 %h_char_value(ptr " + raw + ")");
            else
                line(value + " = call i64 %h_byte_value(ptr " + raw + ")");
            std::string bits = value;
            if (param->kind == ScalarKind::Float) {
                bits = "%unboxed_bits_" + std::to_string(i);
                line(bits + " = bitcast double " + value + " to i64");
            }
            const std::string slot =
                "%raw_args_slot_" + std::to_string(flat);
            line(slot + " = getelementptr [" + std::to_string(raw_count) +
                 " x i64], ptr %raw_args, i64 0, i64 " +
                 std::to_string(flat));
            line("store i64 " + bits + ", ptr " + slot);
        }
        alloca_line("%self_out_bits = alloca i64");
        alloca_line("%self_status_slot = alloca i32");
        line("%self_diag_base = call i64 %h_scalar_diag_base()");
        line("%self_status = call i32 @" + internal_symbol +
             "(ptr %table, ptr %raw_args, ptr %self_out_bits)");
        line("store i32 %self_status, ptr %self_status_slot");
        line("br label %Lselfcheck");
        label_line("Lselfcheck");
        line("%self_cur = load i32, ptr %self_status_slot");
        line("%self_is_tail = icmp eq i32 %self_cur, 2");
        line("br i1 %self_is_tail, label %Lselftail, label %Lselfdone");
        label_line("Lselftail");
        line("%tail_entry = call ptr %h_scalar_tail_take_entry()");
        line("%tail_none = icmp eq ptr %tail_entry, null");
        line("br i1 %tail_none, label %Linnerfail, label %Lselftailcall");
        label_line("Lselftailcall");
        line("%tail_args = call ptr %h_scalar_tail_args()");
        line("%tail_status = call i32 %tail_entry(ptr %table, ptr "
             "%tail_args, ptr %self_out_bits)");
        line("store i32 %tail_status, ptr %self_status_slot");
        line("br label %Lselfcheck");
        label_line("Lselfdone");
        line("call void %h_scalar_call_leave(i64 %self_diag_base)");
        line("%self_ok = icmp ne i32 %self_cur, 0");
        line("br i1 %self_ok, label %Lbox, label %Linnerfail");
        label_line("Linnerfail");
        line("call void %h_scalar_call_leave(i64 %self_diag_base)");
        line("ret ptr null");
        label_line("Lbox");
        line("%self_result_bits = load i64, ptr %self_out_bits");
        std::string boxed;
        if (plan_.return_kind == ScalarKind::Float) {
            line("%self_result_double = bitcast i64 %self_result_bits to double");
            boxed = "%self_result_box";
            line(boxed + " = call ptr %h_make_float(double %self_result_double)");
        } else if (plan_.return_kind == ScalarKind::Int) {
            boxed = "%self_result_box";
            line(boxed + " = call ptr %h_make_int(i64 %self_result_bits)");
        } else if (plan_.return_kind == ScalarKind::Bool) {
            boxed = "%self_result_box";
            line(boxed + " = call ptr %h_make_bool(i64 %self_result_bits)");
        } else if (plan_.return_kind == ScalarKind::Char) {
            boxed = "%self_result_box";
            line(boxed + " = call ptr %h_make_char(i64 %self_result_bits)");
        } else {
            boxed = "%self_result_box";
            line(boxed + " = call ptr %h_make_byte(i64 %self_result_bits)");
        }
        line("ret ptr " + boxed);
        label_line("Lfallback");
        line("%fallback_result = call ptr @" + generic_symbol_ +
             "(ptr %table, ptr %args)");
        line("ret ptr %fallback_result");
        std::string header = header_;
        if (!hoisted_allocas_.empty()) {
            const std::size_t entry = header.find("entry:\n");
            if (entry != std::string::npos)
                header.insert(entry + 7, hoisted_allocas_);
            else
                header = hoisted_allocas_ + header;
        }
        out = globals_ + header + "}\n";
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
                case ski::bc::Op::LoadGlobal:
                case ski::bc::Op::LoadName: {
                    if (!internal_)
                        return false;
                    const uint8_t call_flags = static_cast<uint8_t>(
                        ins.flags & (ski::bc::kInstrFlagScalarSelfCall |
                                     ski::bc::kInstrFlagScalarDirectCall));
                    if (call_flags != ski::bc::kInstrFlagScalarSelfCall &&
                        call_flags != ski::bc::kInstrFlagScalarDirectCall)
                        return false;
                    line("store i64 0, ptr %st_" + std::to_string(depth));
                    break;
                }
                case ski::bc::Op::Call: {
                    if (!internal_)
                        return false;
                    const bool self_call =
                        (ins.flags &
                         ski::bc::kInstrFlagScalarSelfCall) != 0;
                    const bool direct_call =
                        (ins.flags &
                         ski::bc::kInstrFlagScalarDirectCall) != 0;
                    if (self_call == direct_call)
                        return false;
                    const uint32_t argc = ins.b;
                    if (depth < static_cast<int>(argc) + 1)
                        return false;
                    const std::string id = std::to_string(next_++);
                    const std::string args_ptr =
                        (direct_call ? "%direct_args_" : "%self_args_") + id;
                    const uint32_t arg_count = argc > 0 ? argc : 1;
                    if (self_call) {
                        if (argc != proto_.nparams)
                            return false;
                        alloca_line(args_ptr + " = alloca [" +
                             std::to_string(arg_count) + " x i64]");
                        for (uint32_t i = 0; i < argc; ++i) {
                            const ScalarParamInfo *param = param_info(i);
                            if (!param ||
                                param->kind == ScalarKind::None)
                                return false;
                            const uint32_t arg_depth =
                                static_cast<uint32_t>(
                                    depth - static_cast<int>(argc) + i);
                            const std::string value =
                                load_stack(arg_depth, param->kind);
                            std::string bits = value;
                            if (param->kind == ScalarKind::Float) {
                                bits = fresh("self_arg_bits");
                                line(bits + " = bitcast double " + value +
                                     " to i64");
                            }
                            const std::string slot =
                                "%self_arg_slot_" + id + "_" +
                                std::to_string(i);
                            line(slot + " = getelementptr [" +
                                 std::to_string(arg_count) +
                                 " x i64], ptr " + args_ptr +
                                 ", i64 0, i64 " + std::to_string(i));
                            line("store i64 " + bits + ", ptr " + slot);
                        }
                        const std::string out_slot =
                            "%self_out_" + id;
                        alloca_line(out_slot + " = alloca i64");
                        const std::string status_slot =
                            "%self_status_slot_" + id;
                        alloca_line(status_slot + " = alloca i32");
                        const std::string pushed =
                            "%self_diag_" + id;
                        line(pushed +
                             " = call i64 %h_scalar_call_enter(i64 " +
                             std::to_string(loc.line) + ", i64 " +
                             std::to_string(loc.column) + ")");
                        const std::string status =
                            "%self_status_" + id;
                        line(status + " = call i32 @" + symbol_ +
                             "(ptr %table, ptr " + args_ptr + ", ptr " +
                             out_slot + ")");
                        line("store i32 " + status + ", ptr " + status_slot);
                        const std::string check_label = label("Lselfcheck");
                        const std::string tail_label = label("Lselftail");
                        const std::string tailcall_label =
                            label("Lselftailcall");
                        const std::string null_label =
                            label("Lselfcallnull");
                        const std::string done_label =
                            label("Lselfcalldone");
                        const std::string fail_label =
                            label("Lselffail");
                        const std::string ok_label =
                            label("Lselfok");
                        line("br label %" + check_label);
                        label_line(check_label);
                        const std::string cur = fresh("selfcur");
                        line(cur + " = load i32, ptr " + status_slot);
                        const std::string is_tail = fresh("selftail");
                        line(is_tail + " = icmp eq i32 " + cur + ", 2");
                        line("br i1 " + is_tail + ", label %" +
                             tail_label + ", label %" + done_label);
                        label_line(tail_label);
                        const std::string entry =
                            fresh("tailentry");
                        line(entry +
                             " = call ptr %h_scalar_tail_take_entry()");
                        const std::string none = fresh("tailnone");
                        line(none + " = icmp eq ptr " + entry + ", null");
                        line("br i1 " + none + ", label %" + null_label +
                             ", label %" + tailcall_label);
                        label_line(null_label);
                        line("store i32 0, ptr " + status_slot);
                        line("br label %" + done_label);
                        label_line(tailcall_label);
                        const std::string tail_args =
                            fresh("tailargs");
                        line(tail_args +
                             " = call ptr %h_scalar_tail_args()");
                        const std::string next_status =
                            fresh("tailstatus");
                        line(next_status + " = call i32 " + entry +
                             "(ptr %table, ptr " + tail_args + ", ptr " +
                             out_slot + ")");
                        line("store i32 " + next_status + ", ptr " +
                             status_slot);
                        line("br label %" + check_label);
                        label_line(done_label);
                        line("call void %h_scalar_call_leave(i64 " +
                             pushed + ")");
                        const std::string final_status =
                            fresh("selfstatus");
                        line(final_status + " = load i32, ptr " +
                             status_slot);
                        const std::string failed =
                            "%self_failed_" + id;
                        line(failed + " = icmp eq i32 " + final_status +
                             ", 0");
                        line("br i1 " + failed + ", label %" +
                             fail_label + ", label %" + ok_label);
                        label_line(fail_label);
                        emit_failure_return();
                        label_line(ok_label);
                        const std::string result_bits =
                            "%self_bits_" + id;
                        line(result_bits + " = load i64, ptr " +
                             out_slot);
                        line("store i64 " + result_bits + ", ptr %st_" +
                             std::to_string(
                                 depth - static_cast<int>(argc) - 1));
                        break;
                    }
                    const int site_index =
                        direct_site_index(static_cast<uint32_t>(pc));
                    if (site_index < 0)
                        return false;
                    const scalar_direct_site &site =
                        (*direct_sites_)[site_index];
                    const ski::bc::CallDesc &desc = *site.desc;
                    if (argc != desc.scalar_param_kinds.size())
                        return false;
                    alloca_line(args_ptr + " = alloca [" +
                         std::to_string(arg_count) + " x i64]");
                    for (uint32_t i = 0; i < argc; ++i) {
                        const ScalarKind kind = static_cast<ScalarKind>(
                            desc.scalar_param_kinds[i]);
                        if (kind == ScalarKind::None)
                            return false;
                        const uint32_t arg_depth =
                            static_cast<uint32_t>(
                                depth - static_cast<int>(argc) + i);
                        const std::string value =
                            load_stack(arg_depth, kind);
                        std::string bits = value;
                        if (kind == ScalarKind::Float) {
                            bits = fresh("direct_arg_bits");
                            line(bits + " = bitcast double " + value +
                                 " to i64");
                        }
                        const std::string slot =
                            "%direct_arg_slot_" + id + "_" +
                            std::to_string(i);
                        line(slot + " = getelementptr [" +
                             std::to_string(arg_count) +
                             " x i64], ptr " + args_ptr +
                             ", i64 0, i64 " + std::to_string(i));
                        line("store i64 " + bits + ", ptr " + slot);
                    }
                    const std::string out_slot = "%direct_out_" + id;
                    alloca_line(out_slot + " = alloca i64");
                    const std::string status_slot =
                        "%direct_status_slot_" + id;
                    alloca_line(status_slot + " = alloca i32");
                    if (site.load_pc >= proto_.code.size())
                        return false;
                    const ski::bc::Instr &load_ins =
                        proto_.code[site.load_pc];
                    const ski::bc::Op load_op =
                        static_cast<ski::bc::Op>(load_ins.op);
                    if ((load_op != ski::bc::Op::LoadGlobal &&
                         load_op != ski::bc::Op::LoadName) ||
                        load_ins.b >= proto_.consts.size())
                        return false;
                    const std::string &call_name =
                        proto_.consts[load_ins.b].name;
                    const long long call_slot =
                        load_op == ski::bc::Op::LoadGlobal
                            ? static_cast<long long>(load_ins.a)
                            : -1LL;
                    const std::string call_gname =
                        "@" + symbol_ + "_direct_name_" +
                        std::to_string(site_index);
                    const std::string pushed = "%direct_diag_" + id;
                    line(pushed +
                         " = call i64 %h_scalar_direct_call_enter(i64 " +
                         std::to_string(call_slot) + ", ptr " +
                         call_gname + ", i64 " +
                         std::to_string(call_name.size()) + ", i64 " +
                         std::to_string(loc.line) + ", i64 " +
                         std::to_string(loc.column) + ")");
                    const std::string status = "%direct_status_" + id;
                    const std::string fn =
                        "%direct_fn_" + std::to_string(site_index);
                    line(status + " = call i32 " + fn +
                         "(ptr %table, ptr " + args_ptr + ", ptr " +
                         out_slot + ")");
                    line("store i32 " + status + ", ptr " + status_slot);
                    const std::string check_label =
                        label("Ldirectcheck");
                    const std::string tail_label =
                        label("Ldirecttail");
                    const std::string tailcall_label =
                        label("Ldirecttailcall");
                    const std::string null_label =
                        label("Ldirectcallnull");
                    const std::string done_label =
                        label("Ldirectcalldone");
                    const std::string fail_label = label("Ldirectfail");
                    const std::string ok_label = label("Ldirectok");
                    line("br label %" + check_label);
                    label_line(check_label);
                    const std::string cur = fresh("directcur");
                    line(cur + " = load i32, ptr " + status_slot);
                    const std::string is_tail = fresh("directistail");
                    line(is_tail + " = icmp eq i32 " + cur + ", 2");
                    line("br i1 " + is_tail + ", label %" +
                         tail_label + ", label %" + done_label);
                    label_line(tail_label);
                    const std::string entry = fresh("tailentry");
                    line(entry +
                         " = call ptr %h_scalar_tail_take_entry()");
                    const std::string none = fresh("tailnone");
                    line(none + " = icmp eq ptr " + entry + ", null");
                    line("br i1 " + none + ", label %" + null_label +
                         ", label %" + tailcall_label);
                    label_line(null_label);
                    line("store i32 0, ptr " + status_slot);
                    line("br label %" + done_label);
                    label_line(tailcall_label);
                    const std::string tail_args = fresh("tailargs");
                    line(tail_args +
                         " = call ptr %h_scalar_tail_args()");
                    const std::string next_status =
                        fresh("tailstatus");
                    line(next_status + " = call i32 " + entry +
                         "(ptr %table, ptr " + tail_args + ", ptr " +
                         out_slot + ")");
                    line("store i32 " + next_status + ", ptr " +
                         status_slot);
                    line("br label %" + check_label);
                    label_line(done_label);
                    line("call void %h_scalar_call_leave(i64 " + pushed +
                         ")");
                    const std::string final_status =
                        fresh("directstatus");
                    line(final_status + " = load i32, ptr " +
                         status_slot);
                    const std::string failed =
                        "%direct_failed_" + id;
                    line(failed + " = icmp eq i32 " + final_status +
                         ", 0");
                    line("br i1 " + failed + ", label %" + fail_label +
                         ", label %" + ok_label);
                    label_line(fail_label);
                    emit_failure_return();
                    label_line(ok_label);
                    const std::string result_bits =
                        "%direct_bits_" + id;
                    line(result_bits + " = load i64, ptr " + out_slot);
                    line("store i64 " + result_bits + ", ptr %st_" +
                         std::to_string(
                             depth - static_cast<int>(argc) - 1));
                    break;
                }
                case ski::bc::Op::TailCall: {
                    if (!internal_)
                        return false;
                    const bool self_call =
                        (ins.flags &
                         ski::bc::kInstrFlagScalarSelfCall) != 0;
                    const bool direct_call =
                        (ins.flags &
                         ski::bc::kInstrFlagScalarDirectCall) != 0;
                    if (self_call == direct_call)
                        return false;
                    const uint32_t argc = ins.b;
                    if (depth < static_cast<int>(argc) + 1)
                        return false;
                    if (self_call) {
                        if (argc != proto_.nparams)
                            return false;
                        for (uint32_t i = 0; i < argc; ++i) {
                            const ScalarParamInfo *param = param_info(i);
                            if (!param ||
                                param->kind == ScalarKind::None)
                                return false;
                            const uint32_t arg_depth =
                                static_cast<uint32_t>(
                                    depth - static_cast<int>(argc) + i);
                            const std::string value =
                                load_stack(arg_depth, param->kind);
                            store_param(i, param->kind, value);
                        }
                        for (const ScalarSlotInfo &slot : plan_.slots) {
                            if (slot.kind == ScalarKind::None)
                                continue;
                            line("store " +
                                 std::string(scalar_type(slot.kind)) + " " +
                                 scalar_zero(slot.kind) + ", ptr %slot_" +
                                 std::to_string(slot.index));
                        }
                        line("br label %L0");
                        falls_through = false;
                        break;
                    }
                    const int site_index =
                        direct_site_index(static_cast<uint32_t>(pc));
                    if (site_index < 0)
                        return false;
                    const scalar_direct_site &site =
                        (*direct_sites_)[site_index];
                    const ski::bc::CallDesc &desc = *site.desc;
                    if (argc != desc.scalar_param_kinds.size())
                        return false;
                    const std::string id = std::to_string(next_++);
                    const uint32_t arg_count = argc > 0 ? argc : 1;
                    const std::string args_ptr =
                        "%tail_args_" + id;
                    alloca_line(args_ptr + " = alloca [" +
                         std::to_string(arg_count) + " x i64]");
                    for (uint32_t i = 0; i < argc; ++i) {
                        const ScalarKind kind =
                            static_cast<ScalarKind>(
                                desc.scalar_param_kinds[i]);
                        if (kind == ScalarKind::None)
                            return false;
                        const uint32_t arg_depth =
                            static_cast<uint32_t>(
                                depth - static_cast<int>(argc) + i);
                        const std::string value =
                            load_stack(arg_depth, kind);
                        std::string bits = value;
                        if (kind == ScalarKind::Float) {
                            bits = fresh("tail_arg_bits");
                            line(bits + " = bitcast double " + value +
                                 " to i64");
                        }
                        const std::string slot =
                            "%tail_arg_slot_" + id + "_" +
                            std::to_string(i);
                        line(slot + " = getelementptr [" +
                             std::to_string(arg_count) +
                             " x i64], ptr " + args_ptr +
                             ", i64 0, i64 " + std::to_string(i));
                        line("store i64 " + bits + ", ptr " + slot);
                    }
                    const std::string fn =
                        "%direct_fn_" + std::to_string(site_index);
                    if (site.load_pc >= proto_.code.size())
                        return false;
                    const ski::bc::Instr &load_ins =
                        proto_.code[site.load_pc];
                    const ski::bc::Op load_op =
                        static_cast<ski::bc::Op>(load_ins.op);
                    if ((load_op != ski::bc::Op::LoadGlobal &&
                         load_op != ski::bc::Op::LoadName) ||
                        load_ins.b >= proto_.consts.size())
                        return false;
                    const std::string &call_name =
                        proto_.consts[load_ins.b].name;
                    if (call_name.empty())
                        return false;
                    const long long call_slot =
                        load_op == ski::bc::Op::LoadGlobal
                            ? static_cast<long long>(load_ins.a)
                            : -1LL;
                    const std::string call_gname =
                        "@" + symbol_ + "_direct_name_" +
                        std::to_string(site_index);
                    const std::string tail_diag =
                        "%tail_diag_" + id;
                    line(tail_diag +
                         " = call i64 %h_scalar_direct_call_enter(i64 " +
                         std::to_string(call_slot) + ", ptr " +
                         call_gname + ", i64 " +
                         std::to_string(call_name.size()) + ", i64 " +
                         std::to_string(loc.line) + ", i64 " +
                         std::to_string(loc.column) + ")");
                    line("call void %h_scalar_tail_request(ptr " + fn +
                         ", ptr " + args_ptr + ", i64 " +
                         std::to_string(argc) + ")");
                    line("ret i32 2");
                    falls_through = false;
                    break;
                }
                case ski::bc::Op::GetIndexBaseCached: {
                    if (!internal_ || ins.b >= proto_.index_ops.size())
                        return false;
                    const ski::bc::IndexDesc &desc =
                        proto_.index_ops[ins.b];
                    const ScalarKind out_kind = info.result_kind;
                    if (flattened_method_) {
                        if (out_kind == ScalarKind::None ||
                            desc.base_kind !=
                                ski::bc::IndexBaseKind::Param ||
                            desc.base_index != 0 ||
                            desc.fields.size() != 1 || !desc.fields[0] ||
                            (!desc.slices.empty() && desc.slices[0]) ||
                            desc.field_hint < 1 ||
                            desc.field_hint > method_fields_)
                            return false;
                        const ScalarParamInfo *param =
                            param_info(desc.field_hint - 1);
                        if (!param || param->kind == ScalarKind::None)
                            return false;
                        const std::string value = load_param(
                            desc.field_hint - 1, param->kind);
                        store_stack((uint32_t)depth, param->kind, value);
                        break;
                    }
                    if (out_kind == ScalarKind::None ||
                        desc.base_kind !=
                            ski::bc::IndexBaseKind::Global ||
                        desc.fields.size() != 1 || desc.fields[0] ||
                        (!desc.slices.empty() && desc.slices[0]) ||
                        desc.const_key >= proto_.consts.size() ||
                        proto_.consts[desc.const_key].kind !=
                            ski::bc::ConstantKind::Value ||
                        !proto_.consts[desc.const_key].value)
                        return false;
                    const value_t *key =
                        proto_.consts[desc.const_key].value.get();
                    long long key_kind = 0;
                    long long key_bits = 0;
                    std::string key_text;
                    bool key_is_string = false;
                    switch (key->type) {
                        case T_int:
                            key_kind = 1;
                            key_bits = ((const int_value_t *)key)->value;
                            break;
                        case T_float: {
                            key_kind = 2;
                            const double number =
                                ((const float_value_t *)key)->value;
                            uint64_t bits = 0;
                            std::memcpy(&bits, &number, sizeof(bits));
                            key_bits = static_cast<long long>(bits);
                            break;
                        }
                        case T_bool:
                            key_kind = 3;
                            key_bits =
                                ((const bool_value_t *)key)->value ? 1 : 0;
                            break;
                        case T_char:
                            key_kind = 4;
                            key_bits = ((const char_value_t *)key)->value;
                            break;
                        case T_byte:
                            key_kind = 5;
                            key_bits = ((const byte_value_t *)key)->value;
                            break;
                        case T_string:
                            key_kind = 6;
                            key_is_string = true;
                            key_text = ((const string_value_t *)key)->value
                                           ? ((const string_value_t *)key)
                                                 ->value
                                           : "";
                            break;
                        default:
                            return false;
                    }
                    const std::string id = std::to_string(next_++);
                    const std::string base_gname =
                        "@" + symbol_ + "_scalar_idx_base_" + id;
                    globals_ += base_gname +
                                " = private unnamed_addr constant [" +
                                std::to_string(desc.base_name.size() + 1) +
                                " x i8] c\"" +
                                scalar_llvm_string(desc.base_name) +
                                "\\00\"\n";
                    std::string key_ptr = "null";
                    long long key_len = 0;
                    if (key_is_string) {
                        const std::string key_gname =
                            "@" + symbol_ + "_scalar_idx_key_" + id;
                        globals_ += key_gname +
                                    " = private unnamed_addr constant [" +
                                    std::to_string(key_text.size() + 1) +
                                    " x i8] c\"" +
                                    scalar_llvm_string(key_text) +
                                    "\\00\"\n";
                        key_ptr = key_gname;
                        key_len = static_cast<long long>(key_text.size());
                    }
                    set_location(loc);
                    const std::string ok = fresh("idxok");
                    line(ok + " = call i64 %h_scalar_index_global(i64 " +
                         std::to_string(desc.base_index) + ", ptr " +
                         base_gname + ", i64 " +
                         std::to_string(key_kind) + ", i64 " +
                         std::to_string(key_bits) + ", ptr " + key_ptr +
                         ", i64 " + std::to_string(key_len) + ", i64 " +
                         std::to_string(static_cast<int>(out_kind)) +
                         ", ptr %st_" + std::to_string(depth) + ")");
                    const std::string failed = fresh("idxfail");
                    line(failed + " = icmp eq i64 " + ok + ", 0");
                    const std::string fail_label = label("Lidxfail");
                    const std::string ok_label = label("Lidxok");
                    line("br i1 " + failed + ", label %" + fail_label +
                         ", label %" + ok_label);
                    label_line(fail_label);
                    emit_failure_return();
                    label_line(ok_label);
                    break;
                }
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
                    const uint32_t mapped = mapped_ir_param(ins.b);
                    if (mapped == UINT32_MAX ||
                        !param_info(mapped))
                        return false;
                    const ScalarParamInfo *param = param_info(mapped);
                    const std::string value =
                        load_param(mapped, param->kind);
                    store_stack((uint32_t)depth, param->kind, value);
                    break;
                }
                case ski::bc::Op::StoreParam: {
                    const uint32_t mapped = mapped_ir_param(ins.b);
                    if (mapped == UINT32_MAX || depth < 1 ||
                        !param_info(mapped))
                        return false;
                    const ScalarParamInfo *param = param_info(mapped);
                    const std::string value =
                        load_stack((uint32_t)(depth - 1), param->kind);
                    store_param(mapped, param->kind, value);
                    break;
                }
                case ski::bc::Op::CompoundParam: {
                    const uint32_t mapped = mapped_ir_param(ins.b);
                    if (mapped == UINT32_MAX || depth < 1 ||
                        !param_info(mapped))
                        return false;
                    const ScalarParamInfo *param = param_info(mapped);
                    const ScalarKind rhs_kind = info.rhs_kind;
                    const std::string old_value =
                        load_param(mapped, param->kind);
                    const std::string rhs =
                        load_stack((uint32_t)(depth - 1), rhs_kind);
                    const char source = (char)(ins.flags & 0x7fu);
                    if (!emit_binary_to_stack(source, param->kind, old_value,
                                              rhs_kind, rhs, param->kind,
                                              (uint32_t)(depth - 1), loc))
                        return false;
                    const std::string updated =
                        load_stack((uint32_t)(depth - 1), param->kind);
                    store_param(mapped, param->kind, updated);
                    break;
                }
                case ski::bc::Op::IncDecParam: {
                    const uint32_t mapped = mapped_ir_param(ins.b);
                    if (mapped == UINT32_MAX || !param_info(mapped))
                        return false;
                    const ScalarParamInfo *param = param_info(mapped);
                    const std::string old_value =
                        load_param(mapped, param->kind);
                    const char op_char = ins.a ? '+' : '-';
                    const std::string one =
                        param->kind == ScalarKind::Float ? "1.0" : "1";
                    if (!emit_binary_to_stack(op_char, param->kind, old_value,
                                              param->kind, one, param->kind,
                                              (uint32_t)depth, loc))
                        return false;
                    const std::string updated =
                        load_stack((uint32_t)depth, param->kind);
                    store_param(mapped, param->kind, updated);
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
                    if (internal_) {
                        std::string bits = value;
                        if (plan_.return_kind == ScalarKind::Float) {
                            bits = fresh("ret_bits");
                            line(bits + " = bitcast double " + value +
                                 " to i64");
                        }
                        line("store i64 " + bits + ", ptr %out");
                        line("ret i32 1");
                    } else {
                        const std::string boxed =
                            box(plan_.return_kind, value);
                        line("ret ptr " + boxed);
                    }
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

bool lower_scalar_function(const ski::bc::BytecodeIr &ir,
                           const std::string &symbol,
                           const std::string &generic_symbol,
                           std::string &out) {
    out.clear();
    const ski::bc::ScalarPlan &plan = ir.scalar_plan;
    if (!plan.eligible || plan.version != 1 ||
        plan.ops.size() != ir.code.size() ||
        ir.stack_depth.size() < ir.code.size() ||
        plan.return_kind == ScalarKind::None)
        return false;
    uint32_t method_fields = 0;
    const bool flattened_method =
        ski::bc::scalar_plan_flattened_method(ir, plan, method_fields);
    if (ir.is_method && !flattened_method)
        return false;
    if (flattened_method) {
        if (plan.params.size() !=
            method_fields + (ir.nparams > 0 ? ir.nparams - 1 : 0))
            return false;
        for (const ski::bc::Instr &ins : ir.code) {
            const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
            if (op != ski::bc::Op::LoadGlobal &&
                op != ski::bc::Op::LoadName &&
                op != ski::bc::Op::Call &&
                op != ski::bc::Op::TailCall)
                continue;
            if ((ins.flags &
                 (ski::bc::kInstrFlagScalarSelfCall |
                  ski::bc::kInstrFlagScalarDirectCall)) != 0)
                return false;
        }
    } else if (plan.params.size() != ir.nparams) {
        return false;
    }
    std::vector<scalar_direct_site> direct_sites;
    if (!analyze_scalar_direct_sites(ir, direct_sites))
        return false;
    const std::string internal_symbol = symbol + "_scalar_abi";
    std::string wrapper;
    scalar_lowerer wrapper_lowerer(ir, plan, symbol, generic_symbol,
                                   false, &direct_sites);
    if (!wrapper_lowerer.emit_recursive_wrapper(internal_symbol, wrapper))
        return false;
    std::string internal;
    scalar_lowerer internal_lowerer(ir, plan, internal_symbol,
                                    generic_symbol, true, &direct_sites);
    if (!internal_lowerer.emit(internal))
        return false;
    out = wrapper + internal;
    return true;
}

} // namespace aot
} // namespace ski

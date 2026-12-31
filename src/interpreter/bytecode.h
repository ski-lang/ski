#ifndef SKI_BYTECODE_H
#define SKI_BYTECODE_H

#include "valuetype.h"
#include "symbol.h"

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

struct ast;
struct symdef;
struct type_constraint;

namespace ski {
namespace bc {

/*
 * A compact, stack-based instruction.  The first implementation keeps a
 * fixed 8-byte encoding: one opcode byte, one flags byte, a 16-bit small
 * operand and a 32-bit large operand (constant index, jump target or argc).
 *
 * The layout deliberately leaves room for wide instructions and side tables
 * (inline caches, handlers, defer tables) in later phases.
 */
struct BytecodeIr;

/* Store/define instruction flag: the stored value is a direct reference to
 * a variable whose explicit closed exact type matches the target type, so
 * the runtime type coercion and constraint check can be skipped. */
constexpr uint8_t kInstrFlagStoreExact = 0x80;

/* Marks a compiler/typechecker-proven scalar self-recursive call site and
 * its callee load.  Generic backends ignore it; scalar backends may use the
 * unboxed internal self-call ABI after an entry self-binding guard.
 * Only LoadGlobal / LoadName / Call / TailCall carry this flag; other
 * opcodes reuse the flag byte for operators or other per-opcode bits. */
constexpr uint8_t kInstrFlagScalarSelfCall = 0x20;

/* Marks a compiler/typechecker-proven scalar direct call to another statically
 * resolved function.  The Call/TailCall uses `a` as an index into call_descs
 * carrying the scalar parameter / return kinds; generic backends ignore it. */
constexpr uint8_t kInstrFlagScalarDirectCall = 0x40;

/* Return instruction flag: the returned value is a direct reference to a
 * variable whose explicit closed exact type matches the function's declared
 * return type, so the return coercion/check can be skipped. */
constexpr uint8_t kInstrFlagReturnExact = 0x01;

/* CompoundGlobal / CompoundSlot flag bit: the instruction came from
 * compiler fusion of `x = x op rhs` and must keep plain binary operator
 * semantics (`apply_binary_value`) rather than `op=` semantics. */
constexpr uint8_t kInstrFlagBinaryAssign = 0x80;

struct Instr {
    uint8_t op = 0;
    uint8_t flags = 0;
    uint16_t a = 0;
    uint32_t b = 0;
};

/*
 * Frozen bytecode opcode ABI: existing numeric values are permanent and must
 * never be renumbered, removed or reused.  New opcodes are appended before
 * Count with the next unused value; unknown opcodes are rejected by the
 * decoder/verifier as requiring a newer runtime.  Instruction flag bits are
 * equally permanent: never change or reuse an existing bit's meaning; new
 * flags may only be added on new opcodes or handled with a new opcode.
 */
enum class Op : uint8_t {
    Nop = 0,

    LoadNull = 1,
    LoadConst = 2,
    LoadName = 3,

    StoreName = 4,
    CompoundName = 5,
    IncDecName = 6,
    LoadGlobal = 7,
    StoreGlobal = 8,
    CompoundGlobal = 9,
    IncDecGlobal = 10,
    DefineName = 11,
    CheckRedefine = 12,
    LoadParam = 13,
    StoreParam = 14,
    CompoundParam = 15,
    IncDecParam = 16,
    DefineSlot = 17,
    LoadSlot = 18,
    StoreSlot = 19,
    CompoundSlot = 20,
    IncDecSlot = 21,
    BinarySlots = 22,
    BinarySlotConst = 23,
    ClearSlot = 24,
    LoadUpvalue = 25,
    StoreUpvalue = 26,
    CompoundUpvalue = 27,
    IncDecUpvalue = 28,

    Pop = 29,
    Dup = 30,
    Swap = 31,

    Add = 32,
    Sub = 33,
    Mul = 34,
    Div = 35,
    Mod = 36,
    Neg = 37,
    BitAnd = 38,
    BitOr = 39,
    BitXor = 40,
    Shl = 41,
    Shr = 42,
    Ushr = 43,
    BitNot = 44,
    Not = 45,

    CmpEq = 46,
    CmpNe = 47,
    CmpLt = 48,
    CmpLe = 49,
    CmpGt = 50,
    CmpGe = 51,
    CmpJump = 52,

    IsType = 53,
    /* Validate a value against a type constant without consuming it. */
    CheckType = 54,

    Jump = 55,
    JumpIfFalse = 56,
    JumpIfTrue = 57,

    NewList = 58,
    NewDict = 59,
    GetIndex = 60,
    GetIndexCached = 61,
    GetIndexBaseCached = 62,
    GetField = 63,
    GetFieldName = 64,
    GetFieldOrEnum = 65,

    IterNew = 66,
    IterNext = 67,
    IterEnd = 68,

    SwitchCheck = 69,
    CaseMatch = 70,
    MatchBegin = 71,
    MatchTest = 72,
    MatchBind = 73,

    AssignIndex = 74,
    CompoundIndex = 75,
    IncDecIndex = 76,

    Yield = 77,
    Fail = 78,
    Pass = 79,
    Recover = 80,

    PushFailHandler = 81,
    PushRecoverHandler = 82,
    PopHandler = 83,
    PopHandlers = 84,
    CheckResult = 85,
    BindName = 86,
    EnterHandlerBody = 87,
    LeaveHandlerBody = 88,

    DeferPush = 89,

    NewStruct = 90,
    NewEnum = 91,
    DeclareStruct = 92,
    DeclareEnum = 93,
    DeclareProtocol = 94,
    DeclareImpl = 95,

    Closure = 96,
    BindFunc = 97,
    /* Attach the type arguments of call descriptor `b` to the function
     * value on top of the stack (`f[int]` as a value). */
    BindTypeArgs = 98,

    CallSpread = 99,

    DeclarePackage = 100,

    Import = 101,

    Call = 102,
    CallMethod = 103,
    StoreBack = 104,
    StoreBackPlace = 105,
    StoreResultBack = 106,
    StoreResultBackPlace = 107,
    ListAppendSelf = 108,
    ListConcatSelf = 109,
    StringAppendSelf = 110,
    TailCall = 111,
    Return = 112,

    PushScope = 113,
    PopScope = 114,

    ControlBreak = 115,
    ControlContinue = 116,
    RuntimeError = 117,

    /* Re-export an imported binding under its own name. */
    ExportName = 118,

    Count = 119
};

static_assert(static_cast<uint8_t>(Op::Count) < 256u,
              "bytecode opcode table exceeds the 8-bit encoding");
static_assert(static_cast<uint8_t>(Op::Nop) == 0u &&
                  static_cast<uint8_t>(Op::LoadNull) == 1u &&
                  static_cast<uint8_t>(Op::Return) == 112u,
              "frozen bytecode opcode numbers changed");

struct SourceLoc {
    int line = 0;
    int column = 0;
};

struct IterDesc {
    std::string key_name;
    std::string value_name;
    bool two_vars = false;
    uint32_t key_slot = UINT32_MAX;
    uint32_t value_slot = UINT32_MAX;
};

enum class IndexBaseKind : uint8_t {
    Name,
    Slot,
    Param,
    Upvalue,
    Global
};

struct IndexDesc {
    std::string base_name;
    std::vector<bool> fields;
    /* Parallel to `fields`: a slice subscript step (`x[a:b]`) carries a
     * `[start, stop, step]` bounds list as its runtime index value. */
    std::vector<bool> slices;
    /* Resolved base used to avoid a name lookup on every write. */
    IndexBaseKind base_kind = IndexBaseKind::Name;
    uint32_t base_index = UINT32_MAX;
    /*
     * Read fusion: `read_cache` selects the threaded inline cache and
     * `const_key` names the constant used as the index.  Both are only set
     * for descriptors referenced by GetIndexBaseCached.
     */
    uint32_t read_cache = UINT32_MAX;
    uint32_t const_key = UINT32_MAX;
    /*
     * `obj[key] = obj[key] op rhs` is compiled as one CompoundIndex when the
     * key and RHS are side-effect safe.  Read/operator diagnostics keep the
     * original RHS source location while write failures keep the assignment
     * instruction location.
     */
    SourceLoc read_loc;
    bool has_read_loc = false;
    /* Optional compiler field-index hint (1-based) for a constant-name
     * field read.  Runtime consumers verify the field name at that index and
     * fall back to the full lookup when it is zero or does not match. */
    uint16_t field_hint = 0;
    /* Compile-time Proven scalar result kind for a constant-key global
     * container read (ScalarKind numeric value; 0 = unknown).  The completed
     * ScalarPlan carries the kind to serialized consumers; this hint is not
     * part of the serialized index descriptor. */
    uint8_t scalar_result_kind = 0;
};

struct ImportSelectionDesc {
    std::string name;
    std::string alias;
    uint32_t slot = UINT32_MAX;
};
/* Pre-resolved receiver place for an `&self` call on a field/index chain. */
struct StoreBackDesc {
    uint32_t index_desc = UINT32_MAX;
    std::vector<uint32_t> index_slots;
};struct ImportDesc {
    std::string path;
    std::string alias;
    std::string base;
    std::vector<ImportSelectionDesc> selections;
};

struct ConstructDesc {
    std::string source;
    std::string name;
    std::string variant;
    bool is_ref = false;
    std::vector<std::string> fields;
    std::vector<bool> spread;
    /* Interned type arguments of an explicitly parameterized literal. */
    std::vector<std::shared_ptr<const struct type_constraint>> type_args;
};

struct FieldOrEnumDesc {
    std::string source;
    std::string base;
    std::string field;
};

struct CallDesc {
    std::vector<bool> spread;
    /* Explicit type arguments written at the call site (f[int](...)).
     * Empty for ordinary calls. */
    std::vector<std::shared_ptr<const struct type_constraint>> type_args;
    /* Non-empty for a spread call to a member (`obj.method(...args)`):
     * the stack value before the arguments is the receiver rather than a
     * callable value. */
    std::string method_name;
    bool method_write_back = false;
    /* Bit i: argument i is a direct referenced variable whose closed exact
     * declared type matches the callee parameter type exactly. */
    std::uint64_t static_args = 0;
    /* Static scalar direct-call signature used by scalar backends that can
     * prove the callee binding at frame entry. */
    bool scalar_direct = false;
    std::uint8_t scalar_return_kind = 0;
    std::vector<std::uint8_t> scalar_param_kinds;
};

struct PatternFieldDesc {
    std::string key;
    std::string rest_name;
    uint32_t pattern = UINT32_MAX;
    bool rest = false;
};

struct PatternSlotDesc {
    std::string name;
    uint32_t slot = UINT32_MAX;
};

struct PatternDesc {
    enum class Kind {
        Literal,
        Binding,
        Type,
        Or,
        And,
        Range,
        As,
        Rest,
        Never,
        List,
        Tuple,
        Container
    };

    Kind kind = Kind::Never;
    std::string name;
    std::string source;
    std::string type_name;
    std::string variant;
    type_constraint type;
    long long range_start = 0;
    long long range_end = 0;
    std::shared_ptr<value_t> literal_value;
    std::shared_ptr<const BytecodeIr> literal_expr;
    std::vector<uint32_t> items;
    uint32_t child = UINT32_MAX;
    std::vector<PatternFieldDesc> fields;
    std::vector<PatternSlotDesc> binding_slots;
    bool is_dict = false;
    /* True when type_name is a full visible path such as aa.bb.T or
     * aa.bb.E.A; runtime resolves struct vs enum variant. */
    bool qualified = false;
};

struct MatchArmDesc {
    uint32_t pattern = UINT32_MAX;
    bool has_guard = false;
};

/* Storage backing one captured local of a deferred expression. */
enum class DeferCaptureKind : uint8_t {
    Slot,
    Param,
    Upvalue,
};

struct DeferCapture {
    std::string name;
    DeferCaptureKind kind = DeferCaptureKind::Slot;
    uint32_t index = 0;
};

struct SlotDesc {
    std::string name;
    type_constraint type;
    bool is_const = false;
};

/* Exact closed scalar kinds eligible for shared backend specialization. */
enum class ScalarKind : uint8_t {
    None = 0,
    Int,
    Float,
    Bool,
    Char,
    Byte,
};

ScalarKind scalar_kind_from_constraint(const struct type_constraint *type);

struct ScalarParamInfo {
    uint32_t index = 0;
    ScalarKind kind = ScalarKind::None;
    bool entry_guard_required = true;
};

struct ScalarSlotInfo {
    uint32_t index = 0;
    ScalarKind kind = ScalarKind::None;
    bool immutable = false;
};

/*
 * Per-instruction scalar operand/result kinds.  `lhs_kind` is also the
 * single operand for unary operations and the condition for jumps; stores
 * and increments record the stored/result kind in `result_kind`.
 */
struct ScalarOpInfo {
    uint32_t pc = 0;
    ScalarKind lhs_kind = ScalarKind::None;
    ScalarKind rhs_kind = ScalarKind::None;
    ScalarKind result_kind = ScalarKind::None;
};

/*
 * Versioned, conservative scalar fast-path plan shared by VM / JIT / AOT.
 * It is derived from compiler type facts and BytecodeIr bytecode.  `slots` is
 * also used as the compiler-side scalar hints before the final plan is
 * built; serialization only carries the completed plan.
 */
struct ScalarPlan {
    uint32_t version = 1;
    bool eligible = false;
    ScalarKind return_kind = ScalarKind::None;
    std::vector<ScalarParamInfo> params;
    std::vector<ScalarSlotInfo> slots;
    std::vector<ScalarOpInfo> ops;
};

/*
 * Operand-level static type plan for IR analysis (P2).  It records the
 * conservative lattice fact for each parameter, slot and stack operand while
 * walking the CFG.  `Exact` is a proven closed scalar kind; `Dynamic` means
 * the value is known not to be a single exact scalar (or control flow merged
 * incompatible kinds); `Unknown` means no usable fact was available.
 * `Callable` is an internal marker for a guarded scalar direct/self call
 * target load.
 */
enum class IrTypeState : uint8_t {
    Unknown = 0,
    Exact,
    Dynamic,
    Callable,
};

struct IrTypeFact {
    IrTypeState state = IrTypeState::Unknown;
    ScalarKind scalar = ScalarKind::None;
};

inline bool ir_type_fact_equal(const IrTypeFact &a, const IrTypeFact &b) {
    return a.state == b.state && a.scalar == b.scalar;
}

struct IrOpTypeInfo {
    uint32_t pc = 0;
    IrTypeFact lhs;
    IrTypeFact rhs;
    IrTypeFact result;
    bool lhs_present = false;
    bool rhs_present = false;
    bool result_present = false;
    bool scalar_valid = false;
    bool analyzed = false;
};

/*
 * Derived operand-level type facts for one BytecodeIr.  `ops` is indexed by
 * pc and contains `Unknown`/absent facts for instructions that could not be
 * analyzed.  `complete` is false when the dataflow stopped at an unsupported
 * opcode or control-flow merge conflict; `failure_reason` describes the
 * first conservative stop.  This plan stays derived/in-memory (ScalarPlan
 * remains the serialized fast-path view), so it does not change the IR ABI.
 */
struct IrTypePlan {
    uint32_t version = 1;
    bool complete = false;
    std::string failure_reason;
    std::vector<IrTypeFact> params;
    std::vector<IrTypeFact> slots;
    std::vector<IrTypeFact> return_facts;
    std::vector<IrOpTypeInfo> ops;
    std::string scalar_failure_reason;
    bool scalar_flow_conflict = false;
};

struct DeclDesc {
    std::string name;
    type_constraint type;
    bool exported = false;
    bool is_const = false;
};

struct DeclFieldMeta {
    std::string name;
    type_constraint type;
    std::shared_ptr<function_code> default_code;
    bool implicit_default = false;
    bool type_omitted = false;
};

struct DeclMethodMeta {
    std::string name;
    std::shared_ptr<function_code> code;
};

struct StructDeclMeta {
    std::string source;
    std::string module;
    std::string name;
    bool exported = false;
    std::vector<std::string> generic_params;
    std::vector<std::string> generic_defaults;
    std::vector<std::string> generic_constraints;
    std::vector<DeclFieldMeta> fields;
};

struct EnumVariantMeta {
    std::string name;
    std::vector<DeclFieldMeta> fields;
};

struct EnumDeclMeta {
    std::string source;
    std::string module;
    std::string name;
    bool exported = false;
    std::vector<std::string> generic_params;
    std::vector<std::string> generic_defaults;
    std::vector<std::string> generic_constraints;
    std::vector<EnumVariantMeta> variants;
};

struct ProtocolParamMeta {
    std::string name;
    type_constraint type;
    bool variadic = false;
    bool has_default = false;
    /* True for an `&self` receiver. */
    bool inout_receiver = false;
};

struct ProtocolMethodMeta {
    std::string name;
    std::vector<ProtocolParamMeta> params;
    /* Optional declared return type of the protocol method. */
    std::shared_ptr<const type_constraint> return_type;
    /* Optional default implementation compiled with the protocol. */
    std::shared_ptr<function_code> code;
};

struct ProtocolDeclMeta {
    std::string source;
    std::string module;
    std::string name;
    bool exported = false;
    std::vector<std::string> generic_params;
    std::vector<std::string> generic_constraints;
    std::vector<ProtocolMethodMeta> methods;
};

struct ImplDeclMeta {
    std::string source;
    std::string type_name;
    /* Reserved for serialization compatibility; protocol impls were removed. */
    std::string protocol_name;
    bool has_protocol = false;
    std::vector<DeclMethodMeta> methods;
};

struct PackageDesc {
    std::string name;
    std::shared_ptr<const BytecodeIr> body;
};

enum class ConstantKind {
    Value,
    Name,
    Type,
    Function
};

struct Constant {
    ConstantKind kind = ConstantKind::Value;
    std::shared_ptr<value_t> value;
    std::string name;
    const struct type_constraint *type = nullptr;
    std::shared_ptr<type_constraint> type_storage;
    std::shared_ptr<function_code> function;
};

/*
 * Per-name inline cache for globals.  It is shared by every Executor that
 * runs this BytecodeIr and is only valid while the owning global scope and its
 * generation are unchanged.
 */
struct NameCacheEntry {
    struct symbol *sym = nullptr;
    const void *global_owner = nullptr;
    uint64_t generation = 0;
};

/*
 * Per-call-site member cache for `obj.field` with a literal field name.
 * It stores the resolved struct/enum owner, field slot or method.  The
 * owner pointer identifies the type definition, so redefinitions naturally
 * miss the cache.
 */
struct MemberCacheEntry {
    const void *owner = nullptr;
    int variant = -1;
    int field = -1;
    ski::intrusive_ptr<function_def> method;
    /* Cached result of the `&self` receiver-mutation analysis for `method`. */
    bool method_self_unchanged_known = false;
    bool method_self_unchanged = false;
};

/*
 * Per-call-site cache for indexing.  The key at `index` is revalidated on
 * every hit, so copy-on-write payload replacement and reordering stay safe.
 */
struct IndexReadCacheEntry {
    size_t size = 0;
    int index = -1;
    /* Field-read cache shared by direct-base field reads. */
    const void *field_owner = nullptr;
    const value_t *field_key = nullptr;
    int field_variant = -1;
    int field = -1;
    /* Direct struct-field cache target for generated-code hits. */
    const void *field_payload = nullptr;
    uint64_t field_payload_id = 0;
    value_t **field_slot = nullptr;
    /* Cached global-symbol resolution for direct-base index reads. */
    void *global_symbol = nullptr;
    const void *global_owner = nullptr;
    uint64_t global_generation = 0;
    /* Cached dict entry/value slot; valid only while payload/id and structural
     * version match. */
    const void *dict_payload = nullptr;
    uint64_t dict_payload_id = 0;
    uint64_t dict_version = 0;
    value_t **dict_slot = nullptr;
    const void *list_payload = nullptr;
    uint64_t list_payload_id = 0;
    uint64_t list_version = 0;
    value_t **list_slot = nullptr;
};

/*
 * Per-call-site cache for single-step constant-key writes.  The field owner
 * identifies the type definition; dictionary entries revalidate both the
 * size and the key at the cached slot.
 */
struct IndexWriteCacheEntry {
    const void *field_owner = nullptr;
    const value_t *field_key = nullptr;
    int field_variant = -1;
    int field = -1;
    /* Runtime identity + field slot for the generated-code scalar field-write
     * fast path.  `field_fast` is 1 only for exact int fields. */
    const void *field_payload = nullptr;
    std::uint64_t field_payload_id = 0;
    value_t **field_slot = nullptr;
    std::uint8_t field_fast = 0;
    size_t dict_size = 0;
    int dict_index = -1;
    const void *dict_payload = nullptr;
    uint64_t dict_payload_id = 0;
    uint64_t dict_version = 0;
    value_t **dict_slot = nullptr;
    const void *list_payload = nullptr;
    uint64_t list_payload_id = 0;
    uint64_t list_version = 0;
    value_t **list_slot = nullptr;
    void *global_symbol = nullptr;
    const void *global_owner = nullptr;
    uint64_t global_generation = 0;
};

struct GlobalAccessCacheEntry {
    void *symbol = nullptr;
    const void *owner = nullptr;
    uint64_t generation = 0;
};

/*
 * Per-call-site cache for `receiver.method(...)` on struct and enum values.
 * The owner pointer identifies the type definition and the generation catches
 * thread-local method-table overrides installed after the cache was filled.
 */
struct MethodCallCacheEntry {
    const void *owner = nullptr;
    ski::intrusive_ptr<function_def> method;
    uint32_t argc = 0;
    uint64_t method_generation = 0;
    int8_t tail_calls = -1;
    bool valid = false;
    /* JIT direct-entry metadata filled once the method body is compiled and
     * verified eligible; arguments are still matched per call. */
    void *jit_entry = nullptr;
    bool jit_ready = false;
    bool self_is_inout = false;
    bool self_unchanged = false;
    bool args_any = false;
    int line = 0;
    int column = 0;
    /* Inline action metadata for trivial field-read method bodies. */
    uint8_t tiny_kind = 0;
    uint8_t tiny_param = 0;
    uint8_t tiny_op = 0;
    int32_t tiny_field = -1;
    int64_t tiny_const = 0;
    /* Precomputed return-type check: 0 = unsupported, 1 = any scalar,
     * 2 = exact scalar value type. */
    uint8_t tiny_return_mode = 0;
    uint8_t tiny_return_val_type = 0;
};

/*
 * Per-call-site direct JIT call cache for ordinary CALL instructions.  The
 * cached code shared_ptr keeps the target identity alive while the cache is
 * installed; generated code still loads the current callee's function_def
 * pointer so closures retain their own captured environment.
 */
struct DirectCallCacheEntry {
    std::shared_ptr<function_code> keepalive;
    function_code *code = nullptr;
    void *entry = nullptr;
    uint32_t argc = 0;
    bool pattern_frame = false;
    bool all_args_any = false;
    bool valid = false;
    int line = 0;
    int column = 0;
    /* Inline action metadata for trivial leaf bodies. */
    uint8_t tiny_kind = 0;
    uint8_t tiny_a = 0;
    uint8_t tiny_b = 0;
    uint8_t tiny_op = 0;
    std::shared_ptr<value_t> tiny_constant;
    /* Pattern-frame tiny direct call metadata (tiny_kind == 4):
     * 1 = list pattern, 2 = dict pattern.  `tiny_a` / `tiny_b` identify
     * the pattern source items consumed by the body operation. */
    uint8_t tiny_pattern_kind = 0;
    std::string tiny_key_a;
    std::string tiny_key_b;
    /* Borrowed dict-literal key order for tiny pattern calls; the literal
     * keys at a call site are constants, so only the first call needs string
     * comparison before later calls reuse the recorded key order. */
    uint8_t tiny_literal_order = 0;
    /* Precomputed return-check mode for tiny direct calls:
     * 0 = unsupported, 1 = any scalar, 2 = exact value type. */
    uint8_t tiny_return_mode = 0;
    uint8_t tiny_return_val_type = 0;
    /* Cached fast argument validation for generated direct calls:
     * 1 = any, 2 = int, 3 = float, 4 = bool, 5 = string, 6 = char,
     * 7 = byte, 8 = null.  `arg_simple_ok` is false when any parameter
     * needs the generic type-constraint matcher. */
    bool arg_simple_ok = false;
    uint8_t arg_count = 0;
    uint8_t arg_kinds[8] = {};
};

/* Cached normalized identity for a finalized BytecodeIr.  Copies start empty so a
 * modified copy can never inherit a stale identity. */
struct BytecodeIrIdentityCache {
    mutable std::mutex mutex;
    mutable bool has_identity = false;
    mutable std::uint64_t fingerprint = 0;
    mutable std::array<std::uint8_t, 16> code_id{};

    BytecodeIrIdentityCache() = default;
    BytecodeIrIdentityCache(const BytecodeIrIdentityCache &) noexcept {}
    BytecodeIrIdentityCache(BytecodeIrIdentityCache &&) noexcept {}
    BytecodeIrIdentityCache &operator=(const BytecodeIrIdentityCache &) noexcept {
        clear();
        return *this;
    }
    BytecodeIrIdentityCache &operator=(BytecodeIrIdentityCache &&) noexcept {
        clear();
        return *this;
    }
    void clear() const {
        std::lock_guard<std::mutex> lock(mutex);
        has_identity = false;
        fingerprint = 0;
        code_id.fill(0);
    }
};

/*
 * A compiled function or top-level chunk.
 *
 * `locs` is parallel to `code`: one source location per instruction.  This is
 * enough to preserve the current diagnostics file:line:column output without
 * storing line information in every instruction.
 */
struct BytecodeIr {
    std::string name;
    std::string package;
    int def_line = 0;
    int def_column = 0;

    std::vector<Instr> code;
    std::vector<Constant> consts;
    mutable std::vector<NameCacheEntry> name_ic;
    mutable std::vector<MemberCacheEntry> member_ic;
    mutable std::vector<IndexReadCacheEntry> index_read_ic;
    mutable std::vector<IndexWriteCacheEntry> index_write_ic;
    mutable std::vector<GlobalAccessCacheEntry> global_ic;
    mutable std::vector<DirectCallCacheEntry> call_ic;
    mutable std::vector<MethodCallCacheEntry> call_method_ic;
    std::vector<SourceLoc> locs;
    std::vector<IterDesc> iters;
    std::vector<IndexDesc> index_ops;
    std::vector<StoreBackDesc> store_back_descs;
    std::vector<ImportDesc> imports;
    std::vector<ConstructDesc> constructs;
    std::vector<FieldOrEnumDesc> field_or_enum;
    std::vector<StructDeclMeta> struct_decls;
    std::vector<EnumDeclMeta> enum_decls;
    std::vector<ProtocolDeclMeta> protocol_decls;
    std::vector<ImplDeclMeta> impl_decls;
    std::vector<PackageDesc> packages;
    std::vector<PatternDesc> patterns;
    std::vector<std::vector<MatchArmDesc>> match_arms;
    std::vector<CallDesc> call_descs;
    std::vector<std::shared_ptr<const BytecodeIr>> defer_irs;
    /* Parallel to defer_irs: locals captured by each deferred expression. */
    std::vector<std::vector<DeferCapture>> defer_captures;

    std::vector<std::string> param_names;
    /* Names of the function's own generic parameters (declaration order)
     * and their source-level constraints. */
    std::vector<std::string> generic_params;
    std::vector<std::string> generic_constraints;
    /* Parallel static parameter types (compile-time checks only). */
    std::vector<struct type_constraint> param_types;
    /* Parallel compile-time hint: 1 for an unannotated plain parameter whose
     * scalar fast-path kind may be inferred under an entry guard.  The
     * completed ScalarPlan carries the inferred kinds; this hint is not part
     * of the serialized format. */
    std::vector<std::uint8_t> param_unannotated;
    /* Compile-time-only receiver field order/kinds for readonly value
     * receiver methods.  Non-empty only while building a method ScalarPlan;
     * the serialized plan carries the flattened field parameter kinds. */
    std::vector<std::pair<std::string, ScalarKind>>
        scalar_method_receiver_fields;
    /* Static return type annotation when checks_return_type is set. */
    struct type_constraint return_type;
    /*
     * Parallel to the parameter list: root pattern index used to destructure
     * a parameter, or UINT32_MAX for a plain parameter.
     */
    std::vector<uint32_t> param_patterns;
    /*
     * True when every destructuring parameter is bound into slots at frame
     * entry.  Only then may the VM enter a fast frame for the function;
     * otherwise it uses the AST call path, which binds patterns itself.
     */
    bool param_patterns_bound = false;
    std::vector<std::string> upvalues;
    /* Static types parallel to `upvalues`; compile-time only. */
    std::vector<struct type_constraint> upvalue_types;
    std::vector<SlotDesc> slots;
    ScalarPlan scalar_plan;
    std::vector<DeclDesc> decls;
    bool uses_names = false;
    /* True when a block scope is observable by name/symbol operations.  A
     * frame-level Import/GetField in the function scope alone does not force
     * every nested loop/block to allocate a runtime scope. */
    bool uses_block_scope_names = false;
    bool uses_params = false;
    bool uses_defers = false;
    bool uses_slots = false;
    /*
     * True when a fast frame can keep slot values directly instead of
     * allocating symbol cells.  Set by the compiler after the final code pass.
     */
    bool slots_direct_safe = false;
    /* True when no parameter name needs a runtime scope lookup. */
    bool params_direct = false;
    /* True when the body creates a closure that can capture parameters. */
    bool has_closures = false;
    /* True when the body installs fail/recover handlers. */
    bool uses_handlers = false;
    /* True when the first parameter is an `&self` inout receiver. */
    bool inout_receiver = false;
    /* Decorated &self wrapper: the body already published the receiver. */
    bool suppress_inout_capture = false;
    /* True for a plain &self body whose bytecode never writes the receiver
     * parameter, so value-receiver callers can skip write-back tokens. */
    bool inout_self_unchanged = false;
    /*
     * True when the body emits YIELD / break / continue, which disqualifies
     * it from the VM fast-frame path.  Set by the compiler so the call path
     * does not have to scan the code array on every call.
     */
    bool fast_frame_blocked = false;
    /* True for a function body whose declared return type must be
     * validated against the actual result inside the frame. */
    bool checks_return_type = false;
    /* Derived from the bytecode: true when every return transfers a value
     * proven to match a closed exact return type, so callers can skip the
     * epilogue return coercion entirely. */
    bool returns_exact = false;
    /* True when the frame's own types can mention a type parameter, so its
     * JIT code must push a TypeEnv entry. */
    bool may_need_type_env = false;

    uint32_t nparams = 0;
    uint32_t required_params = 0;
    uint32_t nlocals = 0;
    uint32_t max_stack = 0;
    /*
     * Operand-stack depth before each instruction, computed by the verifier.
     * -1 marks an unreachable instruction.  The JIT uses this to address
     * operands at fixed frame offsets instead of maintaining a runtime stack
     * pointer.
     */
    mutable std::vector<int> stack_depth;

    bool variadic = false;
    bool is_generator = false;
    bool is_method = false;

    uint32_t version = 1;

    /* Provider-assigned identity for metadata-only Protos reconstructed from
     * a native manifest.  When set, native dispatch resolves by code id
     * instead of hashing the (absent) bytecode. */
    std::array<std::uint8_t, 16> native_code_id{};
    bool has_native_code_id = false;
    /* Cached flow facts from the provider manifest for metadata-only Protos
     * whose instruction stream is intentionally absent. */
    bool native_metadata_present = false;
    std::vector<std::uint8_t> native_upvalue_used;
    std::vector<std::string> native_global_names;
    mutable BytecodeIrIdentityCache identity_cache;
};

using BytecodeIrPtr = std::shared_ptr<const BytecodeIr>;

/* A readonly value-receiver method ScalarPlan flattens the receiver's scalar
 * fields ahead of the explicit parameters.  Returns the receiver field count
 * (the first params entries) for such a plan, or false for ordinary plans. */
bool scalar_plan_flattened_method(const BytecodeIr &ir,
                                  const ScalarPlan &plan,
                                  uint32_t &field_count);
/* Map an original IR parameter index to its flattened ScalarPlan parameter
 * index.  Returns UINT32_MAX for the whole receiver parameter. */
uint32_t scalar_plan_ir_param_index(const BytecodeIr &ir,
                                    const ScalarPlan &plan,
                                    uint32_t ir_index);
/* Map an original IR parameter index to its flattened ScalarPlan parameter
 * index for a compile-time method layout. */
uint32_t scalar_compile_param_index(const BytecodeIr &ir,
                                    uint32_t receiver_fields,
                                    uint32_t ir_index);

const char *op_name(Op op);

/* Human-readable disassembly, used by SKI_VM_TRACE and debugging. */
std::string disassemble(const BytecodeIr &ir);

/* True when every return in the verified BytecodeIr is proven to carry the
 * function's closed exact return type. */
bool bytecode_ir_returns_exact(const BytecodeIr &ir);

/* Analyze operand/slot/stack types for a verified BytecodeIr without
 * requiring the function to be scalar-specializable.  Hints are the compiler
 * scalar-slot hints (same convention as build_scalar_plan). */
void analyze_ir_types(const BytecodeIr &ir,
                      const std::vector<ScalarSlotInfo> &hints,
                      IrTypePlan &out);
void analyze_ir_types(const BytecodeIr &ir, IrTypePlan &out);

/* Rebuild `ir.scalar_plan` from current compiler hints, type constraints,
 * bytecode and slot initialization facts.  Always conservative: any
 * unsupported opcode, control-flow merge conflict or unknown kind leaves the
 * plan ineligible. */
void build_scalar_plan(BytecodeIr &ir);

/*
 * True when executing this ir contains an explicit suspension opcode
 * (YIELD) or is a generator body.  JIT compilation rejects these.
 *
 * Ordinary functions may still suspend through native task.wait() calls;
 * their JIT slots are memory-backed GC roots, so those frames can be
 * suspended and resumed by the fiber runtime.
 */
bool bytecode_ir_may_suspend(const BytecodeIr &ir);

} // namespace bc
} // namespace ski

#endif

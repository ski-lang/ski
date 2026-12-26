#ifndef SKI_IPC_NATIVE_PROTOCOL_H
#define SKI_IPC_NATIVE_PROTOCOL_H

#include "thread_transfer_codec.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ski {
namespace bc {
struct BytecodeIr;
}
namespace ipc {

/*
 * Native AOT-first cross-process protocol ("SKNP").
 *
 * Code is never transported in a frame.  A FunctionRef carries only a
 * provider index and a 128-bit code id; captures travel as ordinary values.
 * Type descriptors may carry method/field-default code refs but never code
 * bodies.  The receiver resolves every code ref against a locally loaded
 * native provider before executing anything.
 */

inline constexpr std::uint16_t kProtocolMajor = 1;
inline constexpr std::uint16_t kProtocolMinor = 0;
inline constexpr std::size_t kFrameHeaderSize = 32;
inline constexpr char kFrameMagic[4] = {'S', 'K', 'N', 'P'};

inline constexpr std::uint32_t kDefaultMaxMetaBytes = 16u * 1024u * 1024u;
inline constexpr std::uint32_t kDefaultMaxBodyBytes = 64u * 1024u * 1024u;
inline constexpr std::uint32_t kDefaultMaxValueDepth = 64u;
inline constexpr std::uint32_t kDefaultMaxValues = 1000000u;
inline constexpr std::uint32_t kDefaultMaxProviders = 1024u;
inline constexpr std::uint32_t kDefaultMaxTypes = 65536u;
inline constexpr std::uint32_t kDefaultMaxGlobals = 65536u;
inline constexpr std::uint32_t kDefaultMaxModules = 65536u;
inline constexpr std::uint32_t kDefaultMaxCaptures = 65536u;
inline constexpr std::uint32_t kDefaultMaxHandles = 65536u;

enum class FrameType : std::uint8_t {
    Hello = 1,
    HelloAck = 2,
    Invoke = 3,
    Result = 4,
    Error = 5,
    Cancel = 6,
    Drain = 7,
    Shutdown = 8,
    ShutdownAck = 9,
    Ping = 10,
    Pong = 11,
    EntryDescriptor = 12,
    /* std.ipc Protocol.Native data frame: binary metadata + opaque body. */
    Data = 13,
};

inline constexpr std::uint8_t kFrameFlagNone = 0;
inline constexpr std::uint8_t kFrameFlagResponse = 1u << 0;

inline constexpr std::uint32_t kCapNativeOnly = 1u << 0;
inline constexpr std::uint32_t kCapHandlePass = 1u << 1;
inline constexpr std::uint32_t kCapCrc32 = 1u << 2;
inline constexpr std::uint32_t kCapBodySlicing = 1u << 3;
inline constexpr std::uint32_t kCapCancel = 1u << 4;
inline constexpr std::uint32_t kCapWorkerReuse = 1u << 5;

enum class ErrorCode : std::uint32_t {
    None = 0,
    InvalidFrame = 1,
    UnsupportedVersion = 2,
    BudgetExceeded = 3,
    InvalidValue = 4,
    MissingProvider = 5,
    ProviderMismatch = 6,
    MissingCode = 7,
    TypeConflict = 8,
    HandleUnsupported = 9,
    RuntimeError = 10,
    Canceled = 11,
};

enum class ProviderKind : std::uint8_t {
    EmbeddedSelf = 0,
    File = 1,
    InheritedHandle = 2,
    Preloaded = 3,
};

/* Capability handle kinds carried by the Invoke handle table.  Actual OS
 * descriptors travel out-of-band (SCM_RIGHTS); the frame only carries the
 * kind and binding name. */
enum class HandleKind : std::uint32_t {
    Stream = 1,
    File = 2,
    Pipe = 3,
    Process = 4,
    Channel = 5,
    Mutex = 6,
    SharedState = 7,
};

inline bool valid_handle_kind(std::uint32_t kind) {
    return kind >= static_cast<std::uint32_t>(HandleKind::Stream) &&
           kind <= static_cast<std::uint32_t>(HandleKind::SharedState);
}

enum class ValueKind : std::uint8_t {
    Null = 0,
    False = 1,
    True = 2,
    Int = 3,
    Float = 4,
    Char = 5,
    Byte = 6,
    String = 7,
    Bytes = 8,
    List = 9,
    Dict = 10,
    Set = 11,
    Deque = 12,
    Struct = 13,
    Enum = 14,
    Function = 15,
    Handle = 16,
    Namespace = 17,
    Error = 18,
    Result = 19,
    /* Reference to a previously encoded shared node; shared_index names the
     * target.  First occurrences carry shared_index on the node itself. */
    SharedRef = 20,
};

struct CodeId {
    std::array<std::uint8_t, 16> bytes{};

    friend bool operator==(const CodeId &left, const CodeId &right) {
        return left.bytes == right.bytes;
    }
    friend bool operator!=(const CodeId &left, const CodeId &right) {
        return !(left == right);
    }
};

struct ProviderId {
    std::array<std::uint8_t, 32> bytes{};

    friend bool operator==(const ProviderId &left, const ProviderId &right) {
        return left.bytes == right.bytes;
    }
    friend bool operator!=(const ProviderId &left, const ProviderId &right) {
        return !(left == right);
    }
};

std::string code_id_hex(const CodeId &id);
std::string provider_id_hex(const ProviderId &id);

/* Function layout carried outside the BytecodeIr body: closure slots, parameter
 * default thunks and parameter-pattern metadata.  It participates in the
 * normalized semantic code identity so two bodies differing only in these
 * layouts cannot share a code_id. */
struct ProtoLayout {
    std::vector<std::uint32_t> upvalue_slots;
    std::vector<std::uint8_t> default_present;
    std::vector<CodeId> default_ids;
    bool has_pattern = false;
    CodeId pattern_id{};
    std::vector<std::uint32_t> pattern_roots;
};

/* Domain-separated 128-bit code identity derived from the normalized semantic
 * BytecodeIr descriptor.  The wire field is fixed at 16 bytes. */
CodeId code_id_from_proto(const ski::bc::BytecodeIr &proto);
CodeId code_id_from_proto(const ski::bc::BytecodeIr &proto,
                          const ProtoLayout &layout);
ProviderId provider_id_from_bytes(std::string_view bytes);


struct Limits {
    std::uint32_t max_meta_bytes = kDefaultMaxMetaBytes;
    std::uint32_t max_body_bytes = kDefaultMaxBodyBytes;
    std::uint32_t max_depth = kDefaultMaxValueDepth;
    std::uint32_t max_values = kDefaultMaxValues;
    std::uint32_t max_providers = kDefaultMaxProviders;
    std::uint32_t max_types = kDefaultMaxTypes;
    std::uint32_t max_globals = kDefaultMaxGlobals;
    std::uint32_t max_modules = kDefaultMaxModules;
    std::uint32_t max_captures = kDefaultMaxCaptures;
    std::uint32_t max_handles = kDefaultMaxHandles;
};

struct FrameHeader {
    std::uint16_t major = kProtocolMajor;
    std::uint16_t minor = kProtocolMinor;
    FrameType type = FrameType::Ping;
    std::uint8_t flags = kFrameFlagNone;
    std::uint16_t header_size = static_cast<std::uint16_t>(kFrameHeaderSize);
    std::uint32_t request_id = 0;
    std::uint32_t meta_len = 0;
    std::uint32_t meta_crc32 = 0;
    std::uint64_t body_len = 0;
};

struct ProviderRef {
    ProviderId provider_id;
    ProviderKind kind = ProviderKind::EmbeddedSelf;
    /* File / InheritedHandle locator.  Empty for EmbeddedSelf/Preloaded. */
    std::string path;
    std::array<std::uint8_t, 32> artifact_sha256{};
    bool has_artifact_sha256 = false;
    /* Fast compatibility rejection before loading a provider artifact. */
    std::uint32_t runtime_abi_hash = 0;
    std::uint32_t helper_table_version = 0;
    std::string platform;
};

struct CodeRef {
    std::uint32_t provider_index = 0;
    CodeId code_id;

    friend bool operator==(const CodeRef &left, const CodeRef &right) {
        return left.provider_index == right.provider_index &&
               left.code_id == right.code_id;
    }
    friend bool operator!=(const CodeRef &left, const CodeRef &right) {
        return !(left == right);
    }
};

struct FunctionRef {
    CodeRef code;
    std::vector<std::string> upvalue_names;
    std::vector<struct WireValue> captures;
};

struct WireValue {
    ValueKind kind = ValueKind::Null;
    std::int64_t int_value = 0;
    double float_value = 0.0;
    std::uint32_t char_value = 0;
    std::uint8_t byte_value = 0;
    /* String/bytes payload. */
    std::string text;
    /* List/set/deque items; struct/enum field values; namespace field values. */
    std::vector<struct WireValue> items;
    /* Struct/enum/namespace field names, parallel to items where applicable. */
    std::vector<std::string> field_names;
    /* Dict keys and values, parallel. */
    std::vector<struct WireValue> keys;
    std::vector<struct WireValue> values;
    /* Struct/enum type index into Invoke::types. */
    std::uint32_t type_index = 0;
    std::uint32_t variant_index = 0;
    /* Capability table index. */
    std::uint32_t handle_index = 0;
    FunctionRef function;
    /* Result values use a single nested item and `result_ok` to select the
     * success or error branch. */
    bool result_ok = true;
    /* Error value payload. */
    std::string error_kind;
    std::string error_message;
    std::string error_source;
    std::int64_t error_line = 0;
    std::int64_t error_column = 0;
    std::vector<std::string> error_trace_sources;
    std::vector<std::string> error_trace_functions;
    std::vector<std::int64_t> error_trace_lines;
    std::vector<std::int64_t> error_trace_columns;
    /* First occurrence of a shared node; UINT32_MAX means unshared. */
    std::uint32_t shared_index = UINT32_MAX;
};

struct TypeFieldDesc {
    std::string name;
    transfer_codec::owned_type type;
    bool has_default = false;
    bool implicit_default = false;
    bool type_omitted = false;
    bool has_default_function = false;
    FunctionRef default_function;
};

struct TypeVariantDesc {
    std::string name;
    std::vector<TypeFieldDesc> fields;
};

struct TypeMethodDesc {
    std::string name;
    FunctionRef function;
};

enum class TypeDescKind : std::uint8_t {
    ProviderType = 0,
    InlineStruct = 1,
    InlineEnum = 2,
};

struct TypeDesc {
    TypeDescKind kind = TypeDescKind::ProviderType;
    CodeRef provider_type;
    CodeId type_id;
    bool is_enum = false;
    std::string source;
    std::string package;
    std::string module;
    std::string name;
    bool exported = false;
    std::vector<std::string> generic_params;
    std::vector<std::string> generic_defaults;
    std::vector<std::string> generic_constraints;
    std::vector<TypeFieldDesc> fields;
    std::vector<TypeVariantDesc> variants;
    std::vector<TypeMethodDesc> methods;
};

/* Stable 128-bit identity for a struct/enum descriptor.  It covers the type
 * shape, method code ids and field-default code ids, but not the provider
 * index, capture values or provider-reference wrapper. */
CodeId type_id_from_desc(const TypeDesc &type);

struct HelloMessage {
    std::uint16_t major = kProtocolMajor;
    std::uint16_t minor = kProtocolMinor;
    std::uint32_t capabilities = kCapNativeOnly | kCapCrc32 |
                                 kCapBodySlicing;
    Limits limits;
    std::vector<ProviderRef> providers;
};

struct HelloAckMessage {
    std::uint16_t selected_major = kProtocolMajor;
    std::uint16_t selected_minor = kProtocolMinor;
    std::uint32_t capabilities = 0;
    std::uint32_t error_code = 0;
    std::string error_message;
    std::vector<CodeId> missing_code_ids;
};

struct GlobalBinding {
    std::string module_scope;
    std::string name;
    WireValue value;
};

struct ModuleBinding {
    std::string key;
    std::string path;
    std::string base;
    std::vector<std::string> export_names;
    std::vector<WireValue> exports;
};

struct InvokeMessage {
    CodeRef entry;
    std::vector<std::string> entry_upvalue_names;
    std::vector<WireValue> entry_captures;
    std::vector<WireValue> args;
    std::vector<TypeDesc> types;
    std::vector<GlobalBinding> globals;
    std::vector<ModuleBinding> modules;
    std::vector<std::uint32_t> handles;
    /* Parallel binding names for handles (Message.handles keys).  May be
     * empty in codec-only frames that carry no handle names. */
    std::vector<std::string> handle_names;
};

struct ResultMessage {
    WireValue value;
    std::vector<TypeDesc> types;
};

struct ErrorMessage {
    ErrorCode code = ErrorCode::RuntimeError;
    std::string message;
    std::string source_name;
    std::int64_t line = 0;
    std::int64_t column = 0;
    std::vector<std::string> call_stack;
};

struct EntryDescriptorMessage {
    std::vector<ProviderRef> providers;
    FunctionRef entry;
    std::vector<TypeDesc> types;
    std::vector<GlobalBinding> globals;
    std::vector<ModuleBinding> modules;
};

std::uint32_t crc32(std::string_view data);

bool encode_frame(const FrameHeader &header, std::string_view meta,
                  std::string_view body, std::string &out,
                  std::string &error);
bool decode_frame(std::string_view bytes, FrameHeader &header,
                  std::string_view &meta, std::string_view &body,
                  std::string &error);
/* Validate just the fixed 32-byte frame header (no CRC/length check yet). */
bool decode_frame_header(std::string_view bytes, FrameHeader &header,
                         std::string &error);

bool encode_hello(std::uint32_t request_id, const HelloMessage &message,
                  std::string &out, std::string &error);
bool decode_hello(std::string_view bytes, HelloMessage &message,
                  std::string &error,
                  const Limits &limits = Limits{});

bool encode_hello_ack(std::uint32_t request_id,
                      const HelloAckMessage &message, std::string &out,
                      std::string &error);
bool decode_hello_ack(std::string_view bytes, HelloAckMessage &message,
                      std::string &error,
                      const Limits &limits = Limits{});

bool encode_invoke(std::uint32_t request_id, const InvokeMessage &message,
                   std::string &out, std::string &error);
bool decode_invoke(std::string_view bytes, InvokeMessage &message,
                   std::string &error,
                   const Limits &limits = Limits{});

bool encode_result(std::uint32_t request_id, const ResultMessage &message,
                   std::string &out, std::string &error);
bool decode_result(std::string_view bytes, ResultMessage &message,
                   std::string &error,
                   const Limits &limits = Limits{});

bool encode_error(std::uint32_t request_id, const ErrorMessage &message,
                  std::string &out, std::string &error);
bool decode_error(std::string_view bytes, ErrorMessage &message,
                  std::string &error,
                  const Limits &limits = Limits{});

bool encode_entry_descriptor(std::uint32_t request_id,
                             const EntryDescriptorMessage &message,
                             std::string &out, std::string &error);
bool decode_entry_descriptor(std::string_view bytes,
                             EntryDescriptorMessage &message,
                             std::string &error,
                             const Limits &limits = Limits{});

bool encode_wire_value(const WireValue &value, std::string &meta,
                       std::string &body, std::string &error);
bool decode_wire_value(std::string_view meta, std::string_view body,
                       WireValue &value, std::string &error,
                       const Limits &limits = Limits{});

} // namespace ipc
} // namespace ski

#endif

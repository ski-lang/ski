#include "ipc_native_protocol.h"

#include "bytecode.h"
#include "symbol.h"

#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

using namespace ski::ipc;

namespace {

int failures = 0;

#define CHECK(condition, message)                                             \
    do {                                                                      \
        if (!(condition)) {                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,      \
                         message);                                           \
            ++failures;                                                       \
        }                                                                     \
    } while (0)

WireValue scalar_int(std::int64_t value) {
    WireValue out;
    out.kind = ValueKind::Int;
    out.int_value = value;
    return out;
}

WireValue make_string(const char *text) {
    WireValue out;
    out.kind = ValueKind::String;
    out.text = text;
    return out;
}

CodeRef make_code_ref(std::uint32_t provider_index,
                      std::uint8_t seed = 0xA5) {
    CodeRef ref;
    ref.provider_index = provider_index;
    for (std::size_t i = 0; i < ref.code_id.bytes.size(); ++i)
        ref.code_id.bytes[i] = static_cast<std::uint8_t>(seed + i);
    return ref;
}

ProviderRef make_provider(ProviderKind kind, const char *path) {
    ProviderRef ref;
    ref.kind = kind;
    ref.path = path ? path : "";
    for (std::size_t i = 0; i < ref.provider_id.bytes.size(); ++i)
        ref.provider_id.bytes[i] = static_cast<std::uint8_t>(i * 3 + 1);
    if (kind == ProviderKind::File) {
        ref.has_artifact_sha256 = true;
        for (std::size_t i = 0; i < ref.artifact_sha256.size(); ++i)
            ref.artifact_sha256[i] = static_cast<std::uint8_t>(0xF0 - i);
    }
    ref.runtime_abi_hash = 0x12345678u;
    ref.helper_table_version = 68u;
    ref.platform = "linux-x86_64";
    return ref;
}

void test_crc_and_frame() {
    CHECK(crc32("123456789") == 0xCBF43926u, "standard CRC32 vector");
    CHECK(crc32("") == 0u, "empty CRC32");

    const std::string meta = "meta-data";
    const std::string body = "body-data";
    FrameHeader header;
    header.type = FrameType::Invoke;
    header.request_id = 42;
    std::string encoded;
    std::string error;
    CHECK(encode_frame(header, meta, body, encoded, error),
          "encode frame succeeds");

    FrameHeader decoded;
    std::string_view decoded_meta;
    std::string_view decoded_body;
    CHECK(decode_frame(encoded, decoded, decoded_meta, decoded_body, error),
          "decode frame succeeds");
    CHECK(decoded.type == FrameType::Invoke && decoded.request_id == 42,
          "frame fields round-trip");
    CHECK(decoded_meta == meta && decoded_body == body,
          "frame payload slices round-trip");
    CHECK(decoded.meta_crc32 == crc32(meta), "frame CRC stored");

    std::string truncated = encoded.substr(0, encoded.size() - 1);
    CHECK(!decode_frame(truncated, decoded, decoded_meta, decoded_body,
                        error),
          "truncated frame rejected");

    std::string trailing = encoded + "!";
    CHECK(!decode_frame(trailing, decoded, decoded_meta, decoded_body,
                        error),
          "trailing frame bytes rejected");

    std::string bad_magic = encoded;
    bad_magic[0] = 'X';
    CHECK(!decode_frame(bad_magic, decoded, decoded_meta, decoded_body,
                        error),
          "bad magic rejected");

    std::string bad_crc = encoded;
    const std::size_t meta_offset = kFrameHeaderSize;
    bad_crc[meta_offset] ^= 0x40;
    CHECK(!decode_frame(bad_crc, decoded, decoded_meta, decoded_body, error),
          "corrupted metadata rejected");

    std::string bad_flags = encoded;
    bad_flags[9] = static_cast<char>(0x80);
    CHECK(!decode_frame(bad_flags, decoded, decoded_meta, decoded_body,
                        error),
          "unknown flags rejected");

    std::string bad_version = encoded;
    bad_version[4] = 2;
    CHECK(!decode_frame(bad_version, decoded, decoded_meta, decoded_body,
                        error),
          "unsupported major version rejected");

    FrameHeader data_header;
    data_header.type = FrameType::Data;
    data_header.request_id = 17;
    std::string data_frame;
    CHECK(encode_frame(data_header, std::string_view("meta"),
                       std::string_view("body"), data_frame, error),
          "encode data frame");
    FrameHeader inspected;
    CHECK(decode_frame_header(std::string_view(data_frame).substr(0, 32),
                              inspected, error) &&
              inspected.type == FrameType::Data &&
              inspected.request_id == 17 &&
              inspected.meta_len == 4 &&
              inspected.body_len == 4,
          "inspect data frame header");
}

void test_hello_roundtrip() {
    HelloMessage hello;
    hello.capabilities = kCapNativeOnly | kCapCrc32 | kCapBodySlicing |
                         kCapWorkerReuse;
    hello.limits.max_body_bytes = 4096;
    hello.providers.push_back(make_provider(ProviderKind::EmbeddedSelf,
                                            nullptr));
    hello.providers.push_back(make_provider(ProviderKind::File,
                                            "/tmp/app-linux-arm64.skim"));
    hello.providers.push_back(make_provider(ProviderKind::InheritedHandle,
                                            nullptr));

    std::string encoded;
    std::string error;
    CHECK(encode_hello(7, hello, encoded, error), "encode hello");
    HelloMessage decoded;
    CHECK(decode_hello(encoded, decoded, error), "decode hello");
    CHECK(decoded.major == kProtocolMajor && decoded.minor == kProtocolMinor,
          "hello version");
    CHECK(decoded.capabilities == hello.capabilities,
          "hello capabilities round-trip");
    CHECK(decoded.limits.max_body_bytes == 4096,
          "hello limits round-trip");
    CHECK(decoded.providers.size() == 3, "hello provider count");
    CHECK(decoded.providers[1].kind == ProviderKind::File &&
              decoded.providers[1].path == "/tmp/app-linux-arm64.skim" &&
              decoded.providers[1].has_artifact_sha256 &&
              decoded.providers[1].artifact_sha256 ==
                  hello.providers[1].artifact_sha256 &&
              decoded.providers[1].runtime_abi_hash == 0x12345678u &&
              decoded.providers[1].helper_table_version == 68u &&
              decoded.providers[1].platform == "linux-x86_64",
          "file provider round-trip");

    /* Peer limits can only tighten local limits. */
    Limits local;
    local.max_body_bytes = 1024;
    std::string changed = encoded;
    /* Decode with a tighter ceiling must clamp, not fail. */
    HelloMessage clamped;
    CHECK(decode_hello(changed, clamped, error, local),
          "hello decodes under tighter ceiling");
    CHECK(clamped.limits.max_body_bytes == 1024,
          "remote limit clamped to local ceiling");
    CHECK(clamped.limits.max_meta_bytes ==
              std::min(hello.limits.max_meta_bytes, local.max_meta_bytes),
          "meta limit clamped");

    /* Bad provider kind is rejected. */
    std::string bad_kind = encoded;
    /* Kind byte is inside meta: header 32 + version(4)+caps(4)+limits(40)+
     * count(4)+provider_id(32). */
    const std::size_t kind_offset =
        kFrameHeaderSize + 4 + 4 + 40 + 4 + 32;
    bad_kind[kind_offset] = static_cast<char>(9);
    HelloMessage bad;
    CHECK(!decode_hello(bad_kind, bad, error),
          "invalid provider kind rejected");

    HelloAckMessage ack;
    ack.selected_major = 1;
    ack.selected_minor = 0;
    ack.capabilities = kCapNativeOnly;
    ack.error_code = 0;
    ack.error_message = "";
    ack.missing_code_ids.push_back(make_code_ref(0).code_id);
    std::string ack_bytes;
    CHECK(encode_hello_ack(7, ack, ack_bytes, error), "encode hello ack");
    HelloAckMessage ack_decoded;
    CHECK(decode_hello_ack(ack_bytes, ack_decoded, error),
          "decode hello ack");
    CHECK(ack_decoded.missing_code_ids.size() == 1 &&
              ack_decoded.missing_code_ids[0] == ack.missing_code_ids[0],
          "hello ack round-trip");
}

void test_wire_values() {
    WireValue root;
    root.kind = ValueKind::Struct;
    root.type_index = 3;
    root.field_names = {"i", "f", "s", "b", "c", "y", "list", "dict",
                        "set", "deque", "fn", "ns", "handle", "enum",
                        "error", "result"};
    root.items.resize(root.field_names.size());
    root.items[0] = scalar_int(-1234567890123LL);
    root.items[1].kind = ValueKind::Float;
    root.items[1].float_value = 1.5;
    root.items[2] = make_string("hello sknp");
    root.items[3].kind = ValueKind::True;
    root.items[4].kind = ValueKind::Char;
    root.items[4].char_value = 0x4E2D;
    root.items[5].kind = ValueKind::Byte;
    root.items[5].byte_value = 0xFE;
    root.items[6].kind = ValueKind::List;
    root.items[6].items = {scalar_int(1), make_string("two")};
    root.items[7].kind = ValueKind::Dict;
    root.items[7].keys = {make_string("k")};
    root.items[7].values = {scalar_int(9)};
    root.items[8].kind = ValueKind::Set;
    root.items[8].items = {scalar_int(3), scalar_int(4)};
    root.items[9].kind = ValueKind::Deque;
    root.items[9].items = {scalar_int(5)};
    root.items[10].kind = ValueKind::Function;
    root.items[10].function.code = make_code_ref(2);
    root.items[10].function.captures = {scalar_int(77),
                                        make_string("capture")};
    root.items[11].kind = ValueKind::Namespace;
    root.items[11].field_names = {"value", "fn"};
    root.items[11].items = {scalar_int(8), root.items[10]};
    root.items[12].kind = ValueKind::Handle;
    root.items[12].handle_index = 4;
    root.items[13].kind = ValueKind::Enum;
    root.items[13].type_index = 5;
    root.items[13].variant_index = 1;
    root.items[13].field_names = {"n"};
    root.items[13].items = {scalar_int(64)};
    root.items[14].kind = ValueKind::Error;
    root.items[14].error_kind = "runtime";
    root.items[14].error_message = "boom";
    root.items[14].error_source = "app.ski";
    root.items[14].error_line = 12;
    root.items[14].error_column = 3;
    root.items[14].error_trace_sources = {"app.ski"};
    root.items[14].error_trace_functions = {"worker"};
    root.items[14].error_trace_lines = {12};
    root.items[14].error_trace_columns = {3};
    root.items[15].kind = ValueKind::Result;
    root.items[15].result_ok = false;
    root.items[15].items = {root.items[14]};

    std::string meta;
    std::string body;
    std::string error;
    CHECK(encode_wire_value(root, meta, body, error),
          "encode nested wire value");
    WireValue decoded;
    CHECK(decode_wire_value(meta, body, decoded, error),
          "decode nested wire value");
    CHECK(decoded.kind == ValueKind::Struct &&
              decoded.type_index == 3 &&
              decoded.field_names == root.field_names,
          "struct header round-trip");
    CHECK(decoded.items.size() == root.items.size(),
          "struct field count round-trip");
    CHECK(decoded.items[0].kind == ValueKind::Int &&
              decoded.items[0].int_value == -1234567890123LL,
          "int round-trip");
    CHECK(decoded.items[1].kind == ValueKind::Float &&
              std::fabs(decoded.items[1].float_value - 1.5) < 1e-12,
          "float round-trip");
    CHECK(decoded.items[2].text == "hello sknp", "string round-trip");
    CHECK(decoded.items[4].char_value == 0x4E2D, "char round-trip");
    CHECK(decoded.items[5].byte_value == 0xFE, "byte round-trip");
    CHECK(decoded.items[6].items.size() == 2 &&
              decoded.items[6].items[1].text == "two",
          "list round-trip");
    CHECK(decoded.items[7].keys.size() == 1 &&
              decoded.items[7].values[0].int_value == 9,
          "dict round-trip");
    CHECK(decoded.items[10].kind == ValueKind::Function &&
              decoded.items[10].function.code ==
                  root.items[10].function.code &&
              decoded.items[10].function.captures.size() == 2 &&
              decoded.items[10].function.captures[1].text == "capture",
          "function ref and captures round-trip");
    CHECK(decoded.items[11].kind == ValueKind::Namespace &&
              decoded.items[11].field_names[1] == "fn" &&
              decoded.items[11].items[1].kind == ValueKind::Function,
          "namespace round-trip");
    CHECK(decoded.items[12].handle_index == 4 && decoded.items[13].variant_index == 1,
          "handle and enum round-trip");
    CHECK(decoded.items[14].kind == ValueKind::Error &&
              decoded.items[14].error_kind == "runtime" &&
              decoded.items[14].error_message == "boom" &&
              decoded.items[14].error_trace_functions.size() == 1 &&
              decoded.items[14].error_trace_functions[0] == "worker",
          "error value round-trip");
    CHECK(decoded.items[15].kind == ValueKind::Result &&
              !decoded.items[15].result_ok &&
              decoded.items[15].items.size() == 1 &&
              decoded.items[15].items[0].kind == ValueKind::Error,
          "result value round-trip");

    /* Budget rejection: excessive nesting. */
    WireValue deep;
    deep.kind = ValueKind::List;
    WireValue *cursor = &deep;
    for (int i = 0; i < 80; ++i) {
        WireValue next;
        next.kind = ValueKind::List;
        cursor->items.push_back(std::move(next));
        cursor = &cursor->items.back();
    }
    std::string deep_meta;
    std::string deep_body;
    CHECK(!encode_wire_value(deep, deep_meta, deep_body, error),
          "deep value rejected by encoder");

    /* Budget rejection: decode with tighter limits. */
    Limits tight;
    tight.max_values = 3;
    WireValue rejected;
    CHECK(!decode_wire_value(meta, body, rejected, error, tight),
          "value count budget enforced on decode");

    /* Body bounds are checked before slicing. */
    std::string bad_meta = meta;
    std::string tiny_body = body.substr(0, body.size() / 2);
    CHECK(!decode_wire_value(bad_meta, tiny_body, rejected, error),
          "out-of-bounds body slice rejected");
    CHECK(!decode_wire_value(meta, body, rejected, error, Limits{0, 1, 64, 1000000, 1024, 65536, 65536, 65536, 65536, 65536}),
          "body limit enforced");
    CHECK(!decode_wire_value(meta + "!", body, rejected, error),
          "trailing metadata rejected");

    /* Invalid value tag. */
    std::string bad_tag_meta = meta;
    bad_tag_meta[0] = static_cast<char>(0x7F);
    CHECK(!decode_wire_value(bad_tag_meta, body, rejected, error),
          "invalid value tag rejected");

    WireValue error_value;
    error_value.kind = ValueKind::Error;
    error_value.error_kind = "runtime";
    error_value.error_message = "boom";
    std::string error_meta;
    std::string error_body;
    CHECK(encode_wire_value(error_value, error_meta, error_body, error),
          "encode error wire value");
    WireValue error_decoded;
    CHECK(decode_wire_value(error_meta, error_body, error_decoded, error) &&
              error_decoded.kind == ValueKind::Error &&
              error_decoded.error_message == "boom",
          "decode error wire value");
    std::string future_tag = error_meta;
    future_tag[0] = static_cast<char>(20);
    CHECK(!decode_wire_value(future_tag, error_body, rejected, error),
          "tag past Result rejected");
    WireValue shared_list;
    shared_list.kind = ValueKind::List;
    shared_list.shared_index = 7;
    shared_list.items = {scalar_int(11)};
    WireValue shared_ref;
    shared_ref.kind = ValueKind::SharedRef;
    shared_ref.shared_index = 7;
    WireValue shared_root;
    shared_root.kind = ValueKind::List;
    shared_root.items = {shared_list, shared_ref};
    std::string shared_meta;
    std::string shared_body;
    CHECK(encode_wire_value(shared_root, shared_meta, shared_body, error),
          "encode shared wire node");
    WireValue shared_decoded;
    CHECK(decode_wire_value(shared_meta, shared_body, shared_decoded, error),
          "decode shared wire node");
    CHECK(shared_decoded.items.size() == 2 &&
              shared_decoded.items[0].shared_index == 7 &&
              shared_decoded.items[1].kind == ValueKind::SharedRef &&
              shared_decoded.items[1].shared_index == 7,
          "shared node and reference round-trip");

}

void test_invoke_and_messages() {
    InvokeMessage invoke;
    invoke.entry = make_code_ref(0, 0x11);
    invoke.entry_upvalue_names = {"captured"};
    invoke.entry_captures = {make_string("entry-capture")};
    invoke.args = {scalar_int(5), make_string("arg")};

    TypeDesc provider_type;
    provider_type.kind = TypeDescKind::ProviderType;
    provider_type.provider_type = make_code_ref(0, 0x22);
    provider_type.type_id = make_code_ref(1, 0x33).code_id;
    invoke.types.push_back(provider_type);

    TypeDesc inline_type;
    inline_type.kind = TypeDescKind::InlineStruct;
    inline_type.is_enum = false;
    inline_type.source = "app.ski";
    inline_type.package = "app";
    inline_type.module = "m";
    inline_type.name = "Point";
    inline_type.exported = true;
    inline_type.generic_params = {"T"};
    inline_type.generic_defaults = {"int"};
    inline_type.generic_constraints = {""};
    TypeFieldDesc field;
    field.name = "x";
    field.type = ski::transfer_codec::make_owned_type(
        new_type_constraint(TYPE_INT));
    field.has_default = true;
    field.has_default_function = true;
    field.default_function.code = make_code_ref(0, 0x44);
    field.default_function.captures = {scalar_int(3)};
    inline_type.fields.push_back(std::move(field));
    TypeMethodDesc method;
    method.name = "sum";
    method.function.code = make_code_ref(0, 0x55);
    method.function.captures = {make_string("method-capture")};
    inline_type.methods.push_back(std::move(method));
    invoke.types.push_back(inline_type);

    GlobalBinding global;
    global.module_scope = "app";
    global.name = "counter";
    global.value = scalar_int(9);
    invoke.globals.push_back(global);

    ModuleBinding module;
    module.key = "dep";
    module.path = "dep.ski";
    module.base = "/app";
    module.export_names = {"calc", "state"};
    module.exports = {[&]() {
                          WireValue fn;
                          fn.kind = ValueKind::Function;
                          fn.function.code = make_code_ref(0, 0x66);
                          return fn;
                      }(),
                      scalar_int(12)};
    invoke.modules.push_back(std::move(module));
    invoke.handles = {static_cast<std::uint32_t>(HandleKind::Stream)};
    invoke.handle_names = {"input"};

    std::string bytes;
    std::string error;
    CHECK(encode_invoke(99, invoke, bytes, error), "encode invoke");
    InvokeMessage decoded;
    CHECK(decode_invoke(bytes, decoded, error), "decode invoke");
    CHECK(decoded.entry == invoke.entry, "invoke entry");
    CHECK(decoded.entry_upvalue_names == invoke.entry_upvalue_names &&
              decoded.entry_captures.size() == 1 &&
              decoded.entry_captures[0].text == "entry-capture",
          "invoke entry closure layout");
    CHECK(decoded.args.size() == 2 &&
              decoded.args[0].int_value == 5 &&
              decoded.args[1].text == "arg",
          "invoke args");
    CHECK(decoded.types.size() == 2 &&
              decoded.types[0].kind == TypeDescKind::ProviderType &&
              decoded.types[0].type_id == provider_type.type_id,
          "provider type descriptor");
    CHECK(decoded.types[1].kind == TypeDescKind::InlineStruct &&
              decoded.types[1].name == "Point" &&
              decoded.types[1].fields.size() == 1 &&
              decoded.types[1].fields[0].name == "x" &&
              decoded.types[1].fields[0].type != nullptr &&
              decoded.types[1].fields[0].type->kind == TYPE_INT &&
              decoded.types[1].fields[0].has_default_function &&
              decoded.types[1].fields[0].default_function.code ==
                  invoke.types[1].fields[0].default_function.code &&
              decoded.types[1].fields[0].default_function.captures.size() == 1 &&
              decoded.types[1].fields[0].default_function.captures[0].int_value == 3 &&
              decoded.types[1].methods.size() == 1 &&
              decoded.types[1].methods[0].function.code ==
                  invoke.types[1].methods[0].function.code &&
              decoded.types[1].methods[0].function.captures.size() == 1 &&
              decoded.types[1].methods[0].function.captures[0].text ==
                  "method-capture",
          "inline type descriptor");
    CHECK(decoded.globals.size() == 1 &&
              decoded.globals[0].name == "counter" &&
              decoded.globals[0].value.int_value == 9,
          "invoke globals");
    CHECK(decoded.modules.size() == 1 &&
              decoded.modules[0].export_names.size() == 2 &&
              decoded.modules[0].export_names[0] == "calc" &&
              decoded.modules[0].exports[0].kind == ValueKind::Function &&
              decoded.modules[0].exports[1].int_value == 12,
          "invoke modules");
    CHECK(decoded.handles.size() == 1 &&
              decoded.handles[0] ==
                  static_cast<std::uint32_t>(HandleKind::Stream) &&
              decoded.handle_names.size() == 1 &&
              decoded.handle_names[0] == "input",
          "invoke handles and binding names");
    InvokeMessage bad_handles = invoke;
    bad_handles.handles = {99};
    std::string rejected_handles;
    CHECK(!encode_invoke(99, bad_handles, rejected_handles, error),
          "invalid invoke handle kind rejected");

    ResultMessage result;
    result.value = scalar_int(123);
    TypeDesc result_type;
    result_type.kind = TypeDescKind::InlineStruct;
    result_type.source = "app.ski";
    result_type.name = "Point";
    result.types.push_back(result_type);
    std::string result_bytes;
    CHECK(encode_result(99, result, result_bytes, error),
          "encode result");
    ResultMessage result_decoded;
    CHECK(decode_result(result_bytes, result_decoded, error),
          "decode result");
    CHECK(result_decoded.value.int_value == 123, "result round-trip");
    CHECK(result_decoded.types.size() == 1 &&
              result_decoded.types[0].name == "Point",
          "result type table round-trip");

    ErrorMessage failure;
    failure.code = ErrorCode::MissingCode;
    failure.message = "native code missing";
    failure.source_name = "app.ski";
    failure.line = 12;
    failure.column = 4;
    failure.call_stack = {"main", "worker"};
    std::string error_bytes;
    CHECK(encode_error(99, failure, error_bytes, error), "encode error");
    ErrorMessage failure_decoded;
    CHECK(decode_error(error_bytes, failure_decoded, error),
          "decode error");
    CHECK(failure_decoded.code == ErrorCode::MissingCode &&
              failure_decoded.message == failure.message &&
              failure_decoded.line == 12 &&
              failure_decoded.call_stack.size() == 2 &&
              failure_decoded.call_stack[1] == "worker",
          "error round-trip");

    ErrorMessage canceled;
    canceled.code = ErrorCode::Canceled;
    canceled.message = "request canceled";
    std::string canceled_bytes;
    CHECK(encode_error(21, canceled, canceled_bytes, error),
          "encode canceled error");
    ErrorMessage canceled_decoded;
    CHECK(decode_error(canceled_bytes, canceled_decoded, error) &&
              canceled_decoded.code == ErrorCode::Canceled,
          "decode canceled error");

    /* Frame type mismatch is rejected. */
    CHECK(!decode_result(error_bytes, result_decoded, error),
          "mismatched frame type rejected");
}

void test_entry_descriptor() {
    EntryDescriptorMessage descriptor;
    descriptor.providers.push_back(make_provider(ProviderKind::EmbeddedSelf,
                                                 nullptr));
    descriptor.providers.push_back(make_provider(ProviderKind::File,
                                                 "/tmp/app.skim"));
    descriptor.entry.code = make_code_ref(0, 0x12);
    WireValue captured = make_string("capture");
    descriptor.entry.captures = {captured};
    TypeDesc type;
    type.kind = TypeDescKind::InlineEnum;
    type.is_enum = true;
    type.source = "app.ski";
    type.package = "app";
    type.module = "m";
    type.name = "Kind";
    TypeVariantDesc variant;
    variant.name = "Num";
    TypeFieldDesc field;
    field.name = "n";
    field.type = ski::transfer_codec::make_owned_type(
        new_type_constraint(TYPE_INT));
    field.has_default = true;
    field.has_default_function = true;
    field.default_function.code = make_code_ref(0, 0x77);
    variant.fields.push_back(std::move(field));
    type.variants.push_back(std::move(variant));
    TypeMethodDesc method;
    method.name = "show";
    method.function.code = make_code_ref(0, 0x88);
    type.methods.push_back(std::move(method));
    descriptor.types.push_back(std::move(type));
    GlobalBinding global;
    global.module_scope = "app";
    global.name = "g";
    global.value = scalar_int(4);
    descriptor.globals.push_back(std::move(global));
    ModuleBinding module;
    module.key = "dep";
    module.path = "dep.ski";
    module.base = "/tmp";
    module.export_names = {"v"};
    module.exports = {make_string("export")};
    descriptor.modules.push_back(std::move(module));

    std::string bytes;
    std::string error;
    CHECK(encode_entry_descriptor(5, descriptor, bytes, error),
          "encode entry descriptor");
    EntryDescriptorMessage decoded;
    CHECK(decode_entry_descriptor(bytes, decoded, error),
          "decode entry descriptor");
    CHECK(decoded.providers.size() == 2 &&
              decoded.providers[1].path == "/tmp/app.skim",
          "entry providers round-trip");
    CHECK(decoded.entry.code == descriptor.entry.code &&
              decoded.entry.captures.size() == 1 &&
              decoded.entry.captures[0].text == "capture",
          "entry function and captures round-trip");
    CHECK(decoded.types.size() == 1 &&
              decoded.types[0].kind == TypeDescKind::InlineEnum &&
              decoded.types[0].is_enum &&
              decoded.types[0].variants.size() == 1 &&
              decoded.types[0].variants[0].fields.size() == 1 &&
              decoded.types[0].variants[0].fields[0]
                      .has_default_function &&
              decoded.types[0].variants[0].fields[0]
                      .default_function.code ==
                  descriptor.types[0].variants[0].fields[0]
                      .default_function.code &&
              decoded.types[0].methods.size() == 1 &&
              decoded.types[0].methods[0].function.code ==
                  descriptor.types[0].methods[0].function.code,
          "entry inline enum descriptor round-trip");
    CHECK(decoded.globals.size() == 1 &&
              decoded.globals[0].value.int_value == 4 &&
              decoded.modules.size() == 1 &&
              decoded.modules[0].exports[0].text == "export",
          "entry globals/modules round-trip");

    /* Entry descriptors must not smuggle frame type confusion. */
    ResultMessage result;
    result.value = scalar_int(1);
    std::string result_bytes;
    CHECK(encode_result(5, result, result_bytes, error),
          "encode result for mismatch");
    CHECK(!decode_entry_descriptor(result_bytes, decoded, error),
          "wrong frame type rejected as entry descriptor");
}

void test_type_identity() {
    TypeDesc type;
    type.kind = TypeDescKind::InlineStruct;
    type.source = "app.ski";
    type.package = "app";
    type.module = "m";
    type.name = "Point";
    TypeFieldDesc field;
    field.name = "x";
    field.type = ski::transfer_codec::make_owned_type(
        new_type_constraint(TYPE_INT));
    field.has_default = true;
    field.has_default_function = true;
    field.default_function.code = make_code_ref(0, 0x41);
    type.fields.push_back(std::move(field));
    TypeMethodDesc method;
    method.name = "sum";
    method.function.code = make_code_ref(0, 0x55);
    type.methods.push_back(std::move(method));

    TypeDesc wrapped = type;
    wrapped.kind = TypeDescKind::ProviderType;
    wrapped.provider_type = make_code_ref(3, 0x99);
    wrapped.type_id = make_code_ref(4, 0x77).code_id;
    wrapped.methods[0].function.upvalue_names = {"self"};
    wrapped.methods[0].function.captures = {make_string("capture")};
    wrapped.fields[0].default_function.captures = {scalar_int(3)};
    const CodeId base = type_id_from_desc(type);
    CHECK(base == type_id_from_desc(wrapped),
          "type id ignores provider wrapper and captures");

    TypeDesc changed_method = type;
    changed_method.methods[0].function.code = make_code_ref(0, 0x56);
    CHECK(base != type_id_from_desc(changed_method),
          "type id covers method code ids");
    TypeDesc changed_default = type;
    changed_default.fields[0].default_function.code =
        make_code_ref(0, 0x42);
    CHECK(base != type_id_from_desc(changed_default),
          "type id covers field default code ids");
}

void test_code_identity() {
    auto first = std::make_shared<ski::bc::BytecodeIr>();
    first->name = "worker";
    first->package = "app";
    ski::bc::Instr ret;
    ret.op = static_cast<std::uint8_t>(ski::bc::Op::Return);
    first->code.push_back(ret);
    auto second = std::make_shared<ski::bc::BytecodeIr>(*first);
    second->name = "worker2";

    const CodeId first_id = code_id_from_proto(*first);
    const CodeId first_again = code_id_from_proto(*first);
    const CodeId second_id = code_id_from_proto(*second);
    CHECK(first_id == first_again, "code id is deterministic");
    CHECK(first_id != second_id, "code id changes with body");
    CHECK(first->identity_cache.has_identity,
          "finalized BytecodeIr identity cache is populated");
    auto copied_after_cache = std::make_shared<ski::bc::BytecodeIr>(*first);
    CHECK(!copied_after_cache->identity_cache.has_identity,
          "BytecodeIr copy starts with an empty identity cache");
    CHECK(code_id_hex(first_id).size() == 32, "code id hex length");

    auto with_debug = std::make_shared<ski::bc::BytecodeIr>(*first);
    with_debug->locs.push_back({90, 12});
    with_debug->stack_depth.push_back(3);
    with_debug->name_ic.emplace_back();
    CHECK(code_id_from_proto(*with_debug) == first_id,
          "code id ignores source locations and mutable caches");

    ProtoLayout layout_a;
    layout_a.upvalue_slots = {3, 5};
    layout_a.default_present = {0, 1};
    layout_a.default_ids = {CodeId{}, make_code_ref(0, 0x21).code_id};
    const CodeId with_layout_a = code_id_from_proto(*first, layout_a);
    CHECK(with_layout_a != first_id,
          "code id covers closure and default layout");
    ProtoLayout layout_b = layout_a;
    layout_b.upvalue_slots = {3, 6};
    CHECK(with_layout_a != code_id_from_proto(*first, layout_b),
          "code id covers upvalue slots");
    layout_b = layout_a;
    layout_b.default_ids[1] = make_code_ref(0, 0x22).code_id;
    CHECK(with_layout_a != code_id_from_proto(*first, layout_b),
          "code id covers parameter default thunks");
    layout_a.has_pattern = true;
    layout_a.pattern_id = make_code_ref(0, 0x31).code_id;
    layout_a.pattern_roots = {UINT32_MAX, 0};
    const CodeId with_pattern = code_id_from_proto(*first, layout_a);
    layout_b = layout_a;
    layout_b.pattern_id = make_code_ref(0, 0x32).code_id;
    CHECK(with_pattern != code_id_from_proto(*first, layout_b),
          "code id covers parameter pattern proto");
    layout_b = layout_a;
    layout_b.pattern_roots = {UINT32_MAX, 1};
    CHECK(with_pattern != code_id_from_proto(*first, layout_b),
          "code id covers parameter pattern roots");

    auto call_proto = std::make_shared<ski::bc::BytecodeIr>(*first);
    ski::bc::CallDesc call;
    call.method_name = "sum";
    call.static_args = 0x1u;
    call_proto->call_descs.push_back(call);
    const CodeId call_id = code_id_from_proto(*call_proto);
    auto call_changed = std::make_shared<ski::bc::BytecodeIr>(*call_proto);
    call_changed->call_descs[0].method_name = "bump";
    CHECK(call_id != code_id_from_proto(*call_changed),
          "code id covers call method descriptor");
    call_changed = std::make_shared<ski::bc::BytecodeIr>(*call_proto);
    call_changed->call_descs[0].static_args = 0x2u;
    CHECK(call_id != code_id_from_proto(*call_changed),
          "code id covers static call layout");
    call_changed = std::make_shared<ski::bc::BytecodeIr>(*call_proto);
    call_changed->call_descs[0].spread = {true};
    CHECK(call_id != code_id_from_proto(*call_changed),
          "code id covers spread call layout");
    call_changed = std::make_shared<ski::bc::BytecodeIr>(*call_proto);
    call_changed->call_descs[0].scalar_direct = true;
    call_changed->call_descs[0].scalar_return_kind = 1;
    CHECK(call_id != code_id_from_proto(*call_changed),
          "code id covers scalar call signature");

    auto make_nested_expr = [](const char *name) {
        auto proto = std::make_shared<ski::bc::BytecodeIr>();
        proto->name = name;
        ski::bc::Constant constant;
        constant.kind = ski::bc::ConstantKind::Name;
        constant.name = name;
        proto->consts.push_back(constant);
        ski::bc::Instr load;
        load.op = static_cast<std::uint8_t>(ski::bc::Op::LoadConst);
        load.b = 0;
        proto->code.push_back(load);
        ski::bc::Instr ret;
        ret.op = static_cast<std::uint8_t>(ski::bc::Op::Return);
        proto->code.push_back(ret);
        return proto;
    };
    auto make_nested_function = [](const char *name,
                                   std::vector<std::uint32_t> slots) {
        auto code = std::make_shared<function_code>();
        code->name = name;
        code->nparams = 1;
        code->required_params = 1;
        code->upvalue_slots = std::move(slots);
        return code;
    };
    auto nested_code_a = make_nested_function("nested", {3, 4});
    auto nested_code_b = make_nested_function("nested", {3, 5});
    auto closure_a = std::make_shared<ski::bc::BytecodeIr>(*first);
    ski::bc::Constant constant;
    constant.kind = ski::bc::ConstantKind::Function;
    constant.function = nested_code_a;
    closure_a->consts.push_back(constant);
    auto closure_b = std::make_shared<ski::bc::BytecodeIr>(*closure_a);
    closure_b->consts[0].function = nested_code_b;
    CHECK(code_id_from_proto(*closure_a) != code_id_from_proto(*closure_b),
          "code id covers nested closure layout");

    auto pattern_a = std::make_shared<ski::bc::BytecodeIr>(*first);
    ski::bc::PatternDesc pattern;
    pattern.kind = ski::bc::PatternDesc::Kind::Literal;
    pattern.literal_expr = make_nested_expr("pa");
    pattern_a->patterns.push_back(pattern);
    auto pattern_b = std::make_shared<ski::bc::BytecodeIr>(*pattern_a);
    pattern_b->patterns[0].literal_expr = make_nested_expr("pb");
    CHECK(code_id_from_proto(*pattern_a) != code_id_from_proto(*pattern_b),
          "code id covers pattern expression semantics");

    auto defer_a = std::make_shared<ski::bc::BytecodeIr>(*first);
    defer_a->defer_protos.push_back(make_nested_expr("da"));
    auto defer_b = std::make_shared<ski::bc::BytecodeIr>(*defer_a);
    defer_b->defer_protos[0] = make_nested_expr("db");
    CHECK(code_id_from_proto(*defer_a) != code_id_from_proto(*defer_b),
          "code id covers deferred expression semantics");

    auto package_a = std::make_shared<ski::bc::BytecodeIr>(*first);
    ski::bc::PackageDesc package;
    package.name = "pkg";
    package.body = make_nested_expr("ma");
    package_a->packages.push_back(package);
    auto package_b = std::make_shared<ski::bc::BytecodeIr>(*package_a);
    package_b->packages[0].body = make_nested_expr("mb");
    CHECK(code_id_from_proto(*package_a) != code_id_from_proto(*package_b),
          "code id covers nested package semantics");

    auto upvalue_a = std::make_shared<ski::bc::BytecodeIr>(*first);
    upvalue_a->upvalues = {"captured"};
    ski::bc::Instr load_upvalue;
    load_upvalue.op = static_cast<std::uint8_t>(ski::bc::Op::LoadUpvalue);
    load_upvalue.b = 0;
    upvalue_a->code.insert(upvalue_a->code.begin(), load_upvalue);
    auto upvalue_b = std::make_shared<ski::bc::BytecodeIr>(*upvalue_a);
    upvalue_b->upvalues[0] = "renamed";
    CHECK(code_id_from_proto(*upvalue_a) != code_id_from_proto(*upvalue_b),
          "code id covers used upvalue binding");
    auto unused_upvalue = std::make_shared<ski::bc::BytecodeIr>(*first);
    unused_upvalue->upvalues = {"soft_name"};
    CHECK(code_id_from_proto(*unused_upvalue) == first_id,
          "unused soft upvalue names do not destabilize code id");

    const ProviderId provider_a = provider_id_from_bytes("provider-a");
    const ProviderId provider_a2 = provider_id_from_bytes("provider-a");
    const ProviderId provider_b = provider_id_from_bytes("provider-b");
    CHECK(provider_a == provider_a2, "provider id is deterministic");
    CHECK(provider_a != provider_b, "provider id changes with bytes");
    CHECK(provider_id_hex(provider_a).size() == 64, "provider id hex length");
}

} // namespace

int main() {
    test_crc_and_frame();
    test_hello_roundtrip();
    test_wire_values();
    test_invoke_and_messages();
    test_entry_descriptor();
    test_type_identity();
    test_code_identity();
    if (failures != 0) {
        std::fprintf(stderr, "ipc_native_protocol_test: %d failure(s)\n",
                     failures);
        return 1;
    }
    std::printf("ipc_native_protocol_test: passed\n");
    return 0;
}

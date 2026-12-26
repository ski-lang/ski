#include "ipc_native_protocol.h"

#include "native_provider.h"
#include "sha256.h"
#include "symbol.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>

namespace ski {
namespace ipc {

namespace {

using transfer_codec::writer;
using transfer_codec::reader;
using transfer_codec::owned_type;

constexpr std::uint32_t kCrcTable[256] = {
    0x00000000u, 0x77073096u, 0xEE0E612Cu, 0x990951BAu, 0x076DC419u,
    0x706AF48Fu, 0xE963A535u, 0x9E6495A3u, 0x0EDB8832u, 0x79DCB8A4u,
    0xE0D5E91Eu, 0x97D2D988u, 0x09B64C2Bu, 0x7EB17CBDu, 0xE7B82D07u,
    0x90BF1D91u, 0x1DB71064u, 0x6AB020F2u, 0xF3B97148u, 0x84BE41DEu,
    0x1ADAD47Du, 0x6DDDE4EBu, 0xF4D4B551u, 0x83D385C7u, 0x136C9856u,
    0x646BA8C0u, 0xFD62F97Au, 0x8A65C9ECu, 0x14015C4Fu, 0x63066CD9u,
    0xFA0F3D63u, 0x8D080DF5u, 0x3B6E20C8u, 0x4C69105Eu, 0xD56041E4u,
    0xA2677172u, 0x3C03E4D1u, 0x4B04D447u, 0xD20D85FDu, 0xA50AB56Bu,
    0x35B5A8FAu, 0x42B2986Cu, 0xDBBBC9D6u, 0xACBCF940u, 0x32D86CE3u,
    0x45DF5C75u, 0xDCD60DCFu, 0xABD13D59u, 0x26D930ACu, 0x51DE003Au,
    0xC8D75180u, 0xBFD06116u, 0x21B4F4B5u, 0x56B3C423u, 0xCFBA9599u,
    0xB8BDA50Fu, 0x2802B89Eu, 0x5F058808u, 0xC60CD9B2u, 0xB10BE924u,
    0x2F6F7C87u, 0x58684C11u, 0xC1611DABu, 0xB6662D3Du, 0x76DC4190u,
    0x01DB7106u, 0x98D220BCu, 0xEFD5102Au, 0x71B18589u, 0x06B6B51Fu,
    0x9FBFE4A5u, 0xE8B8D433u, 0x7807C9A2u, 0x0F00F934u, 0x9609A88Eu,
    0xE10E9818u, 0x7F6A0DBBu, 0x086D3D2Du, 0x91646C97u, 0xE6635C01u,
    0x6B6B51F4u, 0x1C6C6162u, 0x856530D8u, 0xF262004Eu, 0x6C0695EDu,
    0x1B01A57Bu, 0x8208F4C1u, 0xF50FC457u, 0x65B0D9C6u, 0x12B7E950u,
    0x8BBEB8EAu, 0xFCB9887Cu, 0x62DD1DDFu, 0x15DA2D49u, 0x8CD37CF3u,
    0xFBD44C65u, 0x4DB26158u, 0x3AB551CEu, 0xA3BC0074u, 0xD4BB30E2u,
    0x4ADFA541u, 0x3DD895D7u, 0xA4D1C46Du, 0xD3D6F4FBu, 0x4369E96Au,
    0x346ED9FCu, 0xAD678846u, 0xDA60B8D0u, 0x44042D73u, 0x33031DE5u,
    0xAA0A4C5Fu, 0xDD0D7CC9u, 0x5005713Cu, 0x270241AAu, 0xBE0B1010u,
    0xC90C2086u, 0x5768B525u, 0x206F85B3u, 0xB966D409u, 0xCE61E49Fu,
    0x5EDEF90Eu, 0x29D9C998u, 0xB0D09822u, 0xC7D7A8B4u, 0x59B33D17u,
    0x2EB40D81u, 0xB7BD5C3Bu, 0xC0BA6CADu, 0xEDB88320u, 0x9ABFB3B6u,
    0x03B6E20Cu, 0x74B1D29Au, 0xEAD54739u, 0x9DD277AFu, 0x04DB2615u,
    0x73DC1683u, 0xE3630B12u, 0x94643B84u, 0x0D6D6A3Eu, 0x7A6A5AA8u,
    0xE40ECF0Bu, 0x9309FF9Du, 0x0A00AE27u, 0x7D079EB1u, 0xF00F9344u,
    0x8708A3D2u, 0x1E01F268u, 0x6906C2FEu, 0xF762575Du, 0x806567CBu,
    0x196C3671u, 0x6E6B06E7u, 0xFED41B76u, 0x89D32BE0u, 0x10DA7A5Au,
    0x67DD4ACCu, 0xF9B9DF6Fu, 0x8EBEEFF9u, 0x17B7BE43u, 0x60B08ED5u,
    0xD6D6A3E8u, 0xA1D1937Eu, 0x38D8C2C4u, 0x4FDFF252u, 0xD1BB67F1u,
    0xA6BC5767u, 0x3FB506DDu, 0x48B2364Bu, 0xD80D2BDAu, 0xAF0A1B4Cu,
    0x36034AF6u, 0x41047A60u, 0xDF60EFC3u, 0xA867DF55u, 0x316E8EEFu,
    0x4669BE79u, 0xCB61B38Cu, 0xBC66831Au, 0x256FD2A0u, 0x5268E236u,
    0xCC0C7795u, 0xBB0B4703u, 0x220216B9u, 0x5505262Fu, 0xC5BA3BBEu,
    0xB2BD0B28u, 0x2BB45A92u, 0x5CB36A04u, 0xC2D7FFA7u, 0xB5D0CF31u,
    0x2CD99E8Bu, 0x5BDEAE1Du, 0x9B64C2B0u, 0xEC63F226u, 0x756AA39Cu,
    0x026D930Au, 0x9C0906A9u, 0xEB0E363Fu, 0x72076785u, 0x05005713u,
    0x95BF4A82u, 0xE2B87A14u, 0x7BB12BAEu, 0x0CB61B38u, 0x92D28E9Bu,
    0xE5D5BE0Du, 0x7CDCEFB7u, 0x0BDBDF21u, 0x86D3D2D4u, 0xF1D4E242u,
    0x68DDB3F8u, 0x1FDA836Eu, 0x81BE16CDu, 0xF6B9265Bu, 0x6FB077E1u,
    0x18B74777u, 0x88085AE6u, 0xFF0F6A70u, 0x66063BCAu, 0x11010B5Cu,
    0x8F659EFFu, 0xF862AE69u, 0x616BFFD3u, 0x166CCF45u, 0xA00AE278u,
    0xD70DD2EEu, 0x4E048354u, 0x3903B3C2u, 0xA7672661u, 0xD06016F7u,
    0x4969474Du, 0x3E6E77DBu, 0xAED16A4Au, 0xD9D65ADCu, 0x40DF0B66u,
    0x37D83BF0u, 0xA9BCAE53u, 0xDEBB9EC5u, 0x47B2CF7Fu, 0x30B5FFE9u,
    0xBDBDF21Cu, 0xCABAC28Au, 0x53B39330u, 0x24B4A3A6u, 0xBAD03605u,
    0xCDD70693u, 0x54DE5729u, 0x23D967BFu, 0xB3667A2Eu, 0xC4614AB8u,
    0x5D681B02u, 0x2A6F2B94u, 0xB40BBE37u, 0xC30C8EA1u, 0x5A05DF1Bu,
    0x2D02EF8Du,
};

template <std::size_t N>
bool write_fixed(writer &out, const std::array<std::uint8_t, N> &bytes) {
    out.data.append(reinterpret_cast<const char *>(bytes.data()), N);
    return true;
}

template <std::size_t N>
bool read_fixed(reader &in, std::array<std::uint8_t, N> &bytes) {
    if (!in.need(N))
        return false;
    std::memcpy(bytes.data(), in.data.data() + in.pos, N);
    in.pos += N;
    return true;
}

bool write_string(writer &out, const std::string &value) {
    if (value.size() > std::numeric_limits<std::uint32_t>::max())
        return false;
    out.u32(static_cast<std::uint32_t>(value.size()));
    out.data.append(value.data(), value.size());
    return true;
}

bool read_string(reader &in, std::string &out, std::uint32_t max_bytes) {
    std::uint32_t length = 0;
    if (!in.u32(length))
        return false;
    if (length > max_bytes || !in.need(length))
        return false;
    out.assign(in.data.data() + in.pos, length);
    in.pos += length;
    return true;
}

bool read_code_id(reader &in, CodeId &id) {
    return read_fixed(in, id.bytes);
}

bool write_code_id(writer &out, const CodeId &id) {
    return write_fixed(out, id.bytes);
}

bool read_provider_id(reader &in, ProviderId &id) {
    return read_fixed(in, id.bytes);
}

bool write_provider_id(writer &out, const ProviderId &id) {
    return write_fixed(out, id.bytes);
}

bool read_code_ref(reader &in, CodeRef &ref) {
    return in.u32(ref.provider_index) && read_code_id(in, ref.code_id);
}

bool write_code_ref(writer &out, const CodeRef &ref) {
    out.u32(ref.provider_index);
    return write_code_id(out, ref.code_id);
}

bool valid_provider_kind(std::uint8_t raw) {
    return raw <= static_cast<std::uint8_t>(ProviderKind::Preloaded);
}

struct ValueEncoder {
    const Limits &limits;
    writer meta;
    std::string body;
    std::string &error;
    std::uint32_t values = 0;

    ValueEncoder(const Limits &limits_in, std::string &error_out)
        : limits(limits_in), error(error_out) {}

    bool count_value(const std::string &what) {
        if (values >= limits.max_values) {
            error = what + " exceeds protocol value budget";
            return false;
        }
        ++values;
        return true;
    }

    bool write_value(const WireValue &value, std::uint32_t depth) {
        if (depth > limits.max_depth) {
            error = "protocol value nesting is too deep";
            return false;
        }
        if (!count_value("value"))
            return false;
        if (value.kind == ValueKind::SharedRef) {
            if (value.shared_index >= limits.max_values) {
                error = "protocol shared reference index exceeds budget";
                return false;
            }
            meta.u8(static_cast<std::uint8_t>(ValueKind::SharedRef));
            meta.u32(value.shared_index);
            return true;
        }
        if (value.shared_index != UINT32_MAX) {
            if (value.shared_index >= limits.max_values) {
                error = "protocol shared node index exceeds budget";
                return false;
            }
            meta.u8(21u);
            meta.u32(value.shared_index);
        }
        meta.u8(static_cast<std::uint8_t>(value.kind));
        switch (value.kind) {
            case ValueKind::Null:
            case ValueKind::False:
            case ValueKind::True:
                return true;
            case ValueKind::Int:
                meta.i64(value.int_value);
                return true;
            case ValueKind::Float:
                meta.f64(value.float_value);
                return true;
            case ValueKind::Char:
                meta.u32(value.char_value);
                return true;
            case ValueKind::Byte:
                meta.u8(value.byte_value);
                return true;
            case ValueKind::String:
            case ValueKind::Bytes: {
                if (body.size() > limits.max_body_bytes) {
                    error = "protocol blob exceeds body budget";
                    return false;
                }
                const std::uint64_t offset = body.size();
                if (value.text.size() >
                    static_cast<std::size_t>(limits.max_body_bytes) -
                        body.size()) {
                    error = "protocol blob exceeds body budget";
                    return false;
                }
                body.append(value.text);
                meta.u64(offset);
                meta.u64(static_cast<std::uint64_t>(value.text.size()));
                return true;
            }
            case ValueKind::List:
            case ValueKind::Set:
            case ValueKind::Deque: {
                if (value.items.size() > limits.max_values) {
                    error = "protocol container item count is too large";
                    return false;
                }
                meta.u32(static_cast<std::uint32_t>(value.items.size()));
                for (const WireValue &item : value.items) {
                    if (!write_value(item, depth + 1))
                        return false;
                }
                return true;
            }
            case ValueKind::Dict: {
                if (value.keys.size() != value.values.size()) {
                    error = "protocol dict key/value counts differ";
                    return false;
                }
                if (value.keys.size() > limits.max_values) {
                    error = "protocol dict item count is too large";
                    return false;
                }
                meta.u32(static_cast<std::uint32_t>(value.keys.size()));
                for (std::size_t i = 0; i < value.keys.size(); ++i) {
                    if (!write_value(value.keys[i], depth + 1) ||
                        !write_value(value.values[i], depth + 1))
                        return false;
                }
                return true;
            }
            case ValueKind::Struct:
            case ValueKind::Enum: {
                if (value.field_names.size() != value.items.size()) {
                    error = "protocol aggregate field counts differ";
                    return false;
                }
                if (value.items.size() > limits.max_values) {
                    error = "protocol aggregate field count is too large";
                    return false;
                }
                meta.u32(value.type_index);
                meta.u32(value.variant_index);
                meta.u32(static_cast<std::uint32_t>(value.items.size()));
                for (std::size_t i = 0; i < value.items.size(); ++i) {
                    if (!write_string(meta, value.field_names[i])) {
                        error = "protocol field name is too large";
                        return false;
                    }
                    if (!write_value(value.items[i], depth + 1))
                        return false;
                }
                return true;
            }
            case ValueKind::Function: {
                if (!write_code_ref(meta, value.function.code)) {
                    error = "protocol code ref is too large";
                    return false;
                }
                if (value.function.upvalue_names.size() >
                    limits.max_captures) {
                    error = "protocol upvalue name count is too large";
                    return false;
                }
                meta.u32(static_cast<std::uint32_t>(
                    value.function.upvalue_names.size()));
                for (const std::string &name :
                     value.function.upvalue_names) {
                    if (!write_string(meta, name)) {
                        error = "protocol upvalue name is too large";
                        return false;
                    }
                }
                if (value.function.captures.size() >
                    limits.max_captures) {
                    error = "protocol function capture count is too large";
                    return false;
                }
                meta.u32(static_cast<std::uint32_t>(
                    value.function.captures.size()));
                for (const WireValue &capture : value.function.captures) {
                    if (!write_value(capture, depth + 1))
                        return false;
                }
                return true;
            }
            case ValueKind::Handle:
                meta.u32(value.handle_index);
                return true;
            case ValueKind::Namespace: {
                if (value.field_names.size() != value.items.size() ||
                    value.items.size() > limits.max_values) {
                    error = "protocol namespace field table is invalid";
                    return false;
                }
                meta.u32(static_cast<std::uint32_t>(value.items.size()));
                for (std::size_t i = 0; i < value.items.size(); ++i) {
                    if (!write_string(meta, value.field_names[i])) {
                        error = "protocol namespace field name is too large";
                        return false;
                    }
                    if (!write_value(value.items[i], depth + 1))
                        return false;
                }
                return true;
            }
            case ValueKind::Error: {
                if (value.error_trace_sources.size() !=
                        value.error_trace_functions.size() ||
                    value.error_trace_sources.size() !=
                        value.error_trace_lines.size() ||
                    value.error_trace_sources.size() !=
                        value.error_trace_columns.size() ||
                    value.error_trace_sources.size() > limits.max_values) {
                    error = "protocol error trace table is invalid";
                    return false;
                }
                if (!write_string(meta, value.error_kind) ||
                    !write_string(meta, value.error_message) ||
                    !write_string(meta, value.error_source)) {
                    error = "protocol error string is too large";
                    return false;
                }
                meta.i64(value.error_line);
                meta.i64(value.error_column);
                meta.u32(static_cast<std::uint32_t>(
                    value.error_trace_sources.size()));
                for (std::size_t i = 0;
                     i < value.error_trace_sources.size(); ++i) {
                    if (!write_string(meta, value.error_trace_sources[i]) ||
                        !write_string(meta,
                                      value.error_trace_functions[i])) {
                        error = "protocol error trace string is too large";
                        return false;
                    }
                    meta.i64(value.error_trace_lines[i]);
                    meta.i64(value.error_trace_columns[i]);
                }
                return true;
            }
            case ValueKind::Result: {
                if (value.items.size() != 1) {
                    error = "protocol result must carry one value";
                    return false;
                }
                meta.u8(value.result_ok ? 1 : 0);
                return write_value(value.items[0], depth + 1);
            }
            case ValueKind::SharedRef:
                return true;
        }
        error = "unknown protocol value kind";
        return false;
    }
};

struct ValueDecoder {
    const Limits &limits;
    reader &meta;
    std::string_view body;
    std::string &error;
    std::uint32_t values = 0;

    ValueDecoder(const Limits &limits_in, reader &meta_in,
                 std::string_view body_in, std::string &error_out)
        : limits(limits_in), meta(meta_in), body(body_in),
          error(error_out) {}

    bool count_value() {
        if (values >= limits.max_values) {
            error = "protocol value count exceeds budget";
            return false;
        }
        ++values;
        return true;
    }

    bool read_string_limited(std::string &out) {
        if (!read_string(meta, out, limits.max_meta_bytes)) {
            error = meta.error.empty() ? "protocol string is invalid"
                                       : meta.error;
            return false;
        }
        return true;
    }

    bool read_value(WireValue &value, std::uint32_t depth) {
        if (depth > limits.max_depth) {
            error = "protocol value nesting is too deep";
            return false;
        }
        if (!count_value())
            return false;
        value = WireValue{};
        std::uint8_t raw_kind = 0;
        if (!meta.u8(raw_kind)) {
            error = meta.error;
            return false;
        }
        if (raw_kind == static_cast<std::uint8_t>(ValueKind::SharedRef)) {
            if (!meta.u32(value.shared_index) ||
                value.shared_index >= limits.max_values) {
                error = "protocol shared reference index is invalid";
                return false;
            }
            value.kind = ValueKind::SharedRef;
            return true;
        }
        if (raw_kind == 21u) {
            if (!meta.u32(value.shared_index) ||
                value.shared_index >= limits.max_values) {
                error = "protocol shared node index is invalid";
                return false;
            }
            if (!meta.u8(raw_kind)) {
                error = meta.error;
                return false;
            }
        }
        if (raw_kind > static_cast<std::uint8_t>(ValueKind::Result) ||
            raw_kind == static_cast<std::uint8_t>(ValueKind::SharedRef)) {
            error = "invalid protocol value tag";
            return false;
        }
        value.kind = static_cast<ValueKind>(raw_kind);
        switch (value.kind) {
            case ValueKind::Null:
            case ValueKind::False:
            case ValueKind::True:
                return true;
            case ValueKind::Int:
                if (!meta.i64(value.int_value)) {
                    error = meta.error;
                    return false;
                }
                return true;
            case ValueKind::Float:
                if (!meta.f64(value.float_value)) {
                    error = meta.error;
                    return false;
                }
                return true;
            case ValueKind::Char:
                if (!meta.u32(value.char_value)) {
                    error = meta.error;
                    return false;
                }
                return true;
            case ValueKind::Byte:
                if (!meta.u8(value.byte_value)) {
                    error = meta.error;
                    return false;
                }
                return true;
            case ValueKind::String:
            case ValueKind::Bytes: {
                std::uint64_t offset = 0;
                std::uint64_t length = 0;
                if (!meta.u64(offset) || !meta.u64(length)) {
                    error = meta.error;
                    return false;
                }
                if (length > limits.max_body_bytes ||
                    offset > body.size() ||
                    length > body.size() - offset) {
                    error = "protocol blob is outside body bounds";
                    return false;
                }
                value.text.assign(body.data() + offset,
                                  static_cast<std::size_t>(length));
                return true;
            }
            case ValueKind::List:
            case ValueKind::Set:
            case ValueKind::Deque: {
                std::uint32_t count = 0;
                if (!meta.u32(count) || count > limits.max_values) {
                    error = meta.error.empty()
                                ? "protocol container count exceeds budget"
                                : meta.error;
                    return false;
                }
                value.items.reserve(count);
                for (std::uint32_t i = 0; i < count; ++i) {
                    WireValue item;
                    if (!read_value(item, depth + 1))
                        return false;
                    value.items.push_back(std::move(item));
                }
                return true;
            }
            case ValueKind::Dict: {
                std::uint32_t count = 0;
                if (!meta.u32(count) || count > limits.max_values) {
                    error = meta.error.empty()
                                ? "protocol dict count exceeds budget"
                                : meta.error;
                    return false;
                }
                value.keys.reserve(count);
                value.values.reserve(count);
                for (std::uint32_t i = 0; i < count; ++i) {
                    WireValue key;
                    WireValue item;
                    if (!read_value(key, depth + 1) ||
                        !read_value(item, depth + 1))
                        return false;
                    value.keys.push_back(std::move(key));
                    value.values.push_back(std::move(item));
                }
                return true;
            }
            case ValueKind::Struct:
            case ValueKind::Enum: {
                std::uint32_t count = 0;
                if (!meta.u32(value.type_index) ||
                    !meta.u32(value.variant_index) ||
                    !meta.u32(count) || count > limits.max_values) {
                    error = meta.error.empty()
                                ? "protocol aggregate count exceeds budget"
                                : meta.error;
                    return false;
                }
                value.field_names.reserve(count);
                value.items.reserve(count);
                for (std::uint32_t i = 0; i < count; ++i) {
                    std::string name;
                    WireValue item;
                    if (!read_string_limited(name) ||
                        !read_value(item, depth + 1))
                        return false;
                    value.field_names.push_back(std::move(name));
                    value.items.push_back(std::move(item));
                }
                return true;
            }
            case ValueKind::Function: {
                if (!read_code_ref(meta, value.function.code)) {
                    error = meta.error.empty()
                                ? "protocol code ref is invalid"
                                : meta.error;
                    return false;
                }
                std::uint32_t upvalue_count = 0;
                if (!meta.u32(upvalue_count) ||
                    upvalue_count > limits.max_captures) {
                    error = meta.error.empty()
                                ? "protocol upvalue count exceeds budget"
                                : meta.error;
                    return false;
                }
                value.function.upvalue_names.reserve(upvalue_count);
                for (std::uint32_t i = 0; i < upvalue_count; ++i) {
                    std::string name;
                    if (!read_string_limited(name))
                        return false;
                    value.function.upvalue_names.push_back(std::move(name));
                }
                std::uint32_t count = 0;
                if (!meta.u32(count) || count > limits.max_captures) {
                    error = meta.error.empty()
                                ? "protocol capture count exceeds budget"
                                : meta.error;
                    return false;
                }
                value.function.captures.reserve(count);
                for (std::uint32_t i = 0; i < count; ++i) {
                    WireValue capture;
                    if (!read_value(capture, depth + 1))
                        return false;
                    value.function.captures.push_back(std::move(capture));
                }
                return true;
            }
            case ValueKind::Handle:
                if (!meta.u32(value.handle_index)) {
                    error = meta.error;
                    return false;
                }
                if (value.handle_index >= limits.max_handles) {
                    error = "protocol handle index exceeds budget";
                    return false;
                }
                return true;
            case ValueKind::Namespace: {
                std::uint32_t count = 0;
                if (!meta.u32(count) || count > limits.max_values) {
                    error = meta.error.empty()
                                ? "protocol namespace count exceeds budget"
                                : meta.error;
                    return false;
                }
                value.field_names.reserve(count);
                value.items.reserve(count);
                for (std::uint32_t i = 0; i < count; ++i) {
                    std::string name;
                    WireValue item;
                    if (!read_string_limited(name) ||
                        !read_value(item, depth + 1))
                        return false;
                    value.field_names.push_back(std::move(name));
                    value.items.push_back(std::move(item));
                }
                return true;
            }
            case ValueKind::Error: {
                if (!read_string_limited(value.error_kind) ||
                    !read_string_limited(value.error_message) ||
                    !read_string_limited(value.error_source)) {
                    error = "protocol error string is invalid";
                    return false;
                }
                std::uint32_t trace_count = 0;
                if (!meta.i64(value.error_line) ||
                    !meta.i64(value.error_column) ||
                    !meta.u32(trace_count) ||
                    trace_count > limits.max_values) {
                    error = meta.error.empty()
                                ? "protocol error trace exceeds budget"
                                : meta.error;
                    return false;
                }
                value.error_trace_sources.reserve(trace_count);
                value.error_trace_functions.reserve(trace_count);
                value.error_trace_lines.reserve(trace_count);
                value.error_trace_columns.reserve(trace_count);
                for (std::uint32_t i = 0; i < trace_count; ++i) {
                    std::string source;
                    std::string function;
                    std::int64_t line = 0;
                    std::int64_t column = 0;
                    if (!read_string_limited(source) ||
                        !read_string_limited(function) ||
                        !meta.i64(line) || !meta.i64(column)) {
                        error = "protocol error trace is invalid";
                        return false;
                    }
                    value.error_trace_sources.push_back(std::move(source));
                    value.error_trace_functions.push_back(std::move(function));
                    value.error_trace_lines.push_back(line);
                    value.error_trace_columns.push_back(column);
                }
                return true;
            }
            case ValueKind::Result: {
                std::uint8_t ok = 0;
                if (!meta.u8(ok) || ok > 1) {
                    error = meta.error.empty()
                                ? "protocol result flag is invalid"
                                : meta.error;
                    return false;
                }
                value.result_ok = ok != 0;
                WireValue item;
                if (!read_value(item, depth + 1))
                    return false;
                value.items.push_back(std::move(item));
                return true;
            }
            case ValueKind::SharedRef:
                return true;
        }
        error = "invalid protocol value tag";
        return false;
    }
};

bool write_function_ref(ValueEncoder &encoder, const FunctionRef &function) {
    if (!write_code_ref(encoder.meta, function.code)) {
        encoder.error = "protocol code ref is invalid";
        return false;
    }
    if (function.upvalue_names.size() > encoder.limits.max_captures) {
        encoder.error = "protocol upvalue name count is too large";
        return false;
    }
    encoder.meta.u32(
        static_cast<std::uint32_t>(function.upvalue_names.size()));
    for (const std::string &name : function.upvalue_names) {
        if (!write_string(encoder.meta, name)) {
            encoder.error = "protocol upvalue name is too large";
            return false;
        }
    }
    if (function.captures.size() > encoder.limits.max_captures) {
        encoder.error = "protocol function capture count is too large";
        return false;
    }
    encoder.meta.u32(static_cast<std::uint32_t>(function.captures.size()));
    for (const WireValue &capture : function.captures) {
        if (!encoder.write_value(capture, 0))
            return false;
    }
    return true;
}

bool read_function_ref(ValueDecoder &decoder, FunctionRef &function) {
    if (!read_code_ref(decoder.meta, function.code)) {
        decoder.error = decoder.meta.error.empty()
                            ? "protocol code ref is invalid"
                            : decoder.meta.error;
        return false;
    }
    std::uint32_t upvalue_count = 0;
    if (!decoder.meta.u32(upvalue_count) ||
        upvalue_count > decoder.limits.max_captures) {
        decoder.error = decoder.meta.error.empty()
                            ? "protocol upvalue count exceeds budget"
                            : decoder.meta.error;
        return false;
    }
    function.upvalue_names.reserve(upvalue_count);
    for (std::uint32_t i = 0; i < upvalue_count; ++i) {
        std::string name;
        if (!read_string(decoder.meta, name,
                         decoder.limits.max_meta_bytes)) {
            decoder.error = decoder.meta.error.empty()
                                ? "protocol upvalue name is invalid"
                                : decoder.meta.error;
            return false;
        }
        function.upvalue_names.push_back(std::move(name));
    }
    std::uint32_t count = 0;
    if (!decoder.meta.u32(count) ||
        count > decoder.limits.max_captures) {
        decoder.error = decoder.meta.error.empty()
                            ? "protocol capture count exceeds budget"
                            : decoder.meta.error;
        return false;
    }
    function.captures.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        WireValue capture;
        if (!decoder.read_value(capture, 0))
            return false;
        function.captures.push_back(std::move(capture));
    }
    return true;
}

bool write_type_desc(ValueEncoder &encoder, const TypeDesc &type,
                     std::string &error) {
    writer &out = encoder.meta;
    out.u8(static_cast<std::uint8_t>(type.kind));
    if (type.kind == TypeDescKind::ProviderType) {
        if (!write_code_ref(out, type.provider_type) ||
            !write_code_id(out, type.type_id)) {
            error = "invalid provider type descriptor";
            return false;
        }
        return true;
    }
    if (type.kind != TypeDescKind::InlineStruct &&
        type.kind != TypeDescKind::InlineEnum) {
        error = "invalid type descriptor kind";
        return false;
    }
    if (!write_string(out, type.source) ||
        !write_string(out, type.package) ||
        !write_string(out, type.module) ||
        !write_string(out, type.name)) {
        error = "type descriptor string is too large";
        return false;
    }
    out.u8(type.is_enum ? 1 : 0);
    out.u8(type.exported ? 1 : 0);
    for (const std::vector<std::string> *list :
         {&type.generic_params, &type.generic_defaults,
          &type.generic_constraints}) {
        if (list->size() > 1024u) {
            error = "type generic table is too large";
            return false;
        }
        out.u32(static_cast<std::uint32_t>(list->size()));
        for (const std::string &item : *list) {
            if (!write_string(out, item)) {
                error = "type generic string is too large";
                return false;
            }
        }
    }
    auto write_fields = [&](const std::vector<TypeFieldDesc> &fields) {
        if (fields.size() > 1000000u)
            return false;
        out.u32(static_cast<std::uint32_t>(fields.size()));
        for (const TypeFieldDesc &field : fields) {
            if (!write_string(out, field.name) ||
                !transfer_codec::write_type(out, field.type.get())) {
                error = "type field is too large";
                return false;
            }
            std::uint8_t flags = 0;
            if (field.has_default)
                flags |= 1u << 0;
            if (field.implicit_default)
                flags |= 1u << 1;
            if (field.type_omitted)
                flags |= 1u << 2;
            if (field.has_default_function)
                flags |= 1u << 3;
            out.u8(flags);
            if (field.has_default_function &&
                !write_function_ref(encoder, field.default_function))
                return false;
        }
        return true;
    };
    if (!write_fields(type.fields))
        return false;
    if (type.variants.size() > 1000000u) {
        error = "type variant table is too large";
        return false;
    }
    out.u32(static_cast<std::uint32_t>(type.variants.size()));
    for (const TypeVariantDesc &variant : type.variants) {
        if (!write_string(out, variant.name) ||
            !write_fields(variant.fields))
            return false;
    }
    if (type.methods.size() > 1000000u) {
        error = "type method table is too large";
        return false;
    }
    out.u32(static_cast<std::uint32_t>(type.methods.size()));
    for (const TypeMethodDesc &method : type.methods) {
        if (!write_string(out, method.name) ||
            !write_function_ref(encoder, method.function)) {
            if (error.empty())
                error = "invalid type method descriptor";
            return false;
        }
    }
    return true;
}

bool read_fields(ValueDecoder &decoder, const Limits &limits,
                 std::vector<TypeFieldDesc> &fields, std::string &error) {
    reader &in = decoder.meta;
    std::uint32_t count = 0;
    if (!in.u32(count) || count > limits.max_types * 1024u) {
        error = in.error.empty() ? "type field count exceeds budget"
                                 : in.error;
        return false;
    }
    fields.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        TypeFieldDesc field;
        if (!read_string(in, field.name, limits.max_meta_bytes)) {
            error = in.error.empty() ? "type field name is invalid"
                                     : in.error;
            return false;
        }
        if (!transfer_codec::read_type_ptr(in, field.type, error))
            return false;
        std::uint8_t flags = 0;
        if (!in.u8(flags) || (flags & ~0x0Fu) != 0) {
            error = "invalid type field flags";
            return false;
        }
        field.has_default = (flags & (1u << 0)) != 0;
        field.implicit_default = (flags & (1u << 1)) != 0;
        field.type_omitted = (flags & (1u << 2)) != 0;
        field.has_default_function = (flags & (1u << 3)) != 0;
        if (field.has_default_function &&
            !read_function_ref(decoder, field.default_function))
            return false;
        fields.push_back(std::move(field));
    }
    return true;
}

bool read_type_desc(ValueDecoder &decoder, const Limits &limits,
                    TypeDesc &type, std::string &error) {
    reader &in = decoder.meta;
    std::uint8_t raw_kind = 0;
    if (!in.u8(raw_kind) ||
        raw_kind > static_cast<std::uint8_t>(TypeDescKind::InlineEnum)) {
        error = "invalid type descriptor kind";
        return false;
    }
    type = TypeDesc{};
    type.kind = static_cast<TypeDescKind>(raw_kind);
    if (type.kind == TypeDescKind::ProviderType) {
        if (!read_code_ref(in, type.provider_type) ||
            !read_code_id(in, type.type_id)) {
            error = "invalid provider type descriptor";
            return false;
        }
        return true;
    }
    if (!read_string(in, type.source, limits.max_meta_bytes) ||
        !read_string(in, type.package, limits.max_meta_bytes) ||
        !read_string(in, type.module, limits.max_meta_bytes) ||
        !read_string(in, type.name, limits.max_meta_bytes)) {
        error = in.error.empty() ? "type descriptor string is invalid"
                                 : in.error;
        return false;
    }
    std::uint8_t is_enum = 0;
    std::uint8_t exported = 0;
    if (!in.u8(is_enum) || !in.u8(exported)) {
        error = in.error;
        return false;
    }
    type.is_enum = is_enum != 0;
    type.exported = exported != 0;
    for (std::vector<std::string> *list :
         {&type.generic_params, &type.generic_defaults,
          &type.generic_constraints}) {
        std::uint32_t count = 0;
        if (!in.u32(count) || count > 1024u) {
            error = "type generic table exceeds budget";
            return false;
        }
        list->reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            std::string item;
            if (!read_string(in, item, limits.max_meta_bytes)) {
                error = in.error.empty() ? "type generic string is invalid"
                                         : in.error;
                return false;
            }
            list->push_back(std::move(item));
        }
    }
    if (!read_fields(decoder, limits, type.fields, error))
        return false;
    std::uint32_t variant_count = 0;
    if (!in.u32(variant_count) ||
        variant_count > limits.max_types * 1024u) {
        error = "type variant count exceeds budget";
        return false;
    }
    type.variants.reserve(variant_count);
    for (std::uint32_t i = 0; i < variant_count; ++i) {
        TypeVariantDesc variant;
        if (!read_string(in, variant.name, limits.max_meta_bytes) ||
            !read_fields(decoder, limits, variant.fields, error)) {
            if (error.empty())
                error = in.error.empty() ? "type variant is invalid"
                                         : in.error;
            return false;
        }
        type.variants.push_back(std::move(variant));
    }
    std::uint32_t method_count = 0;
    if (!in.u32(method_count) || method_count > limits.max_types * 1024u) {
        error = "type method count exceeds budget";
        return false;
    }
    type.methods.reserve(method_count);
    for (std::uint32_t i = 0; i < method_count; ++i) {
        TypeMethodDesc method;
        if (!read_string(in, method.name, limits.max_meta_bytes) ||
            !read_function_ref(decoder, method.function)) {
            if (error.empty())
                error = in.error.empty() ? "type method is invalid"
                                         : in.error;
            return false;
        }
        type.methods.push_back(std::move(method));
    }
    return true;
}

bool write_limits(writer &out, const Limits &limits) {
    out.u32(limits.max_meta_bytes);
    out.u32(limits.max_body_bytes);
    out.u32(limits.max_depth);
    out.u32(limits.max_values);
    out.u32(limits.max_providers);
    out.u32(limits.max_types);
    out.u32(limits.max_globals);
    out.u32(limits.max_modules);
    out.u32(limits.max_captures);
    out.u32(limits.max_handles);
    return true;
}

bool read_limits(reader &in, Limits &limits, const Limits &ceiling) {
    Limits value;
    if (!in.u32(value.max_meta_bytes) || !in.u32(value.max_body_bytes) ||
        !in.u32(value.max_depth) || !in.u32(value.max_values) ||
        !in.u32(value.max_providers) || !in.u32(value.max_types) ||
        !in.u32(value.max_globals) || !in.u32(value.max_modules) ||
        !in.u32(value.max_captures) || !in.u32(value.max_handles))
        return false;
    limits = value;
    /* A remote peer can only tighten the local connection limits. */
    limits.max_meta_bytes = std::min(value.max_meta_bytes, ceiling.max_meta_bytes);
    limits.max_body_bytes = std::min(value.max_body_bytes, ceiling.max_body_bytes);
    limits.max_depth = std::min(value.max_depth, ceiling.max_depth);
    limits.max_values = std::min(value.max_values, ceiling.max_values);
    limits.max_providers = std::min(value.max_providers, ceiling.max_providers);
    limits.max_types = std::min(value.max_types, ceiling.max_types);
    limits.max_globals = std::min(value.max_globals, ceiling.max_globals);
    limits.max_modules = std::min(value.max_modules, ceiling.max_modules);
    limits.max_captures = std::min(value.max_captures, ceiling.max_captures);
    limits.max_handles = std::min(value.max_handles, ceiling.max_handles);
    return true;
}

bool decode_meta_frame(std::string_view bytes, FrameType expected,
                       const Limits &limits, std::string_view &meta,
                       std::string_view &body, std::string &error) {
    FrameHeader header;
    if (!decode_frame(bytes, header, meta, body, error))
        return false;
    if (header.type != expected) {
        error = "unexpected protocol frame type";
        return false;
    }
    if (header.minor != kProtocolMinor) {
        error = "unsupported protocol minor version";
        return false;
    }
    if (header.meta_len > limits.max_meta_bytes ||
        header.body_len > limits.max_body_bytes) {
        error = "protocol frame exceeds negotiated limits";
        return false;
    }
    return true;
}

bool finish_meta(reader &meta, std::string &error) {
    if (meta.pos != meta.data.size()) {
        error = "trailing bytes in protocol metadata";
        return false;
    }
    return true;
}

bool write_frame_message(FrameType type, std::uint8_t flags,
                         std::uint32_t request_id, const writer &meta,
                         const std::string &body, std::string &out,
                         std::string &error) {
    FrameHeader header;
    header.type = type;
    header.flags = flags;
    header.request_id = request_id;
    return encode_frame(header, meta.data, body, out, error);
}

} // namespace

std::string code_id_hex(const CodeId &id) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(id.bytes.size() * 2);
    for (std::size_t i = 0; i < id.bytes.size(); ++i) {
        out[i * 2] = kHex[id.bytes[i] >> 4];
        out[i * 2 + 1] = kHex[id.bytes[i] & 0x0F];
    }
    return out;
}

std::string provider_id_hex(const ProviderId &id) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(id.bytes.size() * 2);
    for (std::size_t i = 0; i < id.bytes.size(); ++i) {
        out[i * 2] = kHex[id.bytes[i] >> 4];
        out[i * 2 + 1] = kHex[id.bytes[i] & 0x0F];
    }
    return out;
}

CodeId code_id_from_proto(const ski::bc::BytecodeIr &proto) {
    return ski::aot::bytecode_ir_identity_code_id(proto);
}

CodeId code_id_from_proto(const ski::bc::BytecodeIr &proto,
                          const ProtoLayout &layout) {
    if (proto.has_native_code_id) {
        CodeId id;
        id.bytes = proto.native_code_id;
        return id;
    }
    const bool empty_layout =
        layout.upvalue_slots.empty() && layout.default_present.empty() &&
        layout.default_ids.empty() && !layout.has_pattern &&
        layout.pattern_roots.empty();
    if (empty_layout)
        return ski::aot::bytecode_ir_identity_code_id(proto);
    std::string material = "ski-code-v2";
    material += ski::aot::bytecode_ir_semantic_descriptor(proto, &layout);
    const std::string digest = ski_sha256_bytes(material);
    CodeId id;
    std::memcpy(id.bytes.data(), digest.data(), id.bytes.size());
    return id;
}

ProviderId provider_id_from_bytes(std::string_view bytes) {
    std::string material = "ski-provider-v1";
    material.append(bytes.data(), bytes.size());
    const std::string digest = ski_sha256_bytes(material);
    ProviderId id;
    std::memcpy(id.bytes.data(), digest.data(), id.bytes.size());
    return id;
}

CodeId type_id_from_desc(const TypeDesc &type) {
    transfer_codec::writer out;
    out.str(type.is_enum ? "enum" : "struct");
    out.str(type.source);
    out.str(type.package);
    out.str(type.module);
    out.str(type.name);
    out.u8(type.exported ? 1 : 0);
    for (const std::vector<std::string> *list :
         {&type.generic_params, &type.generic_defaults,
          &type.generic_constraints}) {
        out.u32(static_cast<std::uint32_t>(list->size()));
        for (const std::string &item : *list)
            out.str(item);
    }
    auto write_field = [&](const TypeFieldDesc &field) {
        out.str(field.name);
        transfer_codec::write_type(out, field.type.get());
        std::uint8_t flags = 0;
        if (field.has_default)
            flags |= 1u << 0;
        if (field.implicit_default)
            flags |= 1u << 1;
        if (field.type_omitted)
            flags |= 1u << 2;
        if (field.has_default_function)
            flags |= 1u << 3;
        out.u8(flags);
        if (field.has_default_function) {
            out.data.append(
                reinterpret_cast<const char *>(
                    field.default_function.code.code_id.bytes.data()),
                field.default_function.code.code_id.bytes.size());
        }
    };
    out.u32(static_cast<std::uint32_t>(type.fields.size()));
    for (const TypeFieldDesc &field : type.fields)
        write_field(field);
    out.u32(static_cast<std::uint32_t>(type.variants.size()));
    for (const TypeVariantDesc &variant : type.variants) {
        out.str(variant.name);
        out.u32(static_cast<std::uint32_t>(variant.fields.size()));
        for (const TypeFieldDesc &field : variant.fields)
            write_field(field);
    }
    std::vector<const TypeMethodDesc *> methods;
    methods.reserve(type.methods.size());
    for (const TypeMethodDesc &method : type.methods)
        methods.push_back(&method);
    std::sort(methods.begin(), methods.end(),
              [](const TypeMethodDesc *left, const TypeMethodDesc *right) {
                  if (left->name != right->name)
                      return left->name < right->name;
                  return left->function.code.code_id.bytes <
                         right->function.code.code_id.bytes;
              });
    out.u32(static_cast<std::uint32_t>(methods.size()));
    for (const TypeMethodDesc *method : methods) {
        out.str(method->name);
        out.data.append(
            reinterpret_cast<const char *>(
                method->function.code.code_id.bytes.data()),
            method->function.code.code_id.bytes.size());
    }
    std::string material = "ski-type-v1";
    material.append(out.data);
    const std::string digest = ski_sha256_bytes(material);
    CodeId id;
    std::memcpy(id.bytes.data(), digest.data(), id.bytes.size());
    return id;
}

std::uint32_t crc32(std::string_view data) {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (unsigned char byte : data)
        crc = kCrcTable[(crc ^ byte) & 0xFFu] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

bool encode_frame(const FrameHeader &header, std::string_view meta,
                  std::string_view body, std::string &out,
                  std::string &error) {
    out.clear();
    if (header.meta_len != 0 || header.meta_crc32 != 0) {
        /* The header fields are always derived from the supplied slices. */
        if (header.meta_len != meta.size() ||
            header.meta_crc32 != crc32(meta)) {
            error = "frame header meta fields do not match payload";
            return false;
        }
    }
    if (meta.size() > std::numeric_limits<std::uint32_t>::max()) {
        error = "frame metadata is too large";
        return false;
    }
    if (header.flags & ~kFrameFlagResponse) {
        error = "unknown frame flags";
        return false;
    }
    out.reserve(kFrameHeaderSize + meta.size() + body.size());
    out.append(kFrameMagic, sizeof(kFrameMagic));
    writer head;
    head.u16(header.major);
    head.u16(header.minor);
    head.u8(static_cast<std::uint8_t>(header.type));
    head.u8(header.flags);
    head.u16(static_cast<std::uint16_t>(kFrameHeaderSize));
    head.u32(header.request_id);
    head.u32(static_cast<std::uint32_t>(meta.size()));
    head.u32(crc32(meta));
    head.u64(static_cast<std::uint64_t>(body.size()));
    out.append(head.data);
    out.append(meta.data(), meta.size());
    out.append(body.data(), body.size());
    return true;
}

bool decode_frame_header(std::string_view bytes, FrameHeader &header,
                         std::string &error) {
    header = FrameHeader{};
    if (bytes.size() < kFrameHeaderSize) {
        error = "truncated protocol frame";
        return false;
    }
    if (std::memcmp(bytes.data(), kFrameMagic, sizeof(kFrameMagic)) != 0) {
        error = "invalid protocol magic";
        return false;
    }
    std::size_t pos = 4;
    auto take_u16 = [&](std::uint16_t &value) {
        value = static_cast<std::uint16_t>(
            static_cast<unsigned char>(bytes[pos]) |
            (static_cast<unsigned char>(bytes[pos + 1]) << 8));
        pos += 2;
    };
    auto take_u32 = [&](std::uint32_t &value) {
        value = 0;
        for (int i = 0; i < 4; ++i)
            value |= static_cast<std::uint32_t>(
                         static_cast<unsigned char>(bytes[pos + (size_t)i]))
                     << (8 * i);
        pos += 4;
    };
    auto take_u64 = [&](std::uint64_t &value) {
        value = 0;
        for (int i = 0; i < 8; ++i)
            value |= static_cast<std::uint64_t>(
                         static_cast<unsigned char>(bytes[pos + (size_t)i]))
                     << (8 * i);
        pos += 8;
    };
    take_u16(header.major);
    take_u16(header.minor);
    header.type = static_cast<FrameType>(
        static_cast<unsigned char>(bytes[pos++]));
    header.flags = static_cast<std::uint8_t>(
        static_cast<unsigned char>(bytes[pos++]));
    std::uint16_t header_size = 0;
    take_u16(header_size);
    header.header_size = header_size;
    if (header.major != kProtocolMajor ||
        header.minor != kProtocolMinor) {
        error = "unsupported protocol version";
        return false;
    }
    if (header_size != kFrameHeaderSize) {
        error = "invalid protocol header size";
        return false;
    }
    if (header.flags & ~kFrameFlagResponse) {
        error = "unknown protocol frame flags";
        return false;
    }
    take_u32(header.request_id);
    take_u32(header.meta_len);
    take_u32(header.meta_crc32);
    take_u64(header.body_len);
    if (static_cast<std::uint8_t>(header.type) < 1 ||
        static_cast<std::uint8_t>(header.type) >
            static_cast<std::uint8_t>(FrameType::Data)) {
        error = "unknown protocol frame type";
        return false;
    }
    return true;
}

bool decode_frame(std::string_view bytes, FrameHeader &header,
                  std::string_view &meta, std::string_view &body,
                  std::string &error) {
    meta = std::string_view();
    body = std::string_view();
    if (!decode_frame_header(bytes, header, error))
        return false;
    const std::size_t meta_len = header.meta_len;
    const std::uint64_t body_len = header.body_len;
    if (bytes.size() - kFrameHeaderSize < meta_len ||
        bytes.size() - kFrameHeaderSize - meta_len < body_len) {
        error = "truncated protocol frame payload";
        return false;
    }
    if (kFrameHeaderSize + meta_len +
            static_cast<std::size_t>(body_len) != bytes.size()) {
        error = "trailing bytes in protocol frame";
        return false;
    }
    meta = bytes.substr(kFrameHeaderSize, meta_len);
    body = bytes.substr(kFrameHeaderSize + meta_len,
                        static_cast<std::size_t>(body_len));
    if (crc32(meta) != header.meta_crc32) {
        error = "protocol metadata checksum mismatch";
        return false;
    }
    return true;
}

bool encode_hello(std::uint32_t request_id, const HelloMessage &message,
                  std::string &out, std::string &error) {
    if (message.providers.size() > kDefaultMaxProviders) {
        error = "too many providers in hello";
        return false;
    }
    writer meta;
    meta.u16(message.major);
    meta.u16(message.minor);
    meta.u32(message.capabilities);
    write_limits(meta, message.limits);
    meta.u32(static_cast<std::uint32_t>(message.providers.size()));
    for (const ProviderRef &provider : message.providers) {
        if (provider.kind != ProviderKind::EmbeddedSelf &&
            provider.kind != ProviderKind::File &&
            provider.kind != ProviderKind::InheritedHandle &&
            provider.kind != ProviderKind::Preloaded) {
            error = "invalid provider kind";
            return false;
        }
        write_provider_id(meta, provider.provider_id);
        meta.u8(static_cast<std::uint8_t>(provider.kind));
        if (!write_string(meta, provider.path)) {
            error = "provider path is too large";
            return false;
        }
        meta.u8(provider.has_artifact_sha256 ? 1 : 0);
        if (provider.has_artifact_sha256)
            write_fixed(meta, provider.artifact_sha256);
        meta.u32(provider.runtime_abi_hash);
        meta.u32(provider.helper_table_version);
        if (!write_string(meta, provider.platform)) {
            error = "provider platform is too large";
            return false;
        }
    }
    return write_frame_message(FrameType::Hello, kFrameFlagNone, request_id,
                               meta, std::string(), out, error);
}

bool decode_hello(std::string_view bytes, HelloMessage &message,
                  std::string &error, const Limits &limits) {
    std::string_view meta_view;
    std::string_view body;
    if (!decode_meta_frame(bytes, FrameType::Hello, limits, meta_view, body,
                           error))
        return false;
    reader meta(meta_view);
    message = HelloMessage{};
    if (!meta.u16(message.major) || !meta.u16(message.minor) ||
        !meta.u32(message.capabilities)) {
        error = meta.error;
        return false;
    }
    if (message.major != kProtocolMajor ||
        message.minor != kProtocolMinor) {
        error = "unsupported hello protocol version";
        return false;
    }
    Limits remote;
    Limits ceiling = limits;
    if (!read_limits(meta, remote, ceiling)) {
        error = meta.error;
        return false;
    }
    message.limits = remote;
    std::uint32_t count = 0;
    if (!meta.u32(count) || count > message.limits.max_providers) {
        error = meta.error.empty() ? "provider count exceeds budget"
                                   : meta.error;
        return false;
    }
    message.providers.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        ProviderRef provider;
        if (!read_provider_id(meta, provider.provider_id)) {
            error = meta.error;
            return false;
        }
        std::uint8_t kind = 0;
        if (!meta.u8(kind) || !valid_provider_kind(kind)) {
            error = "invalid provider kind";
            return false;
        }
        provider.kind = static_cast<ProviderKind>(kind);
        if (!read_string(meta, provider.path, message.limits.max_meta_bytes)) {
            error = meta.error.empty() ? "provider path is invalid"
                                       : meta.error;
            return false;
        }
        std::uint8_t has_hash = 0;
        if (!meta.u8(has_hash) || has_hash > 1) {
            error = "invalid provider hash flag";
            return false;
        }
        provider.has_artifact_sha256 = has_hash != 0;
        if (provider.has_artifact_sha256 &&
            !read_fixed(meta, provider.artifact_sha256)) {
            error = meta.error;
            return false;
        }
        if (!meta.u32(provider.runtime_abi_hash) ||
            !meta.u32(provider.helper_table_version) ||
            !read_string(meta, provider.platform,
                         message.limits.max_meta_bytes)) {
            error = meta.error.empty() ? "provider profile is invalid"
                                       : meta.error;
            return false;
        }
        message.providers.push_back(std::move(provider));
    }
    if (!finish_meta(meta, error))
        return false;
    if (!body.empty()) {
        error = "hello frame has unexpected body";
        return false;
    }
    return true;
}

bool encode_hello_ack(std::uint32_t request_id,
                      const HelloAckMessage &message, std::string &out,
                      std::string &error) {
    writer meta;
    meta.u16(message.selected_major);
    meta.u16(message.selected_minor);
    meta.u32(message.capabilities);
    meta.u32(message.error_code);
    if (!write_string(meta, message.error_message)) {
        error = "hello ack error message is too large";
        return false;
    }
    if (message.missing_code_ids.size() > kDefaultMaxProviders * 64u) {
        error = "too many missing code ids";
        return false;
    }
    meta.u32(static_cast<std::uint32_t>(message.missing_code_ids.size()));
    for (const CodeId &id : message.missing_code_ids)
        write_code_id(meta, id);
    return write_frame_message(FrameType::HelloAck, kFrameFlagResponse,
                               request_id, meta, std::string(), out, error);
}

bool decode_hello_ack(std::string_view bytes, HelloAckMessage &message,
                      std::string &error, const Limits &limits) {
    std::string_view meta_view;
    std::string_view body;
    if (!decode_meta_frame(bytes, FrameType::HelloAck, limits, meta_view,
                           body, error))
        return false;
    reader meta(meta_view);
    message = HelloAckMessage{};
    if (!meta.u16(message.selected_major) ||
        !meta.u16(message.selected_minor) ||
        !meta.u32(message.capabilities) || !meta.u32(message.error_code)) {
        error = meta.error;
        return false;
    }
    if (!read_string(meta, message.error_message, limits.max_meta_bytes)) {
        error = meta.error.empty() ? "invalid hello ack message"
                                   : meta.error;
        return false;
    }
    std::uint32_t count = 0;
    if (!meta.u32(count) || count > limits.max_types) {
        error = "missing code id list exceeds budget";
        return false;
    }
    message.missing_code_ids.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        CodeId id;
        if (!read_code_id(meta, id)) {
            error = meta.error;
            return false;
        }
        message.missing_code_ids.push_back(id);
    }
    if (!finish_meta(meta, error))
        return false;
    if (!body.empty()) {
        error = "hello ack frame has unexpected body";
        return false;
    }
    return true;
}

bool encode_invoke(std::uint32_t request_id, const InvokeMessage &message,
                   std::string &out, std::string &error) {
    Limits limits;
    ValueEncoder encoder(limits, error);
    if (!write_code_ref(encoder.meta, message.entry)) {
        error = "invalid invoke entry code ref";
        return false;
    }
    encoder.meta.u32(static_cast<std::uint32_t>(
        message.entry_upvalue_names.size()));
    for (const std::string &name : message.entry_upvalue_names) {
        if (!write_string(encoder.meta, name)) {
            error = "invoke entry upvalue name is too large";
            return false;
        }
    }
    encoder.meta.u32(
        static_cast<std::uint32_t>(message.entry_captures.size()));
    for (const WireValue &capture : message.entry_captures) {
        if (!encoder.write_value(capture, 0))
            return false;
    }
    if (message.args.size() > limits.max_values) {
        error = "too many invoke arguments";
        return false;
    }
    encoder.meta.u32(static_cast<std::uint32_t>(message.args.size()));
    for (const WireValue &arg : message.args) {
        if (!encoder.write_value(arg, 0))
            return false;
    }
    if (message.types.size() > limits.max_types) {
        error = "too many invoke type descriptors";
        return false;
    }
    encoder.meta.u32(static_cast<std::uint32_t>(message.types.size()));
    for (const TypeDesc &type : message.types) {
        if (!write_type_desc(encoder, type, error))
            return false;
    }
    if (message.globals.size() > limits.max_globals) {
        error = "too many invoke globals";
        return false;
    }
    encoder.meta.u32(static_cast<std::uint32_t>(message.globals.size()));
    for (const GlobalBinding &binding : message.globals) {
        if (!write_string(encoder.meta, binding.module_scope) ||
            !write_string(encoder.meta, binding.name) ||
            !encoder.write_value(binding.value, 0)) {
            if (error.empty())
                error = "invalid invoke global binding";
            return false;
        }
    }
    if (message.modules.size() > limits.max_modules) {
        error = "too many invoke modules";
        return false;
    }
    encoder.meta.u32(static_cast<std::uint32_t>(message.modules.size()));
    for (const ModuleBinding &module : message.modules) {
        if (module.export_names.size() != module.exports.size() ||
            module.exports.size() > limits.max_values) {
            error = "invalid invoke module export table";
            return false;
        }
        if (!write_string(encoder.meta, module.key) ||
            !write_string(encoder.meta, module.path) ||
            !write_string(encoder.meta, module.base)) {
            error = "invalid invoke module";
            return false;
        }
        encoder.meta.u32(
            static_cast<std::uint32_t>(module.export_names.size()));
        for (std::size_t i = 0; i < module.export_names.size(); ++i) {
            if (!write_string(encoder.meta, module.export_names[i]) ||
                !encoder.write_value(module.exports[i], 0)) {
                if (error.empty())
                    error = "invalid invoke module export";
                return false;
            }
        }
    }
    if (message.handles.size() > limits.max_handles) {
        error = "too many invoke handles";
        return false;
    }
    if (!message.handle_names.empty() &&
        message.handle_names.size() != message.handles.size()) {
        error = "invoke handle name table is inconsistent";
        return false;
    }
    encoder.meta.u32(static_cast<std::uint32_t>(message.handles.size()));
    for (std::uint32_t kind : message.handles) {
        if (!valid_handle_kind(kind)) {
            error = "invalid invoke handle kind";
            return false;
        }
        encoder.meta.u32(kind);
    }
    if (!message.handles.empty()) {
        encoder.meta.u32(static_cast<std::uint32_t>(
            message.handle_names.size()));
        for (const std::string &name : message.handle_names) {
            if (!write_string(encoder.meta, name)) {
                error = "invoke handle name is too large";
                return false;
            }
        }
    }
    if (encoder.meta.data.size() > limits.max_meta_bytes ||
        encoder.body.size() > limits.max_body_bytes) {
        error = "invoke message exceeds protocol limits";
        return false;
    }
    return write_frame_message(FrameType::Invoke, kFrameFlagNone,
                               request_id, encoder.meta, encoder.body, out,
                               error);
}

bool decode_invoke(std::string_view bytes, InvokeMessage &message,
                   std::string &error, const Limits &limits) {
    std::string_view meta_view;
    std::string_view body;
    if (!decode_meta_frame(bytes, FrameType::Invoke, limits, meta_view, body,
                           error))
        return false;
    reader meta(meta_view);
    message = InvokeMessage{};
    if (!read_code_ref(meta, message.entry)) {
        error = meta.error.empty() ? "invalid invoke entry" : meta.error;
        return false;
    }
    std::uint32_t entry_upvalue_count = 0;
    if (!meta.u32(entry_upvalue_count) ||
        entry_upvalue_count > limits.max_captures) {
        error = meta.error.empty()
                    ? "invoke entry upvalue count exceeds budget"
                    : meta.error;
        return false;
    }
    message.entry_upvalue_names.reserve(entry_upvalue_count);
    for (std::uint32_t i = 0; i < entry_upvalue_count; ++i) {
        std::string name;
        if (!read_string(meta, name, limits.max_meta_bytes)) {
            error = meta.error.empty() ? "invalid invoke entry upvalue name"
                                       : meta.error;
            return false;
        }
        message.entry_upvalue_names.push_back(std::move(name));
    }
    ValueDecoder decoder(limits, meta, body, error);
    std::uint32_t entry_capture_count = 0;
    if (!meta.u32(entry_capture_count) ||
        entry_capture_count > limits.max_captures) {
        error = meta.error.empty()
                    ? "invoke entry capture count exceeds budget"
                    : meta.error;
        return false;
    }
    message.entry_captures.reserve(entry_capture_count);
    for (std::uint32_t i = 0; i < entry_capture_count; ++i) {
        WireValue capture;
        if (!decoder.read_value(capture, 0))
            return false;
        message.entry_captures.push_back(std::move(capture));
    }
    std::uint32_t count = 0;
    if (!meta.u32(count) || count > limits.max_values) {
        error = meta.error.empty() ? "invoke argument count exceeds budget"
                                   : meta.error;
        return false;
    }
    message.args.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        WireValue arg;
        if (!decoder.read_value(arg, 0))
            return false;
        message.args.push_back(std::move(arg));
    }
    if (!meta.u32(count) || count > limits.max_types) {
        error = meta.error.empty() ? "invoke type count exceeds budget"
                                   : meta.error;
        return false;
    }
    message.types.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        TypeDesc type;
        if (!read_type_desc(decoder, limits, type, error))
            return false;
        message.types.push_back(std::move(type));
    }
    if (!meta.u32(count) || count > limits.max_globals) {
        error = meta.error.empty() ? "invoke global count exceeds budget"
                                   : meta.error;
        return false;
    }
    message.globals.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        GlobalBinding binding;
        if (!read_string(meta, binding.module_scope, limits.max_meta_bytes) ||
            !read_string(meta, binding.name, limits.max_meta_bytes) ||
            !decoder.read_value(binding.value, 0)) {
            if (error.empty())
                error = meta.error.empty() ? "invalid invoke global binding"
                                           : meta.error;
            return false;
        }
        message.globals.push_back(std::move(binding));
    }
    if (!meta.u32(count) || count > limits.max_modules) {
        error = meta.error.empty() ? "invoke module count exceeds budget"
                                   : meta.error;
        return false;
    }
    message.modules.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        ModuleBinding module;
        std::uint32_t export_count = 0;
        if (!read_string(meta, module.key, limits.max_meta_bytes) ||
            !read_string(meta, module.path, limits.max_meta_bytes) ||
            !read_string(meta, module.base, limits.max_meta_bytes) ||
            !meta.u32(export_count) ||
            export_count > limits.max_values) {
            error = meta.error.empty() ? "invalid invoke module"
                                       : meta.error;
            return false;
        }
        module.export_names.reserve(export_count);
        module.exports.reserve(export_count);
        for (std::uint32_t j = 0; j < export_count; ++j) {
            std::string name;
            WireValue value;
            if (!read_string(meta, name, limits.max_meta_bytes) ||
                !decoder.read_value(value, 0)) {
                if (error.empty())
                    error = meta.error.empty() ? "invalid invoke module export"
                                               : meta.error;
                return false;
            }
            module.export_names.push_back(std::move(name));
            module.exports.push_back(std::move(value));
        }
        message.modules.push_back(std::move(module));
    }
    if (!meta.u32(count) || count > limits.max_handles) {
        error = meta.error.empty() ? "invoke handle count exceeds budget"
                                   : meta.error;
        return false;
    }
    message.handles.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t kind = 0;
        if (!meta.u32(kind)) {
            error = meta.error;
            return false;
        }
        if (!valid_handle_kind(kind)) {
            error = "invalid invoke handle kind";
            return false;
        }
        message.handles.push_back(kind);
    }
    if (!message.handles.empty()) {
        std::uint32_t name_count = 0;
        if (!meta.u32(name_count) || name_count > limits.max_handles) {
            error = meta.error.empty()
                        ? "invoke handle name count exceeds budget"
                        : meta.error;
            return false;
        }
        if (name_count != 0 && name_count != message.handles.size()) {
            error = "invoke handle name table is inconsistent";
            return false;
        }
        message.handle_names.reserve(name_count);
        for (std::uint32_t i = 0; i < name_count; ++i) {
            std::string name;
            if (!read_string(meta, name, limits.max_meta_bytes)) {
                error = meta.error.empty() ? "invalid invoke handle name"
                                           : meta.error;
                return false;
            }
            message.handle_names.push_back(std::move(name));
        }
    }
    if (!finish_meta(meta, error))
        return false;
    return true;
}

bool encode_result(std::uint32_t request_id, const ResultMessage &message,
                   std::string &out, std::string &error) {
    Limits limits;
    ValueEncoder encoder(limits, error);
    if (!encoder.write_value(message.value, 0))
        return false;
    if (message.types.size() > limits.max_types) {
        error = "too many result type descriptors";
        return false;
    }
    encoder.meta.u32(static_cast<std::uint32_t>(message.types.size()));
    for (const TypeDesc &type : message.types) {
        if (!write_type_desc(encoder, type, error))
            return false;
    }
    if (encoder.meta.data.size() > limits.max_meta_bytes ||
        encoder.body.size() > limits.max_body_bytes) {
        error = "result message exceeds protocol limits";
        return false;
    }
    return write_frame_message(FrameType::Result, kFrameFlagResponse,
                               request_id, encoder.meta, encoder.body, out,
                               error);
}

bool decode_result(std::string_view bytes, ResultMessage &message,
                   std::string &error, const Limits &limits) {
    std::string_view meta_view;
    std::string_view body;
    if (!decode_meta_frame(bytes, FrameType::Result, limits, meta_view, body,
                           error))
        return false;
    reader meta(meta_view);
    message = ResultMessage{};
    ValueDecoder decoder(limits, meta, body, error);
    if (!decoder.read_value(message.value, 0))
        return false;
    std::uint32_t type_count = 0;
    if (!meta.u32(type_count) || type_count > limits.max_types) {
        error = meta.error.empty() ? "result type count exceeds budget"
                                   : meta.error;
        return false;
    }
    message.types.reserve(type_count);
    for (std::uint32_t i = 0; i < type_count; ++i) {
        TypeDesc type;
        if (!read_type_desc(decoder, limits, type, error))
            return false;
        message.types.push_back(std::move(type));
    }
    return finish_meta(meta, error);
}

bool encode_error(std::uint32_t request_id, const ErrorMessage &message,
                  std::string &out, std::string &error) {
    writer meta;
    meta.u32(static_cast<std::uint32_t>(message.code));
    if (!write_string(meta, message.message) ||
        !write_string(meta, message.source_name)) {
        error = "error message is too large";
        return false;
    }
    meta.i64(message.line);
    meta.i64(message.column);
    if (message.call_stack.size() > 1024u) {
        error = "error call stack is too large";
        return false;
    }
    meta.u32(static_cast<std::uint32_t>(message.call_stack.size()));
    for (const std::string &frame : message.call_stack) {
        if (!write_string(meta, frame)) {
            error = "error call stack frame is too large";
            return false;
        }
    }
    return write_frame_message(FrameType::Error, kFrameFlagResponse,
                               request_id, meta, std::string(), out, error);
}

bool decode_error(std::string_view bytes, ErrorMessage &message,
                  std::string &error, const Limits &limits) {
    std::string_view meta_view;
    std::string_view body;
    if (!decode_meta_frame(bytes, FrameType::Error, limits, meta_view, body,
                           error))
        return false;
    reader meta(meta_view);
    message = ErrorMessage{};
    std::uint32_t code = 0;
    if (!meta.u32(code) || code > static_cast<std::uint32_t>(
                                      ErrorCode::Canceled)) {
        error = "invalid protocol error code";
        return false;
    }
    message.code = static_cast<ErrorCode>(code);
    if (!read_string(meta, message.message, limits.max_meta_bytes) ||
        !read_string(meta, message.source_name, limits.max_meta_bytes) ||
        !meta.i64(message.line) || !meta.i64(message.column)) {
        error = meta.error.empty() ? "invalid protocol error frame"
                                   : meta.error;
        return false;
    }
    std::uint32_t count = 0;
    if (!meta.u32(count) || count > 1024u) {
        error = "error call stack count exceeds budget";
        return false;
    }
    message.call_stack.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        std::string frame;
        if (!read_string(meta, frame, limits.max_meta_bytes)) {
            error = meta.error.empty() ? "invalid error call stack frame"
                                       : meta.error;
            return false;
        }
        message.call_stack.push_back(std::move(frame));
    }
    if (!finish_meta(meta, error))
        return false;
    if (!body.empty()) {
        error = "error frame has unexpected body";
        return false;
    }
    return true;
}

bool encode_entry_descriptor(std::uint32_t request_id,
                             const EntryDescriptorMessage &message,
                             std::string &out, std::string &error) {
    Limits limits;
    if (message.providers.size() > limits.max_providers) {
        error = "too many entry providers";
        return false;
    }
    ValueEncoder encoder(limits, error);
    encoder.meta.u32(static_cast<std::uint32_t>(message.providers.size()));
    for (const ProviderRef &provider : message.providers) {
        if (provider.kind != ProviderKind::EmbeddedSelf &&
            provider.kind != ProviderKind::File &&
            provider.kind != ProviderKind::InheritedHandle &&
            provider.kind != ProviderKind::Preloaded) {
            error = "invalid provider kind";
            return false;
        }
        write_provider_id(encoder.meta, provider.provider_id);
        encoder.meta.u8(static_cast<std::uint8_t>(provider.kind));
        if (!write_string(encoder.meta, provider.path)) {
            error = "provider path is too large";
            return false;
        }
        encoder.meta.u8(provider.has_artifact_sha256 ? 1 : 0);
        if (provider.has_artifact_sha256) {
            write_fixed(encoder.meta, provider.artifact_sha256);
        }
        encoder.meta.u32(provider.runtime_abi_hash);
        encoder.meta.u32(provider.helper_table_version);
        if (!write_string(encoder.meta, provider.platform)) {
            error = "provider platform is too large";
            return false;
        }
    }
    if (!write_function_ref(encoder, message.entry))
        return false;
    if (message.types.size() > limits.max_types) {
        error = "too many entry types";
        return false;
    }
    encoder.meta.u32(static_cast<std::uint32_t>(message.types.size()));
    for (const TypeDesc &type : message.types) {
        if (!write_type_desc(encoder, type, error))
            return false;
    }
    if (message.globals.size() > limits.max_globals) {
        error = "too many entry globals";
        return false;
    }
    encoder.meta.u32(static_cast<std::uint32_t>(message.globals.size()));
    for (const GlobalBinding &binding : message.globals) {
        if (!write_string(encoder.meta, binding.module_scope) ||
            !write_string(encoder.meta, binding.name) ||
            !encoder.write_value(binding.value, 0)) {
            if (error.empty())
                error = "invalid entry global binding";
            return false;
        }
    }
    if (message.modules.size() > limits.max_modules) {
        error = "too many entry modules";
        return false;
    }
    encoder.meta.u32(static_cast<std::uint32_t>(message.modules.size()));
    for (const ModuleBinding &module : message.modules) {
        if (module.export_names.size() != module.exports.size() ||
            module.exports.size() > limits.max_values) {
            error = "invalid entry module export table";
            return false;
        }
        if (!write_string(encoder.meta, module.key) ||
            !write_string(encoder.meta, module.path) ||
            !write_string(encoder.meta, module.base)) {
            error = "invalid entry module";
            return false;
        }
        encoder.meta.u32(
            static_cast<std::uint32_t>(module.export_names.size()));
        for (std::size_t i = 0; i < module.export_names.size(); ++i) {
            if (!write_string(encoder.meta, module.export_names[i]) ||
                !encoder.write_value(module.exports[i], 0)) {
                if (error.empty())
                    error = "invalid entry module export";
                return false;
            }
        }
    }
    if (encoder.meta.data.size() > limits.max_meta_bytes ||
        encoder.body.size() > limits.max_body_bytes) {
        error = "entry descriptor exceeds protocol limits";
        return false;
    }
    return write_frame_message(FrameType::EntryDescriptor, kFrameFlagNone,
                               request_id, encoder.meta, encoder.body, out,
                               error);
}

bool decode_entry_descriptor(std::string_view bytes,
                             EntryDescriptorMessage &message,
                             std::string &error, const Limits &limits) {
    std::string_view meta_view;
    std::string_view body;
    if (!decode_meta_frame(bytes, FrameType::EntryDescriptor, limits,
                           meta_view, body, error))
        return false;
    reader meta(meta_view);
    message = EntryDescriptorMessage{};
    std::uint32_t count = 0;
    if (!meta.u32(count) || count > limits.max_providers) {
        error = meta.error.empty() ? "entry provider count exceeds budget"
                                   : meta.error;
        return false;
    }
    message.providers.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        ProviderRef provider;
        if (!read_provider_id(meta, provider.provider_id)) {
            error = meta.error;
            return false;
        }
        std::uint8_t kind = 0;
        if (!meta.u8(kind) || !valid_provider_kind(kind)) {
            error = "invalid entry provider kind";
            return false;
        }
        provider.kind = static_cast<ProviderKind>(kind);
        if (!read_string(meta, provider.path, limits.max_meta_bytes)) {
            error = meta.error.empty() ? "invalid entry provider path"
                                       : meta.error;
            return false;
        }
        std::uint8_t has_hash = 0;
        if (!meta.u8(has_hash) || has_hash > 1) {
            error = "invalid entry provider hash flag";
            return false;
        }
        provider.has_artifact_sha256 = has_hash != 0;
        if (provider.has_artifact_sha256 &&
            !read_fixed(meta, provider.artifact_sha256)) {
            error = meta.error;
            return false;
        }
        if (!meta.u32(provider.runtime_abi_hash) ||
            !meta.u32(provider.helper_table_version) ||
            !read_string(meta, provider.platform, limits.max_meta_bytes)) {
            error = meta.error.empty() ? "entry provider profile is invalid"
                                       : meta.error;
            return false;
        }
        message.providers.push_back(std::move(provider));
    }
    ValueDecoder decoder(limits, meta, body, error);
    if (!read_function_ref(decoder, message.entry))
        return false;
    if (!meta.u32(count) || count > limits.max_types) {
        error = meta.error.empty() ? "entry type count exceeds budget"
                                   : meta.error;
        return false;
    }
    message.types.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        TypeDesc type;
        if (!read_type_desc(decoder, limits, type, error))
            return false;
        message.types.push_back(std::move(type));
    }
    if (!meta.u32(count) || count > limits.max_globals) {
        error = meta.error.empty() ? "entry global count exceeds budget"
                                   : meta.error;
        return false;
    }
    message.globals.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        GlobalBinding binding;
        if (!read_string(meta, binding.module_scope, limits.max_meta_bytes) ||
            !read_string(meta, binding.name, limits.max_meta_bytes) ||
            !decoder.read_value(binding.value, 0)) {
            if (error.empty())
                error = meta.error.empty()
                            ? "invalid entry global binding"
                            : meta.error;
            return false;
        }
        message.globals.push_back(std::move(binding));
    }
    if (!meta.u32(count) || count > limits.max_modules) {
        error = meta.error.empty() ? "entry module count exceeds budget"
                                   : meta.error;
        return false;
    }
    message.modules.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        ModuleBinding module;
        std::uint32_t export_count = 0;
        if (!read_string(meta, module.key, limits.max_meta_bytes) ||
            !read_string(meta, module.path, limits.max_meta_bytes) ||
            !read_string(meta, module.base, limits.max_meta_bytes) ||
            !meta.u32(export_count) ||
            export_count > limits.max_values) {
            error = meta.error.empty() ? "invalid entry module"
                                       : meta.error;
            return false;
        }
        module.export_names.reserve(export_count);
        module.exports.reserve(export_count);
        for (std::uint32_t j = 0; j < export_count; ++j) {
            std::string name;
            WireValue value;
            if (!read_string(meta, name, limits.max_meta_bytes) ||
                !decoder.read_value(value, 0)) {
                if (error.empty())
                    error = meta.error.empty()
                                ? "invalid entry module export"
                                : meta.error;
                return false;
            }
            module.export_names.push_back(std::move(name));
            module.exports.push_back(std::move(value));
        }
        message.modules.push_back(std::move(module));
    }
    return finish_meta(meta, error);
}

bool encode_wire_value(const WireValue &value, std::string &meta,
                       std::string &body, std::string &error) {
    Limits limits;
    ValueEncoder encoder(limits, error);
    if (!encoder.write_value(value, 0))
        return false;
    if (encoder.meta.data.size() > limits.max_meta_bytes ||
        encoder.body.size() > limits.max_body_bytes) {
        error = "wire value exceeds protocol limits";
        return false;
    }
    meta = std::move(encoder.meta.data);
    body = std::move(encoder.body);
    return true;
}

bool decode_wire_value(std::string_view meta_bytes, std::string_view body,
                       WireValue &value, std::string &error,
                       const Limits &limits) {
    if (meta_bytes.size() > limits.max_meta_bytes ||
        body.size() > limits.max_body_bytes) {
        error = "wire value exceeds protocol limits";
        return false;
    }
    reader meta(meta_bytes);
    ValueDecoder decoder(limits, meta, body, error);
    if (!decoder.read_value(value, 0))
        return false;
    return finish_meta(meta, error);
}

} // namespace ipc
} // namespace ski

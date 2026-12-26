#ifndef SKI_BYTECODE_IR_CODEC_H
#define SKI_BYTECODE_IR_CODEC_H

#include "bytecode.h"
#include "thread_transfer_codec.h"

#include <functional>
#include <memory>
#include <string>

struct function_code;
struct type_constraint;
struct value_t;

namespace ski {
namespace bc {
namespace codec {

/*
 * Encode / decode the BytecodeIr graph.  Runtime objects referenced by a BytecodeIr
 * (constant values, type constraints and nested function bodies) are supplied
 * by the host through these hooks, so the codec owns the bytecode structure
 * while the caller owns how runtime attachments are represented.
 */
struct bytecode_ir_codec_hooks {
    std::function<bool(transfer_codec::writer &, const struct value_t *,
                       int depth, std::string &error)>
        write_value;
    std::function<bool(transfer_codec::reader &,
                       transfer_codec::value_owner &, int depth,
                       std::string &error)>
        read_value;
    std::function<bool(transfer_codec::writer &,
                       const struct type_constraint *)>
        write_type;
    std::function<bool(transfer_codec::reader &,
                       transfer_codec::owned_type &, std::string &error)>
        read_type;
    std::function<bool(transfer_codec::reader &,
                       struct type_constraint &, std::string &error)>
        read_type_value;
    std::function<bool(transfer_codec::writer &,
                       const std::shared_ptr<function_code> &,
                       const char *what, std::string &error)>
        write_function;
    std::function<bool(transfer_codec::reader &,
                       std::shared_ptr<function_code> &, std::string &error)>
        read_function;
    std::function<bool(const BytecodeIr &, const function_code *)>
        is_declaration_function;
    /* Optional reference hooks used by metadata-only manifest codecs.  When
     * set, nested BytecodeIr references are encoded as provider-local code ids
     * instead of recursively embedding their bodies. */
    std::function<bool(transfer_codec::writer &, const BytecodeIr &,
                       std::string &error)>
        write_proto_ref;
    std::function<bool(transfer_codec::reader &, std::shared_ptr<BytecodeIr> &,
                       std::string &error)>
        read_proto_ref;
};

bool write_proto(transfer_codec::writer &out, const BytecodeIr &proto,
                 const bytecode_ir_codec_hooks &hooks, std::string &error);
bool read_proto(transfer_codec::reader &in, std::shared_ptr<BytecodeIr> &proto,
                const bytecode_ir_codec_hooks &hooks, std::string &error);

/* Metadata-only variant: omits instruction/location arrays and requires the
 * reference hooks for nested BytecodeIr nodes.  Used by the native provider
 * manifest; receivers no longer need the original image BytecodeIr payloads. */
bool write_bytecode_ir_metadata(transfer_codec::writer &out, const BytecodeIr &proto,
                          const bytecode_ir_codec_hooks &hooks,
                          std::string &error);
bool read_bytecode_ir_metadata(transfer_codec::reader &in,
                         std::shared_ptr<BytecodeIr> &proto,
                         const bytecode_ir_codec_hooks &hooks,
                         std::string &error);

} // namespace codec
} // namespace bc
} // namespace ski

#endif

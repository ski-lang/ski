#ifndef SKI_PROTO_CODEC_H
#define SKI_PROTO_CODEC_H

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
 * Encode / decode the Proto graph.  Runtime objects referenced by a Proto
 * (constant values, type constraints and nested function bodies) are supplied
 * by the host through these hooks, so the codec owns the bytecode structure
 * while the caller owns how runtime attachments are represented.
 */
struct proto_codec_hooks {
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
    std::function<bool(const Proto &, const function_code *)>
        is_declaration_function;
};

bool write_proto(transfer_codec::writer &out, const Proto &proto,
                 const proto_codec_hooks &hooks, std::string &error);
bool read_proto(transfer_codec::reader &in, std::shared_ptr<Proto> &proto,
                const proto_codec_hooks &hooks, std::string &error);

} // namespace codec
} // namespace bc
} // namespace ski

#endif

#include "ipc_native_protocol.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, std::size_t size) {
    if (size == 0 || size > 1024 * 1024)
        return 0;

    const std::string_view bytes(reinterpret_cast<const char *>(data), size);
    std::string error;

    ski::ipc::FrameHeader header;
    std::string_view meta;
    std::string_view body;
    if (!ski::ipc::decode_frame(bytes, header, meta, body, error))
        return 0;

    /* Exercise every SKNP message decoder with the same validated frame
     * bytes.  Each decoder must reject mismatched frame types and malformed
     * metadata/body without assuming trusted lengths. */
    ski::ipc::HelloMessage hello;
    ski::ipc::decode_hello(bytes, hello, error);
    ski::ipc::HelloAckMessage ack;
    ski::ipc::decode_hello_ack(bytes, ack, error);
    ski::ipc::InvokeMessage invoke;
    ski::ipc::decode_invoke(bytes, invoke, error);
    ski::ipc::ResultMessage result;
    ski::ipc::decode_result(bytes, result, error);
    ski::ipc::ErrorMessage failure;
    ski::ipc::decode_error(bytes, failure, error);
    ski::ipc::EntryDescriptorMessage descriptor;
    ski::ipc::decode_entry_descriptor(bytes, descriptor, error);
    return 0;
}

#include "vm.h"

#include "valuetype.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, std::size_t size) {
    if (size == 0 || size > 1024 * 1024)
        return 0;

    std::string bytes(reinterpret_cast<const char *>(data), size);
    std::string error;

    if ((data[0] & 1) == 0) {
        struct value_t *value = nullptr;
        if (ski_vm_deserialize_message_payload(bytes, value, error))
            freeval(value);
        return 0;
    }

    std::shared_ptr<struct thread_transfer_function> entry;
    std::vector<std::pair<std::string, thread_transfer_value>> globals;
    std::vector<struct thread_transfer_module> modules;
    std::vector<struct thread_transfer_type> types;
    ski_vm_deserialize_thread_payload(bytes, entry, globals, modules, types,
                                      error);
    return 0;
}

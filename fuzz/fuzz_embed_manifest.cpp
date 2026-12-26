#include "aot_provider.h"
#include "native_provider.h"

#include <cstddef>
#include <cstdint>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, std::size_t size) {
    if (size > 2u * 1024u * 1024u)
        return 0;
    ski_aot_entry_table table{};
    table.version = kSkiAotEntryTableVersion;
    table.count = 0;
    table.entries = nullptr;
    ski_aot_manifest manifest{};
    manifest.version = kSkiAotManifestVersion;
    manifest.data = data;
    manifest.size = size;
    ski::aot::native_provider provider;
    std::string error;
    provider.attach_static(&table, &manifest, error);
    return 0;
}

#ifndef SKI_NATIVE_PROVIDER_H
#define SKI_NATIVE_PROVIDER_H

#include "aot_provider.h"
#include "bytecode.h"

#include <cstdint>
#include <string>

namespace ski {
namespace aot {

/* Stable structural fingerprint of a Proto, used to match a compiled native
 * entry at runtime. */
std::uint64_t proto_fingerprint(const ski::bc::Proto &proto);

class native_provider;

/* Provider consulted by the call path on this thread. */
void set_active_native_provider(native_provider *provider);
native_provider *active_native_provider();
/* Number of calls that actually entered native code. */
void note_native_call();
std::uint64_t native_call_count();

/*
 * Loads a native code provider (a shared library built from LLVM IR) and
 * owns the helper table handed to it.  The provider is an optional runtime
 * optimization: a failed load leaves the caller on the Proto path.
 */
class native_provider {
  public:
    native_provider() = default;
    ~native_provider();

    native_provider(const native_provider &) = delete;
    native_provider &operator=(const native_provider &) = delete;

    bool load(const std::string &path, std::string &error);
    void unload();
    void *lookup(const std::string &name) const;
    ski_aot_helpers *helpers() { return &helpers_; }
    const ski_aot_entry *find(std::uint64_t proto_hash) const;

  private:
    void *handle_ = nullptr;
    ski_aot_helpers helpers_{};
    const ski_aot_entry_table *entries_ = nullptr;
};

} // namespace aot
} // namespace ski

#endif

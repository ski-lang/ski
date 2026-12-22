#ifndef SKI_NATIVE_PROVIDER_H
#define SKI_NATIVE_PROVIDER_H

#include "aot_provider.h"

#include <string>

namespace ski {
namespace aot {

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

  private:
    void *handle_ = nullptr;
    ski_aot_helpers helpers_{};
};

} // namespace aot
} // namespace ski

#endif

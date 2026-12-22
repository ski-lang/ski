#include "native_provider.h"

#include "valuetype.h"
#include "value_runtime.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace ski {
namespace aot {

namespace {

void *make_int(long long value) {
    return newintval(value);
}

long long int_value(void *value) {
    if (!value || ((struct value_t *)value)->type != T_int)
        return 0;
    return ((struct int_value_t *)value)->value;
}

void *add_values(void *left, void *right) {
    return apply_binary_value('+', (struct value_t *)left,
                              (struct value_t *)right);
}

void release_value(void *value) {
    freeval((struct value_t *)value);
}

void *dup_value(void *value) {
    return dupval((struct value_t *)value);
}

} // namespace

native_provider::~native_provider() {
    unload();
}

bool native_provider::load(const std::string &path, std::string &error) {
    unload();
    error.clear();
#ifdef _WIN32
    handle_ = (void *)LoadLibraryA(path.c_str());
    if (!handle_) {
        error = "cannot load native provider: " + path;
        return false;
    }
#else
    handle_ = dlopen(path.c_str(), RTLD_NOW);
    if (!handle_) {
        const char *message = dlerror();
        error = message ? message : "cannot load native provider";
        return false;
    }
#endif
    helpers_.version = kSkiAotHelpersVersion;
    helpers_.make_int = &make_int;
    helpers_.int_value = &int_value;
    helpers_.add_values = &add_values;
    helpers_.release_value = &release_value;
    helpers_.dup_value = &dup_value;
    return true;
}

void native_provider::unload() {
    if (!handle_)
        return;
#ifdef _WIN32
    FreeLibrary((HMODULE)handle_);
#else
    dlclose(handle_);
#endif
    handle_ = nullptr;
    helpers_ = ski_aot_helpers{};
}

void *native_provider::lookup(const std::string &name) const {
    if (!handle_)
        return nullptr;
#ifdef _WIN32
    return (void *)GetProcAddress((HMODULE)handle_, name.c_str());
#else
    return dlsym(handle_, name.c_str());
#endif
}

} // namespace aot
} // namespace ski

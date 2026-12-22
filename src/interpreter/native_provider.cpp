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

void *binary_op(long long op, void *left, void *right) {
    return apply_binary_value((int)op, (struct value_t *)left,
                              (struct value_t *)right);
}

void release_value(void *value) {
    freeval((struct value_t *)value);
}

void *dup_value(void *value) {
    return dupval((struct value_t *)value);
}

void *unary_op(long long op, void *value) {
    if (op == '-')
        return apply_unary_negate((struct value_t *)value);
    return nullptr;
}

long long compare_values(long long op, void *left, void *right) {
    if (!left || !right)
        return -1;
    struct value_t *l = (struct value_t *)left;
    struct value_t *r = (struct value_t *)right;
    if (l->type != T_int || r->type != T_int)
        return -1;
    const long long x = ((struct int_value_t *)l)->value;
    const long long y = ((struct int_value_t *)r)->value;
    const int cmp = x < y ? -1 : (x > y ? 1 : 0);
    switch (op) {
        case 1: return cmp > 0;
        case 2: return cmp < 0;
        case 3: return cmp != 0;
        case 4: return cmp == 0;
        case 5: return cmp >= 0;
        case 6: return cmp <= 0;
        default: return -1;
    }
}

void *null_value() {
    return newnull();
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
    helpers_.binary_op = &binary_op;
    helpers_.release_value = &release_value;
    helpers_.dup_value = &dup_value;
    helpers_.unary_op = &unary_op;
    helpers_.compare_values = &compare_values;
    helpers_.null_value = &null_value;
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

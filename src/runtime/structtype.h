#ifndef _STRUCTTYPE_H_
#define _STRUCTTYPE_H_

#include "symbol.h"
#include "valuetype.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct string_view_hash {
    using is_transparent = void;
    std::size_t operator()(std::string_view value) const noexcept {
        return std::hash<std::string_view>{}(value);
    }
};

struct string_view_equal {
    using is_transparent = void;
    bool operator()(std::string_view left, std::string_view right) const noexcept {
        return left == right;
    }
};

using transparent_string_index_map =
    std::unordered_map<std::string, int, string_view_hash, string_view_equal>;

struct field_def {
    std::string name;
    struct type_constraint type;
    bool has_default = false;
    bool implicit_default = false;
    bool type_omitted = false;
    ski::intrusive_ptr<function_def> default_value;
};

struct method_sig {
    std::string name;
    /* Includes the receiver as the first parameter. */
    std::vector<struct type_constraint> params;
    /* True when the protocol declares an `&self` receiver. */
    bool inout_receiver = false;
    int required_params = 0;
    bool variadic = false;
    /* Null means the protocol does not constrain the return type. */
    std::shared_ptr<const struct type_constraint> return_type;
};

enum protocol_builtin_kind {
    PROTOCOL_BUILTIN_NONE = 0,
    PROTOCOL_BUILTIN_HASHABLE,
    PROTOCOL_BUILTIN_KEYABLE,
    PROTOCOL_BUILTIN_ITERABLE,
    PROTOCOL_BUILTIN_CALLABLE,
    PROTOCOL_BUILTIN_RPC_CLIENT,
    PROTOCOL_BUILTIN_RPC_JOB,
    PROTOCOL_BUILTIN_RPC_SERVER,
    PROTOCOL_BUILTIN_LOCKABLE,
};

struct protocol_def {
    std::string name;
    std::string source;
    std::string package;
    std::string module;
    bool exported;
    std::vector<std::string> generic_params;
    std::vector<std::string> generic_constraints;
    std::vector<method_sig> methods;
    /* Methods with a default body, keyed by method name. */
    std::unordered_map<std::string, ski::intrusive_ptr<function_def>> defaults;
    /*
     * Non-zero for the built-in traits declared by std.traits.  Their
     * conformance is supplied by the runtime/typechecker instead of ordinary
     * structural method matching (Hashable) or by a builtin conformance table
     * (Iterable).
     */
    enum protocol_builtin_kind builtin_kind = PROTOCOL_BUILTIN_NONE;
};

struct variant_def {
    std::string name;
    std::vector<field_def> fields;
    transparent_string_index_map field_index;
};

enum type_owner_kind {
    TYPE_OWNER_STRUCT,
    TYPE_OWNER_ENUM,
};

struct type_def {
    enum type_owner_kind kind;
    std::string name;
    std::string source;
    std::string package;
    std::string module;
    bool exported;
    std::unordered_map<std::string, ski::intrusive_ptr<function_def>> methods;
    /* Method names explicitly declared by `impl Type`, not injected defaults. */
    std::unordered_set<std::string> explicit_methods;
    /* Generic declaration metadata; type arguments are erased at runtime. */
    std::vector<std::string> generic_params;
    /* Default type argument descriptors, parallel to generic_params. */
    std::vector<std::string> generic_defaults;
    /* Source-level generic constraints, parallel to generic_params.  Empty
     * entries mean "unconstrained". */
    std::vector<std::string> generic_constraints;
    /*
     * Method names supplied by a protocol default rather than an impl, mapped
     * to the protocol that supplied them (for conflict detection).
     */
    std::unordered_map<std::string, const protocol_def *> default_methods;
};

struct enum_def : type_def {
    std::vector<variant_def> variants;
    transparent_string_index_map variant_index;
};

struct struct_def : type_def {
    std::vector<field_def> fields;
    transparent_string_index_map field_index;
};

/* Small copyable field vector for struct/enum payloads.  Most payloads have
 * only one or two fields, so keep those inline and avoid a heap allocation on
 * every literal construction and COW copy. */
class struct_field_list {
public:
    using value_type = value_t *;
    using iterator = value_t **;
    using const_iterator = value_t *const *;

    struct_field_list() = default;
    struct_field_list(const struct_field_list &other) {
        *this = other;
    }
    struct_field_list(struct_field_list &&other) noexcept {
        move_from(other);
    }
    ~struct_field_list() { destroy(); }

    struct_field_list &operator=(const struct_field_list &other) {
        if (this == &other)
            return *this;
        if (other.size_) {
            reserve(other.size_);
            for (size_t i = 0; i < other.size_; ++i)
                data_[i] = other.data_[i];
        }
        size_ = other.size_;
        return *this;
    }
    struct_field_list &operator=(struct_field_list &&other) noexcept {
        if (this == &other)
            return *this;
        destroy();
        move_from(other);
        return *this;
    }

    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    value_t *&operator[](size_t index) { return data_[index]; }
    value_t *const &operator[](size_t index) const {
        return data_[index];
    }
    iterator begin() { return data_; }
    iterator end() { return data_ + size_; }
    const_iterator begin() const { return data_; }
    const_iterator end() const { return data_ + size_; }
    value_t *&back() { return data_[size_ - 1]; }
    value_t *const &back() const { return data_[size_ - 1]; }
    value_t **data() { return data_; }
    value_t *const *data() const { return data_; }
    static void layout_offsets(std::size_t &data_offset,
                               std::size_t &size_offset) {
        struct_field_list probe;
        data_offset = static_cast<std::size_t>(
            reinterpret_cast<char *>(&probe.data_) -
            reinterpret_cast<char *>(&probe));
        size_offset = static_cast<std::size_t>(
            reinterpret_cast<char *>(&probe.size_) -
            reinterpret_cast<char *>(&probe));
    }

    void clear() { size_ = 0; }
    void assign_taken(value_t **items, size_t count) {
        if (count > capacity_)
            grow(count);
        for (size_t i = 0; i < count; ++i)
            data_[i] = items[i];
        size_ = count;
    }
    void reserve(size_t count) {
        if (count > capacity_)
            grow(count);
    }
    void resize(size_t count, value_t *value = nullptr) {
        if (count > capacity_)
            grow(count);
        while (size_ < count)
            data_[size_++] = value;
        size_ = count;
    }
    void push_back(value_t *value) {
        if (size_ == capacity_)
            grow(capacity_ ? capacity_ * 2 : inline_capacity);
        data_[size_++] = value;
    }

private:
    static constexpr size_t inline_capacity = 2;
    void grow(size_t count) {
        value_t **next = new value_t *[count];
        for (size_t i = 0; i < size_; ++i)
            next[i] = data_[i];
        if (data_ != inline_)
            delete[] data_;
        data_ = next;
        capacity_ = count;
    }
    void destroy() {
        if (data_ != inline_)
            delete[] data_;
        data_ = inline_;
        size_ = 0;
        capacity_ = inline_capacity;
    }
    void move_from(struct_field_list &other) {
        if (other.data_ == other.inline_) {
            for (size_t i = 0; i < other.size_; ++i)
                inline_[i] = other.data_[i];
            data_ = inline_;
            size_ = other.size_;
            capacity_ = inline_capacity;
            other.size_ = 0;
        } else {
            data_ = other.data_;
            size_ = other.size_;
            capacity_ = other.capacity_;
            other.data_ = other.inline_;
            other.size_ = 0;
            other.capacity_ = inline_capacity;
        }
    }

    value_t *inline_[inline_capacity] = {nullptr, nullptr};
    value_t **data_ = inline_;
    size_t size_ = 0;
    size_t capacity_ = inline_capacity;
};

struct struct_payload {
    /* Unique identity for inline-cache validation; reused addresses always
     * receive a fresh identity. */
    std::uint64_t id = 0;
    struct_field_list fields;
    /* Cached structural hash for structs used as dict/set keys.  Struct
     * values use copy-on-write, so the payload stored in a dict key never
     * changes in place. */
    mutable std::uint64_t hash = 0;
    mutable bool hash_valid = false;
    struct_payload();
    ~struct_payload();
};

std::shared_ptr<struct_payload> make_struct_payload();

/* Interned generic instantiation of a user type.  Arguments are runtime type
 * constraints; the same def plus argument text always yields the same
 * pointer, and instances live for the process lifetime. */
struct type_instance {
    const struct type_def *def = nullptr;
    std::vector<std::shared_ptr<const struct type_constraint>> args;
};

struct struct_value_t {
    enum val_type type;
    struct_def *def;
    std::shared_ptr<struct_payload> payload;
    /* Mirror of payload.get() for JIT inline-cache validation. */
    struct_payload *payload_raw = nullptr;
    /* Interned generic instantiation, or null when erased. */
    const struct type_instance *instance = nullptr;
    bool readonly = false;
};

struct method_value_t {
    enum val_type type;
    /* Owned receiver snapshot. */
    value_t *receiver;
    ski::intrusive_ptr<function_def> method;
    /* Type arguments bound to a generic method value. */
    std::vector<std::shared_ptr<const struct type_constraint>> type_args;
};

struct enum_value_t {
    enum val_type type;
    enum_def *def;
    int variant;
    std::shared_ptr<struct_payload> payload;
    /* Mirror of payload.get() for JIT inline-cache validation. */
    struct_payload *payload_raw = nullptr;
    /* Interned generic instantiation, or null when erased. */
    const struct type_instance *instance = nullptr;
};

/* Interns an instantiation.  Empty arguments return null (erased value). */
const struct type_instance *structtype_intern_instance(
    const struct type_def *def,
    std::vector<std::shared_ptr<const struct type_constraint>> args);

void structtype_shutdown();
/* Register prelude protocols (Hashable, Iterable, Callable).  Idempotent. */
void structtype_install_builtin_protocols();
/* Register closed-set enums owned by native std modules.  Idempotent. */
void structtype_install_builtin_enums();

/*
 * Visit long-lived function definitions owned by the type registry (impl
 * methods and field defaults).  The cycle collector uses this to keep their
 * upvalue cells reachable.
 */
void structtype_visit_functions(
    const std::function<void(const ski::intrusive_ptr<function_def> &)> &visit);

/* Snapshot type declarations owned by one source file.  Used by check-only
 * tooling (LSP hover/completion) to describe declarations without executing
 * them; returned pointers stay valid until the registry is shut down. */
void structtype_collect_source_types(
    const char *source, std::vector<struct_def *> &structs,
    std::vector<enum_def *> &enums,
    std::vector<protocol_def *> &protocols);

struct_def *structtype_find_struct(const char *module, const char *name);
struct_def *structtype_find_struct_by_name(const char *package,
                                           const char *name,
                                           bool *ambiguous = NULL);
type_def *structtype_find_type(const char *module, const char *name);
protocol_def *structtype_find_protocol(const char *module, const char *name);
/* Monotonic epoch of the type/protocol registry: caches keyed by it must be
 * dropped when it changes. */
uint64_t structtype_registry_epoch();
/* Unique protocol declaring `method`, or null when none or ambiguous. */
const struct protocol_def *structtype_find_protocol_by_method(
    const char *method);
protocol_def *structtype_find_protocol_by_name(const char *package,
                                         const char *name,
                                         bool *ambiguous = NULL);
protocol_def *structtype_resolve_protocol(const char *module, const char *name,
                                    bool require_exported,
                                    std::string &error);
enum_def *structtype_find_enum(const char *module, const char *name);
enum_def *structtype_find_enum_by_name(const char *package,
                                       const char *name,
                                       bool *ambiguous = NULL);
bool structtype_type_exists(const char *module, const char *name);
bool structtype_is_exported_type(const char *package, const char *name);
bool named_type_visible(const char *source, const char *name);

enum structtype_lookup_kind {
    STRUCTTYPE_LOOKUP_NONE,
    STRUCTTYPE_LOOKUP_STRUCT,
    STRUCTTYPE_LOOKUP_ENUM,
    STRUCTTYPE_LOOKUP_PROTOCOL,
};

enum structtype_lookup_status {
    STRUCTTYPE_LOOKUP_FOUND,
    STRUCTTYPE_LOOKUP_NOT_FOUND,
    STRUCTTYPE_LOOKUP_AMBIGUOUS,
    STRUCTTYPE_LOOKUP_NOT_VISIBLE,
    STRUCTTYPE_LOOKUP_ERROR,
};

struct structtype_lookup_result {
    enum structtype_lookup_kind kind;
    struct_def *structure;
    enum_def *enumeration;
    protocol_def *protocol;

    structtype_lookup_result()
        : kind(STRUCTTYPE_LOOKUP_NONE),
          structure(NULL),
          enumeration(NULL),
          protocol(NULL) {}
};

/*
 * Resolve a type name as seen from a source file / logical module.
 *
 * Types declared in importer_source or importer_module are visible even when
 * not exported.  Other types must be exported.  Qualified names resolve
 * import aliases registered for importer_source.
 */
enum structtype_lookup_status structtype_lookup_type(
    const char *importer_source, const char *importer_module,
    const char *name, struct structtype_lookup_result &out,
    std::string &error, bool allow_exported_by_name = false);

/* Try the descriptor's compile-time source first, then the caller's runtime
 * source.  Nested closures can be compiled under a helper's source, while the
 * selective-import alias is registered under the source that wrote the
 * expression, so both candidates are needed. */
enum structtype_lookup_status structtype_lookup_type_fallback(
    const char *primary_source, const char *fallback_source,
    const char *importer_module, const char *name,
    struct structtype_lookup_result &out, std::string &error);

bool structtype_create_struct(const char *source, const char *package,
                              const char *module, const char *name, bool exported,
                              std::vector<field_def> fields,
                              struct_def *&out, std::string &error);
bool structtype_prepare_struct(const char *source, const char *package,
                               const char *module, const char *name, bool exported,
                               struct_def *&out, std::string &error);
void structtype_set_generic_params(
    type_def *def, std::vector<std::string> params,
    std::vector<std::string> defaults,
    std::vector<std::string> constraints = {});
bool structtype_finalize_struct(struct_def *def,
                                std::vector<field_def> fields,
                                std::string &error);
void structtype_rollback_struct(struct_def *def);
bool structtype_create_protocol(const char *source, const char *package,
                             const char *module, const char *name, bool exported,
                             std::vector<method_sig> methods,
                             protocol_def *&out, std::string &error,
                             std::vector<std::string> generic_params = {},
                             std::vector<std::string> generic_constraints = {});
bool structtype_create_enum(const char *source, const char *package,
                            const char *module, const char *name, bool exported,
                            std::vector<variant_def> variants,
                            enum_def *&out, std::string &error);
bool structtype_add_protocol_default(protocol_def *protocol, const std::string &name,
                                  ski::intrusive_ptr<function_def> code,
                                  std::string &error);
bool structtype_prepare_enum(const char *source, const char *package,
                             const char *module, const char *name, bool exported,
                             enum_def *&out, std::string &error);
bool structtype_finalize_enum(enum_def *def,
                              std::vector<variant_def> variants,
                              std::string &error);
void structtype_rollback_enum(enum_def *def);
bool structtype_add_method(type_def *def, const std::string &name,
                           ski::intrusive_ptr<function_def> code,
                           std::string &error);
bool structtype_set_default_method(type_def *def, const std::string &name,
                                   ski::intrusive_ptr<function_def> code,
                                   const protocol_def *protocol,
                                   std::string &error);
ski::intrusive_ptr<function_def> structtype_method(const type_def *def,
                                                const std::string &name);
/* A `new` method without a receiver is a type-level constructor. */
bool structtype_is_constructor(const function_def *method);
/* True when the method declares an `&self` inout receiver. */
bool structtype_method_self_is_inout(const function_def *method);
ski::intrusive_ptr<function_def> structtype_constructor(const type_def *def);
/* Unbound function value for `Type.new`, or null; caller owns the value. */
struct value_t *structtype_constructor_value(const type_def *def);
void structtype_set_thread_method(const type_def *def, const std::string &name,
                                  ski::intrusive_ptr<function_def> method);
#if (defined(__GNUC__) || defined(__clang__)) && defined(__ELF__)
#define SKI_STRUCT_TLS_MODEL __attribute__((tls_model("global-dynamic")))
#else
#define SKI_STRUCT_TLS_MODEL
#endif

extern constinit SKI_THREAD_LOCAL SKI_STRUCT_TLS_MODEL uint64_t
    g_structtype_method_generation;
inline uint64_t structtype_method_generation() {
    return g_structtype_method_generation;
}
/* Monotonic epoch for type declarations / registry resets.  Used by hot
 * runtime lookup caches; any type creation, finalization, or rollback bumps
 * it.  Keep the atomic load inline for field/method inline caches. */
extern std::atomic<uint64_t> g_structtype_registry_generation;
inline uint64_t structtype_registry_generation() {
    return g_structtype_registry_generation.load(std::memory_order_relaxed);
}
std::vector<std::string> structtype_method_names(const type_def *def);
ski::intrusive_ptr<function_def> structtype_protocol_default(
    const protocol_def *protocol, const std::string &name);

/* Structural protocol conformance and injected default-method refresh. */
bool structtype_method_signature_matches(const method_sig &sig,
                                          const struct function_code *code,
                                          std::string &error);
bool structtype_method_signature_matches(
    const method_sig &sig, const struct function_code *code,
    const std::vector<std::string> &generic_params, std::string &error);
bool structtype_satisfies_protocol(const type_def *def,
                                   const protocol_def *protocol);
bool structtype_satisfies_protocol(
    const type_def *def, const protocol_def *protocol,
    std::unordered_map<std::string, struct type_constraint> *bindings_out);
std::vector<const protocol_def *> structtype_protocols(const type_def *def);

/* Built-in trait conformance for std.traits.Hashable / std.traits.Iterable. */
bool builtin_type_name_is_hashable(const char *name);
bool builtin_type_name_is_iterable(const char *name);
bool builtin_type_satisfies_protocol(const char *name,
                                     const protocol_def *protocol);
std::vector<const protocol_def *> builtin_type_protocols(const char *name);
bool value_satisfies_builtin_protocol(const struct value_t *value,
                                      const protocol_def *protocol);
bool value_is_iterable(const struct value_t *value);
bool value_is_callable(const struct value_t *value);
/* Builtin iterator method id for Op::CallMethod fallback: B_iter_items for
 * dict and B_iter_elements for other iterables; -1 when not applicable. */
int builtin_iter_method_id(const struct value_t *value);
/* Builtin zero-argument length method id for scalar and container receivers;
 * -1 when not applicable. */
int builtin_length_method_id(const struct value_t *value);
/* Look up the std.traits.Iterable-compatible iter method on a user type.
 * Returns false when the method is missing or does not return generator[T]. */
bool structtype_find_iter_method(const type_def *def,
                                 ski::intrusive_ptr<function_def> &out);
bool structtype_refresh_protocol_defaults(type_def *def, std::string &error);
bool structtype_refresh_all_protocol_defaults(std::string &error);
bool structtype_has_protocol(const type_def *def, const protocol_def *protocol);
int structtype_field_index(const struct_def *def, std::string_view name);
int structtype_variant_index(const enum_def *def, std::string_view name);
int structtype_variant_field_index(const variant_def *variant,
                                   std::string_view name);

/* Compare named types after resolving package-qualified names and aliases. */
bool structtype_named_types_equal(const char *module_a, const char *name_a,
                                  const char *module_b, const char *name_b);

/* importer is the source identity; target is the package/module name. */
void structtype_register_alias(const char *importer, const char *alias,
                               const char *target);

/* Selective import alias for a type; type_name is its exported name. */
void structtype_register_type_alias(const char *importer, const char *alias,
                                    const char *target,
                                    const char *type_name);

/* Re-export `name` from `source` under `importer`: the importer resolves the
 * name to the same definition as the source.  Returns false when the source
 * does not name a known type. */
bool structtype_register_reexport(const char *importer, const char *source,
                                  const char *name);

/* Recursive natural default value for a type constraint.  Returns NULL when
 * the type has no implicit default (tensor, functions, handles, non-nullable
 * refs, unresolved components, recursion cycles, ...).  The interpreter
 * installs a builder that can also evaluate explicit field defaults. */
using default_value_builder_fn = struct value_t *(*)(
    const struct type_constraint *type);
void set_default_value_builder(default_value_builder_fn builder);
struct value_t *default_value_for_type(const struct type_constraint *type);

struct value_t *newstructval(struct_def *def,
                             std::shared_ptr<struct_payload> payload);
struct value_t *newenumval(enum_def *def, int variant,
                           std::shared_ptr<struct_payload> payload);
struct struct_value_t *alloc_struct_value();
void recycle_struct_value(struct struct_value_t *value);
struct enum_value_t *alloc_enum_value();
void recycle_enum_value(struct enum_value_t *value);
void struct_value_pools_shutdown();
struct value_t *newmethodval(value_t *receiver,
                             ski::intrusive_ptr<function_def> method);

/* Attaches an interned type instance to a struct or enum value. */
void attach_type_instance(
    struct value_t *value,
    const std::vector<std::shared_ptr<const struct type_constraint>> &args);
void ensure_unique_struct(struct struct_value_t *value);
void ensure_unique_struct_for_field(struct struct_value_t *value,
                                    size_t field);

/* Runtime implementation of a TYPE_NAMED type constraint. */
bool named_type_matches(const char *module, const char *name,
                        const struct value_t *value);
/* Builtin conformance for type checking only: the runtime keeps its
 * kind-based operator fast paths.  `kind` uses type_constraint_kind. */
bool builtin_protocol_accepts_kind(const char *protocol_name,
                                  enum type_constraint_kind kind);
bool builtin_protocol_accepts_value(const char *protocol_name,
                                   const struct value_t *value);

#endif

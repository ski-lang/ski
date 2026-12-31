#ifndef _VALUETYPE_H_
#define _VALUETYPE_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>
#include <utility>

#include "error_info.h"
#include "intrusive_ptr.h"
#include "tensor.h"

#if (defined(__GNUC__) || defined(__clang__)) && defined(__ELF__)
#define SKI_VALUE_TLS_MODEL __attribute__((tls_model("global-dynamic")))
#else
#define SKI_VALUE_TLS_MODEL
#endif

#if defined(_MSC_VER)
#define SKI_VALUE_ALWAYS_INLINE __forceinline
#elif defined(__GNUC__) || defined(__clang__)
#define SKI_VALUE_ALWAYS_INLINE inline __attribute__((always_inline))
#else
#define SKI_VALUE_ALWAYS_INLINE inline
#endif

struct symlist;
struct scope_t;
struct symbol;
struct value_t;
struct type_constraint;
struct scope_context;

namespace ski {
namespace bc {
struct BytecodeIr;
}
}

/* Opaque cache slot owned by a function_code.  Copies start empty so moved
 * or copied codes never inherit a stale layout identity. */
struct identity_cache_slot {
    mutable std::mutex mutex;
    mutable std::shared_ptr<void> value;
    mutable std::atomic<std::uint64_t> generation{0};

    identity_cache_slot() = default;
    identity_cache_slot(const identity_cache_slot &) noexcept {}
    identity_cache_slot(identity_cache_slot &&) noexcept {}
    identity_cache_slot &operator=(const identity_cache_slot &) noexcept {
        reset();
        return *this;
    }
    identity_cache_slot &operator=(identity_cache_slot &&) noexcept {
        reset();
        return *this;
    }
    void reset() const {
        std::lock_guard<std::mutex> lock(mutex);
        value.reset();
        generation.fetch_add(1, std::memory_order_acq_rel);
    }
};

/* Cached scalar direct-call signature derived from a finalized ScalarPlan.
 * `valid=false` records a completed probe that found no usable signature. */
struct function_scalar_signature {
    bool valid = false;
    std::uint8_t return_kind = 0;
    std::vector<std::uint8_t> param_kinds;
    /* IR produced while speculatively compiling the target for its scalar
     * signature, reused by the VM/JIT/AOT body cache to avoid recompiling. */
    std::shared_ptr<const ski::bc::BytecodeIr> probe_ir;
};

struct function_code : std::enable_shared_from_this<function_code> {
    function_code();
    ~function_code();
    struct symlist *sl = nullptr;
    int nparams = 0;
    int required_params = 0;
    std::string name;
    bool is_method = false;
    /* Decorated &self wrapper: do not capture self on Return. */
    bool suppress_inout_capture = false;
    bool variadic = false;
    bool is_generator = false;
    int def_line = 0;
    int def_column = 0;
    /* Package that defined this function, used for lazy compilation. */
    std::string package;
    /* Module container that defined this function; empty for ordinary
     * packages and the entry script. */
    std::string module;
    /* Source file that defined this function, used for import alias lookup. */
    std::string source;
    /* Source/package/name of the type owning a method body.  Used only by
     * compiler-side scalar-plan analysis; copied method bodies retain it. */
    std::string method_owner_source;
    std::string method_owner_package;
    std::string method_owner_name;
    /* Optional static return type annotation; shared by function values. */
    std::shared_ptr<const struct type_constraint> ret_type;
    /* Static-only return type inferred from the body when there is no
     * annotation.  The runtime keeps using ret_type for coercion.
     * For generator functions this stores the full generator[element, send]
     * type so callers see the inferred element and send types. */
    std::shared_ptr<const struct type_constraint> inferred_ret_type;
    /* Per-return-expression static types before joining, used to apply
     * call-site expected context to open return types such as `return []`.
     * Same raw-pointer convention as inferred_param_types. */
    std::vector<const void *> inferred_return_types;
    /* Static-only parameter types inferred for unannotated parameters
     * (including implicit generic type variables).  One optional entry per
     * symlist position; null keeps the source signature.  The pointer is an
     * interned typechecker TypeNode with process lifetime. */
    std::vector<const void *> inferred_param_types;
    /* Cache the unannotated-parameter scan per registry epoch so deferred
     * lint passes do not rescan/recreate the same implicit variables. */
    bool inferred_param_cache_valid = false;
    std::uint64_t inferred_param_cache_epoch = 0;
    /* Names of this function's own generic parameters, in declaration
     * order.  Used to bind explicit type arguments at runtime. */
    std::vector<std::string> generic_params;
    /* Source-level constraints parallel to generic_params (empty string
     * when unconstrained), kept for runtime checks and diagnostics. */
    std::vector<std::string> generic_constraints;
    /* Captured binding names, resolved to symbol cells at closure creation. */
    std::vector<std::string> upvalues;
    /* Parallel to `upvalues`: the parent-frame slot to capture, or
     * UINT32_MAX when the name must be resolved through params, inherited
     * upvalues or global symbols. */
    std::vector<std::uint32_t> upvalue_slots;
    /* Static types parallel to `upvalues`; compile-time only. */
    std::vector<struct type_constraint> upvalue_types;
    /*
     * Opaque per-function execution cache owned by the VM bridge.  Kept as
     * void* so the runtime layer does not depend on interpreter/JIT types.
     */
    void *vm_cache = nullptr;
    /* Provider-manifest metadata retained for transferred native functions
     * so a function code created on a short-lived worker thread can still be
     * serialized or invoked after that thread's VM cache is torn down. */
    std::shared_ptr<const ski::bc::BytecodeIr> retained_ir;
    /* Cached layout/code_id for this finalized function code. */
    mutable identity_cache_slot identity_cache;
    /* Cached scalar direct-call signature (compiler-only).  Copies reset it
     * through identity_cache_slot so stale signatures are never inherited. */
    mutable identity_cache_slot scalar_signature_cache;
    /* Unique static-check identity used to name implicit generic variables.
     * Stable for this function code across repeated checks, but never reused
     * when an AST is freed and a new function is allocated at the same address. */
    std::uint64_t typecheck_identity = 0;
    /* Process-unique lifetime identity for runtime-side identity caches. */
    std::uint64_t lifetime_id = 0;
};

/* Package whose code is currently executing, used by `_` package-private members. */
extern constinit SKI_THREAD_LOCAL SKI_VALUE_TLS_MODEL const std::string
    *current_private_package;

struct private_package_guard {
    const std::string *previous;

    explicit private_package_guard(const std::string *package)
        : previous(current_private_package) {
        current_private_package = package;
    }
    ~private_package_guard() { current_private_package = previous; }
    private_package_guard(const private_package_guard &) = delete;
    private_package_guard &operator=(const private_package_guard &) = delete;
};

/* True when `name` may be accessed from the current package context. */
bool private_member_access_allowed(const char *name,
                                   const char *owner_package);

/*
 * Explicit upvalue storage.  While a frame is alive the cell is open and
 * points at the frame slot (or symbol cell); when the frame exits the cell is
 * closed and takes ownership of the value.  Closures only hold cells, never
 * raw frame/symbol pointers.
 */
struct upvalue_cell : ski::intrusive_ref_counted<upvalue_cell> {
    struct value_t **slot = nullptr;
    struct value_t *value = nullptr;
    const struct type_constraint *type = nullptr;
    struct scope_context *owner = nullptr;
    std::string name;
    bool is_const = false;

    /*
     * Cells are chained per thread so the cycle collector can find cells
     * that are no longer reachable from any root.  A closed cell
     * (slot == nullptr) owns its value.
     */
    uint64_t gc_epoch = 0;
    struct upvalue_cell *gc_prev = nullptr;
    struct upvalue_cell *gc_next = nullptr;

    upvalue_cell();
    ~upvalue_cell();
};

/* Head of the current thread's upvalue-cell registry (GC use only). */
struct upvalue_cell *gc_cell_registry_head();

/* Cell allocation budget accounting for the runtime safepoint. */
std::size_t value_cell_allocations();
void value_reset_cell_allocations();
std::size_t *value_cell_allocations_address();
std::size_t value_live_functions();

/*
 * Destination for a decorated &self body's final receiver.  The token owns
 * the published value: a raw pointer into a VM operand stack would dangle
 * when the stack reallocates or a frame is saved and restored.
 */
struct inout_token {
    struct value_t *value = nullptr;
    bool alive = true;
    /* True when this token belongs to the call site, so a callee Return
     * publishes it for the following StoreBack.  Wrapper tokens are
     * published by _inout.finish instead. */
    bool caller_owned = false;
    int fills = 0;

    ~inout_token();
};

/*
 * One type-parameter binding captured by a closure.  Plain C++ data: it
 * never enters the GC graph and is released together with the closure.
 */
struct type_env_capture {
    std::string name;
    std::shared_ptr<const struct type_constraint> type;
};

struct function_def : ski::intrusive_ref_counted<function_def> {
    function_def();
    ~function_def();
    function_def(const function_def &other);
    function_def(function_def &&other) noexcept = delete;
    function_def &operator=(const function_def &other) = delete;
    function_def &operator=(function_def &&other) noexcept = delete;

    std::shared_ptr<function_code> code;
    std::shared_ptr<scope_t> closure;
    std::vector<ski::intrusive_ptr<upvalue_cell>> upvalues;
    /* Type-parameter bindings visible where this closure was created.
     * Restored beneath the callee's own bindings on every call. */
    std::vector<type_env_capture> type_env;
    /* Set on forwarded bodies so Return can publish into the caller slot. */
    std::shared_ptr<inout_token> out_token;
};

enum val_type {
    T_int = 1,
    T_float,
    T_bool,
    T_string,
    T_char,
    T_byte,
    T_bytes,
    T_tensor,
    T_list,
    T_dict,
    T_func,
    T_builtin,
    T_userdata,
    T_result,
    T_error,
    T_struct,
    T_enum,
    T_deque,
    T_heap,
    T_set,
    T_method,
    T_native,
    T_null,
    T_class,
    T_return,
    T_break,
    T_continue,
    T_goto
};

struct value_t {
    enum val_type type;
};

struct control_value_t {
    enum val_type type;
    char *label;
};

struct int_value_t {
    enum val_type type;
    long long value;
    /* True for process-wide small-int singletons; freeval must not delete. */
    bool interned = false;
};

struct float_value_t {
    enum val_type type;
    double value;
};

struct bool_value_t {
    enum val_type type;
    bool value;
};

/* Lazily built positional metadata for a string value.  Byte offsets are
 * sampled every sparse_index_stride codepoints so random access only rescans
 * a bounded number of characters. */
struct string_index {
    const char *value = nullptr;
    std::size_t byte_length = 0;
    std::size_t storage_size = 0;
    std::size_t codepoint_count = 0;
    bool ascii = false;
    bool offsets_ready = false;
    std::vector<std::size_t> offsets;
};

struct string_storage : ski::intrusive_ref_counted<string_storage> {
    std::string data;
    /* Shared by every string value/slice that uses this buffer. */
    mutable std::shared_ptr<string_index> index;
    /* Cached dict/set key hash; invalidated when the buffer is mutated. */
    mutable std::uint64_t hash = 0;
    mutable bool hash_valid = false;

    string_storage() = default;
    explicit string_storage(std::string value) : data(std::move(value)) {}
    string_storage(const string_storage &other)
        : data(other.data), index(other.index), hash(other.hash),
          hash_valid(other.hash_valid) {}
    string_storage &operator=(const string_storage &) = delete;
};

/* Cached FNV-1a hash of a storage-backed string.  Shared by dict/set keys
 * and string equality fast paths. */
std::uint64_t string_storage_hash(const struct string_storage *storage);

struct string_value_t {
    enum val_type type;
    /* `value` points at `storage->data` when storage is set.  Borrowed
     * names (VM member lookups) leave storage null and point `value` at
     * caller-owned memory that outlives the temporary value.  The buffer is
     * mutable so STRING_APPEND_SELF can grow it when uniquely owned. */
    char *value = nullptr;
    ski::intrusive_ptr<string_storage> storage;
};

struct char_value_t {
    enum val_type type;
    unsigned int value; /* Unicode scalar value */
};

struct byte_value_t {
    enum val_type type;
    unsigned int value; /* 0..255 */
};

/* Reference-counted byte buffer with copy-on-write mutation.  Values that
 * share a buffer keep value semantics; `write()` detaches when the buffer is
 * aliased.  A view references external read-only bytes (e.g. a string's
 * UTF-8 buffer) without copying until mutation or explicit materialization. */
struct bytes_buffer {
    std::shared_ptr<std::string> storage;
    const char *view_data = nullptr;
    std::size_t view_size = 0;
    std::shared_ptr<void> owner;

    bytes_buffer() = default;
    explicit bytes_buffer(std::string data);
    bytes_buffer(const char *data, std::size_t size,
                 std::shared_ptr<void> owner);

    const std::string &read() const;
    std::string &write();
    std::size_t size() const;
    bool empty() const;
    const char *data() const;
    const char *c_str() const;
    const char &operator[](std::size_t index) const;
    bool is_view() const { return !storage && view_data != nullptr; }
    operator const std::string &() const { return read(); }
};

struct bytes_value_t {
    enum val_type type;
    bytes_buffer value;
    bool readonly = false;
};

/* Tensor values share one immutable storage payload.  Every write first
 * detaches into a fresh dense buffer, so aliased values never observe it. */
struct tensor_storage_ref {
    tensor_storage_ptr storage;

    tensor_storage_ref() = default;
    explicit tensor_storage_ref(tensor_storage_ptr data);
    const tensor_storage_ptr &read() const;
    tensor_storage_ptr detach(tensor_error *error) const;
};

struct tensor_value_t {
    enum val_type type;
    tensor_storage_ref value;
    bool readonly = false;
};

/* Vector-like storage with inline capacity and a monotonic structural
 * version used by generated index caches.  Small list/dict literals keep
 * their items inline (no heap buffer); element updates through operator[] do
 * not change structure, while reallocation/insertion/removal and iterator-based
 * reordering bump the version. */
template <typename T, std::size_t InlineCapacity = 4>
class versioned_item_list {
    static_assert(InlineCapacity > 0, "inline capacity required");
    static_assert(std::is_trivially_copy_constructible<T>::value &&
                      std::is_trivially_destructible<T>::value,
                  "versioned_item_list expects simple copyable items");

public:
    using value_type = T;
    using size_type = std::size_t;
    using iterator = T *;
    using const_iterator = const T *;
    using reverse_iterator = std::reverse_iterator<iterator>;
    using const_reverse_iterator = std::reverse_iterator<const_iterator>;

    /* Read-only iteration runs on shared payloads from several threads, so
     * the version counter must not be a plain integer. */
    std::atomic<std::uint64_t> version{0};

    versioned_item_list() noexcept
        : data_(inline_ptr()), size_(0), capacity_(InlineCapacity) {}
    versioned_item_list(const versioned_item_list &other)
        : version(other.version.load(std::memory_order_relaxed)),
          data_(inline_ptr()), size_(0), capacity_(InlineCapacity) {
        copy_from(other);
    }
    versioned_item_list(versioned_item_list &&other) noexcept
        : version(other.version.load(std::memory_order_relaxed)),
          data_(inline_ptr()), size_(0), capacity_(InlineCapacity) {
        move_from(other);
    }
    ~versioned_item_list() {
        if (data_ != inline_ptr())
            ::operator delete(data_);
    }
    versioned_item_list &operator=(const versioned_item_list &other) {
        if (this != &other) {
            destroy();
            version.store(other.version.load(std::memory_order_relaxed),
                          std::memory_order_relaxed);
            copy_from(other);
        }
        return *this;
    }
    versioned_item_list &operator=(versioned_item_list &&other) noexcept {
        if (this != &other) {
            destroy();
            version.store(other.version.load(std::memory_order_relaxed),
                          std::memory_order_relaxed);
            move_from(other);
        }
        return *this;
    }
    versioned_item_list &operator=(const std::vector<T> &other) {
        assign(other.begin(), other.end());
        return *this;
    }
    versioned_item_list &operator=(std::vector<T> &&other) {
        assign(other.begin(), other.end());
        return *this;
    }

    size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }
    size_t capacity() const noexcept { return capacity_; }
    void touch() noexcept {
        version.fetch_add(1, std::memory_order_relaxed);
    }

    T *data() noexcept { return data_; }
    const T *data() const noexcept { return data_; }
    T &operator[](size_t index) noexcept { return data_[index]; }
    const T &operator[](size_t index) const noexcept { return data_[index]; }
    T &at(size_t index) {
        if (index >= size_)
            throw std::out_of_range("versioned_item_list index");
        return data_[index];
    }
    const T &at(size_t index) const {
        if (index >= size_)
            throw std::out_of_range("versioned_item_list index");
        return data_[index];
    }
    T &front() noexcept { return data_[0]; }
    const T &front() const noexcept { return data_[0]; }
    T &back() noexcept { return data_[size_ - 1]; }
    const T &back() const noexcept { return data_[size_ - 1]; }

    /* Iteration is read-only with respect to container structure and must
     * not bump the version; structural mutators and iterator-reordering
     * algorithms call touch() explicitly. */
    iterator begin() noexcept { return data_; }
    iterator end() noexcept { return data_ + size_; }
    const_iterator begin() const noexcept { return data_; }
    const_iterator end() const noexcept { return data_ + size_; }
    const_iterator cbegin() const noexcept { return data_; }
    const_iterator cend() const noexcept { return data_ + size_; }
    reverse_iterator rbegin() noexcept {
        return reverse_iterator(data_ + size_);
    }
    reverse_iterator rend() noexcept { return reverse_iterator(data_); }
    const_reverse_iterator rbegin() const noexcept {
        return const_reverse_iterator(data_ + size_);
    }
    const_reverse_iterator rend() const noexcept {
        return const_reverse_iterator(data_);
    }

    void reserve(size_t count) {
        if (count > capacity_) {
            grow(count);
            touch();
        }
    }
    void shrink_to_fit() {
        bool changed = false;
        if (data_ != inline_ptr() && size_ <= InlineCapacity) {
            T *next = inline_ptr();
            for (size_t i = 0; i < size_; ++i)
                new (next + i) T(std::move(data_[i]));
            ::operator delete(data_);
            data_ = next;
            capacity_ = InlineCapacity;
            changed = true;
        } else if (data_ != inline_ptr() && size_ < capacity_) {
            const size_t next_capacity =
                size_ > InlineCapacity ? size_ : InlineCapacity;
            T *next = static_cast<T *>(
                ::operator new(sizeof(T) * next_capacity));
            for (size_t i = 0; i < size_; ++i)
                new (next + i) T(std::move(data_[i]));
            ::operator delete(data_);
            data_ = next;
            capacity_ = next_capacity;
            changed = true;
        }
        if (changed)
            touch();
    }
    /* Batch-build helper: appends without bumping the structural version.
     * Callers must publish the payload only after one explicit touch(). */
    void push_back_unversioned(const T &value) {
        ensure_extra(1);
        new (data_ + size_) T(value);
        ++size_;
    }
    void push_back_unversioned(T &&value) {
        ensure_extra(1);
        new (data_ + size_) T(std::move(value));
        ++size_;
    }
    template <typename... Args>
    T &emplace_back_unversioned(Args &&...args) {
        ensure_extra(1);
        new (data_ + size_) T(std::forward<Args>(args)...);
        ++size_;
        return data_[size_ - 1];
    }
    void push_back(const T &value) {
        ensure_extra(1);
        new (data_ + size_) T(value);
        ++size_;
        touch();
    }
    void push_back(T &&value) {
        ensure_extra(1);
        new (data_ + size_) T(std::move(value));
        ++size_;
        touch();
    }
    template <typename... Args>
    T &emplace_back(Args &&...args) {
        ensure_extra(1);
        new (data_ + size_) T(std::forward<Args>(args)...);
        ++size_;
        touch();
        return data_[size_ - 1];
    }
    void pop_back() {
        if (size_ == 0)
            return;
        --size_;
        touch();
    }
    void clear() {
        if (size_ == 0)
            return;
        size_ = 0;
        touch();
    }
    void resize(size_t count) {
        if (count == size_)
            return;
        if (count > capacity_)
            grow(count);
        if (count > size_) {
            for (size_t i = size_; i < count; ++i)
                new (data_ + i) T();
        }
        size_ = count;
        touch();
    }
    void resize(size_t count, const T &value) {
        if (count == size_)
            return;
        if (count > capacity_)
            grow(count);
        if (count > size_) {
            for (size_t i = size_; i < count; ++i)
                new (data_ + i) T(value);
        }
        size_ = count;
        touch();
    }
    void assign(size_t count, const T &value) {
        size_ = 0;
        if (count > capacity_)
            grow(count);
        for (size_t i = 0; i < count; ++i)
            new (data_ + i) T(value);
        size_ = count;
        touch();
    }
    template <typename It>
    void assign(It first, It last) {
        size_ = 0;
        for (; first != last; ++first)
            append_raw(*first);
        touch();
    }
    iterator erase(const_iterator at) {
        const size_t index = static_cast<size_t>(at - data_);
        if (index < size_) {
            for (size_t i = index; i + 1 < size_; ++i)
                data_[i] = std::move(data_[i + 1]);
            --size_;
        }
        touch();
        return data_ + index;
    }
    iterator erase(const_iterator first, const_iterator last) {
        const size_t begin = static_cast<size_t>(first - data_);
        const size_t end = static_cast<size_t>(last - data_);
        if (end > begin && begin < size_) {
            const size_t stop = end < size_ ? end : size_;
            const size_t count = stop - begin;
            for (size_t i = stop; i < size_; ++i)
                data_[begin + (i - stop)] = std::move(data_[i]);
            size_ -= count;
        }
        touch();
        return data_ + begin;
    }
    iterator insert(const_iterator at, const T &value) {
        const size_t index = static_cast<size_t>(at - data_);
        ensure_extra(1);
        if (index < size_) {
            new (data_ + size_) T(std::move(data_[size_ - 1]));
            for (size_t i = size_ - 1; i > index; --i)
                data_[i] = std::move(data_[i - 1]);
            data_[index] = value;
        } else {
            new (data_ + index) T(value);
        }
        ++size_;
        touch();
        return data_ + index;
    }
    iterator insert(const_iterator at, T &&value) {
        const size_t index = static_cast<size_t>(at - data_);
        ensure_extra(1);
        if (index < size_) {
            new (data_ + size_) T(std::move(data_[size_ - 1]));
            for (size_t i = size_ - 1; i > index; --i)
                data_[i] = std::move(data_[i - 1]);
            data_[index] = std::move(value);
        } else {
            new (data_ + index) T(std::move(value));
        }
        ++size_;
        touch();
        return data_ + index;
    }
    template <typename It>
    iterator insert(const_iterator at, It first, It last) {
        const size_t index = static_cast<size_t>(at - data_);
        if (first == last)
            return data_ + index;
        std::vector<T> combined;
        const size_t count =
            static_cast<size_t>(std::distance(first, last));
        combined.reserve(size_ + count);
        for (size_t i = 0; i < index; ++i)
            combined.push_back(data_[i]);
        for (; first != last; ++first)
            combined.push_back(*first);
        for (size_t i = index; i < size_; ++i)
            combined.push_back(data_[i]);
        assign(combined.begin(), combined.end());
        return data_ + index;
    }
    void swap(versioned_item_list &other) {
        if (this == &other)
            return;
        versioned_item_list tmp(std::move(*this));
        *this = std::move(other);
        other = std::move(tmp);
        touch();
        other.touch();
    }
    bool operator==(const versioned_item_list &other) const {
        if (size_ != other.size_)
            return false;
        for (size_t i = 0; i < size_; ++i) {
            if (!(data_[i] == other.data_[i]))
                return false;
        }
        return true;
    }
    bool operator!=(const versioned_item_list &other) const {
        return !(*this == other);
    }

private:
    T *inline_ptr() noexcept {
        return reinterpret_cast<T *>(inline_storage_);
    }
    const T *inline_ptr() const noexcept {
        return reinterpret_cast<const T *>(inline_storage_);
    }
    void destroy() noexcept {
        if (data_ != inline_ptr())
            ::operator delete(data_);
        data_ = inline_ptr();
        size_ = 0;
        capacity_ = InlineCapacity;
    }
    void copy_from(const versioned_item_list &other) {
        if (other.size_ > InlineCapacity) {
            data_ = static_cast<T *>(
                ::operator new(sizeof(T) * other.size_));
            capacity_ = other.size_;
        }
        for (size_t i = 0; i < other.size_; ++i)
            new (data_ + i) T(other.data_[i]);
        size_ = other.size_;
    }
    void move_from(versioned_item_list &other) noexcept {
        if (other.data_ == other.inline_ptr()) {
            data_ = inline_ptr();
            capacity_ = InlineCapacity;
            for (size_t i = 0; i < other.size_; ++i)
                new (data_ + i) T(std::move(other.data_[i]));
            size_ = other.size_;
        } else {
            data_ = other.data_;
            size_ = other.size_;
            capacity_ = other.capacity_;
        }
        other.data_ = other.inline_ptr();
        other.size_ = 0;
        other.capacity_ = InlineCapacity;
    }
    void grow(size_t requested) {
        size_t next_capacity = capacity_ ? capacity_ * 2 : InlineCapacity;
        if (next_capacity < InlineCapacity)
            next_capacity = InlineCapacity;
        if (next_capacity < requested)
            next_capacity = requested;
        T *next = static_cast<T *>(
            ::operator new(sizeof(T) * next_capacity));
        for (size_t i = 0; i < size_; ++i)
            new (next + i) T(std::move_if_noexcept(data_[i]));
        if (data_ != inline_ptr())
            ::operator delete(data_);
        data_ = next;
        capacity_ = next_capacity;
    }
    void ensure_extra(size_t extra) {
        if (size_ + extra > capacity_)
            grow(size_ + extra);
    }
    void append_raw(const T &value) {
        ensure_extra(1);
        new (data_ + size_) T(value);
        ++size_;
    }

    alignas(T) unsigned char inline_storage_[sizeof(T) * InlineCapacity];
    T *data_ = nullptr;
    size_t size_ = 0;
    size_t capacity_ = InlineCapacity;
};

using dict_item_list =
    versioned_item_list<std::pair<value_t *, value_t *>, 4>;
using list_item_list = versioned_item_list<value_t *, 4>;

std::uint64_t next_value_payload_id();

struct list_payload : ski::intrusive_ref_counted<list_payload> {
    std::uint64_t id = next_value_payload_id();
    list_item_list items;
    /* Tuple/pair literals and pair-producing builtins create immutable
     * payloads.  Ordinary list literals remain mutable. */
    bool frozen = false;
    /* Cached structural hash for frozen list payloads used as dict/set
     * keys.  Frozen payloads never change, so the cache stays valid. */
    mutable std::uint64_t hash = 0;
    mutable bool hash_valid = false;
    ~list_payload();
};

struct dict_payload : ski::intrusive_ref_counted<dict_payload> {
    std::uint64_t id = next_value_payload_id();
    dict_item_list items;
    /* True for std/package namespaces, which keep dot access for exports. */
    bool is_namespace = false;
    /* Logical package name for a namespace value (for example "app.aa.bb").
     * Empty for ordinary dicts.  Qualified type lookup uses this to map a
     * visible package path such as aa.bb to the registered package name. */
    std::string logical_package;
    /* Lazily built index for large dictionaries.  Indices refer to `items`;
     * any size change invalidates it. */
    mutable std::unordered_map<std::uint64_t, std::vector<std::size_t>> index;
    mutable bool index_valid = false;
    mutable std::size_t index_size = 0;
    /* Root std namespace lazily materializes script-only modules on first
     * member access. */
    std::function<value_t *(const std::string &)> lazy_member;
    bool lazy_member_active = false;
    ~dict_payload();
};

struct list_value_t {
    enum val_type type;
    ski::intrusive_ptr<list_payload> payload;
    /* Mirror of payload.get() for generated-code index cache validation. */
    list_payload *payload_raw = nullptr;
    /* Non-owning read-only view marker used by `const` bindings and refs.
     * Copies stored in mutable locations clear this bit and rely on payload
     * copy-on-write for separation. */
    bool readonly = false;
};

/*
 * Persistent deque: two singly-linked stacks sharing their tails with older
 * versions, so push/pop are O(1) amortized while the value keeps value
 * semantics.  `front` is in queue order (head is the front element); `back`
 * is stored reversed (head is the back element).
 */
struct deque_node {
    value_t *value = nullptr;
    std::shared_ptr<deque_node> next;
    ~deque_node();
};

struct deque_payload {
    std::shared_ptr<deque_node> front;
    std::shared_ptr<deque_node> front_tail;
    std::shared_ptr<deque_node> back;
    std::shared_ptr<deque_node> back_tail;
    std::size_t front_size = 0;
    std::size_t back_size = 0;
    ~deque_payload();
};

struct deque_value_t {
    enum val_type type;
    std::shared_ptr<deque_payload> payload;
};

/*
 * Persistent leftist heap: immutable nodes shared between versions, so push
 * and pop create O(log n) new nodes while the value keeps value semantics.
 */
struct heap_node {
    value_t *value = nullptr;
    std::shared_ptr<heap_node> left;
    std::shared_ptr<heap_node> right;
    int rank = 1;
    ~heap_node();
};

struct heap_payload {
    std::shared_ptr<heap_node> root;
    value_t *less = nullptr;
    std::size_t size = 0;
    ~heap_payload();
};

struct heap_value_t {
    enum val_type type;
    std::shared_ptr<heap_payload> payload;
};

/*
 * Persistent set: a randomized treap ordered by key hash (with a bucket per
 * hash for collisions) plus a persistent insertion log, so add/remove are
 * O(log n) and the value keeps value semantics.
 */
struct set_bucket {
    std::vector<value_t *> keys;
    ~set_bucket();
};

struct set_node {
    std::uint64_t hash = 0;
    std::uint64_t priority = 0;
    std::shared_ptr<set_bucket> bucket;
    std::shared_ptr<set_node> left;
    std::shared_ptr<set_node> right;
};

struct set_payload {
    std::shared_ptr<set_node> root;
    std::shared_ptr<deque_payload> order;
    std::size_t size = 0;
    ~set_payload();
};

struct set_value_t {
    enum val_type type;
    std::shared_ptr<set_payload> payload;
};

struct dict_value_t {
    enum val_type type;
    ski::intrusive_ptr<dict_payload> payload;
    /* Mirror of payload.get() for generated-code index cache validation. */
    dict_payload *payload_raw = nullptr;
    bool readonly = false;
};

struct func_value_t {
    enum val_type type;
    ski::intrusive_ptr<function_def> def;
    /* Type arguments bound to a generic function value, e.g. `f[int]`.
     * Empty when erased. */
    std::vector<std::shared_ptr<const struct type_constraint>> type_args;
    /* Free-list link used only while the object is pooled. */
    struct func_value_t *next = nullptr;
};

struct builtin_value_t {
    enum val_type type;
    int functype;
    /* Owned receiver for a bound builtin method (`xs.append`), else null. */
    struct value_t *receiver = nullptr;
};

/* Native callable value: static bindings and manifest-bound FFI functions.
 * `children` keeps script values reachable for the cycle collector. */
struct native_function_value {
    enum val_type type;
    std::function<struct value_t *(
        const std::vector<struct value_t *> &args)>
        call;
    std::shared_ptr<void> owner;
    std::vector<struct value_t *> children;

    ~native_function_value();
};

/* Capability markers for opaque network handles.  Presence of one of these
 * tables on a native_type declares that instances implement the matching
 * static capability type; the tables carry no methods of their own. */
struct socket_ops {};
struct listener_ops {};

using io_ready_fn = bool (*)(void *data, bool &readable, bool &writable,
                             bool &closed, std::string &error);

struct stream_ops {
    bool (*read)(void *data, std::size_t max_bytes, long long timeout_ms,
                 std::string &out, bool &eof, std::string &error);
    bool (*write)(void *data, const std::string &bytes, long long timeout_ms,
                  std::size_t &written, std::string &error);
    bool (*flush)(void *data, std::string &error);
    bool (*close)(void *data, bool &was_open, std::string &error);
    bool (*eof)(void *data, bool &eof, std::string &error);
    bool (*seekable)(void *data);
    bool (*seek)(void *data, long long offset, int whence,
                 long long &position, std::string &error);
    bool (*tell)(void *data, long long &position, std::string &error);
    struct value_t *(*read_async)(void *data,
                                  const std::shared_ptr<void> &owner,
                                  std::size_t max_bytes, long long timeout_ms,
                                  std::string &error);
    struct value_t *(*write_async)(void *data,
                                   const std::shared_ptr<void> &owner,
                                   const std::string &bytes,
                                   long long timeout_ms,
                                   std::string &error);
    io_ready_fn ready = nullptr;
};

struct native_type {
    const char *name;
    /* Return a human-readable representation of one instance. */
    std::string (*describe)(const void *data);
    const struct stream_ops *stream = nullptr;
    /* Optional named field access for dot syntax (`p.x`, `p.x = v`).
     * Implementations report their own errors. */
    struct value_t *(*get_field)(void *data, const char *name) = nullptr;
    bool (*set_field)(void *data, const char *name,
                      struct value_t *value) = nullptr;
    /* Visit script values owned by the userdata payload so the cycle
     * collector can see them (e.g. a callback holding a script function).
     * See the GC integration checklist in docs/architecture.md. */
    void (*for_each_child)(
        const void *data,
        const std::function<void(const struct value_t *)> &fn) = nullptr;
    /* Field lookup that also receives the userdata being indexed.  Natives
     * whose methods capture the owner state use this to root that exact
     * userdata; `self` is a borrowed pointer valid for the call only. */
    struct value_t *(*get_field_with_self)(
        struct value_t *self, void *data, const char *name) = nullptr;
    const struct socket_ops *socket_ops = nullptr;
    const struct listener_ops *listener_ops = nullptr;
    /* Opaque capability markers for static types.  These are identity tags:
     * only their non-null presence matters, just like the network ops tables.
     * Keep them at the end so existing aggregate initializers stay valid. */
    const void *endpoint_ops = nullptr;
    const void *job_ops = nullptr;
    const void *process_ops = nullptr;
    /* Marker for the Lockable prelude protocol. */
    const void *lockable_ops = nullptr;
    /* Optional zero-timeout readiness probe (streams / process_io). */
    io_ready_fn ready = nullptr;
};

extern const char kEndpointCapability;
extern const char kJobCapability;
extern const char kProcessCapability;

struct userdata_value_t {
    enum val_type type;
    const struct native_type *meta;
    std::shared_ptr<void> data;
    /* Read-only ref/weak view; propagates across value copies. */
    bool readonly = false;
};

struct error_value_t {
    enum val_type type;
    std::string kind;
    std::string message;
    /* Source location and call stack captured when the error is raised.
     * Errors constructed by user code (for example std.error.new) leave
     * these empty.  `trace` is ordered from the innermost frame to the
     * outermost one. */
    std::string source;
    int line = 0;
    int column = 0;
    std::vector<error_frame> trace;
};

struct result_value_t {
    enum val_type type;
    bool ok;
    struct value_t *value;
    struct value_t *error;
};

struct value_t *newreturn();
struct value_t *newbreak(const char *label = NULL);
struct value_t *newcontinue(const char *label = NULL);
struct value_t *newgotoval(const char *label);
constexpr long long kSmallIntMin = -512;
constexpr long long kSmallIntMax = 4096;
constexpr size_t kMaxFreeInts = 4096;
extern constinit SKI_THREAD_LOCAL SKI_VALUE_TLS_MODEL int_value_t *free_int_head;
extern constinit SKI_THREAD_LOCAL SKI_VALUE_TLS_MODEL size_t free_int_count;
extern int_value_t *const g_small_int_values;
/* Value-runtime measurement switch (SKI_VALUE_STATS).  When false the
 * instrumentation branches are predicted not-taken. */
extern bool ski_value_stats_enabled;
void ski_value_stats_note_int_hit();
void ski_value_stats_note_shared_make(int type,
                                      unsigned long long count = 1);
void ski_value_stats_note_cow_detach(int type);
void ski_value_stats_note_scope_construct();
void ski_value_stats_note_scope_destroy();
void ski_value_stats_note_scope_weak_lock();
value_t *ski_small_int_value(long long i);
struct value_t *newintval(long long i);
SKI_VALUE_ALWAYS_INLINE struct value_t *newintval_fast(long long i) {
    if (i >= kSmallIntMin && i <= kSmallIntMax) {
        if (g_small_int_values)
            return (struct value_t *)&g_small_int_values[i - kSmallIntMin];
        return ski_small_int_value(i);
    }
    if (free_int_head) {
        struct int_value_t *v = free_int_head;
        free_int_head = reinterpret_cast<int_value_t *>(v->value);
        --free_int_count;
        if (ski_value_stats_enabled)
            ski_value_stats_note_int_hit();
        /* Free-list entries are recycled int wrappers; type/interned bits
         * stay T_int/false across release. */
        v->value = i;
        return (struct value_t *)v;
    }
    return newintval(i);
}
struct value_t *newfloatval(double f);
struct value_t *newboolval(bool b);
struct value_t *newstrval(const char *s);
struct value_t *newstrval(const char *s, size_t len);
struct value_t *newcharval(unsigned int codepoint);
struct value_t *newbyteval(unsigned int value);
struct value_t *newbytesval(std::string data);
struct value_t *newbytesview(const char *data, std::size_t size,
                             std::shared_ptr<void> owner);
struct value_t *newtensorval(tensor_storage_ptr data);
struct value_t *newbuiltinval(int functype);
/* Builtin method bound to an owned receiver. */
struct value_t *newboundbuiltinval(int functype, struct value_t *receiver);
struct value_t *newnativeval(
    std::function<struct value_t *(
        const std::vector<struct value_t *> &args)> call,
    std::shared_ptr<void> owner = nullptr);
/* Register a script value that a native callable keeps reachable in C++
 * state, so the cycle collector can see it even if the owning value is
 * dropped while the native callable is still alive. */
void native_add_child(struct value_t *native, struct value_t *child);
struct value_t *newerrorval(const std::string &kind,
                            const std::string &message);
/* Attach a source location and call stack to an error value.  Errors that
 * already carry a location (for example one re-raised with `pass`) keep it. */
void error_set_trace(struct value_t *value, const std::string &source,
                     int line, int column,
                     const std::vector<error_frame> &trace);
bool error_has_trace(const struct value_t *value);
struct value_t *newresultok(struct value_t *value);
struct value_t *newresulterr(struct value_t *error);
struct value_t *newresulterr_message(const std::string &kind,
                                     const std::string &message);
/* Convert any value into an error value, taking ownership of `value`. */
struct value_t *normalize_error(struct value_t *value,
                                const char *default_kind);
const char *error_kind_of(const struct value_t *value);
std::string error_message_of(const struct value_t *value);
struct value_t *newuserdataval(const struct native_type *meta,
                               std::shared_ptr<void> data);
struct value_t *newnull();
struct value_t *newfuncval(
    std::shared_ptr<function_code> code,
    std::shared_ptr<struct scope_t> closure,
    std::vector<ski::intrusive_ptr<struct upvalue_cell>> upvalues = {},
    std::vector<std::shared_ptr<const struct type_constraint>> type_args = {});
void free_function_code(struct function_code *code);
struct value_t *dupval(struct value_t *v);

/* Read-only views used by deep `const` bindings.  The flag lives on the
 * wrapper rather than the shared payload: storing a value-type copy into a
 * mutable location clears it (COW separates on write), while ref/weak views
 * keep it across copies. */
bool value_is_readonly(const struct value_t *v);
void value_set_readonly(struct value_t *v, bool readonly);
void value_mark_readonly(struct value_t *v);
void value_thaw_for_store(struct value_t *v);
void value_propagate_readonly(const struct value_t *parent,
                              struct value_t *result);

SKI_VALUE_ALWAYS_INLINE bool value_may_be_readonly(const struct value_t *v) {
    if (!v)
        return false;
    switch (v->type) {
        case T_list:
        case T_dict:
        case T_struct:
        case T_bytes:
        case T_tensor:
        case T_userdata:
            return true;
        default:
            return false;
    }
}

SKI_VALUE_ALWAYS_INLINE void value_thaw_for_store_fast(struct value_t *v) {
    if (!value_may_be_readonly(v))
        return;
    value_thaw_for_store(v);
}

SKI_VALUE_ALWAYS_INLINE void value_propagate_readonly_fast(
    const struct value_t *parent, struct value_t *result) {
    if (!value_may_be_readonly(result))
        return;
    value_propagate_readonly(parent, result);
}

/* Release thread-local value free lists before a worker runtime exits. */
void value_runtime_thread_shutdown();
struct list_value_t *newlistval();
struct list_value_t *newtupleval();
struct dict_value_t *newdictval();
struct deque_value_t *newdequeval();
/* Takes ownership of `less`. */
struct heap_value_t *newheapval(struct value_t *less);
struct set_value_t *newsetval();

/* Borrowed pointers in queue order; no dupval. */
void deque_items_in_order(const struct deque_payload *payload,
                          std::vector<value_t *> &out);
/* Persistent push; dupvals `value` and returns a new payload. */
std::shared_ptr<deque_payload> deque_push_back_payload(
    const std::shared_ptr<deque_payload> &source, struct value_t *value);
/* Borrowed pointers in level order; no dupval. */
void heap_items_level_order(const struct heap_payload *payload,
                            std::vector<value_t *> &out);
/* Set membership and persistent updates. */
bool set_contains(const struct set_payload *payload, const struct value_t *key);
std::shared_ptr<set_node> set_insert(const std::shared_ptr<set_node> &root,
                                     const struct value_t *key, bool &added);
std::shared_ptr<set_node> set_erase(const std::shared_ptr<set_node> &root,
                                    const struct value_t *key, bool &removed);
/* Borrowed keys in insertion order (latest occurrence wins); no dupval. */
void set_values_in_order(const struct set_payload *payload,
                         std::vector<value_t *> &out);

/* Free a value and everything it owns. NULL is safe. */
void freeval(struct value_t *v);

/* Inline non-interned integer release shared by JIT/VM hot helpers. */
SKI_VALUE_ALWAYS_INLINE void freeintval_fast(int_value_t *integer) {
    if (free_int_count < kMaxFreeInts) {
        integer->value = reinterpret_cast<long long>(free_int_head);
        free_int_head = integer;
        ++free_int_count;
        return;
    }
    freeval((value_t *)integer);
}

/* Inline fast paths for AOT/VM helper boundaries.  Float/string/container
 * values and statistics builds still take the full runtime paths. */
SKI_VALUE_ALWAYS_INLINE struct value_t *dup_value_fast(struct value_t *v) {
    if (!v)
        return nullptr;
    if (!ski_value_stats_enabled) {
        switch (v->type) {
            case T_int:
                return newintval_fast(
                    ((const struct int_value_t *)v)->value);
            case T_bool:
            case T_byte:
            case T_null:
                return v;
            case T_char:
                if (((const struct char_value_t *)v)->value < 256)
                    return v;
                break;
            default:
                break;
        }
    }
    return dupval(v);
}

SKI_VALUE_ALWAYS_INLINE void release_value_fast(struct value_t *v) {
    if (!v)
        return;
    if (!ski_value_stats_enabled) {
        switch (v->type) {
            case T_int: {
                struct int_value_t *integer =
                    (struct int_value_t *)v;
                if (integer->interned)
                    return;
                freeintval_fast(integer);
                return;
            }
            case T_bool:
            case T_byte:
            case T_null:
                return;
            case T_char:
                if (((const struct char_value_t *)v)->value < 256)
                    return;
                break;
            default:
                break;
        }
    }
    freeval(v);
}

/* Print a value in a human-readable form (no trailing newline). */
void printvalue(struct value_t *v);

/* Convert a value to its human-readable string form. */
std::string value_to_string(const struct value_t *v);

const char *typename_of(const struct value_t *v);

#endif

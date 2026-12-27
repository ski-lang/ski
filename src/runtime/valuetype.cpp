#include "valuetype.h"
#include "dict.h"
#include "refvalue.h"
#include "value_ops.h"
#include "stdio_stream.h"
#include "structtype.h"
#include "unicode.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <utility>

namespace {
#if (defined(__GNUC__) || defined(__clang__)) && defined(__ELF__)
#define SKI_VT_TLS_MODEL __attribute__((tls_model("global-dynamic")))
#else
#define SKI_VT_TLS_MODEL
#endif

std::atomic<std::uint32_t> next_value_payload_thread_id{1};
SKI_THREAD_LOCAL SKI_VT_TLS_MODEL std::uint32_t value_payload_thread_id =
    next_value_payload_thread_id.fetch_add(1, std::memory_order_relaxed);
SKI_THREAD_LOCAL SKI_VT_TLS_MODEL std::uint32_t value_payload_sequence = 0;
} // namespace

constinit SKI_THREAD_LOCAL SKI_VT_TLS_MODEL int_value_t *free_int_head = nullptr;
constinit SKI_THREAD_LOCAL SKI_VT_TLS_MODEL size_t free_int_count = 0;

std::uint64_t next_value_payload_id() {
    return (static_cast<std::uint64_t>(value_payload_thread_id) << 32) |
           ++value_payload_sequence;
}

const char kEndpointCapability = 0;
const char kJobCapability = 0;
const char kProcessCapability = 0;

namespace {
SKI_THREAD_LOCAL int render_depth = 0;
struct render_depth_guard {
    render_depth_guard() { ++render_depth; }
    ~render_depth_guard() { --render_depth; }
};

constinit SKI_THREAD_LOCAL SKI_VT_TLS_MODEL int free_depth = 0;
struct free_depth_guard {
    free_depth_guard() { ++free_depth; }
    ~free_depth_guard() { --free_depth; }
};

constinit SKI_THREAD_LOCAL SKI_VT_TLS_MODEL struct upvalue_cell *gc_cell_head = nullptr;
constinit SKI_THREAD_LOCAL SKI_VT_TLS_MODEL std::size_t gc_cell_allocations_since_collect = 0;
constinit SKI_THREAD_LOCAL SKI_VT_TLS_MODEL std::size_t live_function_values = 0;

/*
 * Opt-in value-runtime instrumentation (SKI_VALUE_STATS=1).  Counters are
 * thread-local and printed on thread shutdown so the hot paths only pay a
 * predictable branch when disabled.  Counts distinguish dup/free by type,
 * wrapper pool hits/misses/recycles/drops, and payload ref-count
 * make/copy/release operations (shared_* field names) plus COW detaches.
 */
constexpr int kValueStatsTypeCount = 32;
constexpr int kPoolString = 0;
constexpr int kPoolList = 1;
constexpr int kPoolDict = 2;
constexpr int kPoolFunc = 3;
constexpr int kPoolInt = 4;
constexpr int kPoolCount = 5;

struct ValuePoolCounters {
    unsigned long long hits = 0;
    unsigned long long misses = 0;
    unsigned long long recycles = 0;
    unsigned long long drops = 0;
};

struct ValueRuntimeStatsTLS {
    unsigned long long dup_total = 0;
    unsigned long long free_total = 0;
    unsigned long long dup[kValueStatsTypeCount] = {};
    unsigned long long fr[kValueStatsTypeCount] = {};
    unsigned long long shared_make_total = 0;
    unsigned long long shared_copy_total = 0;
    unsigned long long shared_release_total = 0;
    unsigned long long shared_make[kValueStatsTypeCount] = {};
    unsigned long long shared_copy[kValueStatsTypeCount] = {};
    unsigned long long shared_release[kValueStatsTypeCount] = {};
    unsigned long long cow_detach_total = 0;
    unsigned long long cow_detach[kValueStatsTypeCount] = {};
    unsigned long long fn_def_make = 0;
    unsigned long long fn_def_copy = 0;
    unsigned long long fn_def_destroy = 0;
    unsigned long long fn_def_ref_copy = 0;
    unsigned long long fn_def_ref_release = 0;
    unsigned long long fn_code_make = 0;
    unsigned long long fn_code_destroy = 0;
    unsigned long long scope_make = 0;
    unsigned long long scope_destroy = 0;
    unsigned long long scope_weak_lock = 0;
    unsigned long long cell_make = 0;
    unsigned long long cell_destroy = 0;
    ValuePoolCounters pools[kPoolCount];
    bool reported = false;
};

SKI_THREAD_LOCAL SKI_VT_TLS_MODEL ValueRuntimeStatsTLS value_stats_tls;

bool value_stats_env_enabled() {
    const char *raw = std::getenv("SKI_VALUE_STATS");
    if (!raw || !*raw)
        return false;
    return !(std::strcmp(raw, "0") == 0 || std::strcmp(raw, "false") == 0 ||
             std::strcmp(raw, "off") == 0 || std::strcmp(raw, "no") == 0);
}

int value_stats_type_index(int type) {
    return type > 0 && type < kValueStatsTypeCount ? type : 0;
}

const char *value_stats_type_name(int type) {
    switch (type) {
        case T_int: return "int";
        case T_float: return "float";
        case T_bool: return "bool";
        case T_string: return "string";
        case T_char: return "char";
        case T_byte: return "byte";
        case T_bytes: return "bytes";
        case T_tensor: return "tensor";
        case T_list: return "list";
        case T_dict: return "dict";
        case T_func: return "func";
        case T_builtin: return "builtin";
        case T_userdata: return "userdata";
        case T_result: return "result";
        case T_error: return "error";
        case T_struct: return "struct";
        case T_enum: return "enum";
        case T_deque: return "deque";
        case T_heap: return "heap";
        case T_set: return "set";
        case T_method: return "method";
        case T_native: return "native";
        case T_null: return "null";
        case T_class: return "class";
        case T_return: return "return";
        case T_break: return "break";
        case T_continue: return "continue";
        case T_goto: return "goto";
        default: return "other";
    }
}

void value_stats_note_dup(int type) {
    ValueRuntimeStatsTLS &s = value_stats_tls;
    ++s.dup_total;
    ++s.dup[value_stats_type_index(type)];
}

void value_stats_note_free(int type) {
    ValueRuntimeStatsTLS &s = value_stats_tls;
    ++s.free_total;
    ++s.fr[value_stats_type_index(type)];
}

void value_stats_note_shared_make(int type, unsigned long long count = 1) {
    if (!count)
        return;
    ValueRuntimeStatsTLS &s = value_stats_tls;
    const int index = value_stats_type_index(type);
    s.shared_make_total += count;
    s.shared_make[index] += count;
}

void value_stats_note_shared_copy(int type, unsigned long long count = 1) {
    if (!count)
        return;
    ValueRuntimeStatsTLS &s = value_stats_tls;
    const int index = value_stats_type_index(type);
    s.shared_copy_total += count;
    s.shared_copy[index] += count;
}

void value_stats_note_shared_release(int type,
                                     unsigned long long count = 1) {
    if (!count)
        return;
    ValueRuntimeStatsTLS &s = value_stats_tls;
    const int index = value_stats_type_index(type);
    s.shared_release_total += count;
    s.shared_release[index] += count;
}

void value_stats_note_cow_detach(int type) {
    ValueRuntimeStatsTLS &s = value_stats_tls;
    const int index = value_stats_type_index(type);
    ++s.cow_detach_total;
    ++s.cow_detach[index];
}

void value_stats_note_pool_alloc(int pool, bool hit) {
    if (hit)
        ++value_stats_tls.pools[pool].hits;
    else
        ++value_stats_tls.pools[pool].misses;
}

void value_stats_note_pool_recycle(int pool, bool drop) {
    if (drop)
        ++value_stats_tls.pools[pool].drops;
    else
        ++value_stats_tls.pools[pool].recycles;
}

void print_value_stats() {
    ValueRuntimeStatsTLS &s = value_stats_tls;
    std::string line = "[value-stats]";
    line += " dup=" + std::to_string(s.dup_total);
    line += " free=" + std::to_string(s.free_total);
    line += " shared_make=" + std::to_string(s.shared_make_total);
    line += " shared_copy=" + std::to_string(s.shared_copy_total);
    line += " shared_release=" + std::to_string(s.shared_release_total);
    line += " cow_detach=" + std::to_string(s.cow_detach_total);
    line += " dup_types=";
    bool first = true;
    for (int i = 0; i < kValueStatsTypeCount; ++i) {
        if (!s.dup[i])
            continue;
        if (!first)
            line += ",";
        line += value_stats_type_name(i);
        line += ":";
        line += std::to_string(s.dup[i]);
        first = false;
    }
    if (first)
        line += "none";
    line += " free_types=";
    first = true;
    for (int i = 0; i < kValueStatsTypeCount; ++i) {
        if (!s.fr[i])
            continue;
        if (!first)
            line += ",";
        line += value_stats_type_name(i);
        line += ":";
        line += std::to_string(s.fr[i]);
        first = false;
    }
    if (first)
        line += "none";
    line += " shared_types=";
    first = true;
    for (int i = 0; i < kValueStatsTypeCount; ++i) {
        if (!s.shared_make[i] && !s.shared_copy[i] &&
            !s.shared_release[i])
            continue;
        if (!first)
            line += ",";
        line += value_stats_type_name(i);
        line += ":m" + std::to_string(s.shared_make[i]);
        line += "/c" + std::to_string(s.shared_copy[i]);
        line += "/r" + std::to_string(s.shared_release[i]);
        first = false;
    }
    if (first)
        line += "none";
    line += " cow_detach_types=";
    first = true;
    for (int i = 0; i < kValueStatsTypeCount; ++i) {
        if (!s.cow_detach[i])
            continue;
        if (!first)
            line += ",";
        line += value_stats_type_name(i);
        line += ":";
        line += std::to_string(s.cow_detach[i]);
        first = false;
    }
    if (first)
        line += "none";
    line += " closure=fn_def:m" + std::to_string(s.fn_def_make);
    line += "/c" + std::to_string(s.fn_def_copy);
    line += "/d" + std::to_string(s.fn_def_destroy);
    line += "/rc" + std::to_string(s.fn_def_ref_copy);
    line += "/rr" + std::to_string(s.fn_def_ref_release);
    line += ",fn_code:m" + std::to_string(s.fn_code_make);
    line += "/d" + std::to_string(s.fn_code_destroy);
    line += ",scope:m" + std::to_string(s.scope_make);
    line += "/d" + std::to_string(s.scope_destroy);
    line += "/lk" + std::to_string(s.scope_weak_lock);
    line += ",cell:m" + std::to_string(s.cell_make);
    line += "/d" + std::to_string(s.cell_destroy);
    static const char *const pool_names[kPoolCount] = {"string", "list", "dict",
                                                       "func", "int"};
    line += " pools=";
    for (int i = 0; i < kPoolCount; ++i) {
        const ValuePoolCounters &p = s.pools[i];
        if (i)
            line += ",";
        line += pool_names[i];
        line += ":h" + std::to_string(p.hits);
        line += "/m" + std::to_string(p.misses);
        line += "/r" + std::to_string(p.recycles);
        line += "/d" + std::to_string(p.drops);
    }
    line += "\n";
    std::fputs(line.c_str(), stderr);
}
} // namespace

bool ski_value_stats_enabled = value_stats_env_enabled();

void ski_value_stats_note_int_hit() {
    if (!ski_value_stats_enabled)
        return;
    value_stats_note_pool_alloc(kPoolInt, true);
}

void ski_value_stats_note_shared_make(int type,
                                      unsigned long long count) {
    if (!ski_value_stats_enabled)
        return;
    value_stats_note_shared_make(type, count);
}

void ski_value_stats_note_cow_detach(int type) {
    if (!ski_value_stats_enabled)
        return;
    value_stats_note_cow_detach(type);
}

void ski_value_stats_note_scope_construct() {
    if (!ski_value_stats_enabled)
        return;
    ++value_stats_tls.scope_make;
}

void ski_value_stats_note_scope_destroy() {
    if (!ski_value_stats_enabled)
        return;
    ++value_stats_tls.scope_destroy;
}

void ski_value_stats_note_scope_weak_lock() {
    if (!ski_value_stats_enabled)
        return;
    ++value_stats_tls.scope_weak_lock;
}

function_code::function_code() {
    static std::atomic<std::uint64_t> next_lifetime_id{1};
    lifetime_id = next_lifetime_id.fetch_add(1, std::memory_order_relaxed);
    if (ski_value_stats_enabled)
        value_stats_tls.fn_code_make++;
}

function_code::~function_code() {
    if (ski_value_stats_enabled)
        value_stats_tls.fn_code_destroy++;
}

function_def::function_def() {
    if (ski_value_stats_enabled)
        value_stats_tls.fn_def_make++;
}

function_def::function_def(const function_def &other)
    : code(other.code), closure(other.closure), upvalues(other.upvalues),
      type_env(other.type_env), out_token(other.out_token) {
    if (ski_value_stats_enabled)
        value_stats_tls.fn_def_copy++;
}

function_def::~function_def() {
    if (ski_value_stats_enabled)
        value_stats_tls.fn_def_destroy++;
}


constinit SKI_THREAD_LOCAL SKI_VT_TLS_MODEL const std::string *current_private_package = nullptr;

bool private_member_access_allowed(const char *name,
                                   const char *owner_package) {
    if (!name || name[0] != '_')
        return true;
    if (!current_private_package || !owner_package)
        return false;
    return *current_private_package == owner_package;
}

struct upvalue_cell *gc_cell_registry_head() {
    return gc_cell_head;
}

std::size_t value_cell_allocations() {
    return gc_cell_allocations_since_collect;
}

void value_reset_cell_allocations() {
    gc_cell_allocations_since_collect = 0;
}

std::size_t *value_cell_allocations_address() {
    return &gc_cell_allocations_since_collect;
}

std::size_t value_live_functions() {
    return live_function_values;
}


static char *dupstr(const char *s) {
    if (!s) s = "";
    size_t len = std::strlen(s) + 1;
    char *p = (char *)std::malloc(len);
    if (!p) {
        std::fprintf(stderr, "out of space\n");
        std::exit(1);
    }
    std::memcpy(p, s, len);
    return p;
}

struct value_t *newreturn() {
    struct value_t *v = new value_t;
    v->type = T_return;
    return v;
}

struct value_t *newbreak(const char *label) {
    struct control_value_t *v = new control_value_t;
    v->type = T_break;
    v->label = label ? dupstr(label) : NULL;
    return (struct value_t *)v;
}

struct value_t *newcontinue(const char *label) {
    struct control_value_t *v = new control_value_t;
    v->type = T_continue;
    v->label = label ? dupstr(label) : NULL;
    return (struct value_t *)v;
}

struct value_t *newgotoval(const char *label) {
    struct control_value_t *v = new control_value_t;
    v->type = T_goto;
    v->label = label ? dupstr(label) : NULL;
    return (struct value_t *)v;
}

namespace {

constexpr long long SMALL_INT_MIN = -512;
constexpr long long SMALL_INT_MAX = 4096;
constexpr size_t SMALL_INT_COUNT =
    (size_t)(SMALL_INT_MAX - SMALL_INT_MIN + 1);

struct small_int_table {
    int_value_t values[SMALL_INT_COUNT];
    small_int_table() {
        for (size_t i = 0; i < SMALL_INT_COUNT; ++i) {
            values[i].type = T_int;
            values[i].value = SMALL_INT_MIN + (long long)i;
            values[i].interned = true;
        }
    }
};

small_int_table &small_ints() {
    static small_int_table table;
    return table;
}

/*
 * Non-interned integers are extremely common in hot loops.  Recycle them
 * through a small thread-local free list instead of paying a general heap
 * allocation for every arithmetic result.
 */
constexpr size_t MAX_FREE_INTS = kMaxFreeInts;

constexpr size_t MAX_FREE_FUNCS = 4096;
constinit SKI_THREAD_LOCAL SKI_VT_TLS_MODEL func_value_t *free_func_head = nullptr;
constinit SKI_THREAD_LOCAL SKI_VT_TLS_MODEL size_t free_func_count = 0;

func_value_t *alloc_func_value() {
    ++live_function_values;
    if (free_func_head) {
        func_value_t *value = free_func_head;
        free_func_head = value->next;
        --free_func_count;
        if (ski_value_stats_enabled)
            value_stats_note_pool_alloc(kPoolFunc, true);
        return new (value) func_value_t;
    }
    if (ski_value_stats_enabled)
        value_stats_note_pool_alloc(kPoolFunc, false);
    return new func_value_t;
}

void recycle_func_value(func_value_t *value) {
    if (live_function_values > 0)
        --live_function_values;
    value->~func_value_t();
    if (free_func_count < MAX_FREE_FUNCS) {
        value->next = free_func_head;
        free_func_head = value;
        ++free_func_count;
        if (ski_value_stats_enabled)
            value_stats_note_pool_recycle(kPoolFunc, false);
    } else {
        ::operator delete(value);
        if (ski_value_stats_enabled)
            value_stats_note_pool_recycle(kPoolFunc, true);
    }
}

/* Recycle small runtime value wrappers whose heap lifetime dominates literal
 * construction/destruction in hot loops.  The link is stored in the first
 * pointer-sized bytes of the destroyed object. */
template <typename T, size_t MaxEntries, int PoolId>
struct ValueRecyclePool {
    void *head = nullptr;
    size_t count = 0;

    T *alloc() {
        if (head) {
            void *raw = head;
            std::memcpy(&head, raw, sizeof(head));
            --count;
            if (ski_value_stats_enabled)
                value_stats_note_pool_alloc(PoolId, true);
            return new (raw) T;
        }
        if (ski_value_stats_enabled)
            value_stats_note_pool_alloc(PoolId, false);
        return new T;
    }

    void recycle(T *value) {
        value->~T();
        if (count < MaxEntries) {
            std::memcpy(reinterpret_cast<unsigned char *>(value), &head,
                        sizeof(head));
            head = value;
            ++count;
            if (ski_value_stats_enabled)
                value_stats_note_pool_recycle(PoolId, false);
        } else {
            ::operator delete(value);
            if (ski_value_stats_enabled)
                value_stats_note_pool_recycle(PoolId, true);
        }
    }

    void clear() {
        while (head) {
            void *raw = head;
            std::memcpy(&head, raw, sizeof(head));
            ::operator delete(raw);
        }
        count = 0;
    }
};

SKI_THREAD_LOCAL ValueRecyclePool<string_value_t, 4096, kPoolString>
    free_string_values;
SKI_THREAD_LOCAL ValueRecyclePool<list_value_t, 4096, kPoolList>
    free_list_values;
SKI_THREAD_LOCAL ValueRecyclePool<dict_value_t, 4096, kPoolDict>
    free_dict_values;

bool_value_t &bool_singleton(bool value) {
    static bool_value_t false_value{T_bool, false};
    static bool_value_t true_value{T_bool, true};
    return value ? true_value : false_value;
}

value_t &null_singleton() {
    static value_t null_value{T_null};
    return null_value;
}

struct byte_value_table {
    byte_value_t values[256];
    byte_value_table() {
        for (unsigned int i = 0; i < 256; ++i) {
            values[i].type = T_byte;
            values[i].value = i;
        }
    }
};

byte_value_table &byte_values() {
    static byte_value_table table;
    return table;
}

struct char_value_table {
    char_value_t values[256];
    char_value_table() {
        for (unsigned int i = 0; i < 256; ++i) {
            values[i].type = T_char;
            values[i].value = i;
        }
    }
};

char_value_table &char_values() {
    static char_value_table table;
    return table;
}

} // namespace

int_value_t *const g_small_int_values = small_ints().values;

value_t *ski_small_int_value(long long i) {
    return (value_t *)&small_ints().values[i - SMALL_INT_MIN];
}

void value_runtime_thread_shutdown() {
    if (ski_value_stats_enabled && !value_stats_tls.reported) {
        value_stats_tls.reported = true;
        print_value_stats();
    }
    while (free_int_head) {
        int_value_t *value = free_int_head;
        free_int_head = reinterpret_cast<int_value_t *>(value->value);
        delete value;
    }
    free_int_count = 0;
    while (free_func_head) {
        func_value_t *value = free_func_head;
        free_func_head = value->next;
        ::operator delete(value);
    }
    free_func_count = 0;
    free_string_values.clear();
    free_list_values.clear();
    free_dict_values.clear();
    struct_value_pools_shutdown();
    render_depth = 0;
    free_depth = 0;
}

struct value_t *newintval(long long i) {
    if (i >= SMALL_INT_MIN && i <= SMALL_INT_MAX)
        return (struct value_t *)&small_ints().values[i - SMALL_INT_MIN];
    if (free_int_head) {
        struct int_value_t *v = free_int_head;
        free_int_head = reinterpret_cast<int_value_t *>(v->value);
        --free_int_count;
        if (ski_value_stats_enabled)
            value_stats_note_pool_alloc(kPoolInt, true);
        v->value = i;
        return (struct value_t *)v;
    }
    if (ski_value_stats_enabled)
        value_stats_note_pool_alloc(kPoolInt, false);
    struct int_value_t *v = new int_value_t;
    v->type = T_int;
    v->value = i;
    v->interned = false;
    return (struct value_t *)v;
}

struct value_t *newfloatval(double f) {
    struct float_value_t *v = new float_value_t;
    v->type = T_float;
    v->value = f;
    return (struct value_t *)v;
}

struct value_t *newboolval(bool b) {
    return (struct value_t *)&bool_singleton(b);
}

std::uint64_t string_storage_hash(const struct string_storage *storage) {
    if (!storage)
        return 0;
    if (!storage->hash_valid) {
        std::uint64_t hash = 1469598103934665603ull;
        for (unsigned char c : storage->data) {
            hash ^= c;
            hash *= 1099511628211ull;
        }
        storage->hash = hash;
        storage->hash_valid = true;
    }
    return storage->hash;
}

struct value_t *newstrval(const char *s) {
    struct string_value_t *v = free_string_values.alloc();
    v->type = T_string;
    v->storage = ski::make_intrusive<string_storage>(
        std::string(s ? s : ""));
    if (ski_value_stats_enabled)
        value_stats_note_shared_make(T_string);
    v->value = v->storage->data.data();
    return (struct value_t *)v;
}

struct value_t *newstrval(const char *s, size_t len) {
    struct string_value_t *v = free_string_values.alloc();
    v->type = T_string;
    if (len > 0 && !s)
        len = 0;
    v->storage = ski::make_intrusive<string_storage>(
        s ? std::string(s, len) : std::string());
    if (ski_value_stats_enabled)
        value_stats_note_shared_make(T_string);
    v->value = v->storage->data.data();
    return (struct value_t *)v;
}

struct value_t *newcharval(unsigned int codepoint) {
    if (codepoint < 256)
        return (struct value_t *)&char_values().values[codepoint];
    struct char_value_t *v = new char_value_t;
    v->type = T_char;
    v->value = codepoint;
    return (struct value_t *)v;
}

struct value_t *newbyteval(unsigned int value) {
    return (struct value_t *)&byte_values().values[value & 0xFFu];
}

bytes_buffer::bytes_buffer(std::string data)
    : storage(std::make_shared<std::string>(std::move(data))) {
    if (ski_value_stats_enabled)
        value_stats_note_shared_make(T_bytes);
}

bytes_buffer::bytes_buffer(const char *data, std::size_t size,
                           std::shared_ptr<void> owner)
    : view_data(data), view_size(size), owner(std::move(owner)) {}

const std::string &bytes_buffer::read() const {
    static const std::string empty;
    if (storage)
        return *storage;
    if (view_data) {
        auto *self = const_cast<bytes_buffer *>(this);
        self->storage = std::make_shared<std::string>(view_data, view_size);
        self->view_data = nullptr;
        self->view_size = 0;
        self->owner.reset();
        if (ski_value_stats_enabled)
            value_stats_note_shared_make(T_bytes);
        return *self->storage;
    }
    return empty;
}

std::string &bytes_buffer::write() {
    if (storage) {
        if (storage.use_count() > 1) {
            storage = std::make_shared<std::string>(*storage);
            if (ski_value_stats_enabled) {
                value_stats_note_shared_make(T_bytes);
                value_stats_note_cow_detach(T_bytes);
            }
        }
        return *storage;
    }
    if (view_data) {
        storage = std::make_shared<std::string>(view_data, view_size);
        view_data = nullptr;
        view_size = 0;
        owner.reset();
        if (ski_value_stats_enabled) {
            value_stats_note_shared_make(T_bytes);
            value_stats_note_cow_detach(T_bytes);
        }
        return *storage;
    }
    storage = std::make_shared<std::string>();
    if (ski_value_stats_enabled)
        value_stats_note_shared_make(T_bytes);
    return *storage;
}

std::size_t bytes_buffer::size() const {
    if (storage)
        return storage->size();
    return view_data ? view_size : 0;
}

bool bytes_buffer::empty() const {
    return size() == 0;
}

const char *bytes_buffer::data() const {
    if (storage)
        return storage->data();
    return view_data ? view_data : "";
}

const char *bytes_buffer::c_str() const {
    return read().c_str();
}

const char &bytes_buffer::operator[](std::size_t index) const {
    if (storage)
        return (*storage)[index];
    return view_data[index];
}

struct value_t *newbytesval(std::string data) {
    struct bytes_value_t *v = new bytes_value_t;
    v->type = T_bytes;
    v->value = bytes_buffer(std::move(data));
    return (struct value_t *)v;
}

struct value_t *newbytesview(const char *data, std::size_t size,
                             std::shared_ptr<void> owner) {
    struct bytes_value_t *v = new bytes_value_t;
    v->type = T_bytes;
    v->value = bytes_buffer(data, size, std::move(owner));
    v->readonly = true;
    return (struct value_t *)v;
}

tensor_storage_ref::tensor_storage_ref(tensor_storage_ptr data)
    : storage(std::move(data)) {}

const tensor_storage_ptr &tensor_storage_ref::read() const {
    static const tensor_storage_ptr empty;
    return storage ? storage : empty;
}

tensor_storage_ptr tensor_storage_ref::detach(tensor_error *error) const {
    return tensor_contiguous_copy(read(), error);
}

struct value_t *newtensorval(tensor_storage_ptr data) {
    struct tensor_value_t *v = new tensor_value_t;
    v->type = T_tensor;
    v->value = tensor_storage_ref(std::move(data));
    return (struct value_t *)v;
}

native_function_value::~native_function_value() {
    for (struct value_t *child : children)
        freeval(child);
}

struct value_t *newnativeval(
    std::function<struct value_t *(
        const std::vector<struct value_t *> &args)> call,
    std::shared_ptr<void> owner) {
    native_function_value *v = new native_function_value;
    v->type = T_native;
    v->call = std::move(call);
    v->owner = std::move(owner);
    return (struct value_t *)v;
}

void native_add_child(struct value_t *native, struct value_t *child) {
    if (!native || native->type != T_native || !child)
        return;
    native_function_value *value = (native_function_value *)native;
    value->children.push_back(dupval(child));
}

struct value_t *newbuiltinval(int functype) {
    struct builtin_value_t *v = new builtin_value_t;
    v->type = T_builtin;
    v->functype = functype;
    return (struct value_t *)v;
}

struct value_t *newboundbuiltinval(int functype, struct value_t *receiver) {
    struct builtin_value_t *v = (struct builtin_value_t *)newbuiltinval(functype);
    v->receiver = receiver;
    return (struct value_t *)v;
}

struct value_t *newuserdataval(const struct native_type *meta,
                               std::shared_ptr<void> data) {
    struct userdata_value_t *v = new userdata_value_t;
    v->type = T_userdata;
    v->meta = meta;
    v->data = std::move(data);
    return (struct value_t *)v;
}

struct value_t *newerrorval(const std::string &kind,
                            const std::string &message) {
    struct error_value_t *v = new error_value_t;
    v->type = T_error;
    v->kind = kind;
    v->message = message;
    return (struct value_t *)v;
}

void error_set_trace(struct value_t *value, const std::string &source,
                     int line, int column,
                     const std::vector<error_frame> &trace) {
    if (!value || value->type != T_error)
        return;
    struct error_value_t *error = (struct error_value_t *)value;
    if (error->line > 0 || !error->trace.empty())
        return;
    error->source = source;
    error->line = line;
    error->column = column;
    error->trace = trace;
}

bool error_has_trace(const struct value_t *value) {
    return value && value->type == T_error &&
           (((const struct error_value_t *)value)->line > 0 ||
            !((const struct error_value_t *)value)->trace.empty());
}

struct value_t *newresultok(struct value_t *value) {
    struct result_value_t *v = new result_value_t;
    v->type = T_result;
    v->ok = true;
    v->value = value;
    v->error = NULL;
    return (struct value_t *)v;
}

struct value_t *newresulterr(struct value_t *error) {
    struct result_value_t *v = new result_value_t;
    v->type = T_result;
    v->ok = false;
    v->value = NULL;
    v->error = error;
    return (struct value_t *)v;
}

struct value_t *newresulterr_message(const std::string &kind,
                                     const std::string &message) {
    return newresulterr(newerrorval(kind, message));
}

struct value_t *normalize_error(struct value_t *value,
                                const char *default_kind) {
    if (value && value->type == T_error)
        return value;
    std::string message = value ? value_to_string(value) : "null";
    freeval(value);
    return newerrorval(default_kind ? default_kind : "error", message);
}

const char *error_kind_of(const struct value_t *value) {
    if (!value || value->type != T_error)
        return "";
    return ((const struct error_value_t *)value)->kind.c_str();
}

std::string error_message_of(const struct value_t *value) {
    if (!value || value->type != T_error)
        return value ? value_to_string(value) : "";
    return ((const struct error_value_t *)value)->message;
}

struct value_t *newnull() {
    return &null_singleton();
}

struct value_t *newfuncval(
    std::shared_ptr<function_code> code,
    std::shared_ptr<struct scope_t> closure,
    std::vector<ski::intrusive_ptr<struct upvalue_cell>> upvalues,
    std::vector<std::shared_ptr<const struct type_constraint>> type_args) {
    struct func_value_t *v = alloc_func_value();
    v->type = T_func;
    v->def = ski::make_intrusive<function_def>();
    if (ski_value_stats_enabled)
        value_stats_note_shared_make(T_func);
    v->def->code = code;
    v->def->closure = closure;
    v->def->upvalues = std::move(upvalues);
    v->type_args = std::move(type_args);
    return (struct value_t *)v;
}

upvalue_cell::upvalue_cell() {
    if (ski_value_stats_enabled)
        value_stats_tls.cell_make++;
    ++gc_cell_allocations_since_collect;
    gc_next = gc_cell_head;
    gc_prev = nullptr;
    if (gc_cell_head)
        gc_cell_head->gc_prev = this;
    gc_cell_head = this;
}

upvalue_cell::~upvalue_cell() {
    if (ski_value_stats_enabled)
        value_stats_tls.cell_destroy++;
    if (gc_prev)
        gc_prev->gc_next = gc_next;
    else
        gc_cell_head = gc_next;
    if (gc_next)
        gc_next->gc_prev = gc_prev;
    if (!slot && value)
        freeval(value);
}

struct list_value_t *newlistval() {
    struct list_value_t *v = free_list_values.alloc();
    v->type = T_list;
    v->payload = ski::make_intrusive<list_payload>();
    if (ski_value_stats_enabled)
        value_stats_note_shared_make(T_list);
    v->payload_raw = v->payload.get();
    return v;
}

struct list_value_t *newtupleval() {
    struct list_value_t *v = newlistval();
    v->payload->frozen = true;
    return v;
}

struct dict_value_t *newdictval() {
    struct dict_value_t *v = free_dict_values.alloc();
    v->type = T_dict;
    v->payload = ski::make_intrusive<dict_payload>();
    if (ski_value_stats_enabled)
        value_stats_note_shared_make(T_dict);
    v->payload_raw = v->payload.get();
    return v;
}

struct deque_value_t *newdequeval() {
    struct deque_value_t *v = new deque_value_t;
    v->type = T_deque;
    v->payload = std::make_shared<deque_payload>();
    if (ski_value_stats_enabled)
        value_stats_note_shared_make(T_deque);
    return v;
}

struct heap_value_t *newheapval(struct value_t *less) {
    struct heap_value_t *v = new heap_value_t;
    v->type = T_heap;
    v->payload = std::make_shared<heap_payload>();
    if (ski_value_stats_enabled)
        value_stats_note_shared_make(T_heap);
    v->payload->less = less;
    return v;
}

struct set_value_t *newsetval() {
    struct set_value_t *v = new set_value_t;
    v->type = T_set;
    v->payload = std::make_shared<set_payload>();
    v->payload->order = std::make_shared<deque_payload>();
    if (ski_value_stats_enabled) {
        value_stats_note_shared_make(T_set);
        value_stats_note_shared_make(T_deque);
    }
    return v;
}

list_payload::~list_payload() {
    for (size_t i = 0; i < items.size(); ++i)
        freeval(items[i]);
}

dict_payload::~dict_payload() {
    for (size_t i = 0; i < items.size(); ++i) {
        freeval(items[i].first);
        freeval(items[i].second);
    }
}

deque_node::~deque_node() {
    freeval(value);
}

namespace {

/*
 * Release a chain iteratively: a long deque would otherwise recurse through
 * shared_ptr destructors and overflow the C++ stack.
 */
void release_deque_chain(std::shared_ptr<deque_node> &head) {
    while (head) {
        if (head.use_count() != 1) {
            head.reset();
            return;
        }
        std::shared_ptr<deque_node> next = std::move(head->next);
        head.reset();
        head = std::move(next);
    }
}

std::shared_ptr<deque_payload> deque_shell_copy(
    const std::shared_ptr<deque_payload> &source) {
    std::shared_ptr<deque_payload> out = std::make_shared<deque_payload>();
    if (!source)
        return out;
    out->front = source->front;
    out->front_tail = source->front_tail;
    out->back = source->back;
    out->back_tail = source->back_tail;
    out->front_size = source->front_size;
    out->back_size = source->back_size;
    return out;
}

} // namespace

deque_payload::~deque_payload() {
    /* Drop the tail references first so the last node becomes unique. */
    front_tail.reset();
    back_tail.reset();
    release_deque_chain(front);
    release_deque_chain(back);
}

void deque_items_in_order(const struct deque_payload *payload,
                          std::vector<value_t *> &out) {
    out.clear();
    if (!payload)
        return;
    out.reserve(payload->front_size + payload->back_size);
    for (std::shared_ptr<deque_node> node = payload->front; node;
         node = node->next)
        out.push_back(node->value);
    std::vector<value_t *> reversed_back;
    reversed_back.reserve(payload->back_size);
    for (std::shared_ptr<deque_node> node = payload->back; node;
         node = node->next)
        reversed_back.push_back(node->value);
    for (std::size_t i = reversed_back.size(); i > 0; --i)
        out.push_back(reversed_back[i - 1]);
}

std::shared_ptr<deque_payload> deque_push_back_payload(
    const std::shared_ptr<deque_payload> &source, struct value_t *value) {
    std::shared_ptr<deque_payload> out = deque_shell_copy(source);
    std::shared_ptr<deque_node> entry = std::make_shared<deque_node>();
    entry->value = dupval(value);
    entry->next = out->back;
    out->back = entry;
    out->back_size += 1;
    if (out->back_size == 1)
        out->back_tail = entry;
    return out;
}

heap_node::~heap_node() {
    freeval(value);
}

namespace {

/*
 * Release a heap tree iteratively.  A leftist heap bounds the right spine but
 * the left spine can still be linear, so recursive shared_ptr teardown is not
 * safe for large heaps.
 */
void release_heap_tree(std::shared_ptr<heap_node> root) {
    std::vector<std::shared_ptr<heap_node>> pending;
    if (root)
        pending.push_back(std::move(root));
    while (!pending.empty()) {
        std::shared_ptr<heap_node> node = std::move(pending.back());
        pending.pop_back();
        if (!node)
            continue;
        if (node.use_count() != 1)
            continue;
        if (node->left)
            pending.push_back(std::move(node->left));
        if (node->right)
            pending.push_back(std::move(node->right));
        node.reset();
    }
}

} // namespace

heap_payload::~heap_payload() {
    freeval(less);
    less = nullptr;
    release_heap_tree(std::move(root));
}

void heap_items_level_order(const struct heap_payload *payload,
                            std::vector<value_t *> &out) {
    out.clear();
    if (!payload || !payload->root)
        return;
    out.reserve(payload->size);
    std::vector<const heap_node *> queue;
    queue.push_back(payload->root.get());
    for (std::size_t i = 0; i < queue.size(); ++i) {
        const heap_node *node = queue[i];
        out.push_back(node->value);
        if (node->left)
            queue.push_back(node->left.get());
        if (node->right)
            queue.push_back(node->right.get());
    }
}

set_bucket::~set_bucket() {
    for (value_t *key : keys)
        freeval(key);
}

namespace {

std::uint64_t splitmix64(std::uint64_t x) {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

bool bucket_has(const set_bucket *bucket, const value_t *key) {
    if (!bucket)
        return false;
    for (value_t *entry : bucket->keys) {
        if (dict_key_equals(entry, key))
            return true;
    }
    return false;
}

void release_set_tree(std::shared_ptr<set_node> root) {
    std::vector<std::shared_ptr<set_node>> pending;
    if (root)
        pending.push_back(std::move(root));
    while (!pending.empty()) {
        std::shared_ptr<set_node> node = std::move(pending.back());
        pending.pop_back();
        if (!node)
            continue;
        if (node.use_count() != 1)
            continue;
        if (node->left)
            pending.push_back(std::move(node->left));
        if (node->right)
            pending.push_back(std::move(node->right));
        node.reset();
    }
}

std::shared_ptr<set_node> make_set_node(std::uint64_t hash,
                                        const value_t *key) {
    std::shared_ptr<set_node> node = std::make_shared<set_node>();
    node->hash = hash;
    node->priority = splitmix64(hash);
    node->bucket = std::make_shared<set_bucket>();
    node->bucket->keys.push_back(dupval(const_cast<value_t *>(key)));
    return node;
}

std::shared_ptr<set_node> clone_set_node(
    const std::shared_ptr<set_node> &node) {
    std::shared_ptr<set_node> out = std::make_shared<set_node>();
    out->hash = node->hash;
    out->priority = node->priority;
    out->bucket = node->bucket;
    out->left = node->left;
    out->right = node->right;
    return out;
}

std::shared_ptr<set_node> set_rotate_right(std::shared_ptr<set_node> y) {
    std::shared_ptr<set_node> x = clone_set_node(y->left);
    std::shared_ptr<set_node> y2 = clone_set_node(y);
    y2->left = x->right;
    x->right = y2;
    return x;
}

std::shared_ptr<set_node> set_rotate_left(std::shared_ptr<set_node> x) {
    std::shared_ptr<set_node> y = clone_set_node(x->right);
    std::shared_ptr<set_node> x2 = clone_set_node(x);
    x2->right = y->left;
    y->left = x2;
    return y;
}

std::shared_ptr<set_node> set_merge(std::shared_ptr<set_node> a,
                                    std::shared_ptr<set_node> b) {
    if (!a)
        return b;
    if (!b)
        return a;
    if (a->priority < b->priority) {
        std::shared_ptr<set_node> out = clone_set_node(a);
        out->right = set_merge(a->right, b);
        return out;
    }
    std::shared_ptr<set_node> out = clone_set_node(b);
    out->left = set_merge(a, b->left);
    return out;
}

std::shared_ptr<set_node> set_insert_impl(
    const std::shared_ptr<set_node> &node, std::uint64_t hash,
    const value_t *key, bool &added) {
    if (!node) {
        added = true;
        return make_set_node(hash, key);
    }
    if (hash == node->hash) {
        if (bucket_has(node->bucket.get(), key)) {
            added = false;
            return node;
        }
        added = true;
        std::shared_ptr<set_node> out = clone_set_node(node);
        std::shared_ptr<set_bucket> bucket = std::make_shared<set_bucket>();
        bucket->keys.reserve(node->bucket->keys.size() + 1);
        for (value_t *entry : node->bucket->keys)
            bucket->keys.push_back(dupval(entry));
        bucket->keys.push_back(dupval(const_cast<value_t *>(key)));
        out->bucket = bucket;
        return out;
    }
    std::shared_ptr<set_node> out = clone_set_node(node);
    if (hash < node->hash) {
        out->left = set_insert_impl(node->left, hash, key, added);
        if (!added)
            return node;
        if (out->left->priority < out->priority)
            out = set_rotate_right(out);
    } else {
        out->right = set_insert_impl(node->right, hash, key, added);
        if (!added)
            return node;
        if (out->right->priority < out->priority)
            out = set_rotate_left(out);
    }
    return out;
}

std::shared_ptr<set_node> set_erase_impl(
    const std::shared_ptr<set_node> &node, std::uint64_t hash,
    const value_t *key, bool &removed) {
    if (!node) {
        removed = false;
        return node;
    }
    if (hash == node->hash) {
        std::size_t index = node->bucket->keys.size();
        for (std::size_t i = 0; i < node->bucket->keys.size(); ++i) {
            if (dict_key_equals(node->bucket->keys[i], key)) {
                index = i;
                break;
            }
        }
        if (index >= node->bucket->keys.size()) {
            removed = false;
            return node;
        }
        removed = true;
        if (node->bucket->keys.size() == 1)
            return set_merge(node->left, node->right);
        std::shared_ptr<set_node> out = clone_set_node(node);
        std::shared_ptr<set_bucket> bucket = std::make_shared<set_bucket>();
        bucket->keys.reserve(node->bucket->keys.size() - 1);
        for (std::size_t i = 0; i < node->bucket->keys.size(); ++i) {
            if (i != index)
                bucket->keys.push_back(dupval(node->bucket->keys[i]));
        }
        out->bucket = bucket;
        return out;
    }
    std::shared_ptr<set_node> out = clone_set_node(node);
    if (hash < node->hash)
        out->left = set_erase_impl(node->left, hash, key, removed);
    else
        out->right = set_erase_impl(node->right, hash, key, removed);
    if (!removed)
        return node;
    return out;
}

} // namespace

set_payload::~set_payload() {
    release_set_tree(std::move(root));
    order.reset();
}

bool set_contains(const struct set_payload *payload,
                  const struct value_t *key) {
    if (!payload || !payload->root || !key || !dict_key_allowed(key))
        return false;
    std::uint64_t hash = dict_key_hash(key);
    for (std::shared_ptr<set_node> node = payload->root; node;) {
        if (hash == node->hash)
            return bucket_has(node->bucket.get(), key);
        node = hash < node->hash ? node->left : node->right;
    }
    return false;
}

std::shared_ptr<set_node> set_insert(const std::shared_ptr<set_node> &root,
                                     const struct value_t *key, bool &added) {
    if (!key || !dict_key_allowed(key)) {
        added = false;
        return root;
    }
    struct value_t *stored =
        ref_key_stored(dupval(const_cast<value_t *>(key)));
    std::shared_ptr<set_node> result =
        set_insert_impl(root, dict_key_hash(stored), stored, added);
    freeval(stored);
    return result;
}

std::shared_ptr<set_node> set_erase(const std::shared_ptr<set_node> &root,
                                    const struct value_t *key,
                                    bool &removed) {
    if (!key || !dict_key_allowed(key)) {
        removed = false;
        return root;
    }
    return set_erase_impl(root, dict_key_hash(key), key, removed);
}

void set_values_in_order(const struct set_payload *payload,
                         std::vector<value_t *> &out) {
    out.clear();
    if (!payload)
        return;
    std::vector<value_t *> log;
    deque_items_in_order(payload->order.get(), log);
    std::vector<value_t *> latest;
    latest.reserve(payload->size);
    struct dict_value_t *seen = newdictval();
    for (std::size_t i = log.size(); i > 0; --i) {
        value_t *key = log[i - 1];
        if (!set_contains(payload, key))
            continue;
        if (dict_find_index(seen, key) >= 0)
            continue;
        dict_append_item(seen, dupval(key), newboolval(true));
        latest.push_back(key);
    }
    freeval((struct value_t *)seen);
    out.reserve(latest.size());
    for (std::size_t i = latest.size(); i > 0; --i)
        out.push_back(latest[i - 1]);
}

struct value_t *dupval(struct value_t *v) {
    if (!v) return NULL;
    const bool stats = ski_value_stats_enabled;
    if (stats)
        value_stats_note_dup((int)v->type);
    switch (v->type) {
        case T_int:
            return newintval_fast(((struct int_value_t *)v)->value);
        case T_float:
            return newfloatval(((struct float_value_t *)v)->value);
        case T_bool:
            return newboolval(((struct bool_value_t *)v)->value);
        case T_string: {
            struct string_value_t *src = (struct string_value_t *)v;
            if (!src->storage)
                return newstrval(src->value);
            struct string_value_t *dst = free_string_values.alloc();
            dst->type = T_string;
            dst->value = src->value;
            dst->storage = src->storage;
            if (stats)
                value_stats_note_shared_copy(T_string);
            return (struct value_t *)dst;
        }
        case T_char:
            return newcharval(((struct char_value_t *)v)->value);
        case T_byte:
            return newbyteval(((struct byte_value_t *)v)->value);
        case T_bytes: {
            struct bytes_value_t *src = (struct bytes_value_t *)v;
            struct bytes_value_t *dst = new bytes_value_t;
            dst->type = T_bytes;
            dst->value = src->value;
            dst->readonly = src->readonly;
            if (stats && src->value.storage)
                value_stats_note_shared_copy(T_bytes);
            return (struct value_t *)dst;
        }
        case T_tensor: {
            struct tensor_value_t *src = (struct tensor_value_t *)v;
            struct tensor_value_t *dst = new tensor_value_t;
            dst->type = T_tensor;
            dst->value = src->value;
            dst->readonly = src->readonly;
            if (stats && src->value.storage)
                value_stats_note_shared_copy(T_tensor);
            return (struct value_t *)dst;
        }
        case T_list: {
            struct list_value_t *src = (struct list_value_t *)v;
            struct list_value_t *dst = free_list_values.alloc();
            dst->type = T_list;
            dst->payload = src->payload;
            dst->payload_raw = dst->payload.get();
            dst->readonly = src->readonly;
            if (stats && src->payload)
                value_stats_note_shared_copy(T_list);
            return (struct value_t *)dst;
        }
        case T_dict: {
            struct dict_value_t *src = (struct dict_value_t *)v;
            struct dict_value_t *dst = free_dict_values.alloc();
            dst->type = T_dict;
            dst->payload = src->payload;
            dst->payload_raw = dst->payload.get();
            dst->readonly = src->readonly;
            if (stats && src->payload)
                value_stats_note_shared_copy(T_dict);
            return (struct value_t *)dst;
        }
        case T_func: {
            struct func_value_t *src = (struct func_value_t *)v;
            struct func_value_t *dst = alloc_func_value();
            dst->type = T_func;
            dst->def = src->def;
            if (!src->type_args.empty())
                dst->type_args = src->type_args;
            if (stats) {
                const unsigned long long count =
                    (src->def ? 1ull : 0ull) + src->type_args.size();
                if (count)
                    value_stats_note_shared_copy(T_func, count);
                if (src->def)
                    value_stats_tls.fn_def_ref_copy++;
            }
            return (struct value_t *)dst;
        }
        case T_builtin: {
            const struct builtin_value_t *src =
                (const struct builtin_value_t *)v;
            return src->receiver
                       ? newboundbuiltinval(src->functype,
                                            dupval(src->receiver))
                       : newbuiltinval(src->functype);
        }
        case T_native: {
            struct native_function_value *src =
                (struct native_function_value *)v;
            struct value_t *copy = newnativeval(src->call, src->owner);
            struct native_function_value *dst =
                (struct native_function_value *)copy;
            if (stats && src->owner)
                value_stats_note_shared_copy(T_native);
            dst->children.reserve(src->children.size());
            for (struct value_t *child : src->children)
                dst->children.push_back(dupval(child));
            return copy;
        }
        case T_userdata: {
            struct userdata_value_t *src = (struct userdata_value_t *)v;
            struct value_t *copy = newuserdataval(src->meta, src->data);
            ((struct userdata_value_t *)copy)->readonly = src->readonly;
            if (stats && src->data)
                value_stats_note_shared_copy(T_userdata);
            return copy;
        }
        case T_error: {
            struct error_value_t *src = (struct error_value_t *)v;
            struct value_t *copy = newerrorval(src->kind, src->message);
            error_set_trace(copy, src->source, src->line, src->column,
                            src->trace);
            return copy;
        }
        case T_result: {
            struct result_value_t *src = (struct result_value_t *)v;
            if (!src->ok)
                return newresulterr(dupval(src->error));
            return newresultok(dupval(src->value));
        }
        case T_struct: {
            struct struct_value_t *src = (struct struct_value_t *)v;
            struct struct_value_t *dst = alloc_struct_value();
            dst->type = T_struct;
            dst->def = src->def;
            dst->payload = src->payload;
            dst->payload_raw = dst->payload.get();
            dst->instance = src->instance;
            dst->readonly = src->readonly;
            if (stats && src->payload)
                value_stats_note_shared_copy(T_struct);
            return (struct value_t *)dst;
        }
        case T_enum: {
            struct enum_value_t *src = (struct enum_value_t *)v;
            struct enum_value_t *dst = alloc_enum_value();
            dst->type = T_enum;
            dst->def = src->def;
            dst->variant = src->variant;
            dst->payload = src->payload;
            dst->payload_raw = dst->payload.get();
            dst->instance = src->instance;
            if (stats && src->payload)
                value_stats_note_shared_copy(T_enum);
            return (struct value_t *)dst;
        }
        case T_deque: {
            struct deque_value_t *src = (struct deque_value_t *)v;
            struct deque_value_t *dst = new deque_value_t;
            dst->type = T_deque;
            dst->payload = src->payload;
            if (stats && src->payload)
                value_stats_note_shared_copy(T_deque);
            return (struct value_t *)dst;
        }
        case T_heap: {
            struct heap_value_t *src = (struct heap_value_t *)v;
            struct heap_value_t *dst = new heap_value_t;
            dst->type = T_heap;
            dst->payload = src->payload;
            if (stats && src->payload)
                value_stats_note_shared_copy(T_heap);
            return (struct value_t *)dst;
        }
        case T_set: {
            struct set_value_t *src = (struct set_value_t *)v;
            struct set_value_t *dst = new set_value_t;
            dst->type = T_set;
            dst->payload = src->payload;
            if (stats && src->payload)
                value_stats_note_shared_copy(T_set);
            return (struct value_t *)dst;
        }
        case T_method: {
            struct method_value_t *src = (struct method_value_t *)v;
            struct method_value_t *dst = new method_value_t;
            dst->type = T_method;
            dst->receiver = src->receiver ? dupval(src->receiver) : NULL;
            dst->method = src->method;
            dst->type_args = src->type_args;
            if (stats) {
                const unsigned long long count =
                    (src->method ? 1ull : 0ull) + src->type_args.size();
                if (count)
                    value_stats_note_shared_copy(T_method, count);
            }
            return (struct value_t *)dst;
        }
        case T_null:
            return newnull();
        case T_return:
            return newreturn();
        case T_break:
            return newbreak(((struct control_value_t *)v)->label);
        case T_continue:
            return newcontinue(((struct control_value_t *)v)->label);
        case T_goto:
            return newgotoval(((struct control_value_t *)v)->label);
        default:
            return NULL;
    }
}

bool value_is_readonly(const struct value_t *v) {
    if (!v)
        return false;
    switch (v->type) {
        case T_list:
            return ((const struct list_value_t *)v)->readonly;
        case T_dict:
            return ((const struct dict_value_t *)v)->readonly;
        case T_struct:
            return ((const struct struct_value_t *)v)->readonly;
        case T_bytes:
            return ((const struct bytes_value_t *)v)->readonly;
        case T_tensor:
            return ((const struct tensor_value_t *)v)->readonly;
        case T_userdata:
            return ((const struct userdata_value_t *)v)->readonly;
        default:
            return false;
    }
}

void value_set_readonly(struct value_t *v, bool readonly) {
    if (!v)
        return;
    switch (v->type) {
        case T_list:
            ((struct list_value_t *)v)->readonly = readonly;
            break;
        case T_dict:
            ((struct dict_value_t *)v)->readonly = readonly;
            break;
        case T_struct:
            ((struct struct_value_t *)v)->readonly = readonly;
            break;
        case T_bytes:
            ((struct bytes_value_t *)v)->readonly = readonly;
            break;
        case T_tensor:
            ((struct tensor_value_t *)v)->readonly = readonly;
            break;
        case T_userdata:
            ((struct userdata_value_t *)v)->readonly = readonly;
            break;
        default:
            break;
    }
}

void value_mark_readonly(struct value_t *v) {
    value_set_readonly(v, true);
}

void value_thaw_for_store(struct value_t *v) {
    if (!v || v->type == T_userdata)
        return;
    value_set_readonly(v, false);
}

void value_propagate_readonly(const struct value_t *parent,
                              struct value_t *result) {
    if (!parent || !result)
        return;
    if (value_is_readonly(parent)) {
        value_set_readonly(result, true);
    } else if (result->type != T_userdata) {
        /* A value wrapper copied out of a mutable container is owned by the
         * reader; stale view bits from a previous const copy do not apply. */
        value_set_readonly(result, false);
    }
}

void freeval(struct value_t *v) {
    if (!v) return;
    const bool stats = ski_value_stats_enabled;
    if (stats)
        value_stats_note_free((int)v->type);
    if (v->type == T_int) {
        struct int_value_t *integer = (struct int_value_t *)v;
        if (!integer->interned) {
            if (free_int_count < MAX_FREE_INTS) {
                integer->value =
                    reinterpret_cast<long long>(free_int_head);
                free_int_head = integer;
                ++free_int_count;
                if (stats)
                    value_stats_note_pool_recycle(kPoolInt, false);
            } else {
                delete integer;
                if (stats)
                    value_stats_note_pool_recycle(kPoolInt, true);
            }
        }
        return;
    }
    if (free_depth > 1000)
        return; /* avoid C++ stack overflow on very deep values */
    free_depth_guard guard;
    if (stats) {
        switch (v->type) {
            case T_string: {
                struct string_value_t *s = (struct string_value_t *)v;
                if (s->storage)
                    value_stats_note_shared_release(T_string);
                break;
            }
            case T_bytes: {
                struct bytes_value_t *s = (struct bytes_value_t *)v;
                if (s->value.storage)
                    value_stats_note_shared_release(T_bytes);
                break;
            }
            case T_tensor: {
                struct tensor_value_t *s = (struct tensor_value_t *)v;
                if (s->value.storage)
                    value_stats_note_shared_release(T_tensor);
                break;
            }
            case T_list: {
                struct list_value_t *s = (struct list_value_t *)v;
                if (s->payload)
                    value_stats_note_shared_release(T_list);
                break;
            }
            case T_dict: {
                struct dict_value_t *s = (struct dict_value_t *)v;
                if (s->payload)
                    value_stats_note_shared_release(T_dict);
                break;
            }
            case T_func: {
                struct func_value_t *f = (struct func_value_t *)v;
                const unsigned long long count =
                    (f->def ? 1ull : 0ull) + f->type_args.size();
                if (count)
                    value_stats_note_shared_release(T_func, count);
                if (f->def)
                    value_stats_tls.fn_def_ref_release++;
                break;
            }
            case T_native: {
                struct native_function_value *n =
                    (struct native_function_value *)v;
                if (n->owner)
                    value_stats_note_shared_release(T_native);
                break;
            }
            case T_userdata: {
                struct userdata_value_t *u = (struct userdata_value_t *)v;
                if (u->data)
                    value_stats_note_shared_release(T_userdata);
                break;
            }
            case T_struct: {
                struct struct_value_t *s = (struct struct_value_t *)v;
                if (s->payload)
                    value_stats_note_shared_release(T_struct);
                break;
            }
            case T_enum: {
                struct enum_value_t *e = (struct enum_value_t *)v;
                if (e->payload)
                    value_stats_note_shared_release(T_enum);
                break;
            }
            case T_deque: {
                struct deque_value_t *d = (struct deque_value_t *)v;
                if (d->payload)
                    value_stats_note_shared_release(T_deque);
                break;
            }
            case T_heap: {
                struct heap_value_t *h = (struct heap_value_t *)v;
                if (h->payload)
                    value_stats_note_shared_release(T_heap);
                break;
            }
            case T_set: {
                struct set_value_t *s = (struct set_value_t *)v;
                if (s->payload)
                    value_stats_note_shared_release(T_set);
                break;
            }
            case T_method: {
                struct method_value_t *m = (struct method_value_t *)v;
                const unsigned long long count =
                    (m->method ? 1ull : 0ull) + m->type_args.size();
                if (count)
                    value_stats_note_shared_release(T_method, count);
                break;
            }
            default:
                break;
        }
    }
    switch (v->type) {
        case T_int:
            break;
        case T_float:
            delete (struct float_value_t *)v;
            break;
        case T_bool:
            /* newboolval returns one of two process-wide singletons. */
            break;
        case T_string: {
            free_string_values.recycle((struct string_value_t *)v);
            break;
        }
        case T_char: {
            struct char_value_t *ch = (struct char_value_t *)v;
            struct char_value_table &table = char_values();
            if (ch < &table.values[0] ||
                ch >= &table.values[256])
                delete ch;
            break;
        }
        case T_byte:
            /* newbyteval returns one of the 256 singleton byte values. */
            break;
        case T_bytes:
            delete (struct bytes_value_t *)v;
            break;
        case T_tensor:
            delete (struct tensor_value_t *)v;
            break;
        case T_list:
            free_list_values.recycle((struct list_value_t *)v);
            break;
        case T_dict:
            free_dict_values.recycle((struct dict_value_t *)v);
            break;
        case T_func:
            recycle_func_value((struct func_value_t *)v);
            break;
        case T_builtin: {
            struct builtin_value_t *builtin = (struct builtin_value_t *)v;
            freeval(builtin->receiver);
            delete builtin;
            break;
        }
        case T_native:
            delete (struct native_function_value *)v;
            break;
        case T_userdata:
            delete (struct userdata_value_t *)v;
            break;
        case T_error:
            delete (struct error_value_t *)v;
            break;
        case T_result: {
            struct result_value_t *r = (struct result_value_t *)v;
            freeval(r->value);
            freeval(r->error);
            delete r;
            break;
        }
        case T_struct:
            recycle_struct_value((struct struct_value_t *)v);
            break;
        case T_enum:
            recycle_enum_value((struct enum_value_t *)v);
            break;
        case T_deque:
            delete (struct deque_value_t *)v;
            break;
        case T_heap:
            delete (struct heap_value_t *)v;
            break;
        case T_set:
            delete (struct set_value_t *)v;
            break;
        case T_method: {
            struct method_value_t *method = (struct method_value_t *)v;
            freeval(method->receiver);
            delete method;
            break;
        }
        case T_null:
            /* newnull returns a process-wide singleton. */
            break;
        case T_return:
            delete v;
            break;
        case T_break:
        case T_continue:
        case T_goto: {
            struct control_value_t *c = (struct control_value_t *)v;
            std::free(c->label);
            delete c;
            break;
        }
        default:
            break;
    }
}

const char *typename_of(const struct value_t *v) {
    if (!v) return "null";
    switch (v->type) {
        case T_int: return "int";
        case T_float: return "float";
        case T_bool: return "bool";
        case T_string: return "string";
        case T_char: return "char";
        case T_byte: return "byte";
        case T_bytes: return "bytes";
        case T_tensor: return "tensor";
        case T_list: return "list";
        case T_dict: return "dict";
        case T_func: return "function";
        case T_builtin: return "builtin";
        case T_userdata: {
            const struct userdata_value_t *u = (const struct userdata_value_t *)v;
            return u->meta ? u->meta->name : "userdata";
        }
        case T_result: return "result";
        case T_error: return "error";
        case T_struct: {
            const struct struct_value_t *s = (const struct struct_value_t *)v;
            return s->def ? s->def->name.c_str() : "struct";
        }
        case T_enum: {
            const struct enum_value_t *e = (const struct enum_value_t *)v;
            return e->def ? e->def->name.c_str() : "enum";
        }
        case T_deque: return "deque";
        case T_heap: return "heap";
        case T_set: return "set";
        case T_method: return "method";
        case T_null: return "null";
        case T_class: return "class";
        case T_return: return "return";
        case T_break: return "break";
        case T_continue: return "continue";
        case T_goto: return "goto";
        default: return "unknown";
    }
}

static std::string format_double(double d) {
    if (std::isnan(d))
        return std::signbit(d) ? "-nan" : "nan";
    if (std::isinf(d))
        return d < 0 ? "-inf" : "inf";

    char buf[64];
    for (int precision = 15; precision <= 17; ++precision) {
        std::snprintf(buf, sizeof buf, "%.*g", precision, d);
        if (std::strtod(buf, NULL) == d)
            break;
    }

    std::string s(buf);
    if (s.find_first_of(".eE") == std::string::npos)
        s += ".0";
    return s;
}

std::string value_to_string(const struct value_t *v) {
    if (!v) return "null";
    if (render_depth > 100)
        return "...";
    render_depth_guard guard;
    switch (v->type) {
        case T_int:
            return std::to_string(((const struct int_value_t *)v)->value);
        case T_float:
            return format_double(((const struct float_value_t *)v)->value);
        case T_bool:
            return ((const struct bool_value_t *)v)->value ? "true" : "false";
        case T_string: {
            const char *s = ((const struct string_value_t *)v)->value;
            return s ? s : "";
        }
        case T_char: {
            std::string out;
            if (!utf8_encode(((const struct char_value_t *)v)->value, out))
                return "<char>";
            return out;
        }
        case T_byte:
            return std::to_string(((const struct byte_value_t *)v)->value);
        case T_bytes: {
            const struct bytes_value_t *b = (const struct bytes_value_t *)v;
            return "<bytes: " + std::to_string(b->value.size()) + ">";
        }
        case T_tensor: {
            const struct tensor_value_t *t =
                (const struct tensor_value_t *)v;
            if (!t->value.read())
                return "<tensor>";
            return tensor_to_string(*t->value.read());
        }
        case T_list: {
            const struct list_value_t *l = (const struct list_value_t *)v;
            /* Frozen lists are tuples / pairs; keep their constructor
             * spelling distinct from ordinary lists. */
            const bool tuple = l->payload && l->payload->frozen;
            std::string out = tuple ? "(" : "[";
            for (size_t i = 0; i < l->payload->items.size(); ++i) {
                if (i) out += ", ";
                out += value_to_string(l->payload->items[i]);
            }
            if (tuple && l->payload->items.size() == 1)
                out += ",";
            out += tuple ? ")" : "]";
            return out;
        }
        case T_dict: {
            const struct dict_value_t *d = (const struct dict_value_t *)v;
            std::string out = "{";
            for (size_t i = 0; i < d->payload->items.size(); ++i) {
                if (i) out += ", ";
                out += value_to_string(d->payload->items[i].first);
                out += ": ";
                out += value_to_string(d->payload->items[i].second);
            }
            out += "}";
            return out;
        }
        case T_func:
            return "<function>";
        case T_builtin:
            return ((const struct builtin_value_t *)v)->receiver
                       ? "<builtin method>"
                       : "<builtin>";
        case T_native:
            return "<native>";
        case T_userdata: {
            const struct userdata_value_t *u = (const struct userdata_value_t *)v;
            if (u->meta && u->meta->describe)
                return u->meta->describe(u->data.get());
            return "<userdata>";
        }
        case T_error:
            return ((const struct error_value_t *)v)->message;
        case T_result: {
            const struct result_value_t *r =
                (const struct result_value_t *)v;
            if (r->ok)
                return "ok(" + value_to_string(r->value) + ")";
            return "err(" + value_to_string(r->error) + ")";
        }
        case T_struct: {
            const struct struct_value_t *s = (const struct struct_value_t *)v;
            if (!s->def || !s->payload)
                return "<struct>";
            if (s->def->fields.empty())
                return s->def->name + " {}";
            std::string out = s->def->name + " { ";
            for (size_t i = 0; i < s->def->fields.size(); ++i) {
                if (i) out += ", ";
                out += s->def->fields[i].name;
                out += ": ";
                out += (i < s->payload->fields.size())
                           ? value_to_string(s->payload->fields[i])
                           : "null";
            }
            out += " }";
            return out;
        }
        case T_enum: {
            const struct enum_value_t *e = (const struct enum_value_t *)v;
            if (!e->def || !e->payload)
                return "<enum>";
            if (e->variant < 0 ||
                (size_t)e->variant >= e->def->variants.size())
                return "<enum>";
            const struct variant_def &variant =
                e->def->variants[(size_t)e->variant];
            std::string out = e->def->name + "." + variant.name;
            if (variant.fields.empty())
                return out;
            out += " { ";
            for (size_t i = 0; i < variant.fields.size(); ++i) {
                if (i) out += ", ";
                out += variant.fields[i].name;
                out += ": ";
                out += (i < e->payload->fields.size())
                           ? value_to_string(e->payload->fields[i])
                           : "null";
            }
            out += " }";
            return out;
        }
        case T_deque: {
            const struct deque_value_t *d = (const struct deque_value_t *)v;
            std::vector<value_t *> items;
            deque_items_in_order(d->payload.get(), items);
            std::string out = "deque([";
            for (size_t i = 0; i < items.size(); ++i) {
                if (i) out += ", ";
                out += value_to_string(items[i]);
            }
            out += "])";
            return out;
        }
        case T_heap: {
            const struct heap_value_t *h = (const struct heap_value_t *)v;
            std::vector<value_t *> items;
            heap_items_level_order(h->payload.get(), items);
            std::string out = "heap([";
            for (size_t i = 0; i < items.size(); ++i) {
                if (i) out += ", ";
                out += value_to_string(items[i]);
            }
            out += "])";
            return out;
        }
        case T_set: {
            const struct set_value_t *s = (const struct set_value_t *)v;
            std::vector<value_t *> items;
            set_values_in_order(s->payload.get(), items);
            std::string out = "set([";
            for (size_t i = 0; i < items.size(); ++i) {
                if (i) out += ", ";
                out += value_to_string(items[i]);
            }
            out += "])";
            return out;
        }
        case T_method:
            return "<method>";
        case T_null:
            return "null";
        case T_class:
            return "<class>";
        case T_return:
            return "<return>";
        case T_break:
            return "<break>";
        case T_continue:
            return "<continue>";
        case T_goto:
            return "<goto>";
        default:
            return "<unknown>";
    }
}

void printvalue(struct value_t *v) {
    std::string s = value_to_string(v);
    std::fputs(s.c_str(), stdout);
    note_stdout_bytes_locked(s.data(), s.size());
}

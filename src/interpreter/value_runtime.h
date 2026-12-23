#ifndef SKI_VALUE_RUNTIME_H
#define SKI_VALUE_RUNTIME_H

#include "builtin_methods.h"
#include "symbol.h"
#include "valuetype.h"

#include <string>
#include <vector>

struct type_constraint;

namespace ski {
namespace bc {
struct MemberCacheEntry;
struct IndexWriteCacheEntry;
}
}

/* Source locations for fused read-modify-write index operations. */
struct index_diag_locs {
    int read_line = 0;
    int read_column = 0;
    int write_line = 0;
    int write_column = 0;
};

/* Builtin method receiver category of a runtime value. */
builtin_receiver builtin_receiver_for_value(const struct value_t *value);
struct value_t *read_member_cached(struct value_t *container,
                                   const char *name,
                                   ski::bc::MemberCacheEntry *cache,
                                   int *cache_status = nullptr);
struct value_t *read_member_value(struct value_t *container,
                                  struct value_t *index,
                                  bool field_access = false);
struct value_t *default_value_for_type(const struct type_constraint *type);
struct value_t *assign_symbol_value(const char *name,
                                    struct value_t *value);
struct value_t *assign_symbol_value_consumed(const char *name,
                                             struct value_t *value);
struct value_t *assign_symbol_value_exact(const char *name,
                                          struct value_t *value);
struct value_t *assign_symbol_value_exact_consumed(const char *name,
                                                   struct value_t *value);
struct value_t *compound_symbol_value(const char *name, int op,
                                      struct value_t *value);
struct value_t *increment_symbol_value(const char *name, int delta,
                                       bool prefix);
struct value_t *assign_symbol_direct(struct symbol *sym,
                                     struct value_t *value);
struct value_t *assign_symbol_direct_consumed(struct symbol *sym,
                                              struct value_t *value);
struct value_t *assign_symbol_direct_exact(struct symbol *sym,
                                           struct value_t *value);
struct value_t *assign_symbol_direct_exact_consumed(struct symbol *sym,
                                                    struct value_t *value);
struct value_t *compound_symbol_direct(struct symbol *sym, int op,
                                       struct value_t *value);
struct value_t *compound_symbol_direct_consumed(struct symbol *sym, int op,
                                                struct value_t *value);
struct value_t *increment_symbol_direct(struct symbol *sym, int delta,
                                        bool prefix);
struct value_t *increment_symbol_direct_consumed(struct symbol *sym,
                                                 int delta, bool prefix);
struct value_t *assign_index_symbol(
    struct symbol *base, const char *base_name,
    std::vector<struct value_t *> &indices,
    const std::vector<bool> &fields, const std::vector<bool> &slices,
    struct value_t *value);
/* Single-step write path that avoids temporary index/field vectors; consumes
 * `index` and `value`. */
struct value_t *assign_single_index_symbol(
    struct symbol *base, const char *base_name, struct value_t *index,
    bool field_access, bool slice_access, struct value_t *value,
    bool duplicate, bool exact = false);
/* Single-step write whose lone index is a borrowed compile-time constant.
 * Consumes `value` but not `key`. */
struct value_t *assign_index_const_symbol(
    struct symbol *base, const char *base_name, const struct value_t *key,
    bool field_access, bool slice_access, struct value_t *value,
    bool duplicate, ski::bc::IndexWriteCacheEntry *cache,
    bool exact = false);
struct value_t *compound_index_const_symbol(
    struct symbol *base, const char *base_name, int op,
    const struct value_t *key, bool field_access, struct value_t *value,
    bool duplicate, ski::bc::IndexWriteCacheEntry *cache,
    const index_diag_locs *locs);
struct value_t *increment_index_const_symbol(
    struct symbol *base, const char *base_name, int delta, bool prefix,
    const struct value_t *key, bool field_access, bool duplicate,
    ski::bc::IndexWriteCacheEntry *cache);
struct value_t *compound_single_index_symbol(
    struct symbol *base, const char *base_name, int op,
    struct value_t *index, bool field_access, struct value_t *value,
    const index_diag_locs *locs);
struct value_t *increment_single_index_symbol(
    struct symbol *base, const char *base_name, int delta, bool prefix,
    struct value_t *index, bool field_access);
/*
 * Fast path for a single non-field write into a dictionary
 * (`dict[key] = value`).  Consumes `key` and `value` and returns a new
 * reference to the stored value, or NULL after reporting an error.
 */
struct value_t *assign_dict_index_fast(struct value_t *container,
                                       struct value_t *key,
                                       struct value_t *value,
                                       bool duplicate);
struct value_t *compound_index_symbol(
    struct symbol *base, const char *base_name, int op,
    std::vector<struct value_t *> &indices,
    const std::vector<bool> &fields, struct value_t *value,
    const index_diag_locs *locs);
struct value_t *increment_index_symbol(
    struct symbol *base, const char *base_name, int delta, bool prefix,
    std::vector<struct value_t *> &indices,
    const std::vector<bool> &fields);

/* Captured `&self` receiver values.  A call-site token is published on
 * normal return and consumed by the following StoreBack opcode; wrapper
 * tokens are published by _inout.finish. */
std::shared_ptr<struct inout_token> inout_token_make(
    bool caller_owned = false);
void inout_token_publish(const std::shared_ptr<struct inout_token> &token);
void inout_token_publish_move(std::shared_ptr<struct inout_token> &token);
bool inout_token_store(const std::shared_ptr<struct inout_token> &token,
                       struct value_t *self_value);
/* JIT call-site pending tokens live in a thread_state stack slot and are
 * transferred to the result stack when published, avoiding shared_ptr
 * refcount traffic on the synchronous &self fast path. */
bool inout_token_store_pending(std::shared_ptr<struct inout_token> &token,
                               struct value_t *self_value);
bool inout_token_store_owned_pending(std::shared_ptr<struct inout_token> &token,
                                     struct value_t *owned_value);
/* Takes ownership of `owned_value`; used when the returning frame can move
 * its receiver slot instead of duplicating it. */
bool inout_token_store_owned(const std::shared_ptr<struct inout_token> &token,
                             struct value_t *owned_value);
bool inout_top_is(const std::shared_ptr<struct inout_token> &token);
struct value_t *inout_take_for_store_back();

struct value_t *do_compare(int op, struct value_t *left,
                           struct value_t *right);
struct value_t *apply_binary_value(int op, struct value_t *left,
                                   struct value_t *right);
struct value_t *apply_unary_negate(struct value_t *value);
struct value_t *apply_compound_value(int op, struct value_t *old,
                                     struct value_t *rhs);
struct value_t *apply_increment(struct value_t *v, int delta);
struct value_t *new_int_checked(__int128 n);
/* Exact integer power; `exponent` must be non-negative.  Reports overflow. */
struct value_t *apply_integer_power(long long base, long long exponent);
/* Reject `**=` with a negative exponent when the target has explicit int type. */
bool power_rejects_negative_target(const struct type_constraint *type,
                                   const char *name,
                                   const struct value_t *value);

bool validate_type_constraint(const struct type_constraint *type);
bool validate_field_type_constraint(const struct type_constraint *type);

/*
 * Upvalue cell access shared by the VM and the JIT.  Cells either point at a
 * live frame slot (`slot`) or own a closed value (`value`).
 */
struct value_t *upvalue_cell_value(const struct upvalue_cell *cell);
struct value_t *upvalue_load(const struct upvalue_cell *cell);
struct value_t *upvalue_store(struct upvalue_cell *cell,
                              struct value_t *value);
struct value_t *upvalue_store_exact(struct upvalue_cell *cell,
                                    struct value_t *value);
struct value_t *upvalue_compound(struct upvalue_cell *cell, int op,
                                 struct value_t *value);
struct value_t *upvalue_incdec(struct upvalue_cell *cell, int delta,
                               bool prefix);
/* Detach an open cell from its frame slot, moving the value into the cell. */
void close_upvalue_cell(struct upvalue_cell &cell);

bool switch_value_supported(const struct value_t *value);
bool validate_function_params(const char *name, struct symlist *params);
const char *import_binding_name(const char *path);

#endif

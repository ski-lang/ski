#ifndef SKI_VALUE_RUNTIME_H
#define SKI_VALUE_RUNTIME_H

#include "symbol.h"
#include "valuetype.h"

#include <string>
#include <vector>

struct type_constraint;

struct value_t *read_member_value(struct value_t *container,
                                  struct value_t *index,
                                  bool field_access = false);
struct value_t *default_value_for_type(const struct type_constraint *type);
struct value_t *assign_symbol_value(const char *name,
                                    struct value_t *value);struct value_t *compound_symbol_value(const char *name, int op,
                                      struct value_t *value);
struct value_t *increment_symbol_value(const char *name, int delta,
                                       bool prefix);
struct value_t *assign_symbol_direct(struct symbol *sym,
                                     struct value_t *value);
struct value_t *compound_symbol_direct(struct symbol *sym, int op,
                                       struct value_t *value);
struct value_t *increment_symbol_direct(struct symbol *sym, int delta,
                                        bool prefix);
struct value_t *assign_index_symbol(
    struct symbol *base, const char *base_name,
    std::vector<struct value_t *> &indices,
    const std::vector<bool> &fields, struct value_t *value);
/*
 * Fast path for a single non-field write into a dictionary
 * (`dict[key] = value`).  Consumes `key` and `value` and returns a new
 * reference to the stored value, or NULL after reporting an error.
 */
struct value_t *assign_dict_index_fast(struct value_t *container,
                                       struct value_t *key,
                                       struct value_t *value);
struct value_t *compound_index_symbol(
    struct symbol *base, const char *base_name, int op,
    std::vector<struct value_t *> &indices,
    const std::vector<bool> &fields, struct value_t *value);
struct value_t *increment_index_symbol(
    struct symbol *base, const char *base_name, int delta, bool prefix,
    std::vector<struct value_t *> &indices,
    const std::vector<bool> &fields);

/* Captured `&self` receiver values, pushed on normal return and consumed by
 * the call site's StoreBack opcode. */
std::shared_ptr<struct inout_token> inout_token_make(
    struct value_t **slot);
void inout_token_set_pending(std::shared_ptr<struct inout_token> token);
std::shared_ptr<struct inout_token> inout_token_take_pending();
bool inout_token_store(const std::shared_ptr<struct inout_token> &token,
                       struct value_t *self_value);
size_t inout_dest_mark();
void inout_dest_push(struct value_t **slot);
int inout_dest_pop(size_t mark);
bool inout_dest_store(struct value_t *value);
size_t inout_mark();
void inout_drain_to(size_t mark);
uint64_t inout_begin();
void inout_fill(struct value_t *self_value);
struct value_t *inout_take(uint64_t token);
struct value_t *inout_take_top();

struct value_t *do_compare(int op, struct value_t *left,
                           struct value_t *right);
struct value_t *apply_binary_value(int op, struct value_t *left,
                                   struct value_t *right);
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

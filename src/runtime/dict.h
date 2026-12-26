#ifndef SKI_DICT_H
#define SKI_DICT_H

#include "valuetype.h"

#include <cstdint>

bool dict_key_allowed(const struct value_t *key);
const char *dict_key_error();
std::uint64_t dict_key_hash(const struct value_t *key);
bool dict_key_equals(const struct value_t *a, const struct value_t *b);
int dict_find_index(const struct dict_value_t *dict,
                    const struct value_t *key);
/* Direct string-key lookup without ref unwrapping/lazy member handling. */
int dict_find_index_string_fast(const struct dict_value_t *dict,
                                const struct value_t *key);
void dict_append_item(struct dict_value_t *dict, struct value_t *key,
                      struct value_t *value);
/* Batch literal builder variant: does not bump the list version; the caller
 * must call items.touch() once after the batch is complete. */
void dict_append_item_unversioned(struct dict_value_t *dict,
                                  struct value_t *key,
                                  struct value_t *value);
void dict_invalidate_index(struct dict_value_t *dict);

#endif

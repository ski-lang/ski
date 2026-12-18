#ifndef _SYMBOL_H_
#define _SYMBOL_H_
#include <cstdarg>
#include "valuetype.h"
extern int yylineno;
void yyerror(const char *s, ...);
void yyerror_v(const char *s, va_list ap);

enum type_constraint_kind {
    TYPE_ANY,
    TYPE_INT,
    TYPE_FLOAT,
    TYPE_NUMBER,
    TYPE_BOOL,
    TYPE_STRING,
    TYPE_CHAR,
    TYPE_BYTE,
    TYPE_BYTES,
    TYPE_LIST,
    TYPE_DICT,
    TYPE_DEQUE,
    TYPE_HEAP,
    TYPE_SET,
    TYPE_FUNCTION,
    TYPE_BUILTIN,
    TYPE_CALLABLE,
    TYPE_NULL,
    /* Static-only "no successful value"; runtime value is null. */
    TYPE_VOID,
    TYPE_USERDATA,
    TYPE_RESULT,
    TYPE_ERROR,
    TYPE_NAMED,
    /* Typed handles.  `name`/`source` describe the inner target type. */
    TYPE_REF,
    TYPE_WEAK,
    TYPE_INVALID,
    /* Static-only type variable used by builtin polymorphic signatures. */
    TYPE_VAR,
    /* Static-only wrapper for task results and generator streams. */
    TYPE_TASK,
    TYPE_GENERATOR,
    /* Static-only opaque userdata categories. */
    TYPE_SOCKET,
    TYPE_LISTENER,
    TYPE_UDP_SOCKET,
    TYPE_WEBSOCKET,
    TYPE_STREAM,
    TYPE_FILE,
    /* Static-only pair and union types. */
    TYPE_PAIR,
    TYPE_UNION,
    TYPE_INTERSECTION,
    TYPE_TUPLE,
    /* Concrete network handles; names match runtime userdata names. */
    TYPE_TCP_SOCKET,
    TYPE_TCP_LISTENER,
    /* Concrete worker / thread handles; names match the runtime userdata
     * names so a value can be checked by either static category or by its
     * concrete identity. */
    TYPE_WORKER_POOL,
    TYPE_WORKER_JOB,
    TYPE_THREAD,
    TYPE_THREAD_MESSAGE,
    TYPE_THREAD_ENDPOINT,
    TYPE_THREAD_POOL,
    TYPE_THREAD_FUTURE,
    /* Static-only capabilities matched through native_type markers. */
    TYPE_ENDPOINT,
    TYPE_JOB,
    /* Concrete process handles and the process lifecycle capability. */
    TYPE_PROCESS,
    TYPE_PROCESS_IO,
    TYPE_PROCESS_PIPE,
    TYPE_PROCESS_HANDLE,
    /* Concrete file watcher handle returned by std.fs.watch. */
    TYPE_FS_WATCHER,
    /* Built-in copy-on-write tensor value. */
    TYPE_TENSOR
};

/* Opaque matcher for `detail` type graphs (union / intersection members).
 * The interpreter installs it; runtimes without one keep the loose check. */
using type_detail_match_fn = bool (*)(const void *detail,
                                     const struct value_t *value);
void set_type_detail_matcher(type_detail_match_fn matcher);
type_detail_match_fn type_detail_matcher();

struct type_constraint {
    enum type_constraint_kind kind;
    /* Interned; used by TYPE_NAMED and the inner type of ref/weak. */
    const char *name;
    const char *source;
    bool nullable;
    /*
     * Runtime arity for pair/tuple constraints; zero means "not fixed" (or
     * not applicable).  The runtime cannot inspect the static detail graph,
     * so this small piece of shape information is copied onto the
     * constraint itself.
     */
    int arity = 0;
    /*
     * Static-checker metadata.  Both pointers are interned and non-owning;
     * the runtime never interprets detail and only uses display for
     * diagnostics/meta output.  Plain annotations leave them NULL.
     */
    const char *display = NULL;
    const void *detail = NULL;
};

struct symbol {
    char *name;
    size_t name_len;
    struct value_t *val;
    struct type_constraint type;
    bool exported;
    bool is_const;
    /* True for a parameter bound without a value while evaluating defaults. */
    bool is_uninitialized;
    /* Stable index in scope_context::global_slots, or UINT32_MAX. */
    uint32_t global_slot = UINT32_MAX;
    /* True when a scope owns this symbol and will free it on pop. */
    bool scope_owned = false;
};

struct symlist {
    struct symbol *sym;
    struct type_constraint *type;
    struct symlist *next;
    bool variadic;
    /* True for an `&self` inout receiver. */
    bool inout_receiver;
    /* Static owner type of an `&self` receiver (interned).  The runtime type
     * stays unconstrained so both T and ref T values bind. */
    const char *receiver_type_name;
    const char *receiver_type_source;
    /* True when this parameter has a default expression. */
    bool has_default;
    /* True when this parameter has a destructuring pattern. */
    bool has_pattern;
};

struct symbol *newsym(const char *name);
struct symlist *newsymlist(struct symbol *sym, struct type_constraint *type,
                           struct symlist *next, bool variadic = false);
void symlistfree(struct symlist *sl);

struct type_constraint *new_type_constraint(enum type_constraint_kind kind);
struct type_constraint *new_named_type_constraint(const char *name,
                                                  const char *source);
void type_constraint_assign(struct type_constraint *dst,
                            const struct type_constraint *src);
void type_constraint_set_any(struct type_constraint *dst);

/* Built-in type names accepted in annotations, including aliases such as
 * str -> string and func -> function. */
bool type_constraint_kind_for_builtin_name(const char *name,
                                           enum type_constraint_kind &kind);
const char *type_constraint_canonical_builtin_name(const char *name);
void free_type_constraint(struct type_constraint *type);
bool type_constraint_matches(const struct type_constraint *type,
                             const struct value_t *value,
                             bool deref_ref = false);
bool type_constraint_equal(const struct type_constraint *a,
                           const struct type_constraint *b);
const char *type_constraint_name(const struct type_constraint *type);

#endif
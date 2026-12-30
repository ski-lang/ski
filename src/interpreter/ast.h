#ifndef _AST_H_
#define _AST_H_
#include "symbol.h"
#include "builtin_ids.h"
#include "valuetype.h"

#include <cstdint>
#include <vector>

struct generic_type_arg;

extern int yylineno;
void yyerror(const char *s,...);

/* AST node tags introduced by match/enum/destructuring.
 *
 * The parser still uses single-character tags for historical reasons; keep
 * this table in sync with ast.cpp's treefree and eval.cpp's dispatch.
 *
 *   '7'  match expression
 *   '8'  match arm
 *   '9'  literal pattern
 *   'e'  binding pattern (name == NULL is a wildcard)
 *   'h'  container pattern (name == NULL: dict; name != NULL: struct/enum)
 *   'z'  list pattern
 *   ':'  rest pattern
 *   '@'  as-pattern (whole-value binding)
 *   '`'  destructuring declaration
 *   '<'  enum declaration
 *   '>'  enum variant
 *   '?'  enum literal
 */
constexpr int NODE_MATCH = '7';
constexpr int NODE_MATCH_ARM = '8';
constexpr int NODE_PATTERN_LITERAL = '9';
constexpr int NODE_PATTERN_BINDING = 'e';
constexpr int NODE_PATTERN_CONTAINER = 'h';
constexpr int NODE_PATTERN_LIST = 'z';
constexpr int NODE_PATTERN_REST = ':';
constexpr int NODE_PATTERN_AS = '@';
constexpr int NODE_PATTERN_NEVER = '#';
constexpr int NODE_PATTERN_TYPE = 0x100;
constexpr int NODE_PATTERN_OR = 0x101;
constexpr int NODE_PATTERN_RANGE = 0x102;
constexpr int NODE_PATTERN_TUPLE = 0x103;
constexpr int NODE_CAST = 0x110;
constexpr int NODE_TUPLE = 0x120;
constexpr int NODE_DESTRUCTURE = '`';
constexpr int NODE_ENUM_DECL = '<';
constexpr int NODE_ENUM_VARIANT = '>';
constexpr int NODE_ENUM_LITERAL = '?';
constexpr int NODE_INCLUDE = 0x130;
constexpr int NODE_GOTO = 0x140;
constexpr int NODE_FUNCTION_BODY = 0x142;
constexpr int NODE_OPTIONAL_CHAIN = 0x150;
constexpr int NODE_REF_TARGET = 0x151;
constexpr int NODE_BRACKET_APPLY = 0x152;
/* export NAME; re-exports an imported binding under the same name. */
constexpr int NODE_GENERIC_APPLY = 0x1A0;
constexpr int NODE_EXPORT_NAME = 0x190;
/* Deferred macro call stored inside a user macro template body.  It is
 * expanded before typechecking and never reaches the runtime. */
constexpr int NODE_USER_MACRO_CALL = 0x160;
/* Explicit `type(...)` argument at a macro call site.  This node never reaches
 * typechecking; the expander consumes it as a type fragment. */
constexpr int NODE_MACRO_TYPE_ARG = 0x170;
constexpr int NODE_BINARY_USHR = 0x180;
constexpr int BRACKET_SUFFIX_NONE = 0;
constexpr int BRACKET_SUFFIX_CALL = 1;
constexpr int BRACKET_SUFFIX_STRUCT = 2;
constexpr int BRACKET_SUFFIX_ENUM = 3;


struct ast {
    int nodetype;
    int line;
    int column;
    struct ast *l;
    struct ast *r;
};

/* Typechecker result attached to expression nodes that the compiler later
 * inspects for static slot/declaration inference.  `type` is an interned
 * ski::typecheck::TypeNode pointer (stored as void* to keep ast.h free of
 * frontend header dependencies).  Proven is a closed exact static type;
 * Hint is best-effort precision that must never remove runtime checks. */
enum ast_type_fact_confidence : std::uint8_t {
    AST_TYPE_FACT_NONE = 0,
    AST_TYPE_FACT_HINT = 1,
    AST_TYPE_FACT_PROVEN = 2,
};

struct ast_type_fact {
    const void *type = nullptr;
    std::uint8_t confidence = AST_TYPE_FACT_NONE;
};

struct source_span {
    int start_line;
    int start_column;
    int end_line;
    int end_column;
};

struct bracket_apply_node {
    int nodetype;
    int line;
    int column;
    struct ast *base;
    struct source_span span;
    int suffix;
    struct ast *suffix_value;
};

struct index_node {
    int nodetype;
    int line;
    int column;
    struct ast *l;
    struct ast *r;
    struct source_span span;
    struct ast_type_fact static_result;
};

/* Explicit `f<T>` / `Type<T>` application.  Kept separate from indexing so
 * brackets never need generic-vs-index disambiguation in the AST. */
struct generic_apply_node {
    int nodetype;
    int line;
    int column;
    struct ast *l;  /* callee / generic type expression */
    struct ast *r;  /* always NULL, keeps binary-node layout */
    struct source_span span;
    /* Generic type arguments are parsed once by the parser and owned here so
     * typechecking never has to recover them from the original source text. */
    struct generic_type_arg *type_args;
    char *type_args_error;
};

struct user_macro_call_node {
    int nodetype;
    int line;
    int column;
    /* Non-NULL only for postfix macro calls; it is the expression to which the
     * callee macro is applied and is bound to `#recv` in the template. */
    struct ast *receiver;
    struct ast *callee;
    struct ast *args;
    struct ast *block;
    int generator;
};

struct macro_type_arg_node {
    int nodetype;
    int line;
    int column;
    struct type_constraint *type;
};

struct fnret {
    int nodetype;
    int line;
    int column;
    struct ast *v;
    /* Static-check marker: returned expression is a direct reference to a
     * variable whose explicit closed exact type matches the declared return
     * type. */
    unsigned char static_exact;
    /* Same marker where the source trust comes from a compiler-enforced
     * runtime slot type; only VM/JIT bytecode uses it. */
    unsigned char static_enforced_exact;
};

struct nbreak {
    int nodetype;
    int line;
    int column;
    char *label;
};

struct ncontinue {
    int nodetype;
    int line;
    int column;
    char *label;
};

struct goto_node {
    int nodetype;
    int line;
    int column;
    char *name;
};

struct label_node {
    int nodetype;
    int line;
    int column;
    char *name;
    struct ast *stmt;
};

struct control_stmt {
    int nodetype;
    int line;
    int column;
    struct ast *value;
};

struct on_error_node {
    int nodetype;
    int line;
    int column;
    struct ast *call;
    char *name;
    struct ast *body;
};

struct is_node {
    int nodetype;
    int line;
    int column;
    struct ast *value;
    struct type_constraint *type;
};

/* `expr as Type` is a static-only type assertion.  Evaluation and bytecode
 * compilation both treat it as the identity on `value`; the type constraint
 * is consumed by the static checker. */
struct cast_node {
    int nodetype;
    int line;
    int column;
    struct ast *value;
    struct type_constraint *type;
};

/* `a?.b`: evaluate `base` once; when it is null the whole chain is null. */
struct optional_chain_node {
    int nodetype;
    int line;
    int column;
    struct ast *l;
    struct ast *r;
};

/* `a.*`: the whole payload of a ref object, used for target replacement. */
struct ref_target_node {
    int nodetype;
    int line;
    int column;
    struct ast *l;
    struct ast *r;
};

struct spread_node {
    int nodetype;
    int line;
    int column;
    struct ast *value;
};

struct nscope {
    int nodetype;
    int line;
    int column;
    struct ast *ast;
};

struct funcdef {
    int nodetype;
    int line;
    int column;
    char *name;
    /* Source file and package captured when the definition is parsed.  They
     * keep closure metadata stable when a function value is created later
     * from included helpers or another file. */
    char *source;
    char *package;
    struct generic_param *generic_params;
    struct symlist *sl;
    struct ast *ast;
    /* Optional `: type` return annotation, owned by the AST node. */
    struct type_constraint *ret_type;
    int moved; /* body/params transferred to a runtime function value */
    int exported;
    int is_generator;
    /* Set for hidden method bodies so the first parameter keeps method
     * semantics (self is const) when called as an ordinary function. */
    int is_method;
    /* Wrapper of a decorated &self method: the hidden body already published
     * the final receiver, so Return must not capture this wrapper's self. */
    int suppress_inout_capture;
    /*
     * Generated forwarder for a decorated generator method.  The forwarder is
     * a normal function whose result is the generator produced by the
     * decorator chain; the source is only used for static yield/send
     * inference.
     */
    struct funcdef *decorated_generator_source;
    /* Static-only self type for a hidden decorated method body.  The hidden
     * body is bound as an ordinary function, so type checking needs the impl
     * type to infer field and yield/send types. */
    struct type_constraint *method_self_type;
};

struct ufncall {
    int nodetype;
    int line;
    int column;
    struct ast *callee;
    struct ast *args;
    /* `launch f(args)`: start the call on a new fiber and return its task. */
    int launch;
    /* Set when `wait` directly awaits this launch, so the task is observed
     * before it can fail. */
    int awaited;
    /* `wait value` lowered to `value.wait()`; used for diagnostics only. */
    int wait_sugar;
    /* Set by the type checker when an explicit `.wait()` call resolves to
     * a task (or an unknown/generic receiver).  Suspension lint uses this
     * to avoid flagging unrelated user methods named `wait`. */
    int task_wait;
    /* Direct `std.*_async` builtin under launch/await: call the raw
     * task-returning builtin instead of creating an outer fiber. */
    int raw_async;
    /* `receiver.method_in_place(...)` rewritten to a builtin call: store the
     * builtin result back into the receiver. */
    int inplace_method;
    /* Explicit type arguments validated for `f[int](...)`, moved here from
     * the erased bracket expression so the runtime can bind them. */
    struct generic_type_arg *type_args;
    /* Bit i: argument i is a direct reference to an exact typed variable and
     * the callee parameter has the same closed exact type. */
    std::uint64_t static_args = 0;
    /* Same mask for arguments trusted via a compiler-enforced runtime slot
     * type.  Only the VM/JIT backends enforce those slot invariants, so the
     * AST evaluator ignores this mask and keeps its full checks. */
    std::uint64_t static_enforced_args = 0;
    /* Typechecker proof that a plain-name callee resolves to the currently
     * checked function itself.  Used for guarded unboxed self-recursion. */
    unsigned char scalar_self_call = 0;
    /* Typechecker proof that a plain-name callee resolves to another known
     * function.  The compiler embeds its scalar signature for guarded direct
     * scalar calls. */
    const struct function_code *scalar_direct_code = nullptr;
    /* Static result type recorded by the type checker for compiler-side
     * slot/declaration inference.  This is metadata only: runtime checks
     * remain governed by the explicit type annotations and stores. */
    struct ast_type_fact static_result;
};

struct flow {
    int nodetype;
    int line;
    int column;
    struct ast *cond;
    struct ast *tl;
    struct ast *el;
};

struct forloop {
    int nodetype;
    int line;
    int column;
    struct ast *init;
    struct ast *cond;
    struct ast *step;
    struct ast *body;
};

struct forinloop {
    int nodetype;
    int line;
    int column;
    char *name;
    char *value_name;
    struct ast *iterable;
    struct ast *body;
    /* Internal typecheck marker: iterable is a direct builtin range call, so
     * AST/VM/JIT iterate it arithmetically instead of materializing a list. */
    int range_fast;
    long long range_start;
    long long range_length;
    long long range_step;
};

struct switch_node {
    int nodetype;
    int line;
    int column;
    struct ast *expr;
    struct ast *cases;
};

struct case_node {
    int nodetype;
    int line;
    int column;
    struct ast *values;
    struct ast *body;
    struct ast *next;
};

/* Pattern matching nodes.
 *
 * nodetype:
 *   '7' match_node
 *   '8' match_arm
 *   '9' literal pattern      (literal)
 *   'e' binding pattern      (name == NULL => wildcard)
 *   'h' container pattern    (name == NULL => dict; name != NULL => struct)
 *   'z' list pattern         (items)
 *   ':' rest pattern         (name == NULL => ignore rest)
 */
struct pattern_field {
    char *key;                 /* NULL for a rest field */
    char *rest_name;           /* rest binding name, may be NULL */
    struct ast *pattern;       /* NULL for a rest field */
    struct pattern_field *next;
};

struct pattern_node {
    int nodetype;
    int line;
    int column;
    char *name;
    char *source;
    char *variant;
    struct ast *literal;
    struct type_constraint *type;
    long long range_start;
    long long range_end;
    struct pattern_field *fields;
    struct ast *items;
    struct ast *next;
    /* True for a multi-level pattern path such as aa.bb.T or aa.bb.E.A.
     * `name` holds the full visible path and the resolver decides whether it
     * names a struct or an enum variant. */
    bool qualified;
};

struct match_arm {
    int nodetype;
    int line;
    int column;
    struct ast *pattern;
    struct ast *guard;
    struct ast *body;
    struct ast *next;
};

struct match_node {
    int nodetype;
    int line;
    int column;
    struct ast *expr;
    struct ast *arms;
};

struct val {
    int nodetype;
    int line;
    int column;
    value_t *val;
};

struct list_node {
    int nodetype;
    int line;
    int column;
    ast *value;
    ast *next;
};

struct dict_node {
    int nodetype;
    int line;
    int column;
    ast *key;
    ast *value;
    ast *next;
};

struct symdef {
    int nodetype;
    int line;
    int column;
    char *name;
    struct ast *v;
    struct type_constraint *type;
    int exported;
    int is_const;
    /* Static-check marker: initializer is a direct exact typed variable
     * matching the declaration's closed exact type. */
    unsigned char static_exact;
    /* Same marker where the source trust comes from a compiler-enforced
     * runtime slot type; only VM/JIT bytecode uses it. */
    unsigned char static_enforced_exact;
};

struct destructure_node {
    int nodetype;
    int line;
    int column;
    struct ast *pattern;
    struct ast *value;
    int is_const;
};

struct struct_member {
    int nodetype;
    int line;
    int column;
    char *name;
    struct type_constraint *type;
    struct ast *func;
    struct ast *default_value;
    /* Field syntax metadata: `x: T;` and `x;` use an implicit type default;
     * `x = e;` / `x;` omit the type annotation. */
    bool type_omitted;
    bool implicit_default;
    /* Stable identity for caching the compiled default expression across
     * repeated compilation of the same declaration statement. */
    std::uint64_t default_cache_id;
    /* Method decorators, stored as an 'L' chain of expressions. */
    struct ast *decorators;
    struct struct_member *next;
};

enum generic_constraint_kind {
    GENERIC_CONSTRAINT_SINGLE,
    GENERIC_CONSTRAINT_AND,
    GENERIC_CONSTRAINT_OR,
};

/*
 * Generic constraints form a binary tree: leaves are type names, AND / OR
 * nodes follow the source expression.  `&` binds tighter than `|` because
 * the parser reduces AND groups first.  A leaf may resolve to a concrete
 * type or to a proto at type-check time.
 */
struct generic_constraint {
    enum generic_constraint_kind kind;
    struct type_constraint *type;
    struct generic_constraint *left;
    struct generic_constraint *right;
};

struct generic_param {
    struct generic_constraint *constraint;
    struct type_constraint *default_type;
    char *name;
    struct generic_param *next;
};

struct generic_type_arg {
    struct type_constraint *type;
    struct generic_type_arg *next;
};

/* Source-like text for a generic constraint tree (`T: A & B | C`).  Returns
 * an empty string when unconstrained. */
std::string generic_constraint_text(const struct generic_constraint *constraint);
struct generic_constraint *newgenericconstraint(
    enum generic_constraint_kind kind, struct type_constraint *type);
struct generic_constraint *combine_genericconstraint(
    struct generic_constraint *left, int op,
    struct generic_constraint *right);
struct generic_param *newgenericparam(char *name,
                                      struct generic_constraint *constraint);
struct generic_type_arg *newgenerictypearg(struct type_constraint *type);
struct generic_type_arg *append_generictypearg(
    struct generic_type_arg *head, struct generic_type_arg *arg);
/* Frees a type-argument list and its constraints. */
void freegenerictypeargs(struct generic_type_arg *args);
struct generic_param *append_genericparam(struct generic_param *head,
                                          struct generic_param *param);

struct struct_node {
    int nodetype;
    int line;
    int column;
    char *name;
    char *source;
    char *module;
    struct generic_param *generic_params;
    struct struct_member *members;
    int exported;
};

struct impl_node {
    int nodetype;
    int line;
    int column;
    char *type_name;
    char *source;
    struct struct_member *methods;
};

struct protocol_method {
    int nodetype;
    int line;
    int column;
    char *name;
    struct symlist *params;
    /* Optional declared return type, shared with the function AST if present. */
    struct type_constraint *ret_type;
    /* Optional default implementation (a function AST node). */
    struct ast *func;
    /* False for signature-only methods, including `-> Type` annotations. */
    bool has_default;
    struct protocol_method *next;
};

struct protocol_node {
    int nodetype;
    int line;
    int column;
    char *name;
    char *source;
    char *module;
    struct generic_param *generic_params;
    struct protocol_method *methods;
    int exported;
};

struct struct_init {
    int nodetype;
    int line;
    int column;
    char *name;
    struct ast *value;
    struct struct_init *next;
};

struct struct_lit_node {
    int nodetype;
    int line;
    int column;
    char *name;
    char *source;
    struct generic_type_arg *type_args;
    bool has_type_args;
    struct source_span type_args_span;
    char *type_args_error;
    /* Type arguments inferred by the checker for a literal written without
     * explicit brackets.  Owned like type_args; consumed by construction. */
    struct generic_type_arg *inferred_type_args;
    struct struct_init *fields;
    bool is_ref;
    /* True when `name` is a full visible type path such as aa.bb.T or
     * aa.bb.E.Variant.  The resolver decides whether it names a struct or an
     * enum variant. */
    bool qualified;
};

struct enum_variant {
    int nodetype;
    int line;
    int column;
    char *name;
    struct struct_member *fields;
    struct enum_variant *next;
};

struct enum_node {
    int nodetype;
    int line;
    int column;
    char *name;
    char *source;
    char *module;
    struct generic_param *generic_params;
    struct enum_variant *variants;
    int exported;
};

struct enum_lit_node {
    int nodetype;
    int line;
    int column;
    char *name;
    char *source;
    char *variant;
    struct generic_type_arg *type_args;
    bool has_type_args;
    struct source_span type_args_span;
    char *type_args_error;
    /* Type arguments inferred by the checker for a literal written without
     * explicit brackets.  Owned like type_args; consumed by construction. */
    struct generic_type_arg *inferred_type_args;
    struct struct_init *fields;
};

struct package_node {
    int nodetype;
    int line;
    int column;
    char *name;
    struct ast *body;
};

struct import_selection {
    char *name;
    char *alias;
    /* Macro selections are bound at parse time and never reach value/type
     * import paths or bytecode. */
    bool is_macro;
    struct import_selection *next;
};

struct import_node {
    int nodetype;
    int line;
    int column;
    char *path;
    char *alias;
    char *base;
    struct import_selection *selections;
};

struct include_node {
    int nodetype;
    int line;
    int column;
    char *path;
};

/* `export NAME;` after an import: re-export the binding under its own name. */
struct export_name_node {
    int nodetype;
    int line;
    int column;
    char *name;
};

struct symref {
    int nodetype;
    int line;
    int column;
    char *name;
    struct ast_type_fact static_result;
};

struct symasgn {
    int nodetype;
    int line;
    int column;
    struct ast *target;
    struct ast *v;
    /* Static-check marker: value is a direct exact typed variable matching
     * the target's closed exact declared type. */
    unsigned char static_exact;
    /* Same marker where either side relies on a compiler-enforced runtime
     * slot type; only VM/JIT bytecode uses it. */
    unsigned char static_enforced_exact;
};

struct compound_asgn {
    int nodetype;
    int line;
    int column;
    struct ast *target;
    int op;
    struct ast *v;
};

struct incdec_node {
    int nodetype;
    int line;
    int column;
    struct ast *target;
    int delta;
    int prefix;
};

struct ast *newast(int nodetype, struct ast *l, struct ast *r);
/* Unary operator nodes may be rewritten into calls by the type checker. */
struct ast *newunary(int nodetype, struct ast *l);
/* Arithmetic and comparison operator nodes need room to be rewritten into
 * method calls by the type checker without replacing the node in its parent. */
struct ast *newarith(int nodetype, struct ast *l, struct ast *r);
struct ast *newcmp(int cmptype, struct ast *l, struct ast *r);
struct ast *newcall(struct ast *callee, struct ast *l);
/* Slice subscript expressions are lowered by the parser to an internal
 * `B_slice` builtin call.  These helpers identify that lowering so lvalue
 * paths can treat slice subscripts as a step instead of an opaque call. */
bool ast_is_slice_call(const struct ast *node);
bool ast_slice_call_parts(const struct ast *node, struct ast **container,
                          struct ast **start, struct ast **stop,
                          struct ast **step);
/* One step of an assignable subscript/member chain. */
struct ast_lvalue_step {
    int kind; /* 0 index, 1 field, 2 slice */
    struct ast *expr;  /* index or field expression */
    struct ast *start; /* slice bounds */
    struct ast *stop;
    struct ast *step;
};
constexpr int AST_LVALUE_INDEX = 0;
constexpr int AST_LVALUE_FIELD = 1;
constexpr int AST_LVALUE_SLICE = 2;
bool ast_decompose_lvalue(struct ast *target,
                          std::vector<ast_lvalue_step> &steps,
                          struct ast *&base);
struct ast *newref(char *s);
struct ast *newasgn(struct ast *target, struct ast *v);
struct ast *newcompound(struct ast *target, int op, struct ast *v);
struct ast *newincdec(struct ast *target, int delta, bool prefix);
struct ast *newscope(struct ast *v);
struct ast *newint(long long i);
struct ast *newfloat(double d);
/* Wrap an owned runtime value as a literal AST node. */
struct ast *newvalnode(value_t *value);
struct ast *newbool(bool b);
struct ast *newstr(const char *s);
struct ast *newchar(long long c);
struct ast *newbyte(long long b);
struct ast *newbuiltin(int functype);
struct ast *newnullast();
struct ast *newflow(int nodetype, struct ast *cond, struct ast *tl, struct ast *tr);
struct ast *newfor(struct ast *init, struct ast *cond, struct ast *step, struct ast *body);
struct ast *newforin(char *name, char *value_name, struct ast *iterable,
                     struct ast *body);
struct ast *newswitch(struct ast *expr, struct ast *cases);
struct ast *newcase(struct ast *values, struct ast *body, struct ast *next);
struct ast *append_case(struct ast *head, struct ast *node);
struct ast *newmatch(struct ast *expr, struct ast *arms);
struct ast *newmatcharm(struct ast *pattern, struct ast *guard,
                        struct ast *body, struct ast *next);
struct ast *append_matcharm(struct ast *head, struct ast *node);
struct ast *newpatternlit(struct ast *literal);
struct ast *newpatternname(char *name);
struct ast *newpatternrest(char *name);
struct ast *newpatternas(struct ast *pattern, char *name);
struct ast *newpatternnever();
struct ast *newpatterntype(struct type_constraint *type);
struct ast *newpatternor(struct ast *left, struct ast *right);
struct ast *newpatternrange(long long start, long long end);
struct ast *newpatterndict(struct pattern_field *fields);
struct ast *newpatternlist(struct ast *items);
struct ast *newpatterntuple(struct ast *items);
struct ast *newpatternstruct(char *name, char *source,
                             struct pattern_field *fields);
struct ast *newpatternvariant(char *name, char *source, char *variant,
                              struct pattern_field *fields);
struct ast *newpatternqualified(char *path, char *source,
                                struct pattern_field *fields);
struct pattern_field *newpatternfield(char *key, struct ast *pattern,
                                      struct pattern_field *next);
struct pattern_field *newpatternrestfield(char *name,
                                          struct pattern_field *next);
struct pattern_field *append_patternfield(struct pattern_field *head,
                                          struct pattern_field *node);
struct ast *append_patternitem(struct ast *head, struct ast *node);
struct ast *newsname(char *s);
struct ast *newvar(char *s, struct ast *v, bool exported = false,
                   bool is_const = false, struct type_constraint *type = NULL);
struct ast *newdestructure(struct ast *pattern, struct ast *value,
                           bool is_const = false);

struct ast *newret(struct ast *v);
struct ast *newbrk(char *label = NULL, int line = 0, int column = 0);
struct ast *newctn(char *label = NULL, int line = 0, int column = 0);
struct ast *newlabel(char *name, struct ast *stmt);
struct ast *newgoto(char *name, int line, int column);
struct ast *newfail(struct ast *v);
struct ast *newrecover(struct ast *v);
struct ast *newpass(struct ast *v);
struct ast *new_wait_call(struct ast *v);
struct ast *newonerror(struct ast *call, char *name, struct ast *body);
struct ast *newis(struct ast *value, struct type_constraint *type);
struct ast *newcast(struct ast *value, struct type_constraint *type);
struct ast *newspread(struct ast *value);

struct ast *newfunc(char *s, struct symlist *sl, struct ast *ast,
                    bool exported = false, bool is_generator = false,
                    struct type_constraint *ret_type = NULL);
struct ast *newyield(struct ast *value);
struct ast *newdefer(struct ast *value);
struct ast *newpackage(char *name, struct ast *body);
struct ast *newimport(char *path, char *alias);
struct import_selection *newimport_selection(char *name, char *alias);
struct import_selection *newmacroimport_selection(char *name, char *alias);
struct import_selection *append_import_selection(struct import_selection *head,
                                                 struct import_selection *tail);
void free_import_selections(struct import_selection *selection);
struct ast *newimport_select(char *path, char *alias,
                             struct import_selection *selections);
struct ast *newinclude(char *path);
struct ast *newexportname(char *name);
void push_func_location(int line, int column);
void clear_func_locations();
std::shared_ptr<function_code> get_function_code(struct funcdef *node);
void release_function_code(struct funcdef *node);

/*
 * Function bodies are owned by the interpreter layer rather than by
 * function_code, so the runtime layer never has to expose an ast* field.
 */
struct ast *function_body_ast(struct function_code *code);
void set_function_body_ast(struct function_code *code, struct ast *body);
void clear_function_body_ast(struct function_code *code);
/* Release thread-local AST/function caches before TLS teardown. */
void ast_thread_shutdown();
void clear_decl_field_default_cache();

/* Parameter default/pattern ASTs are interpreter-owned metadata. */
struct ast *symlist_default_ast(struct symlist *sl);
/* Detach and return the default AST without freeing it. */
struct ast *take_symlist_default_ast(struct symlist *sl);
void set_symlist_default_ast(struct symlist *sl, struct ast *body);
struct ast *symlist_pattern_ast(struct symlist *sl);
void set_symlist_pattern_ast(struct symlist *sl, struct ast *pattern);
void clear_symlist_metadata(struct symlist *sl);
/* Free a parameter list, including any default-value expression ASTs.
 * symlistfree() itself stays runtime-only and does not inspect AST nodes. */
void symlistfree_full(struct symlist *sl);


struct ast *newlist(struct ast *v, struct ast *l);
struct ast *newtuple(struct ast *v, struct ast *l);
struct ast *newdict(struct ast *k, struct ast *v, struct ast *l);

struct ast *newstructdecl(char *name, char *source,
                          struct generic_param *generic_params,
                          struct struct_member *members,
                          bool exported = false);
struct ast *newstructfield(char *name, struct type_constraint *type);
struct ast *newstructmethod(char *name, struct ast *func);
struct ast *append_struct_member(struct ast *head, struct ast *member);
struct ast *newimpl(char *type_name, char *source,
                    struct struct_member *methods);
struct ast *newprotocoldecl(char *name, char *source,
                         struct generic_param *generic_params,
                         struct protocol_method *methods,
                         bool exported = false);
struct ast *newprotocolmethod(char *name, struct symlist *params,
                           struct type_constraint *ret_type, struct ast *func,
                           bool has_default);
struct ast *append_protocol_method(struct ast *head, struct ast *method);
struct ast *newstructlit(char *name, char *source,
                         struct generic_type_arg *type_args,
                         struct struct_init *fields,
                         bool is_ref = false);
struct ast *newoptionalchain(struct ast *base, char *name);
struct ast *newbracketapply(struct ast *base, int start_line,
                            int start_column, int end_line,
                            int end_column, int suffix,
                            struct ast *suffix_value);
struct ast *newindex(struct ast *container, struct ast *index,
                     int start_line, int start_column, int end_line,
                     int end_column);
struct ast *newgenericapply(struct ast *callee, int start_line,
                            int start_column, int end_line, int end_column);
struct ast *new_user_macro_call(struct ast *receiver, struct ast *callee,
                                struct ast *args, struct ast *block,
                                int line, int column, bool generator);
struct ast *new_macro_type_arg(struct type_constraint *type, int line,
                               int column);
struct type_constraint *macro_type_arg_take(struct ast *node);
struct ast *newenumdecl(char *name, char *source,
                        struct generic_param *generic_params,
                        struct enum_variant *variants,
                        bool exported = false);
struct ast *newenumvariant(char *name, struct struct_member *fields,
                           struct enum_variant *next);
struct enum_variant *append_enumvariant(struct enum_variant *head,
                                        struct enum_variant *node);
struct ast *newenumlit(char *name, char *source, char *variant,
                       struct generic_type_arg *type_args,
                       struct struct_init *fields);
struct ast *newstructinit(char *name, struct ast *value);
struct ast *append_struct_init(struct ast *head, struct ast *init);


void treefree(struct ast *);

/* Allocate and release node structs through the AST arena. */
void *ast_node_alloc(size_t size);
void ast_node_free(void *ptr);

#endif
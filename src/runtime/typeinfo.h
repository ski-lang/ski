#ifndef SKI_TYPEINFO_H
#define SKI_TYPEINFO_H

struct value_t;

/*
 * Read-only type introspection used by std.meta.
 *
 * Every function takes a type argument: a struct/enum value, a value whose
 * runtime type is a built-in named type, or a type-name string.  Results are
 * freshly allocated ordinary values; no runtime type pointers are exposed.
 */
struct value_t *typeinfo_type_info(const char *importer_source,
                                   const char *importer_module,
                                   struct value_t *type_arg);
struct value_t *typeinfo_fields(const char *importer_source,
                                const char *importer_module,
                                struct value_t *type_arg);
struct value_t *typeinfo_variants(const char *importer_source,
                                  const char *importer_module,
                                  struct value_t *type_arg);
struct value_t *typeinfo_methods(const char *importer_source,
                                 const char *importer_module,
                                 struct value_t *type_arg);
struct value_t *typeinfo_protocols(const char *importer_source,
                                const char *importer_module,
                                struct value_t *type_arg);
struct value_t *typeinfo_implements(const char *importer_source,
                                    const char *importer_module,
                                    struct value_t *type_arg,
                                    struct value_t *protocol_arg);
struct value_t *typeinfo_has_method(const char *importer_source,
                                    const char *importer_module,
                                    struct value_t *type_arg,
                                    struct value_t *name_arg);
struct value_t *typeinfo_field(const char *importer_source,
                               const char *importer_package,
                               struct value_t *type_arg,
                               struct value_t *name_arg);
struct value_t *typeinfo_method(const char *importer_source,
                                const char *importer_package,
                                struct value_t *type_arg,
                                struct value_t *name_arg);
struct value_t *typeinfo_variant(const char *importer_source,
                                 const char *importer_package,
                                 struct value_t *type_arg,
                                 struct value_t *name_arg);
struct value_t *typeinfo_has_variant(const char *importer_source,
                                     const char *importer_package,
                                     struct value_t *type_arg,
                                     struct value_t *name_arg);
struct value_t *typeinfo_has_field(const char *importer_source,
                                   const char *importer_module,
                                   struct value_t *type_arg,
                                   struct value_t *name_arg);
struct value_t *typeinfo_has_type(const char *importer_source,
                                  const char *importer_module,
                                  struct value_t *type_arg);
struct value_t *typeinfo_generic_info(const char *importer_source,
                                      const char *importer_module,
                                      struct value_t *type_arg);
struct value_t *typeinfo_type_args(const char *importer_source,
                                   const char *importer_module,
                                   struct value_t *type_arg);
struct value_t *typeinfo_type_params(const char *importer_source,
                                     const char *importer_module,
                                     struct value_t *type_arg);

#endif

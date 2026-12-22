#ifndef SKI_EMBEDDED_INCLUDES_H
#define SKI_EMBEDDED_INCLUDES_H

#include <string>

namespace ski {
namespace package_internal {

struct embedded_include_source {
    const char *package;
    const char *path;
    const char *source;
};

/* Look up an included source fragment embedded in the interpreter binary.
 * Paths are relative to the package root (for example "sub/helpers.ski").
 * The table is currently empty: std.nn was the last user of include and is
 * now a single source file. */
const embedded_include_source *find_embedded_include(
    const std::string &package, const std::string &path);

} // namespace package_internal
} // namespace ski

#endif

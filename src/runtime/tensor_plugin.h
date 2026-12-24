#ifndef SKI_TENSOR_PLUGIN_LOADER_H_
#define SKI_TENSOR_PLUGIN_LOADER_H_

#include "tensor.h"

#include <string>
#include <vector>

struct tensor_plugin_info {
    std::string name;
    std::string path;
    std::size_t op_count = 0;
    std::vector<std::string> op_names;
};

/* Load a native tensor plugin and register its ops.  The plugin name comes
 * from its descriptor, not from the file name. */
bool tensor_plugin_load(const std::string &path, tensor_plugin_info *info,
                        tensor_error *error);

/* Strict unload: fails with tensor.plugin_busy while any bound op, active
 * call, or pending async operation exists. */
bool tensor_plugin_unload(const std::string &name, tensor_error *error);

std::vector<tensor_plugin_info> tensor_plugin_list();

#endif

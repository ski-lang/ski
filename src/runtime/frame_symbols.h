#ifndef SKI_FRAME_SYMBOLS_H
#define SKI_FRAME_SYMBOLS_H

#include "symbol.h"
#include "valuetype.h"

#include <cstddef>
#include <string>
#include <vector>

namespace ski {

/*
 * Owns reusable symbol views for one frame array (parameters or slots).
 *
 * A view is a shallow snapshot of one storage entry: `val` points at the
 * current value and `type` is deliberately `any`, matching the VM's direct
 * slot path.  Callers must write `val` back to their storage after mutating
 * through the view.
 */
class symbol_view_set {
  public:
    struct symbol *view(std::size_t index, struct value_t *value,
                        const char *name, bool is_const = false) {
        if (views_.size() <= index)
            views_.resize(index + 1);
        struct symbol &sym = views_[index];
        sym.name = const_cast<char *>(name ? name : "");
        sym.name_len =
            name ? std::char_traits<char>::length(name) : 0;
        sym.val = value;
        type_constraint_set_any(&sym.type);
        sym.exported = false;
        sym.is_const = is_const;
        sym.is_uninitialized = false;
        sym.scope_owned = false;
        sym.global_slot = UINT32_MAX;
        return &sym;
    }

  private:
    std::vector<struct symbol> views_;
};

} // namespace ski

#endif

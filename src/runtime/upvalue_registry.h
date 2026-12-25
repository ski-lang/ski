#ifndef SKI_UPVALUE_REGISTRY_H
#define SKI_UPVALUE_REGISTRY_H

#include "valuetype.h"
#include "value_runtime.h"
#include "scopestack.h"

#include <memory>
#include <string>
#include <vector>

namespace ski {

/*
 * Open upvalue cells owned by one frame.
 *
 * A cell is keyed by the storage it observes.  Closing detaches the cell from
 * that storage and moves the value into the cell.  The VM executor and the
 * native frame both use this type, so the lifecycle rules live in one place.
 */
class upvalue_registry {
  public:
    ski::intrusive_ptr<struct upvalue_cell> open(
        struct value_t **storage, const struct type_constraint *type,
        const std::string &name, bool is_const) {
        for (const ski::intrusive_ptr<struct upvalue_cell> &cell : cells_) {
            if (cell->slot == storage)
                return cell;
        }
        ski::intrusive_ptr<struct upvalue_cell> cell =
            ski::make_intrusive<struct upvalue_cell>();
        cell->slot = storage;
        cell->type = type;
        cell->owner = &active_scope_context();
        cell->name = name;
        cell->is_const = is_const;
        cells_.push_back(cell);
        return cell;
    }

    void close_at(struct value_t **storage) {
        for (auto it = cells_.begin(); it != cells_.end();) {
            if ((*it)->slot == storage) {
                close_upvalue_cell(**it);
                it = cells_.erase(it);
            } else {
                ++it;
            }
        }
    }

    void close_all() {
        for (const ski::intrusive_ptr<struct upvalue_cell> &cell : cells_)
            close_upvalue_cell(*cell);
        cells_.clear();
    }

    void close_scope(scope_t *scope) {
        if (!scope)
            return;
        for (struct symbol *sym : scope->syms.small) {
            if (sym)
                close_at(&sym->val);
        }
    }

    const std::vector<ski::intrusive_ptr<struct upvalue_cell>> &cells() const {
        return cells_;
    }

    /* Frame save/restore moves the whole cell list out and back. */
    std::vector<ski::intrusive_ptr<struct upvalue_cell>> &mutable_cells() {
        return cells_;
    }

  private:
    std::vector<ski::intrusive_ptr<struct upvalue_cell>> cells_;
};

} // namespace ski

#endif

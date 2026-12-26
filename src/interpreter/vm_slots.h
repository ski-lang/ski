#ifndef SKI_VM_SLOTS_H
#define SKI_VM_SLOTS_H

#include "bytecode.h"
#include "valuetype.h"
#include "frame_values.h"

#include <cstdint>
#include <vector>

struct function_def;

struct VmSlotView {
    const ski::bc::BytecodeIr *proto = nullptr;
    const function_def *current_def = nullptr;
    ski::frame_values *param_values = nullptr;
    ski::frame_values *slot_values = nullptr;
    std::vector<uint8_t> *slot_const = nullptr;
};

value_t *assign_direct_param(const VmSlotView &view, uint32_t index,
                             value_t *value, bool exact = false);
value_t *compound_direct_param(const VmSlotView &view, uint32_t index,
                               int op, value_t *value);
value_t *incdec_direct_param(const VmSlotView &view, uint32_t index,
                             int delta, bool prefix);

value_t *assign_direct_slot(const VmSlotView &view, uint32_t index,
                            value_t *value, bool exact = false);
value_t *compound_direct_slot(const VmSlotView &view, uint32_t index,
                              int op, value_t *value);
value_t *incdec_direct_slot(const VmSlotView &view, uint32_t index,
                            int delta, bool prefix);

value_t *binary_slot_fused_direct(const VmSlotView &view,
                                  const ski::bc::Instr &ins,
                                  bool constant_rhs);

#endif

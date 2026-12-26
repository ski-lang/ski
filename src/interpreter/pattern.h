#ifndef SKI_PATTERN_H
#define SKI_PATTERN_H

#include <cstdint>
#include <string>
#include <vector>

#include "bytecode.h"

struct ast;
struct value_t;

namespace ski {
namespace bc {
struct BytecodeIr;
}
}

struct pattern_binding {
    /* Non-owning pointer into the active AST or BytecodeIr pattern storage. */
    const char *name = nullptr;
    struct value_t *value = nullptr;
};

/* Dense boolean flags with inline storage for common small type shapes
 * (struct fields, enum variants).  Larger shapes fall back to a heap word
 * array instead of allocating on every match. */
class SmallBoolSet {
public:
    explicit SmallBoolSet(size_t count) : size_(count) {
        if (count > kInlineBits) {
            word_count_ = (count + 63) / 64;
            heap_ = new std::uint64_t[word_count_]();
        }
    }
    ~SmallBoolSet() { delete[] heap_; }
    SmallBoolSet(const SmallBoolSet &) = delete;
    SmallBoolSet &operator=(const SmallBoolSet &) = delete;

    bool test(size_t index) const {
        if (index >= size_)
            return false;
        if (heap_)
            return (heap_[index >> 6] & (std::uint64_t{1} << (index & 63))) != 0;
        return (inline_[index >> 6] &
                (std::uint64_t{1} << (index & 63))) != 0;
    }
    void set(size_t index) {
        if (index >= size_)
            return;
        if (heap_)
            heap_[index >> 6] |= std::uint64_t{1} << (index & 63);
        else
            inline_[index >> 6] |= std::uint64_t{1} << (index & 63);
    }
    bool empty() const { return size_ == 0; }
    size_t size() const { return size_; }

private:
    static constexpr size_t kInlineBits = 128;
    static constexpr size_t kInlineWords = kInlineBits / 64;
    std::uint64_t inline_[kInlineWords] = {0, 0};
    std::uint64_t *heap_ = nullptr;
    size_t word_count_ = 0;
    size_t size_ = 0;
};

void free_pattern_bindings(std::vector<pattern_binding> &bindings);
bool bind_pattern_value(std::vector<pattern_binding> &bindings,
                        const char *name, struct value_t *value);
bool match_pattern(struct ast *pattern, struct value_t *value,
                   std::vector<pattern_binding> &bindings);
/* BytecodeIr-pattern matching for the native-AOT provider without the VM
 * interpreter; literal expressions execute through native entries. */
bool match_pattern_proto_native(const ski::bc::BytecodeIr &proto, std::uint32_t index,
                                struct value_t *value,
                                std::vector<pattern_binding> &bindings);

/*
 * Static plan for the VM/AOT "simple param destructuring" fast path.
 * Only plain list binding patterns and plain dict string-key binding patterns
 * with unique non-wildcard names qualify.  Runtime still validates the actual
 * container shape/keys and may fall back to the generic matcher.
 */
struct simple_param_pattern_plan {
    enum class Kind { None, List, Dict } kind = Kind::None;
    std::vector<int> slot_indices;
};

inline bool plan_simple_param_pattern(const ski::bc::Proto &proto, std::uint32_t root,
                               std::size_t slot_count,
                               simple_param_pattern_plan &out) {
    out = simple_param_pattern_plan{};
    if (root >= proto.patterns.size())
        return false;
    const ski::bc::PatternDesc &pattern = proto.patterns[root];
    const auto &slots = pattern.binding_slots;
    auto find_slot = [&](const char *name) -> int {
        for (const auto &entry : slots) {
            if ((std::size_t)entry.slot < slot_count && entry.name == name)
                return static_cast<int>(entry.slot);
        }
        return -1;
    };

    if (pattern.kind == ski::bc::PatternDesc::Kind::List) {
        const size_t count = pattern.items.size();
        out.kind = simple_param_pattern_plan::Kind::List;
        out.slot_indices.assign(count, -1);
        for (size_t i = 0; i < count; ++i) {
            uint32_t item_index = pattern.items[i];
            if (item_index >= proto.patterns.size())
                return false;
            const ski::bc::PatternDesc &item = proto.patterns[item_index];
            if (item.kind != ski::bc::PatternDesc::Kind::Binding)
                return false;
            const char *name = item.name.c_str();
            if (!name || !*name || std::strcmp(name, "_") == 0)
                return false;
            for (size_t j = 0; j < i; ++j) {
                const ski::bc::PatternDesc &prev =
                    proto.patterns[pattern.items[j]];
                if (std::strcmp(prev.name.c_str(), name) == 0)
                    return false;
            }
            int slot = find_slot(name);
            if (slot < 0)
                return false;
            for (size_t j = 0; j < i; ++j) {
                if (out.slot_indices[j] == slot)
                    return false;
            }
            out.slot_indices[i] = slot;
        }
        return true;
    }

    if (pattern.kind == ski::bc::PatternDesc::Kind::Container &&
        pattern.is_dict && pattern.variant.empty() &&
        pattern.type_name.empty() && !pattern.fields.empty()) {
        const size_t count = pattern.fields.size();
        out.kind = simple_param_pattern_plan::Kind::Dict;
        out.slot_indices.assign(count, -1);
        for (size_t i = 0; i < count; ++i) {
            const ski::bc::PatternFieldDesc &field = pattern.fields[i];
            if (field.rest || field.key.empty() ||
                field.pattern >= proto.patterns.size())
                return false;
            const ski::bc::PatternDesc &item = proto.patterns[field.pattern];
            if (item.kind != ski::bc::PatternDesc::Kind::Binding)
                return false;
            const char *name = item.name.c_str();
            if (!name || !*name || std::strcmp(name, "_") == 0)
                return false;
            for (size_t j = 0; j < i; ++j) {
                const ski::bc::PatternDesc &prev =
                    proto.patterns[pattern.fields[j].pattern];
                if (std::strcmp(prev.name.c_str(), name) == 0)
                    return false;
            }
            int slot = find_slot(name);
            if (slot < 0)
                return false;
            for (size_t j = 0; j < i; ++j) {
                if (out.slot_indices[j] == slot)
                    return false;
            }
            out.slot_indices[i] = slot;
        }
        return true;
    }

    out = simple_param_pattern_plan{};
    return false;
}


/* Returns false after reporting a missing enum variant (or another
 * exhaustiveness error).  Non-enum subjects are always considered fine. */
bool match_exhaustive_check(struct ast *arms, struct value_t *subject);

#endif

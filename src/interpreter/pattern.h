#ifndef SKI_PATTERN_H
#define SKI_PATTERN_H

#include <cstdint>
#include <string>
#include <vector>

struct ast;
struct value_t;

namespace ski {
namespace bc {
struct Proto;
}
}

struct pattern_binding {
    /* Non-owning pointer into the active AST or Proto pattern storage. */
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
/* Proto-pattern matching for the native-AOT provider without the VM
 * interpreter; literal expressions execute through native entries. */
bool match_pattern_proto_native(const ski::bc::Proto &proto, std::uint32_t index,
                                struct value_t *value,
                                std::vector<pattern_binding> &bindings);

/* Returns false after reporting a missing enum variant (or another
 * exhaustiveness error).  Non-enum subjects are always considered fine. */
bool match_exhaustive_check(struct ast *arms, struct value_t *subject);

#endif

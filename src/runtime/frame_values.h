#ifndef SKI_FRAME_VALUES_H
#define SKI_FRAME_VALUES_H

#include "valuetype.h"

#include <cstddef>
#include <utility>
#include <vector>

namespace ski {

/*
 * Owned storage for the values of one frame's parameters or slots.
 *
 * Every entry owns one reference.  Entries are released on destruction,
 * clear(), release_all() or reset(); take() transfers ownership out.  The
 * class is deliberately small so the VM executor and native code can share
 * the same ownership rules.
 */
class frame_values {
  public:
    frame_values() = default;
    explicit frame_values(std::size_t count) : values_(count, nullptr) {}
    ~frame_values() { release_all(); }

    frame_values(const frame_values &) = delete;
    frame_values &operator=(const frame_values &) = delete;

    frame_values(frame_values &&other) noexcept
        : values_(std::move(other.values_)) {
        other.values_.clear();
    }
    frame_values &operator=(frame_values &&other) noexcept {
        if (this != &other) {
            release_all();
            values_ = std::move(other.values_);
            other.values_.clear();
        }
        return *this;
    }

    struct value_t *&operator[](std::size_t index) { return values_[index]; }
    struct value_t *operator[](std::size_t index) const {
        return values_[index];
    }

    struct value_t **data() { return values_.data(); }
    struct value_t *const *data() const { return values_.data(); }
    std::size_t size() const { return values_.size(); }
    std::size_t capacity() const { return values_.capacity(); }
    bool empty() const { return values_.empty(); }

    void resize(std::size_t count) { values_.resize(count, nullptr); }
    void reserve(std::size_t count) { values_.reserve(count); }
    void push_back(struct value_t *value) { values_.push_back(value); }
    /* Replace the contents; existing values are released first. */
    void assign(std::size_t count, struct value_t *value) {
        release_all();
        values_.assign(count, value);
    }

    /* Replace one entry, releasing the previous value. */
    void reset(std::size_t index, struct value_t *owned) {
        if (index >= values_.size())
            values_.resize(index + 1, nullptr);
        if (values_[index] != owned)
            release_value_fast(values_[index]);
        values_[index] = owned;
    }

    /* Release one entry but keep the slot. */
    void release_at(std::size_t index) {
        if (index >= values_.size())
            return;
        release_value_fast(values_[index]);
        values_[index] = nullptr;
    }

    /* Transfer one entry out; the slot becomes null. */
    struct value_t *take(std::size_t index) {
        if (index >= values_.size())
            return nullptr;
        struct value_t *value = values_[index];
        values_[index] = nullptr;
        return value;
    }

    void clear() { release_all(); }
    /* Drop entries without releasing; used for borrowed call parameters. */
    void forget_all() { values_.clear(); }

    void release_all() {
        for (struct value_t *&value : values_) {
            release_value_fast(value);
            value = nullptr;
        }
        values_.clear();
    }

    std::vector<struct value_t *>::iterator begin() {
        return values_.begin();
    }
    std::vector<struct value_t *>::iterator end() { return values_.end(); }
    std::vector<struct value_t *>::const_iterator begin() const {
        return values_.begin();
    }
    std::vector<struct value_t *>::const_iterator end() const {
        return values_.end();
    }

  private:
    std::vector<struct value_t *> values_;
};

} // namespace ski

#endif

#ifndef SKI_THREAD_TRANSFER_CODEC_H
#define SKI_THREAD_TRANSFER_CODEC_H

#include "valuetype.h"
#include "symbol.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>

struct type_constraint;

namespace ski {
namespace transfer_codec {

inline constexpr uint32_t kCodecMaxCount = 1000000u;
inline constexpr uint32_t kCodecMaxString = 64u * 1024u * 1024u;

struct value_deleter {
    void operator()(struct value_t *value) const { freeval(value); }
};

using owned_value = std::shared_ptr<struct value_t>;
using owned_type = std::shared_ptr<struct type_constraint>;

struct value_owner {
    struct value_t *pointer = nullptr;

    value_owner() = default;
    explicit value_owner(struct value_t *value) : pointer(value) {}
    value_owner(const value_owner &) = delete;
    value_owner &operator=(const value_owner &) = delete;
    value_owner(value_owner &&other) noexcept : pointer(other.pointer) {
        other.pointer = nullptr;
    }
    value_owner &operator=(value_owner &&other) noexcept {
        if (this != &other) {
            reset();
            pointer = other.pointer;
            other.pointer = nullptr;
        }
        return *this;
    }
    ~value_owner() { reset(); }

    struct value_t *get() const { return pointer; }
    struct value_t *release() {
        struct value_t *value = pointer;
        pointer = nullptr;
        return value;
    }
    void reset() {
        if (pointer) {
            freeval(pointer);
            pointer = nullptr;
        }
    }
};

inline owned_value take_owned(value_owner &owner) {
    return owned_value(owner.release(), value_deleter());
}

inline owned_type make_owned_type(struct type_constraint *type) {
    return owned_type(type, [](struct type_constraint *value) {
        free_type_constraint(value);
    });
}

struct writer {
    std::string data;

    void u8(uint8_t value) { data.push_back((char)value); }

    void u16(uint16_t value) {
        u8((uint8_t)(value & 0xFF));
        u8((uint8_t)((value >> 8) & 0xFF));
    }

    void u32(uint32_t value) {
        for (int i = 0; i < 4; ++i)
            u8((uint8_t)((value >> (8 * i)) & 0xFF));
    }

    void u64(uint64_t value) {
        for (int i = 0; i < 8; ++i)
            u8((uint8_t)((value >> (8 * i)) & 0xFF));
    }

    void i64(int64_t value) { u64((uint64_t)value); }

    void f64(double value) {
        uint64_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        u64(bits);
    }

    void str(std::string_view value) {
        u32((uint32_t)value.size());
        data.append(value.data(), value.size());
    }

    void raw(const std::string &value) { data.append(value); }
};

struct reader {
    /* Non-owning view: callers keep the buffer alive for the read duration,
     * which lets image/BytecodeIr decoding read slices of one buffer without
     * copying them first. */
    std::string_view data;
    std::size_t pos = 0;
    std::string error;

    explicit reader(std::string_view bytes) : data(bytes) {}

    bool need(std::size_t count) {
        if (pos + count <= data.size())
            return true;
        error = "truncated thread payload";
        return false;
    }

    bool u8(uint8_t &value) {
        if (!need(1))
            return false;
        value = (uint8_t)data[pos++];
        return true;
    }

    bool u16(uint16_t &value) {
        value = 0;
        for (int i = 0; i < 2; ++i) {
            uint8_t byte = 0;
            if (!u8(byte))
                return false;
            value |= (uint16_t)byte << (8 * i);
        }
        return true;
    }

    bool u32(uint32_t &value) {
        value = 0;
        for (int i = 0; i < 4; ++i) {
            uint8_t byte = 0;
            if (!u8(byte))
                return false;
            value |= (uint32_t)byte << (8 * i);
        }
        return true;
    }

    bool u64(uint64_t &value) {
        value = 0;
        for (int i = 0; i < 8; ++i) {
            uint8_t byte = 0;
            if (!u8(byte))
                return false;
            value |= (uint64_t)byte << (8 * i);
        }
        return true;
    }

    bool i64(int64_t &value) {
        uint64_t bits = 0;
        if (!u64(bits))
            return false;
        value = (int64_t)bits;
        return true;
    }

    bool f64(double &value) {
        uint64_t bits = 0;
        if (!u64(bits))
            return false;
        std::memcpy(&value, &bits, sizeof(value));
        return true;
    }

    bool str(std::string &value) {
        uint32_t size = 0;
        if (!u32(size))
            return false;
        if (size > kCodecMaxString) {
            error = "thread payload string is too large";
            return false;
        }
        if (!need(size))
            return false;
        value.assign(data.data() + pos, size);
        pos += size;
        return true;
    }

    bool count(uint32_t &value) {
        if (!u32(value))
            return false;
        if (value > kCodecMaxCount) {
            error = "thread payload item count is too large";
            return false;
        }
        return true;
    }

    /* Like str(), but returns a view into the underlying buffer instead of
     * copying it out.  The buffer must outlive the view. */
    bool str_view(std::string_view &value) {
        uint32_t size = 0;
        if (!u32(size))
            return false;
        if (size > kCodecMaxString) {
            error = "thread payload string is too large";
            return false;
        }
        if (!need(size))
            return false;
        value = std::string_view(data.data() + pos, size);
        pos += size;
        return true;
    }
};

bool write_type(writer &out, const struct type_constraint *type);
bool read_type_ptr(reader &in, owned_type &type, std::string &error);
bool read_type_value(reader &in, struct type_constraint &type,
                     std::string &error);

/* Reject heap comparators that cannot be reconstructed safely in another
 * thread: closures and references to non-std external globals/modules. */
bool validate_heap_comparator_value(const struct value_t *less,
                                    std::string &error);

bool write_value(writer &out, const struct value_t *value, int depth,
                 std::string &error);
bool read_value(reader &in, value_owner &value, int depth,
                std::string &error);

} // namespace transfer_codec
} // namespace ski

#endif

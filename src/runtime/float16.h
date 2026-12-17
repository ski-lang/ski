#ifndef SKI_FLOAT16_H
#define SKI_FLOAT16_H

#include <cstdint>
#include <cstring>

/* IEEE-754 binary16 and bfloat16 conversion helpers shared by the tensor
 * runtime and byte packing builtins.  Header-only so low-level modules do not
 * need to depend on the tensor library just for bit conversion. */

inline float tensor_half_to_float(std::uint16_t value) {
    const std::uint32_t sign =
        static_cast<std::uint32_t>(value & 0x8000u) << 16;
    const std::uint32_t exponent = (value >> 10) & 0x1Fu;
    std::uint32_t mantissa = value & 0x3FFu;
    std::uint32_t bits = 0;
    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign;
        } else {
            int e = -14;
            while ((mantissa & 0x400u) == 0) {
                mantissa <<= 1;
                --e;
            }
            mantissa &= 0x3FFu;
            bits = sign | (static_cast<std::uint32_t>(e + 127) << 23) |
                   (mantissa << 13);
        }
    } else if (exponent == 31) {
        bits = sign | 0x7F800000u | (mantissa << 13);
    } else {
        bits = sign |
               ((exponent - 15 + 127) << 23) | (mantissa << 13);
    }
    float result = 0.0f;
    std::memcpy(&result, &bits, sizeof(result));
    return result;
}

inline std::uint16_t tensor_float_to_half(float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const std::uint32_t sign = (bits >> 16) & 0x8000u;
    const std::int32_t exponent =
        static_cast<std::int32_t>((bits >> 23) & 0xFFu);
    const std::uint32_t mantissa = bits & 0x7FFFFFu;
    if (exponent == 0xFF) {
        if (mantissa == 0)
            return static_cast<std::uint16_t>(sign | 0x7C00u);
        std::uint16_t payload =
            static_cast<std::uint16_t>(mantissa >> 13);
        if (payload == 0)
            payload = 1;
        return static_cast<std::uint16_t>(sign | 0x7C00u | payload);
    }
    const std::int32_t target = exponent - 127 + 15;
    if (target >= 31)
        return static_cast<std::uint16_t>(sign | 0x7C00u);
    if (target <= 0) {
        if (target < -10)
            return static_cast<std::uint16_t>(sign);
        std::uint32_t mant = mantissa | 0x800000u;
        const int shift = 14 - target;
        std::uint32_t half = mant >> shift;
        const std::uint32_t round = 1u << (shift - 1);
        if ((mant & round) != 0 &&
            ((mant & (round - 1)) != 0 || (half & 1u) != 0))
            ++half;
        return static_cast<std::uint16_t>(sign | half);
    }
    std::uint32_t half =
        sign | (static_cast<std::uint32_t>(target) << 10) |
        (mantissa >> 13);
    const std::uint32_t round = 1u << 12;
    if ((mantissa & round) != 0 &&
        ((mantissa & (round - 1)) != 0 || (half & 1u) != 0))
        ++half;
    return static_cast<std::uint16_t>(half);
}

inline float tensor_bf16_to_float(std::uint16_t value) {
    const std::uint32_t bits = static_cast<std::uint32_t>(value) << 16;
    float result = 0.0f;
    std::memcpy(&result, &bits, sizeof(result));
    return result;
}

inline std::uint16_t tensor_float_to_bf16(float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    if ((bits & 0x7F800000u) == 0x7F800000u)
        return static_cast<std::uint16_t>(bits >> 16);
    const std::uint32_t lsb = (bits >> 16) & 1u;
    bits += 0x7FFFu + lsb;
    return static_cast<std::uint16_t>(bits >> 16);
}

#endif

#include "sha256.h"

#include <cstdint>
#include <cstring>

#if (defined(__x86_64__) || defined(__i386__)) && \
    (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define SKI_SHA256_HAVE_SHAEXT 1
#else
#define SKI_SHA256_HAVE_SHAEXT 0
#endif

#if defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
#include <arm_neon.h>
#define SKI_SHA256_HAVE_ARMV8_SHA2 1
#if defined(__linux__) || defined(__ANDROID__)
#include <sys/auxv.h>
#if defined(__has_include)
#if __has_include(<asm/hwcap.h>)
#include <asm/hwcap.h>
#endif
#endif
#ifndef HWCAP_SHA2
#define HWCAP_SHA2 (1UL << 6)
#endif
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#else
#define SKI_SHA256_HAVE_ARMV8_SHA2 0
#endif

namespace {

constexpr uint32_t kSha256K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
    0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
    0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

uint32_t rotate_right(uint32_t value, unsigned bits) {
    return (value >> bits) | (value << (32 - bits));
}

struct sha256_context {
    uint32_t state[8];
    uint64_t bit_length;
    unsigned char buffer[64];
    size_t buffer_length;
};

void sha256_init(sha256_context &context) {
    context.state[0] = 0x6a09e667;
    context.state[1] = 0xbb67ae85;
    context.state[2] = 0x3c6ef372;
    context.state[3] = 0xa54ff53a;
    context.state[4] = 0x510e527f;
    context.state[5] = 0x9b05688c;
    context.state[6] = 0x1f83d9ab;
    context.state[7] = 0x5be0cd19;
    context.bit_length = 0;
    context.buffer_length = 0;
}

void sha256_transform(uint32_t state[8], const unsigned char *block) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = ((uint32_t)block[i * 4] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) |
               ((uint32_t)block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = rotate_right(w[i - 15], 7) ^
                      rotate_right(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotate_right(w[i - 2], 17) ^
                      rotate_right(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    uint32_t e = state[4];
    uint32_t f = state[5];
    uint32_t g = state[6];
    uint32_t h = state[7];

    for (int i = 0; i < 64; ++i) {
        uint32_t s1 = rotate_right(e, 6) ^ rotate_right(e, 11) ^
                      rotate_right(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + s1 + ch + kSha256K[i] + w[i];
        uint32_t s0 = rotate_right(a, 2) ^ rotate_right(a, 13) ^
                      rotate_right(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

#if SKI_SHA256_HAVE_SHAEXT
__attribute__((target("sha,sse4.1")))
void sha256_transform_shaext(uint32_t state[8], const unsigned char *data,
                             size_t blocks) {
    __m128i STATE0, STATE1, ABEF_SAVE, CDGH_SAVE;
    __m128i MSG, TMP, MSG0, MSG1, MSG2, MSG3;
    const __m128i MASK = _mm_set_epi64x(0x0c0d0e0f08090a0bULL,
                                        0x0405060700010203ULL);

    TMP = _mm_loadu_si128((const __m128i *)&state[0]);
    STATE1 = _mm_loadu_si128((const __m128i *)&state[4]);
    TMP = _mm_shuffle_epi32(TMP, 0xB1);
    STATE1 = _mm_shuffle_epi32(STATE1, 0x1B);
    STATE0 = _mm_alignr_epi8(TMP, STATE1, 8);
    STATE1 = _mm_blend_epi16(STATE1, TMP, 0xF0);

#define SKI_SHA256_RND4(M, K3, K2, K1, K0)                                \
    do {                                                                  \
        MSG = _mm_add_epi32(                                              \
            (M), _mm_set_epi64x(                                          \
                     ((uint64_t)(K3) << 32) | (uint64_t)(K2),             \
                     ((uint64_t)(K1) << 32) | (uint64_t)(K0)));           \
        STATE1 = _mm_sha256rnds2_epu32(STATE1, STATE0, MSG);              \
        MSG = _mm_shuffle_epi32(MSG, 0x0E);                               \
        STATE0 = _mm_sha256rnds2_epu32(STATE0, STATE1, MSG);              \
    } while (0)

    while (blocks--) {
        ABEF_SAVE = STATE0;
        CDGH_SAVE = STATE1;

        MSG0 = _mm_shuffle_epi8(
            _mm_loadu_si128((const __m128i *)(data + 0)), MASK);
        SKI_SHA256_RND4(MSG0, kSha256K[3], kSha256K[2], kSha256K[1],
                        kSha256K[0]);
        MSG1 = _mm_shuffle_epi8(
            _mm_loadu_si128((const __m128i *)(data + 16)), MASK);
        SKI_SHA256_RND4(MSG1, kSha256K[7], kSha256K[6], kSha256K[5],
                        kSha256K[4]);
        MSG0 = _mm_sha256msg1_epu32(MSG0, MSG1);
        MSG2 = _mm_shuffle_epi8(
            _mm_loadu_si128((const __m128i *)(data + 32)), MASK);
        SKI_SHA256_RND4(MSG2, kSha256K[11], kSha256K[10], kSha256K[9],
                        kSha256K[8]);
        MSG1 = _mm_sha256msg1_epu32(MSG1, MSG2);
        MSG3 = _mm_shuffle_epi8(
            _mm_loadu_si128((const __m128i *)(data + 48)), MASK);
        SKI_SHA256_RND4(MSG3, kSha256K[15], kSha256K[14], kSha256K[13],
                        kSha256K[12]);
        TMP = _mm_alignr_epi8(MSG3, MSG2, 4);
        MSG0 = _mm_add_epi32(MSG0, TMP);
        MSG0 = _mm_sha256msg2_epu32(MSG0, MSG3);
        MSG2 = _mm_sha256msg1_epu32(MSG2, MSG3);

#define SKI_SHA256_SCHEDULE(MSG_CUR, MSG_OLD, MSG_NEXT, MSG_PREV,          \
                            K3, K2, K1, K0)                               \
    do {                                                                  \
        SKI_SHA256_RND4(MSG_CUR, K3, K2, K1, K0);                         \
        TMP = _mm_alignr_epi8(MSG_CUR, MSG_PREV, 4);                      \
        MSG_NEXT = _mm_add_epi32(MSG_NEXT, TMP);                          \
        MSG_NEXT = _mm_sha256msg2_epu32(MSG_NEXT, MSG_CUR);               \
        MSG_OLD = _mm_sha256msg1_epu32(MSG_OLD, MSG_CUR);                 \
    } while (0)

        SKI_SHA256_SCHEDULE(MSG0, MSG3, MSG1, MSG3, kSha256K[19],
                            kSha256K[18], kSha256K[17], kSha256K[16]);
        SKI_SHA256_SCHEDULE(MSG1, MSG0, MSG2, MSG0, kSha256K[23],
                            kSha256K[22], kSha256K[21], kSha256K[20]);
        SKI_SHA256_SCHEDULE(MSG2, MSG1, MSG3, MSG1, kSha256K[27],
                            kSha256K[26], kSha256K[25], kSha256K[24]);
        SKI_SHA256_SCHEDULE(MSG3, MSG2, MSG0, MSG2, kSha256K[31],
                            kSha256K[30], kSha256K[29], kSha256K[28]);
        SKI_SHA256_SCHEDULE(MSG0, MSG3, MSG1, MSG3, kSha256K[35],
                            kSha256K[34], kSha256K[33], kSha256K[32]);
        SKI_SHA256_SCHEDULE(MSG1, MSG0, MSG2, MSG0, kSha256K[39],
                            kSha256K[38], kSha256K[37], kSha256K[36]);
        SKI_SHA256_SCHEDULE(MSG2, MSG1, MSG3, MSG1, kSha256K[43],
                            kSha256K[42], kSha256K[41], kSha256K[40]);
        SKI_SHA256_SCHEDULE(MSG3, MSG2, MSG0, MSG2, kSha256K[47],
                            kSha256K[46], kSha256K[45], kSha256K[44]);
        SKI_SHA256_SCHEDULE(MSG0, MSG3, MSG1, MSG3, kSha256K[51],
                            kSha256K[50], kSha256K[49], kSha256K[48]);
        SKI_SHA256_SCHEDULE(MSG1, MSG0, MSG2, MSG0, kSha256K[55],
                            kSha256K[54], kSha256K[53], kSha256K[52]);
        SKI_SHA256_SCHEDULE(MSG2, MSG1, MSG3, MSG1, kSha256K[59],
                            kSha256K[58], kSha256K[57], kSha256K[56]);
        SKI_SHA256_SCHEDULE(MSG3, MSG2, MSG0, MSG2, kSha256K[63],
                            kSha256K[62], kSha256K[61], kSha256K[60]);

#undef SKI_SHA256_SCHEDULE
        STATE0 = _mm_add_epi32(STATE0, ABEF_SAVE);
        STATE1 = _mm_add_epi32(STATE1, CDGH_SAVE);
        data += 64;
    }
#undef SKI_SHA256_RND4

    TMP = _mm_shuffle_epi32(STATE0, 0x1B);
    STATE1 = _mm_shuffle_epi32(STATE1, 0xB1);
    STATE0 = _mm_blend_epi16(TMP, STATE1, 0xF0);
    STATE1 = _mm_alignr_epi8(STATE1, TMP, 8);
    _mm_storeu_si128((__m128i *)&state[0], STATE0);
    _mm_storeu_si128((__m128i *)&state[4], STATE1);
}

bool shaext_available() {
    static const bool available = [] {
        __builtin_cpu_init();
        return __builtin_cpu_supports("sha") &&
               __builtin_cpu_supports("sse4.1");
    }();
    return available;
}
#endif

#if SKI_SHA256_HAVE_ARMV8_SHA2
#if defined(__clang__)
#define SKI_SHA256_ARMV8_TARGET __attribute__((target("sha2,neon")))
#else
#define SKI_SHA256_ARMV8_TARGET __attribute__((target("arch=armv8-a+crypto")))
#endif

SKI_SHA256_ARMV8_TARGET
void sha256_transform_armv8_sha2(uint32_t state[8],
                                 const unsigned char *data, size_t blocks) {
    uint32x4_t abcd = vld1q_u32(&state[0]);
    uint32x4_t efgh = vld1q_u32(&state[4]);
    while (blocks--) {
        const uint32x4_t abcd_orig = abcd;
        const uint32x4_t efgh_orig = efgh;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        uint32x4_t s0 = vreinterpretq_u32_u8(vld1q_u8(data + 0));
        uint32x4_t s1 = vreinterpretq_u32_u8(vld1q_u8(data + 16));
        uint32x4_t s2 = vreinterpretq_u32_u8(vld1q_u8(data + 32));
        uint32x4_t s3 = vreinterpretq_u32_u8(vld1q_u8(data + 48));
#else
        uint32x4_t s0 =
            vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 0)));
        uint32x4_t s1 =
            vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 16)));
        uint32x4_t s2 =
            vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 32)));
        uint32x4_t s3 =
            vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 48)));
#endif

#define SKI_SHA256_ARM_ROUND(SCHEDULE, K_OFFSET)                         \
        do {                                                             \
            const uint32x4_t wk = vaddq_u32(                             \
                (SCHEDULE), vld1q_u32(&kSha256K[(K_OFFSET)]));           \
            const uint32x4_t prev = abcd;                                \
            abcd = vsha256hq_u32(prev, efgh, wk);                        \
            efgh = vsha256h2q_u32(efgh, prev, wk);                       \
        } while (0)

        SKI_SHA256_ARM_ROUND(s0, 0);
        SKI_SHA256_ARM_ROUND(s1, 4);
        SKI_SHA256_ARM_ROUND(s2, 8);
        SKI_SHA256_ARM_ROUND(s3, 12);

        for (size_t offset = 16; offset < 64; offset += 16) {
            s0 = vsha256su1q_u32(vsha256su0q_u32(s0, s1), s2, s3);
            SKI_SHA256_ARM_ROUND(s0, offset);
            s1 = vsha256su1q_u32(vsha256su0q_u32(s1, s2), s3, s0);
            SKI_SHA256_ARM_ROUND(s1, offset + 4);
            s2 = vsha256su1q_u32(vsha256su0q_u32(s2, s3), s0, s1);
            SKI_SHA256_ARM_ROUND(s2, offset + 8);
            s3 = vsha256su1q_u32(vsha256su0q_u32(s3, s0), s1, s2);
            SKI_SHA256_ARM_ROUND(s3, offset + 12);
        }

#undef SKI_SHA256_ARM_ROUND

        abcd = vaddq_u32(abcd, abcd_orig);
        efgh = vaddq_u32(efgh, efgh_orig);
        data += 64;
    }
    vst1q_u32(&state[0], abcd);
    vst1q_u32(&state[4], efgh);
}

#undef SKI_SHA256_ARMV8_TARGET

bool armv8_sha2_available() {
    static const bool available = [] {
#if defined(__linux__) || defined(__ANDROID__)
        return (getauxval(AT_HWCAP) & HWCAP_SHA2) != 0;
#elif defined(__APPLE__)
        int value = 0;
        size_t size = sizeof(value);
        return sysctlbyname("hw.optional.armv8_2_sha256", &value, &size,
                            nullptr, 0) == 0 && value != 0;
#elif defined(_WIN32)
#if defined(PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE)
        return IsProcessorFeaturePresent(
                   PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE) != 0;
#else
        return false;
#endif
#else
        return false;
#endif
    }();
    return available;
}
#endif

void sha256_transform_blocks(uint32_t state[8], const unsigned char *data,
                             size_t blocks) {
#if SKI_SHA256_HAVE_SHAEXT
    if (blocks > 0 && shaext_available()) {
        sha256_transform_shaext(state, data, blocks);
        return;
    }
#elif SKI_SHA256_HAVE_ARMV8_SHA2
    if (blocks > 0 && armv8_sha2_available()) {
        sha256_transform_armv8_sha2(state, data, blocks);
        return;
    }
#endif
    for (size_t i = 0; i < blocks; ++i)
        sha256_transform(state, data + i * 64);
}

void sha256_update(sha256_context &context, const unsigned char *data,
                   size_t length) {
    context.bit_length += (uint64_t)length * 8;
    if (context.buffer_length == 0 && length >= 64) {
        const size_t blocks = length / 64;
        sha256_transform_blocks(context.state, data, blocks);
        data += blocks * 64;
        length -= blocks * 64;
    }
    while (length > 0) {
        size_t take = 64 - context.buffer_length;
        if (take > length)
            take = length;
        std::memcpy(context.buffer + context.buffer_length, data, take);
        context.buffer_length += take;
        data += take;
        length -= take;
        if (context.buffer_length == 64) {
            sha256_transform_blocks(context.state, context.buffer, 1);
            context.buffer_length = 0;
        }
    }
}

void sha256_final(sha256_context &context, unsigned char digest[32]) {
    size_t i = context.buffer_length;
    context.buffer[i++] = 0x80;
    if (i > 56) {
        while (i < 64)
            context.buffer[i++] = 0;
        sha256_transform_blocks(context.state, context.buffer, 1);
        i = 0;
    }
    while (i < 56)
        context.buffer[i++] = 0;
    uint64_t bit_length = context.bit_length;
    for (int j = 7; j >= 0; --j)
        context.buffer[56 + (7 - j)] = (unsigned char)(bit_length >> (j * 8));
    sha256_transform_blocks(context.state, context.buffer, 1);

    for (size_t j = 0; j < 8; ++j) {
        digest[j * 4] = (unsigned char)(context.state[j] >> 24);
        digest[j * 4 + 1] = (unsigned char)(context.state[j] >> 16);
        digest[j * 4 + 2] = (unsigned char)(context.state[j] >> 8);
        digest[j * 4 + 3] = (unsigned char)context.state[j];
    }
}

}  // namespace

std::string ski_sha256_bytes(std::string_view data) {
    sha256_context context;
    sha256_init(context);
    sha256_update(context, reinterpret_cast<const unsigned char *>(data.data()),
                  data.size());
    unsigned char digest[32];
    sha256_final(context, digest);
    return std::string(reinterpret_cast<const char *>(digest), sizeof digest);
}

std::string ski_hex_encode(const std::string &data) {
    static const char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(data.size() * 2);
    for (unsigned char byte : data) {
        result.push_back(digits[byte >> 4]);
        result.push_back(digits[byte & 0x0F]);
    }
    return result;
}

std::string ski_hmac_sha256_bytes(const std::string &key,
                                    const std::string &data) {
    std::string normalized_key = key;
    if (normalized_key.size() > 64)
        normalized_key = ski_sha256_bytes(normalized_key);
    normalized_key.resize(64, '\0');

    std::string inner(64, '\0');
    std::string outer(64, '\0');
    for (size_t i = 0; i < 64; ++i) {
        inner[i] = (char)((unsigned char)normalized_key[i] ^ 0x36);
        outer[i] = (char)((unsigned char)normalized_key[i] ^ 0x5C);
    }
    std::string inner_hash = ski_sha256_bytes(inner + data);
    return ski_sha256_bytes(outer + inner_hash);
}

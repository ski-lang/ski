#include "aot_provider.h"
#include "bytecode_ir_store.h"
#include "sha256.h"
#include "ski_engine.h"
#include "valuetype.h"

#include "std_fingerprint.inc"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>

#ifndef SKI_BUILD_VERSION
#define SKI_BUILD_VERSION "0.1.0"
#endif
#ifndef SKI_PROFILE_NAME
#define SKI_PROFILE_NAME "full"
#endif
#ifndef SKI_PROFILE_ID
#define SKI_PROFILE_ID 2
#endif

namespace {

std::string endian_marker() {
    const std::uint16_t probe = 1;
    return *reinterpret_cast<const std::uint8_t *>(&probe) == 1 ? "le" : "be";
}

std::string feature_marker() {
    std::string marker;
#ifdef SKI_ENABLE_FFI
    marker += "|ffi";
#endif
#ifdef SKI_ENABLE_DB
    marker += "|db";
#endif
#ifdef SKI_ENABLE_TLS
    marker += "|tls";
#endif
#ifdef SKI_ENABLE_NET
    marker += "|net";
#endif
#ifdef SKI_ENABLE_HTTP
    marker += "|http";
#endif
#ifdef SKI_ENABLE_HTTP_SERVER
    marker += "|http_server";
#endif
#ifdef SKI_ENABLE_WEBSOCKET
    marker += "|websocket";
#endif
#ifdef SKI_ENABLE_THREADS
    marker += "|threads";
#endif
#ifdef SKI_ENABLE_PROCESS
    marker += "|process";
#endif
#ifdef SKI_ENABLE_TENSOR
    marker += "|tensor";
#endif
#ifdef SKI_ENABLE_CACHE
    marker += "|cache";
#endif
#ifdef SKI_ENABLE_KV
    marker += "|kv";
#endif
    return marker;
}

const char *native_platform_key() {
#if defined(_WIN32)
    const char *os = "win";
#elif defined(__linux__)
    const char *os = "linux";
#elif defined(__APPLE__)
    const char *os = "macos";
#else
    const char *os = "other";
#endif
#if defined(__x86_64__) || defined(_M_X64)
    const char *arch = "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    const char *arch = "arm64";
#elif defined(__i386__) || defined(_M_IX86)
    const char *arch = "x86";
#else
    const char *arch = "unknown";
#endif
#if defined(_MSC_VER)
    const char *compiler = "msvc";
#elif defined(__clang__)
    const char *compiler = "clang";
#elif defined(__GNUC__)
    const char *compiler = "gcc";
#else
    const char *compiler = "unknown";
#endif
    static std::string key = std::string(os) + "-" + arch + "-" + compiler;
    return key.c_str();
}

std::uint32_t digest_u32(const std::string &data) {
    const std::string digest = ski_sha256_bytes(data);
    std::uint32_t value = 0;
    std::memcpy(&value, digest.data(), sizeof(value));
    return value;
}

std::uint32_t runtime_abi_hash() {
    std::string abi = "ski-bc-abi";
    abi += "|v=" + std::to_string(ski::bc::store::kRuntimeAbiVersion);
    abi += "|ptr=" + std::to_string(sizeof(void *));
    abi += "|value=" + std::to_string(sizeof(struct value_t));
    abi += "|endian=" + endian_marker();
    abi += "|features=" + feature_marker();
    abi += "|platform=" + std::string(native_platform_key());
    return digest_u32(abi);
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        std::fprintf(stderr,
                     "usage: %s <metadata-output>\n",
                     argc > 0 ? argv[0] : "embed_runtime_metadata");
        return 2;
    }
    std::string text;
    text += "runtime_version=";
    text += SKI_BUILD_VERSION;
    text += "\n";
    text += "runtime_abi_hash=" + std::to_string(runtime_abi_hash()) + "\n";
    text += "bytecode_ir_codec_version=" +
            std::to_string(ski::bc::store::kProtoAbiVersion) + "\n";
    text += "std_fingerprint=" + std::to_string(kStdFingerprint) + "\n";
    text += "helper_table_version=" +
            std::to_string(kSkiAotHelpersVersion) + "\n";
    text += "entry_table_version=" +
            std::to_string(kSkiAotEntryTableVersion) + "\n";
    text += "aot_manifest_version=" +
            std::to_string(kSkiAotManifestVersion) + "\n";
    text += "profile=";
    text += SKI_PROFILE_NAME;
    text += "\n";
    text += "profile_id=" + std::to_string(SKI_PROFILE_ID) + "\n";
    text += "engine_api_version=" +
            std::to_string(SKI_ENGINE_IMAGE_INFO_VERSION) + "\n";

    std::ofstream out(argv[1], std::ios::binary | std::ios::trunc);
    if (!out) {
        std::fprintf(stderr, "cannot write metadata file: %s\n", argv[1]);
        return 1;
    }
    out << text;
    if (!out) {
        std::fprintf(stderr, "failed to write metadata file: %s\n", argv[1]);
        return 1;
    }
    return 0;
}

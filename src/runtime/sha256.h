#ifndef SKI_SHA256_H
#define SKI_SHA256_H

#include <string>
#include <string_view>

/* Raw 32-byte SHA-256 digest. */
std::string ski_sha256_bytes(std::string_view data);

/* Lowercase hexadecimal encoding of raw bytes. */
std::string ski_hex_encode(const std::string &data);

/* HMAC-SHA256, returned as raw 32 bytes. */
std::string ski_hmac_sha256_bytes(const std::string &key,
                                    const std::string &data);

#endif

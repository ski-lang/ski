#include "builtins_internal.h"
#include "fs_api.h"
#include "runtime_state.h"
#include "float16.h"

#include <cstring>
#include <memory>
#include <string_view>

static bool is_valid_utf8(const char *data, size_t size) {
    size_t pos = 0;
    while (pos < size) {
        unsigned char c = (unsigned char)data[pos];
        if (c < 0x80) {
            ++pos;
            continue;
        }
        size_t n;
        unsigned char low = 0x80;
        unsigned char high = 0xBF;
        if (c >= 0xC2 && c <= 0xDF) {
            n = 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            n = 3;
            if (c == 0xE0)
                low = 0xA0;
            else if (c == 0xED)
                high = 0x9F;
        } else if (c >= 0xF0 && c <= 0xF4) {
            n = 4;
            if (c == 0xF0)
                low = 0x90;
            else if (c == 0xF4)
                high = 0x8F;
        } else {
            return false;
        }
        if (pos + n > size)
            return false;
        unsigned char second = (unsigned char)data[pos + 1];
        if (second < low || second > high)
            return false;
        for (size_t i = 2; i < n; ++i) {
            if (((unsigned char)data[pos + i] & 0xC0) != 0x80)
                return false;
        }
        pos += n;
    }
    return true;
}

static std::string bytes_to_hex_string(const char *data, size_t size) {
    static const char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(size * 2);
    for (size_t i = 0; i < size; ++i) {
        unsigned char byte = (unsigned char)data[i];
        result.push_back(digits[byte >> 4]);
        result.push_back(digits[byte & 0x0F]);
    }
    return result;
}

static int hex_digit_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void pack_raw_bits(unsigned long long bits, long long size,
                          bool little, std::string &data) {
    data.assign((size_t)size, '\0');
    for (long long i = 0; i < size; ++i) {
        unsigned char byte = (unsigned char)(bits & 0xFF);
        size_t pos = little ? (size_t)i : (size_t)(size - 1 - i);
        data[pos] = (char)byte;
        bits >>= 8;
    }
}

static bool pack_integer_bytes(long long value, long long size, bool little,
                               std::string &data, const char *who) {
    if (size < 1 || size > 8) {
        yyerror("%s size must be between 1 and 8", who);
        return false;
    }
    if (size < 8) {
        unsigned bits = (unsigned)(size * 8);
        long long minimum = -(1LL << (bits - 1));
        long long maximum = (1LL << bits) - 1;
        if (value < minimum || value > maximum) {
            yyerror("%s value %lld does not fit in %lld bytes", who, value,
                    size);
            return false;
        }
    }
    pack_raw_bits((unsigned long long)value, size, little, data);
    return true;
}

static bool parse_byteorder(struct value_t *value, const char *who,
                            bool &little) {
    int variant = -1;
    if (!builtin_enum_arg(value, "std.bytes", "ByteOrder", variant)) {
        yyerror("%s byteorder must be std.bytes.ByteOrder", who);
        return false;
    }
    const std::string &name =
        ((struct enum_value_t *)value)
            ->def->variants[(size_t)variant]
            .name;
    if (name == "Little") {
        little = true;
        return true;
    }
    if (name == "Big") {
        little = false;
        return true;
    }
    yyerror("%s byteorder must be std.bytes.ByteOrder.Little or .Big", who);
    return false;
}

static bool parse_byteorder_text(const char *text, bool &little) {
    if (std::strcmp(text, "little") == 0 || std::strcmp(text, "le") == 0 ||
        std::strcmp(text, "little-endian") == 0) {
        little = true;
        return true;
    }
    if (std::strcmp(text, "big") == 0 || std::strcmp(text, "be") == 0 ||
        std::strcmp(text, "big-endian") == 0) {
        little = false;
        return true;
    }
    return false;
}

static bool parse_bytes_options(const std::vector<struct value_t *> &args,
                                std::size_t index, const char *who, bool task,
                                long long &timeout_ms) {
    struct value_t *options = NULL;
    timeout_ms = 0;
    if (!ski_fs::get_options_arg(args, index, options, who))
        return false;
    if (task && !ski_fs::timeout_option(options, timeout_ms, who))
        return false;
    if (task)
        return ski_fs::validate_options(options, who, {"timeout_ms"});
    return ski_fs::validate_options(options, who, {});
}

static struct value_t *do_read_bytes(const std::string &resolved_path) {
    std::string data;
    if (!ski_fs::read_file_data(resolved_path, data))
        return NULL;
    return newbytesval(std::move(data));
}

static struct value_t *do_write_bytes(const std::string &resolved_path,
                                      const std::string &data, bool append) {
    if (!ski_fs::write_file_data(resolved_path, data, append))
        return NULL;
    return newintval((long long)data.size());
}

struct value_t *call_bytes_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    struct value_t *arg = args.empty() ? NULL : args[0];
    struct value_t *ret = NULL;
    switch (functype) {
        case B_bytes_from_string: {
            if (arg->type != T_string) {
                yyerror("bytes_from_string expects a string, got %s",
                        typename_of(arg));
                break;
            }
            const char *text = ((struct string_value_t *)arg)->value;
            ret = newbytesval(std::string(text, std::strlen(text)));
            break;
        }
        case B_bytes_to_string: {
            if (arg->type != T_bytes) {
                yyerror("bytes_to_string expects bytes, got %s",
                        typename_of(arg));
                break;
            }
            const bytes_buffer &data = ((struct bytes_value_t *)arg)->value;
            const char *ptr = data.data();
            const size_t len = data.size();
            if (std::memchr(ptr, '\0', len) != nullptr) {
                yyerror("bytes_to_string: bytes contain NUL byte");
                break;
            }
            if (!is_valid_utf8(ptr, len)) {
                yyerror("bytes_to_string: bytes are not valid UTF-8");
                break;
            }
            ret = newstrval(ptr, len);
            break;
        }
        case B_bytes_from_char: {
            if (arg->type != T_char) {
                yyerror("bytes_from_char expects char, got %s",
                        typename_of(arg));
                break;
            }
            std::string data;
            if (!utf8_encode(((struct char_value_t *)arg)->value, data)) {
                yyerror("bytes_from_char: invalid char value");
                break;
            }
            ret = newbytesval(data);
            break;
        }
        case B_char_from_bytes: {
            if (arg->type != T_bytes) {
                yyerror("char_from_bytes expects bytes, got %s",
                        typename_of(arg));
                break;
            }
            const bytes_buffer &data = ((struct bytes_value_t *)arg)->value;
            size_t consumed = 0;
            unsigned int codepoint = 0;
            if (!utf8_decode_one(data.data(), data.size(), consumed,
                                 codepoint) ||
                consumed != data.size()) {
                yyerror("char_from_bytes expects exactly one UTF-8 character");
                break;
            }
            ret = newcharval(codepoint);
            break;
        }
        case B_bytes_len: {
            if (arg->type != T_bytes) {
                yyerror("bytes_len expects bytes, got %s", typename_of(arg));
                break;
            }
            ret = newintval((long long)((struct bytes_value_t *)arg)->value.size());
            break;
        }
        case B_bytes_get: {
            if (args[0]->type != T_bytes) {
                yyerror("bytes_get expects bytes, got %s",
                        typename_of(args[0]));
                break;
            }
            if (args[1]->type != T_int) {
                yyerror("bytes_get index must be an integer, got %s",
                        typename_of(args[1]));
                break;
            }
            const bytes_buffer &data = ((struct bytes_value_t *)args[0])->value;
            long long i = ((struct int_value_t *)args[1])->value;
            if (i < 0 || (unsigned long long)i >= data.size()) {
                yyerror("bytes_get index %lld out of range", i);
                break;
            }
            ret = newbyteval((unsigned char)data[(size_t)i]);
            break;
        }
        case B_bytes_slice: {
            if (arg->type != T_bytes) {
                yyerror("bytes_slice expects bytes, got %s", typename_of(arg));
                break;
            }
            if (args[1]->type != T_int ||
                ((struct int_value_t *)args[1])->value < 0) {
                yyerror("bytes_slice start must be a non-negative integer");
                break;
            }
            size_t start = (size_t)((struct int_value_t *)args[1])->value;
            size_t count = std::string::npos;
            if (args.size() == 3) {
                if (args[2]->type != T_int ||
                    ((struct int_value_t *)args[2])->value < 0) {
                    yyerror("bytes_slice length must be a non-negative integer");
                    break;
                }
                count = (size_t)((struct int_value_t *)args[2])->value;
            }
            const bytes_buffer &data = ((struct bytes_value_t *)arg)->value;
            const size_t size = data.size();
            if (start > size)
                start = size;
            if (count > size - start)
                count = size - start;
            ret = newbytesval(std::string(data.data() + start, count));
            break;
        }
        case B_bytes_view: {
            if (arg->type != T_bytes) {
                yyerror("bytes_view expects bytes, got %s", typename_of(arg));
                break;
            }
            if (args.size() < 2 || args.size() > 3) {
                yyerror("bytes_view expects 2 or 3 arguments, got %d",
                        (int)args.size());
                break;
            }
            if (args[1]->type != T_int ||
                ((struct int_value_t *)args[1])->value < 0) {
                yyerror("bytes_view start must be a non-negative integer");
                break;
            }
            size_t start = (size_t)((struct int_value_t *)args[1])->value;
            size_t count = std::string::npos;
            if (args.size() == 3) {
                if (args[2]->type != T_int ||
                    ((struct int_value_t *)args[2])->value < 0) {
                    yyerror("bytes_view length must be a non-negative integer");
                    break;
                }
                count = (size_t)((struct int_value_t *)args[2])->value;
            }
            const bytes_buffer &data = ((struct bytes_value_t *)arg)->value;
            const size_t size = data.size();
            if (start > size)
                start = size;
            if (count > size - start)
                count = size - start;
            const char *base = data.data();
            std::shared_ptr<void> owner;
            if (data.storage) {
                owner = data.storage;
            } else if (data.owner) {
                owner = data.owner;
            } else {
                auto copy = std::make_shared<std::string>(base, size);
                base = copy->data();
                owner = copy;
            }
            ret = newbytesview(base + start, count, std::move(owner));
            break;
        }
        case B_bytes_extend_in_place: {
            if (args.size() != 2 || !args[0] || args[0]->type != T_bytes) {
                yyerror("std.bytes.extend_in_place expects bytes and "
                        "bytes/string");
                break;
            }
            if (value_is_readonly(args[0])) {
                yyerror("cannot modify read-only bytes");
                break;
            }
            std::string extra;
            if (args[1] && args[1]->type == T_bytes) {
                const bytes_buffer &src = ((struct bytes_value_t *)args[1])->value;
                extra.assign(src.data(), src.size());
            } else if (args[1] && args[1]->type == T_string)
                extra = ((struct string_value_t *)args[1])->value;
            else {
                yyerror("std.bytes.extend_in_place expects bytes or string, "
                        "got %s", args[1] ? typename_of(args[1]) : "null");
                break;
            }
            struct bytes_value_t *target = (struct bytes_value_t *)args[0];
            if (!target->value.storage) {
                target->value.storage = std::make_shared<std::string>();
            } else if (target->value.storage.use_count() > 2) {
                target->value.storage = std::make_shared<std::string>(
                    *target->value.storage);
            }
            target->value.storage->append(extra);
            ret = dupval(args[0]);
            break;
        }
        case B_bytes_concat: {
            if (args[0]->type != T_bytes || args[1]->type != T_bytes) {
                yyerror("bytes_concat expects two bytes values, got %s and %s",
                        typename_of(args[0]), typename_of(args[1]));
                break;
            }
            const bytes_buffer &left = ((struct bytes_value_t *)args[0])->value;
            const bytes_buffer &right = ((struct bytes_value_t *)args[1])->value;
            std::string data(left.data(), left.size());
            data.append(right.data(), right.size());
            ret = newbytesval(std::move(data));
            break;
        }
        case B_bytes_find: {
            if (args.size() < 2 || args.size() > 3 ||
                !args[0] || args[0]->type != T_bytes) {
                yyerror("bytes_find expects bytes, needle and optional start");
                break;
            }
            std::string_view needle;
            if (args[1] && args[1]->type == T_bytes) {
                const bytes_buffer &src = ((struct bytes_value_t *)args[1])->value;
                needle = std::string_view(src.data(), src.size());
            } else if (args[1] && args[1]->type == T_string) {
                needle = std::string_view(
                    ((struct string_value_t *)args[1])->value);
            } else {
                yyerror("bytes_find needle must be bytes or string");
                break;
            }
            long long start = 0;
            if (args.size() == 3) {
                if (!args[2] || args[2]->type != T_int ||
                    ((struct int_value_t *)args[2])->value < 0) {
                    yyerror("bytes_find start must be a non-negative integer");
                    break;
                }
                start = ((struct int_value_t *)args[2])->value;
            }
            const bytes_buffer &buf = ((struct bytes_value_t *)args[0])->value;
            std::string_view data(buf.data(), buf.size());
            if ((unsigned long long)start > data.size()) {
                ret = newintval(-1);
                break;
            }
            const size_t found = data.find(needle, (size_t)start);
            ret = newintval(found == std::string_view::npos
                                ? -1
                                : (long long)found);
            break;
        }
        case B_bytes_hex: {
            if (arg->type != T_bytes) {
                yyerror("bytes_hex expects bytes, got %s", typename_of(arg));
                break;
            }
            const bytes_buffer &data = ((struct bytes_value_t *)arg)->value;
            ret = newstrval(
                bytes_to_hex_string(data.data(), data.size()).c_str());
            break;
        }
        case B_bytes_from_hex: {
            if (arg->type != T_string) {
                yyerror("bytes_from_hex expects a string, got %s",
                        typename_of(arg));
                break;
            }
            const char *text = ((struct string_value_t *)arg)->value;
            size_t len = std::strlen(text);
            if (len % 2 != 0) {
                yyerror("bytes_from_hex expects an even number of hex digits");
                break;
            }
            std::string data;
            data.reserve(len / 2);
            bool ok = true;
            for (size_t i = 0; i < len; i += 2) {
                int hi = hex_digit_value(text[i]);
                int lo = hex_digit_value(text[i + 1]);
                if (hi < 0 || lo < 0) {
                    yyerror("bytes_from_hex: invalid hex digit at position %zu",
                            i);
                    ok = false;
                    break;
                }
                data.push_back((char)(unsigned char)((hi << 4) | lo));
            }
            if (ok)
                ret = newbytesval(std::move(data));
            break;
        }
        case B_bytes_to_int: {
            if (args[0]->type != T_bytes) {
                yyerror("bytes_to_int expects bytes, got %s",
                        typename_of(args[0]));
                break;
            }
            if (args[1]->type != T_int) {
                yyerror("bytes_to_int size must be an integer");
                break;
            }
            long long size = ((struct int_value_t *)args[1])->value;
            if (size < 1 || size > 8) {
                yyerror("bytes_to_int size must be between 1 and 8");
                break;
            }
            bool little = false;
            if (!parse_byteorder(args[2], "bytes_to_int", little))
                break;
            long long offset = 0;
            if (args.size() >= 4) {
                if (args[3]->type != T_int ||
                    ((struct int_value_t *)args[3])->value < 0) {
                    yyerror("bytes_to_int offset must be a non-negative integer");
                    break;
                }
                offset = ((struct int_value_t *)args[3])->value;
            }
            bool is_signed = args.size() == 5 && truthy(args[4]);
            const bytes_buffer &data = ((struct bytes_value_t *)args[0])->value;
            size_t start = (size_t)offset;
            size_t count = (size_t)size;
            if (start > data.size() || count > data.size() - start) {
                yyerror("bytes_to_int: need %lld bytes at offset %lld, got %zu",
                        size, offset, data.size());
                break;
            }
            unsigned long long value = 0;
            for (size_t i = 0; i < count; ++i) {
                size_t pos = little ? start + count - 1 - i : start + i;
                value = (value << 8) | (unsigned char)data[pos];
            }
            if (is_signed) {
                if (count < 8) {
                    unsigned long long sign_bit = 1ULL << (count * 8 - 1);
                    if (value & sign_bit)
                        value -= (1ULL << (count * 8));
                }
                ret = newintval((long long)value);
            } else if (value > 0x7FFFFFFFFFFFFFFFULL) {
                yyerror("bytes_to_int: unsigned 64-bit value is too large");
            } else {
                ret = newintval((long long)value);
            }
            break;
        }
        case B_int_to_bytes: {
            if (args[0]->type != T_int) {
                yyerror("int_to_bytes expects an integer value, got %s",
                        typename_of(args[0]));
                break;
            }
            if (args[1]->type != T_int) {
                yyerror("int_to_bytes size must be an integer");
                break;
            }
            long long size = ((struct int_value_t *)args[1])->value;
            bool little = false;
            if (!parse_byteorder(args[2], "int_to_bytes", little))
                break;
            std::string data;
            if (!pack_integer_bytes(
                    ((struct int_value_t *)args[0])->value, size, little, data,
                    "int_to_bytes"))
                break;
            ret = newbytesval(std::move(data));
            break;
        }
        case B_bytes_from_f16:
        case B_bytes_from_f32:
        case B_bytes_from_f64:
        case B_bytes_from_bf16: {
            const char *who =
                functype == B_bytes_from_f16
                    ? "bytes_from_f16"
                    : (functype == B_bytes_from_f32
                           ? "bytes_from_f32"
                           : (functype == B_bytes_from_f64
                                  ? "bytes_from_f64" : "bytes_from_bf16"));
            if (args.empty() || args.size() > 2) {
                yyerror("%s expects 1 to 2 arguments, got %d", who,
                        (int)args.size());
                break;
            }
            if (!is_numeric(args[0])) {
                yyerror("%s expects a number, got %s", who,
                        typename_of(args[0]));
                break;
            }
            bool little = true;
            if (args.size() == 2 &&
                !parse_byteorder(args[1], who, little))
                break;
            const float narrowed = (float)as_double(args[0]);
            unsigned long long bits = 0;
            long long size = 0;
            if (functype == B_bytes_from_f16) {
                bits = tensor_float_to_half(narrowed);
                size = 2;
            } else if (functype == B_bytes_from_bf16) {
                bits = tensor_float_to_bf16(narrowed);
                size = 2;
            } else if (functype == B_bytes_from_f32) {
                std::uint32_t raw = 0;
                std::memcpy(&raw, &narrowed, sizeof(raw));
                bits = raw;
                size = 4;
            } else {
                const double wide = as_double(args[0]);
                std::memcpy(&bits, &wide, sizeof(bits));
                size = 8;
            }
            std::string data;
            pack_raw_bits(bits, size, little, data);
            ret = newbytesval(std::move(data));
            break;
        }
        case B_bytes_from_i32: {
            if (args.empty() || args.size() > 2) {
                yyerror("bytes_from_i32 expects 1 to 2 arguments, got %d",
                        (int)args.size());
                break;
            }
            if (args[0]->type != T_int) {
                yyerror("bytes_from_i32 expects an integer value, got %s",
                        typename_of(args[0]));
                break;
            }
            bool little = true;
            if (args.size() == 2 &&
                !parse_byteorder(args[1], "bytes_from_i32", little))
                break;
            std::string data;
            if (!pack_integer_bytes(
                    ((struct int_value_t *)args[0])->value, 4, little, data,
                    "bytes_from_i32"))
                break;
            ret = newbytesval(std::move(data));
            break;
        }
        case B_bytes_from_byte: {
            if (args.size() != 1) {
                yyerror("bytes_from_byte expects 1 argument, got %d",
                        (int)args.size());
                break;
            }
            long long value = 0;
            if (args[0]->type == T_byte) {
                value = (long long)((struct byte_value_t *)args[0])->value;
            } else if (args[0]->type == T_int) {
                value = ((struct int_value_t *)args[0])->value;
            } else {
                yyerror("bytes_from_byte expects a byte or integer, got %s",
                        typename_of(args[0]));
                break;
            }
            std::string data;
            if (!pack_integer_bytes(value, 1, true, data, "bytes_from_byte"))
                break;
            ret = newbytesval(std::move(data));
            break;
        }
        case B_bytes_byte_order: {
            if (args[0]->type != T_string) {
                yyerror("bytes_byte_order expects a string, got %s",
                        typename_of(args[0]));
                break;
            }
            bool little = false;
            if (!parse_byteorder_text(
                    ((struct string_value_t *)args[0])->value, little)) {
                yyerror("bytes_byte_order must be \"little\" or \"big\"");
                break;
            }
            ret = builtin_enum_value("std.bytes", "ByteOrder",
                                     little ? "Little" : "Big");
            if (!ret)
                yyerror("std.bytes.ByteOrder is not registered");
            break;
        }
        case B_read_bytes: {
            std::string path;
            long long timeout_ms = 0;
            if (!ski_fs::check_arg_count(args, 1, 2) ||
                !ski_fs::require_string(args[0], "path", path) ||
                !parse_bytes_options(args, 1, "std.fs.read_bytes", false,
                                     timeout_ms))
                break;
            ret = do_read_bytes(thread_resolve_path(path));
            break;
        }
        case B_write_bytes:
        case B_append_bytes: {
            const char *who = functype == B_write_bytes
                                  ? "std.fs.write_bytes"
                                  : "std.fs.append_bytes";
            std::string path;
            std::string data;
            long long timeout_ms = 0;
            if (!ski_fs::check_arg_count(args, 2, 3) ||
                !ski_fs::require_string(args[0], "path", path) ||
                !ski_fs::require_bytes(args[1], data) ||
                !parse_bytes_options(args, 2, who, false, timeout_ms))
                break;
            ret = do_write_bytes(thread_resolve_path(path), data,
                                 functype == B_append_bytes);
            break;
        }
        case B_fs_read_bytes_async: {
            std::string path;
            long long timeout_ms = 0;
            if (!ski_fs::check_arg_count(args, 1, 2) ||
                !ski_fs::require_string(args[0], "path", path) ||
                !parse_bytes_options(args, 1, "std.fs.read_bytes_async", true,
                                     timeout_ms))
                break;
            const std::string resolved = thread_resolve_path(path);
            ret = ski_fs::spawn_task(
                [resolved]() -> struct value_t * {
                    return do_read_bytes(resolved);
                });
            break;
        }
        case B_fs_write_bytes_async:
        case B_fs_append_bytes_async: {
            const char *who = functype == B_fs_write_bytes_async
                                  ? "std.fs.write_bytes_async"
                                  : "std.fs.append_bytes_async";
            std::string path;
            std::string data;
            long long timeout_ms = 0;
            if (!ski_fs::check_arg_count(args, 2, 3) ||
                !ski_fs::require_string(args[0], "path", path) ||
                !ski_fs::require_bytes(args[1], data) ||
                !parse_bytes_options(args, 2, who, true, timeout_ms))
                break;
            const std::string resolved = thread_resolve_path(path);
            const bool append = functype == B_fs_append_bytes_async;
            ret = ski_fs::spawn_task(
                [resolved, data, append]() -> struct value_t * {
                    return do_write_bytes(resolved, data, append);
                });
            break;
        }
        default:
            yyerror("unknown built-in function %d", functype);
            break;
    }
    return ret;
}

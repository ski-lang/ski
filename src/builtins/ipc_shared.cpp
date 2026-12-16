#include "ipc_shared.h"
#include "builtins_support.h"

#include "builtins_internal.h"
#include "builtin_ids.h"
#include "dict.h"
#include "fiber.h"
#include "path.h"
#include "valuetype.h"

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <thread>
#include <unistd.h>
#endif

namespace {

#if !defined(_WIN32)
using ski::builtins_internal::dict_get;
#endif

value_t *shared_fail(const char *kind, const std::string &message) {
    eval_raise(newerrorval(kind, message.c_str()));
    return nullptr;
}

#if !defined(_WIN32)

constexpr uint64_t kSharedMagic = 0x534B495043534831ULL; /* SKIPCSH1 */
constexpr uint32_t kSharedVersion = 1;
constexpr std::size_t kHeaderBytes = 16; /* magic + version + slot count */

uint64_t slot_hash(const std::string &name) {
    uint64_t hash = 1469598103934665603ULL;
    for (unsigned char byte : name) {
        hash ^= (uint64_t)byte;
        hash *= 1099511628211ULL;
    }
    return hash;
}

struct shared_state_value
    : std::enable_shared_from_this<shared_state_value> {
    std::string path;
    std::vector<std::string> slots;
    std::unordered_map<std::string, std::size_t> index;
    void *mapping = nullptr;
    std::size_t mapping_size = 0;
    long long *data = nullptr;
    bool remove_on_close = false;

    ~shared_state_value() { close(); }

    void close() {
        if (mapping) {
            ::munmap(mapping, mapping_size);
            mapping = nullptr;
            data = nullptr;
            mapping_size = 0;
        }
        if (remove_on_close && !path.empty()) {
            ::unlink(path.c_str());
            path.clear();
            remove_on_close = false;
        }
    }

    bool closed() const { return mapping == nullptr; }
};

std::string shared_describe(const void *data) {
    const shared_state_value *state =
        static_cast<const shared_state_value *>(data);
    if (!state || state->closed())
        return "<ipc shared_state: closed>";
    return "<ipc shared_state>";
}

value_t *shared_state_get_field(value_t *self, void *data,
                                const char *name);

value_t *shared_state_get_field_plain(void *data, const char *name) {
    return shared_state_get_field(nullptr, data, name);
}

const native_type kSharedStateType = {
    "ipc_shared_state",
    shared_describe,
    nullptr,
    shared_state_get_field_plain,
    nullptr,
    nullptr,
    shared_state_get_field,
};

bool validate_slots(value_t *value, std::vector<std::string> &slots,
                    std::string &error) {
    if (!value || value->type != T_list) {
        error = "ipc.shared_state slots must be a list of strings";
        return false;
    }
    for (value_t *item : ((list_value_t *)value)->payload->items) {
        if (!item || item->type != T_string ||
            ((string_value_t *)item)->value[0] == '\0') {
            error = "ipc.shared_state slot names must be non-empty strings";
            return false;
        }
        slots.push_back(((string_value_t *)item)->value);
    }
    std::sort(slots.begin(), slots.end());
    for (std::size_t i = 1; i < slots.size(); ++i) {
        if (slots[i] == slots[i - 1]) {
            error = "ipc.shared_state slot names must be unique";
            return false;
        }
    }
    return true;
}

bool read_bool_option(value_t *options, const char *key,
                      bool &out, std::string &error) {
    value_t *value = dict_get(options, key);
    if (!value)
        return true;
    if (value->type != T_bool) {
        error = std::string("ipc.shared_state ") + key + " must be a bool";
        return false;
    }
    out = ((bool_value_t *)value)->value;
    return true;
}

bool header_matches(const void *mapping,
                    const std::vector<std::string> &slots,
                    std::string &error) {
    const char *bytes = static_cast<const char *>(mapping);
    uint64_t magic = 0;
    uint32_t version = 0;
    uint32_t count = 0;
    std::memcpy(&magic, bytes, sizeof(magic));
    std::memcpy(&version, bytes + sizeof(magic), sizeof(version));
    std::memcpy(&count, bytes + sizeof(magic) + sizeof(version),
                sizeof(count));
    if (magic != kSharedMagic || version != kSharedVersion ||
        count != slots.size()) {
        error = "ipc.shared_state header or slot schema mismatch";
        return false;
    }
    const uint64_t *stored =
        reinterpret_cast<const uint64_t *>(bytes + kHeaderBytes);
    for (std::size_t i = 0; i < slots.size(); ++i) {
        if (stored[i] != slot_hash(slots[i])) {
            error = "ipc.shared_state slot schema mismatch";
            return false;
        }
    }
    return true;
}

value_t *open_shared_state(const std::vector<value_t *> &args) {
    if (args.empty() || args.size() > 2 ||
        args[0]->type != T_string) {
        yyerror("ipc.shared_state expects path[, options]");
        return nullptr;
    }
    const std::string path = ((string_value_t *)args[0])->value;
    if (path.empty() || path.find('\0') != std::string::npos) {
        yyerror("ipc.shared_state path must be a non-empty string");
        return nullptr;
    }
    value_t *options = args.size() == 2 ? args[1] : nullptr;
    if (options && options->type != T_dict) {
        yyerror("ipc.shared_state options must be a dict");
        return nullptr;
    }
    std::vector<std::string> slots;
    std::string error;
    value_t *slots_value = dict_get(options, "slots");
    if (!validate_slots(slots_value, slots, error)) {
        yyerror("%s", error.c_str());
        return nullptr;
    }
    bool create = false;
    bool remove_on_close = false;
    if (!read_bool_option(options, "create", create, error) ||
        !read_bool_option(options, "remove_on_close",
                          remove_on_close, error)) {
        yyerror("%s", error.c_str());
        return nullptr;
    }

    const std::size_t data_offset =
        kHeaderBytes + slots.size() * sizeof(uint64_t);
    const std::size_t total_size =
        data_offset + slots.size() * sizeof(long long);
    const std::string native_path =
        ski::path_from_utf8(path).string();

    int flags = O_RDWR;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    int fd = -1;
    bool created = false;
    if (create) {
        fd = ::open(native_path.c_str(), flags | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) {
            created = true;
        } else if (errno == EEXIST) {
            fd = ::open(native_path.c_str(), flags);
        }
    } else {
        fd = ::open(native_path.c_str(), flags);
    }
    if (fd < 0) {
        const int saved = errno;
        return shared_fail(
            saved == ENOENT ? "ipc.not_found" : "ipc.invalid_state",
            std::string("ipc.shared_state cannot open state: ") +
                std::strerror(saved));
    }
    if (created) {
        if (::fchmod(fd, 0600) != 0 ||
            ::ftruncate(fd, (off_t)total_size) != 0) {
            const int saved = errno;
            ::close(fd);
            ::unlink(native_path.c_str());
            return shared_fail("ipc.invalid_state",
                               std::string("ipc.shared_state cannot "
                                           "initialize state: ") +
                                   std::strerror(saved));
        }
        std::vector<char> header(data_offset, 0);
        const uint64_t magic = kSharedMagic;
        const uint32_t version = kSharedVersion;
        const uint32_t count = (uint32_t)slots.size();
        std::memcpy(header.data(), &magic, sizeof(magic));
        std::memcpy(header.data() + sizeof(magic), &version,
                    sizeof(version));
        std::memcpy(header.data() + sizeof(magic) + sizeof(version),
                    &count, sizeof(count));
        for (std::size_t i = 0; i < slots.size(); ++i) {
            const uint64_t hash = slot_hash(slots[i]);
            std::memcpy(header.data() + kHeaderBytes +
                            i * sizeof(uint64_t),
                        &hash, sizeof(hash));
        }
        if (::pwrite(fd, header.data(), header.size(), 0) !=
            (ssize_t)header.size()) {
            const int saved = errno;
            ::close(fd);
            ::unlink(native_path.c_str());
            return shared_fail("ipc.invalid_state",
                               std::string("ipc.shared_state cannot "
                                           "write header: ") +
                                   std::strerror(saved));
        }
    } else {
        struct stat info;
        if (::fstat(fd, &info) != 0 ||
            info.st_size < (off_t)total_size) {
            const int saved = errno;
            ::close(fd);
            return shared_fail("ipc.state_mismatch",
                               std::string("ipc.shared_state size does not "
                                           "match slots: ") +
                                   std::strerror(saved));
        }
    }

    void *mapping = ::mmap(nullptr, total_size, PROT_READ | PROT_WRITE,
                           MAP_SHARED, fd, 0);
    const int saved = errno;
    ::close(fd);
    if (mapping == MAP_FAILED) {
        return shared_fail("ipc.invalid_state",
                           std::string("ipc.shared_state cannot map: ") +
                               std::strerror(saved));
    }
    if (!header_matches(mapping, slots, error)) {
        ::munmap(mapping, total_size);
        return shared_fail("ipc.state_mismatch", error);
    }

    auto state = std::make_shared<shared_state_value>();
    state->path = native_path;
    state->slots = slots;
    state->mapping = mapping;
    state->mapping_size = total_size;
    state->data = reinterpret_cast<long long *>(
        static_cast<char *>(mapping) + data_offset);
    state->remove_on_close = remove_on_close;
    for (std::size_t i = 0; i < slots.size(); ++i)
        state->index[slots[i]] = i;

    return newuserdataval(&kSharedStateType, std::move(state));
}

bool slot_index(const shared_state_value *state, value_t *value,
                std::size_t &index, const char *operation) {
    if (!value || value->type != T_string) {
        yyerror("ipc shared_state.%s expects a slot name", operation);
        return false;
    }
    const std::string name = ((string_value_t *)value)->value;
    auto found = state->index.find(name);
    if (found == state->index.end()) {
        yyerror("ipc shared_state has no slot %s", name.c_str());
        return false;
    }
    index = found->second;
    return true;
}

value_t *shared_state_get_field(value_t *self, void *data,
                                const char *name) {
    shared_state_value *raw = static_cast<shared_state_value *>(data);
    if (!raw || !name) {
        yyerror("ipc.shared_state has no such field");
        return nullptr;
    }
    std::shared_ptr<shared_state_value> state = raw->shared_from_this();
    auto method = [state, self](
        std::function<value_t *(const std::vector<value_t *> &)> call) {
        value_t *fn = newnativeval(std::move(call), state);
        native_add_child(fn, self);
        return fn;
    };
    if (std::strcmp(name, "load") == 0) {
        return method([state](const std::vector<value_t *> &args) {
            if (args.size() != 1) {
                yyerror("ipc shared_state.load expects a slot name");
                return (value_t *)nullptr;
            }
            if (state->closed()) {
                yyerror("ipc shared_state is closed");
                return (value_t *)nullptr;
            }
            std::size_t index = 0;
            if (!slot_index(state.get(), args[0], index, "load"))
                return (value_t *)nullptr;
            return newintval(
                __atomic_load_n(state->data + index, __ATOMIC_SEQ_CST));
        });
    }
    if (std::strcmp(name, "store") == 0) {
        return method([state](const std::vector<value_t *> &args) {
            if (args.size() != 2 || args[1]->type != T_int) {
                yyerror("ipc shared_state.store expects slot and int");
                return (value_t *)nullptr;
            }
            if (state->closed()) {
                yyerror("ipc shared_state is closed");
                return (value_t *)nullptr;
            }
            std::size_t index = 0;
            if (!slot_index(state.get(), args[0], index, "store"))
                return (value_t *)nullptr;
            __atomic_store_n(state->data + index,
                             ((int_value_t *)args[1])->value,
                             __ATOMIC_SEQ_CST);
            return (value_t *)newnull();
        });
    }
    if (std::strcmp(name, "fetch_add") == 0) {
        return method([state](const std::vector<value_t *> &args) {
            if (args.size() != 2 || args[1]->type != T_int) {
                yyerror("ipc shared_state.fetch_add expects slot and int");
                return (value_t *)nullptr;
            }
            if (state->closed()) {
                yyerror("ipc shared_state is closed");
                return (value_t *)nullptr;
            }
            std::size_t index = 0;
            if (!slot_index(state.get(), args[0], index, "fetch_add"))
                return (value_t *)nullptr;
            return newintval(__atomic_fetch_add(
                state->data + index, ((int_value_t *)args[1])->value,
                __ATOMIC_SEQ_CST));
        });
    }
    if (std::strcmp(name, "compare_exchange") == 0) {
        return method([state](const std::vector<value_t *> &args) {
            if (args.size() != 3 || args[1]->type != T_int ||
                args[2]->type != T_int) {
                yyerror("ipc shared_state.compare_exchange expects slot, "
                        "expected and desired ints");
                return (value_t *)nullptr;
            }
            if (state->closed()) {
                yyerror("ipc shared_state is closed");
                return (value_t *)nullptr;
            }
            std::size_t index = 0;
            if (!slot_index(state.get(), args[0], index,
                            "compare_exchange"))
                return (value_t *)nullptr;
            long long expected = ((int_value_t *)args[1])->value;
            const bool exchanged = __atomic_compare_exchange_n(
                state->data + index, &expected,
                ((int_value_t *)args[2])->value, false,
                __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            return newboolval(exchanged);
        });
    }
    if (std::strcmp(name, "close") == 0) {
        return method([state](const std::vector<value_t *> &args) {
            if (!args.empty()) {
                yyerror("ipc shared_state.close expects no arguments");
                return (value_t *)nullptr;
            }
            state->close();
            return (value_t *)newnull();
        });
    }
    if (std::strcmp(name, "slots") == 0) {
        return method([state](const std::vector<value_t *> &args) {
            if (!args.empty()) {
                yyerror("ipc shared_state.slots expects no arguments");
                return (value_t *)nullptr;
            }
            value_t *result = (value_t *)newlistval();
            for (const std::string &slot : state->slots)
                ((list_value_t *)result)
                    ->payload->items.push_back(newstrval(slot.c_str()));
            return result;
        });
    }
    yyerror("ipc.shared_state has no field %s", name);
    return nullptr;
}

struct ipc_lock_value : std::enable_shared_from_this<ipc_lock_value> {
    std::string path;
    int fd = -1;
    bool held = false;

    ~ipc_lock_value() { release(); }

    void release() {
        if (!held)
            return;
        held = false;
        if (fd >= 0) {
            ::flock(fd, LOCK_UN);
            ::close(fd);
            fd = -1;
        }
    }
};

bool acquire_ipc_lock(int fd, long long timeout_ms, std::string &error) {
    if (timeout_ms <= 0) {
        while (::flock(fd, LOCK_EX) != 0) {
            if (errno != EINTR) {
                error = std::string("ipc.lock: ") + std::strerror(errno);
                return false;
            }
        }
        return true;
    }
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    for (;;) {
        if (::flock(fd, LOCK_EX | LOCK_NB) == 0)
            return true;
        if (errno != EWOULDBLOCK && errno != EAGAIN && errno != EINTR) {
            error = std::string("ipc.lock: ") + std::strerror(errno);
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            error = "ipc.lock: timed out waiting for the lock";
            return false;
        }
        if (fiber_in_fiber())
            fiber_wait_for([] { return false; }, 1);
        else
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

value_t *ipc_lock_get_field(void *data, const char *name) {
    ipc_lock_value *raw = static_cast<ipc_lock_value *>(data);
    if (!raw || !name) {
        yyerror("std.ipc.Lock has no such field");
        return nullptr;
    }
    std::shared_ptr<ipc_lock_value> state = raw->shared_from_this();
    if (std::strcmp(name, "release") == 0) {
        return newnativeval(
            [state](const std::vector<value_t *> &args) {
                if (!args.empty()) {
                    yyerror("Lock.release expects no arguments");
                    return (value_t *)nullptr;
                }
                state->release();
                return newboolval(true);
            },
            state);
    }
    if (std::strcmp(name, "held") == 0)
        return newboolval(raw->held);
    yyerror("std.ipc.Lock has no such field");
    return nullptr;
}

const struct native_type kIpcLockType = {
    "ipc_lock",
    [](const void *) -> std::string { return "<ipc_lock>"; },
    nullptr,
    ipc_lock_get_field,
    nullptr,
    nullptr,
    nullptr, nullptr, nullptr,
    nullptr,
    nullptr,
};

value_t *open_ipc_lock(const std::vector<value_t *> &args) {
    if (args.empty() || args.size() > 2 || args[0]->type != T_string) {
        yyerror("ipc.lock expects path[, options]");
        return nullptr;
    }
    const std::string path = ((string_value_t *)args[0])->value;
    if (path.empty() || path.find('\0') != std::string::npos) {
        yyerror("ipc.lock path must be a non-empty string");
        return nullptr;
    }
    long long timeout_ms = 0;
    if (args.size() == 2) {
        if (args[1]->type != T_dict) {
            yyerror("ipc.lock options must be a dict");
            return nullptr;
        }
        value_t *timeout = dict_get(args[1], "timeout_ms");
        if (timeout) {
            if (timeout->type != T_int ||
                ((int_value_t *)timeout)->value < 0) {
                yyerror("ipc.lock timeout_ms must be a non-negative "
                        "integer");
                return nullptr;
            }
            timeout_ms = ((int_value_t *)timeout)->value;
        }
    }
    const std::string native_path = ski::path_from_utf8(path).string();
    int flags = O_RDWR | O_CREAT;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    int fd = ::open(native_path.c_str(), flags, 0600);
    if (fd < 0) {
        yyerror("ipc.lock: cannot open %s: %s", path.c_str(),
                std::strerror(errno));
        return nullptr;
    }
    std::string error;
    if (!acquire_ipc_lock(fd, timeout_ms, error)) {
        ::close(fd);
        yyerror("%s", error.c_str());
        return nullptr;
    }
    auto state = std::make_shared<ipc_lock_value>();
    state->path = native_path;
    state->fd = fd;
    state->held = true;
    return newuserdataval(&kIpcLockType, state);
}

#endif  /* !_WIN32 */

}  // namespace

value_t *call_ipc_shared_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    if (functype == B_ipc_shared_open) {
#if defined(_WIN32)
        (void)args;
        return shared_fail("ipc.unsupported_platform",
                           "ipc.shared_state is not supported on Windows");
#else
        return open_shared_state(args);
#endif
    }
    if (functype == B_ipc_lock) {
#if defined(_WIN32)
        (void)args;
        return shared_fail("ipc.unsupported_platform",
                           "ipc.lock is not supported on Windows");
#else
        return open_ipc_lock(args);
#endif
    }
    yyerror("unknown ipc shared function");
    return nullptr;
}

#include "capability_handle.h"

#include "dict.h"
#include "filetype.h"
#include "platform.h"
#include "control_runtime.h"
#include "process_spawn.h"
#include "runtime_state.h"
#include "valuetype.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

using ski::ipc::HandleKind;

constexpr std::size_t kMaxPassedHandles = 64;

struct capability_state {
    HandleKind kind = HandleKind::Stream;
    int fd = -1;
    std::string name;
    bool eof = false;
    std::mutex mutex;

    ~capability_state() {
#ifndef _WIN32
        if (fd >= 0)
            ::close(fd);
#endif
        fd = -1;
    }
};

std::string capability_kind_name(HandleKind kind) {
    switch (kind) {
        case HandleKind::Stream: return "stream";
        case HandleKind::File: return "file";
        case HandleKind::Pipe: return "pipe";
        case HandleKind::Process: return "process";
        case HandleKind::Channel: return "channel";
        case HandleKind::Mutex: return "mutex";
        case HandleKind::SharedState: return "shared_state";
    }
    return "unknown";
}

std::string describe_capability(const void *data) {
    const capability_state *state =
        static_cast<const capability_state *>(data);
    if (!state)
        return "<capability>";
    return "<capability:" + capability_kind_name(state->kind) +
           (state->fd >= 0 ? "" : " closed") + ">";
}

struct value_t *capability_get_field(void *data, const char *name) {
    capability_state *state = static_cast<capability_state *>(data);
    if (!state || !name) {
        yyerror("capability has no such field");
        return nullptr;
    }
    if (std::strcmp(name, "kind") == 0) {
        std::lock_guard<std::mutex> lock(state->mutex);
        return newstrval(capability_kind_name(state->kind).c_str());
    }
    if (std::strcmp(name, "closed") == 0) {
        std::lock_guard<std::mutex> lock(state->mutex);
        return newboolval(state->fd < 0);
    }
    yyerror("capability has no field %s", name);
    return nullptr;
}

bool capability_read(void *data, std::size_t max_bytes, long long timeout_ms,
                     std::string &out, bool &eof, std::string &error) {
    out.clear();
    eof = false;
#ifndef _WIN32
    capability_state *state = static_cast<capability_state *>(data);
    if (!state) {
        error = "capability stream is closed";
        return false;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->fd < 0) {
        error = "capability stream is closed";
        return false;
    }
    if (state->eof) {
        eof = true;
        return true;
    }
    if (max_bytes == 0)
        return true;
    const std::size_t request = std::min<std::size_t>(max_bytes, 64 * 1024);
    const auto started = std::chrono::steady_clock::now();
    for (;;) {
        if (runtime_interrupted())
            return false;
        int wait_ms = 50;
        if (timeout_ms > 0) {
            const long long elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started)
                    .count();
            const long long remaining = timeout_ms - elapsed;
            if (remaining <= 0) {
                error = "read timed out";
                return false;
            }
            if (remaining < wait_ms)
                wait_ms = (int)remaining;
        }
        struct pollfd pfd;
        pfd.fd = state->fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        const int ready = ::poll(&pfd, 1, wait_ms);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            error = std::strerror(errno);
            return false;
        }
        if (ready == 0)
            continue;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            /* Drain readable bytes before reporting EOF/hangup. */
            if (!(pfd.revents & POLLIN) && pfd.revents != POLLHUP) {
                error = "capability stream error";
                return false;
            }
        }
        char buffer[64 * 1024];
        const ssize_t got = ::read(state->fd, buffer, request);
        if (got > 0) {
            out.assign(buffer, (std::size_t)got);
            return true;
        }
        if (got == 0) {
            state->eof = true;
            eof = true;
            return true;
        }
        if (errno == EINTR)
            continue;
        error = std::strerror(errno);
        return false;
    }
#else
    (void)data;
    (void)max_bytes;
    (void)timeout_ms;
    error = "capability streams are not supported on this platform";
    return false;
#endif
}

bool capability_write(void *data, const std::string &bytes,
                      long long timeout_ms, std::size_t &written,
                      std::string &error) {
    written = 0;
#ifndef _WIN32
    capability_state *state = static_cast<capability_state *>(data);
    if (!state) {
        error = "capability stream is closed";
        return false;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->fd < 0) {
        error = "capability stream is closed";
        return false;
    }
    const auto started = std::chrono::steady_clock::now();
    while (written < bytes.size()) {
        if (runtime_interrupted())
            return false;
        int wait_ms = 50;
        if (timeout_ms > 0) {
            const long long elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started)
                    .count();
            const long long remaining = timeout_ms - elapsed;
            if (remaining <= 0) {
                error = "write timed out";
                return false;
            }
            if (remaining < wait_ms)
                wait_ms = (int)remaining;
        }
        struct pollfd pfd;
        pfd.fd = state->fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        const int ready = ::poll(&pfd, 1, wait_ms);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            error = std::strerror(errno);
            return false;
        }
        if (ready == 0)
            continue;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            error = "capability stream error";
            return false;
        }
        const ssize_t sent =
            ::write(state->fd, bytes.data() + written,
                    bytes.size() - written);
        if (sent > 0) {
            written += (std::size_t)sent;
            state->eof = false;
            continue;
        }
        if (sent == 0) {
            error = "write returned 0 bytes";
            return false;
        }
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            continue;
        error = std::strerror(errno);
        return false;
    }
    return true;
#else
    (void)data;
    (void)bytes;
    (void)timeout_ms;
    error = "capability streams are not supported on this platform";
    return false;
#endif
}

bool capability_flush(void *data, std::string &error) {
    capability_state *state = static_cast<capability_state *>(data);
    if (!state) {
        error = "capability stream is closed";
        return false;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->fd < 0) {
        error = "capability stream is closed";
        return false;
    }
    return true;
}

bool capability_close(void *data, bool &was_open, std::string &error) {
    capability_state *state = static_cast<capability_state *>(data);
    if (!state) {
        was_open = false;
        return true;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    was_open = state->fd >= 0;
#ifndef _WIN32
    if (state->fd >= 0 && ::close(state->fd) != 0) {
        error = std::strerror(errno);
        state->fd = -1;
        return false;
    }
#endif
    state->fd = -1;
    state->eof = true;
    return true;
}

bool capability_eof(void *data, bool &eof, std::string &error) {
    capability_state *state = static_cast<capability_state *>(data);
    if (!state) {
        error = "capability stream is closed";
        return false;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->fd < 0) {
        error = "capability stream is closed";
        return false;
    }
    eof = state->eof;
    return true;
}

bool capability_seekable(void *data) {
#ifndef _WIN32
    capability_state *state = static_cast<capability_state *>(data);
    if (!state)
        return false;
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->fd >= 0 && ::lseek(state->fd, 0, SEEK_CUR) >= 0;
#else
    (void)data;
    return false;
#endif
}

bool capability_seek(void *data, long long offset, int whence,
                     long long &position, std::string &error) {
#ifndef _WIN32
    capability_state *state = static_cast<capability_state *>(data);
    if (!state) {
        error = "capability stream is closed";
        return false;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->fd < 0) {
        error = "capability stream is closed";
        return false;
    }
    const off_t result = ::lseek(state->fd, (off_t)offset, whence);
    if (result < 0) {
        error = std::strerror(errno);
        return false;
    }
    state->eof = false;
    position = (long long)result;
    return true;
#else
    (void)data;
    (void)offset;
    (void)whence;
    (void)position;
    error = "capability streams are not supported on this platform";
    return false;
#endif
}

bool capability_tell(void *data, long long &position, std::string &error) {
#ifndef _WIN32
    capability_state *state = static_cast<capability_state *>(data);
    if (!state) {
        error = "capability stream is closed";
        return false;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->fd < 0) {
        error = "capability stream is closed";
        return false;
    }
    const off_t result = ::lseek(state->fd, 0, SEEK_CUR);
    if (result < 0) {
        error = std::strerror(errno);
        return false;
    }
    position = (long long)result;
    return true;
#else
    (void)data;
    (void)position;
    error = "capability streams are not supported on this platform";
    return false;
#endif
}

const stream_ops kCapabilityStreamOps = {
    capability_read,
    capability_write,
    capability_flush,
    capability_close,
    capability_eof,
    capability_seekable,
    capability_seek,
    capability_tell,
    nullptr,
    nullptr,
};

const native_type kCapabilityType = {
    "capability",
    describe_capability,
    &kCapabilityStreamOps,
    capability_get_field,
};

bool supported_import_kind(HandleKind kind) {
    return kind == HandleKind::Stream || kind == HandleKind::File ||
           kind == HandleKind::Pipe;
}

bool validate_received_fd(HandleKind kind, int fd, std::string &error) {
#ifndef _WIN32
    struct stat info;
    if (::fstat(fd, &info) != 0) {
        error = "invalid capability descriptor";
        return false;
    }
    if (kind == HandleKind::File && !S_ISREG(info.st_mode)) {
        error = "capability handle kind mismatch: expected file";
        return false;
    }
    if (kind == HandleKind::Pipe &&
        !(S_ISFIFO(info.st_mode) || S_ISSOCK(info.st_mode))) {
        error = "capability handle kind mismatch: expected pipe/stream";
        return false;
    }
    return true;
#else
    (void)kind;
    (void)fd;
    error = "capability handle passing is not supported on this platform";
    return false;
#endif
}

} // namespace

bool capability_is_value(const struct value_t *value) {
    if (!value || value->type != T_userdata)
        return false;
    const userdata_value_t *userdata =
        (const userdata_value_t *)value;
    return userdata->meta == &kCapabilityType;
}

struct value_t *capability_import_value(ski::ipc::HandleKind kind, int fd,
                                        const std::string &name,
                                        std::string &error) {
    if (!supported_import_kind(kind)) {
        error = "capability handle kind is not supported: " +
                capability_kind_name(kind);
#ifndef _WIN32
        if (fd >= 0)
            ::close(fd);
#endif
        return nullptr;
    }
    if (fd < 0) {
        error = "capability handle has no descriptor";
        return nullptr;
    }
    if (!validate_received_fd(kind, fd, error)) {
#ifndef _WIN32
        ::close(fd);
#endif
        return nullptr;
    }
    auto state = std::make_shared<capability_state>();
    state->kind = kind;
    state->fd = fd;
    state->name = name;
    return newuserdataval(&kCapabilityType, std::move(state));
}

bool capability_export_value(struct value_t *value,
                             ski::ipc::HandleKind &kind, int &fd,
                             std::string &error) {
#ifdef _WIN32
    (void)value;
    (void)kind;
    (void)fd;
    error = "capability handle passing is not supported on this platform";
    return false;
#else
    if (!value) {
        error = "capability handle is null";
        return false;
    }
    if (is_file_value(value)) {
        std::shared_ptr<file_resource> resource = file_value(value);
        if (!resource || !platform_file_is_open(resource->file)) {
            error = "file capability is closed";
            return false;
        }
        const int file_fd = platform_file_fd(resource->file);
        if (file_fd < 0) {
            error = "file capability has no descriptor";
            return false;
        }
        kind = HandleKind::File;
        fd = file_fd;
        return true;
    }
    if (capability_is_value(value)) {
        userdata_value_t *userdata = (userdata_value_t *)value;
        capability_state *state =
            static_cast<capability_state *>(userdata->data.get());
        if (!state) {
            error = "capability handle is invalid";
            return false;
        }
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->fd < 0) {
            error = "capability handle is closed";
            return false;
        }
        kind = state->kind;
        fd = state->fd;
        return true;
    }
    if (process_pipe_fd(value, fd)) {
        kind = HandleKind::Pipe;
        return true;
    }
    error = "only OS-backed capability handles can cross a process boundary";
    return false;
#endif
}

bool capability_build_handles(const std::vector<std::uint32_t> &kinds,
                              const std::vector<std::string> &names,
                              std::vector<int> &fds,
                              struct value_t *&handles,
                              std::string &error) {
    handles = (struct value_t *)newdictval();
    if (kinds.size() != fds.size() ||
        (!names.empty() && names.size() != kinds.size())) {
        capability_close_fds(fds);
        freeval(handles);
        handles = nullptr;
        error = "invoke handle table is inconsistent";
        return false;
    }
    if (names.empty() && !kinds.empty()) {
        capability_close_fds(fds);
        freeval(handles);
        handles = nullptr;
        error = "invoke capability handles are missing names";
        return false;
    }
    std::vector<std::string> seen;
    seen.reserve(names.size());
    for (std::size_t i = 0; i < kinds.size(); ++i) {
        if (names[i].empty() ||
            std::find(seen.begin(), seen.end(), names[i]) != seen.end()) {
            capability_close_fds(fds);
            freeval(handles);
            handles = nullptr;
            error = "invoke capability handle name is invalid or duplicated";
            return false;
        }
        seen.push_back(names[i]);
        const auto kind = static_cast<ski::ipc::HandleKind>(kinds[i]);
        value_t *capability =
            capability_import_value(kind, fds[i], names[i], error);
        if (!capability) {
            fds[i] = -1;
            capability_close_fds(fds);
            freeval(handles);
            handles = nullptr;
            return false;
        }
        fds[i] = -1; /* ownership moved into the capability value */
        dict_append_item((dict_value_t *)handles,
                         newstrval(names[i].c_str()), capability);
    }
    fds.clear();
    return true;
}

void capability_close_fds(std::vector<int> &fds) {
#ifndef _WIN32
    for (int fd : fds) {
        if (fd >= 0)
            ::close(fd);
    }
#endif
    fds.clear();
}

bool capability_send_fds(int socket_fd, std::uint32_t request_id,
                         const std::vector<int> &fds, std::string &error) {
#ifndef _WIN32
    if (socket_fd < 0) {
        error = "native worker has no capability handle channel";
        return false;
    }
    if (fds.size() > kMaxPassedHandles) {
        error = "too many capability handles in one request";
        return false;
    }
    unsigned char header[8];
    for (int i = 0; i < 4; ++i) {
        header[i] = (unsigned char)((request_id >> (8 * i)) & 0xffu);
        const std::uint32_t count =
            static_cast<std::uint32_t>(fds.size());
        header[4 + i] = (unsigned char)((count >> (8 * i)) & 0xffu);
    }
    struct msghdr message;
    std::memset(&message, 0, sizeof(message));
    struct iovec iov;
    iov.iov_base = header;
    iov.iov_len = sizeof(header);
    message.msg_iov = &iov;
    message.msg_iovlen = 1;
    std::vector<unsigned char> control;
    if (!fds.empty()) {
        control.resize(CMSG_SPACE(fds.size() * sizeof(int)));
        std::memset(control.data(), 0, control.size());
        message.msg_control = control.data();
        message.msg_controllen = control.size();
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&message);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(fds.size() * sizeof(int));
        std::memcpy(CMSG_DATA(cmsg), fds.data(),
                    fds.size() * sizeof(int));
    }
#ifdef MSG_NOSIGNAL
    const int flags = MSG_NOSIGNAL;
#else
    const int flags = 0;
#endif
    ssize_t sent = -1;
    do {
        sent = ::sendmsg(socket_fd, &message, flags);
    } while (sent < 0 && errno == EINTR);
    if (sent < 0) {
        error = std::string("cannot send capability handles: ") +
                std::strerror(errno);
        return false;
    }
    std::size_t done = (std::size_t)sent;
    while (done < sizeof(header)) {
        const ssize_t rest =
            ::send(socket_fd, header + done, sizeof(header) - done, flags);
        if (rest < 0) {
            if (errno == EINTR)
                continue;
            error = std::string("cannot send capability handles: ") +
                    std::strerror(errno);
            return false;
        }
        if (rest == 0) {
            error = "capability handle channel closed";
            return false;
        }
        done += (std::size_t)rest;
    }
    return true;
#else
    (void)socket_fd;
    (void)request_id;
    (void)fds;
    error = "capability handle passing is not supported on this platform";
    return false;
#endif
}

bool capability_recv_fds(int socket_fd, std::uint32_t request_id,
                         std::size_t count, std::vector<int> &fds,
                         std::string &error) {
    fds.clear();
#ifndef _WIN32
    if (socket_fd < 0) {
        error = "native worker has no capability handle channel";
        return false;
    }
    if (count > kMaxPassedHandles) {
        error = "too many capability handles in one request";
        return false;
    }
    unsigned char header[8];
    std::size_t got = 0;
    std::vector<unsigned char> control(
        CMSG_SPACE(kMaxPassedHandles * sizeof(int)), 0);
    bool first = true;
    while (got < sizeof(header)) {
        struct msghdr message;
        std::memset(&message, 0, sizeof(message));
        struct iovec iov;
        iov.iov_base = header + got;
        iov.iov_len = sizeof(header) - got;
        message.msg_iov = &iov;
        message.msg_iovlen = 1;
        if (first) {
            message.msg_control = control.data();
            message.msg_controllen = control.size();
        }
        int flags = 0;
#ifdef MSG_CMSG_CLOEXEC
        if (first)
            flags |= MSG_CMSG_CLOEXEC;
#endif
        const ssize_t received = ::recvmsg(socket_fd, &message, flags);
        if (received < 0) {
            if (errno == EINTR)
                continue;
            error = std::string("cannot receive capability handles: ") +
                    std::strerror(errno);
            capability_close_fds(fds);
            return false;
        }
        if (received == 0) {
            error = "capability handle channel closed";
            capability_close_fds(fds);
            return false;
        }
        if (first) {
            if ((message.msg_flags & MSG_CTRUNC) != 0) {
                error = "capability handle control data was truncated";
                capability_close_fds(fds);
                return false;
            }
            for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&message); cmsg;
                 cmsg = CMSG_NXTHDR(&message, cmsg)) {
                if (cmsg->cmsg_level != SOL_SOCKET ||
                    cmsg->cmsg_type != SCM_RIGHTS)
                    continue;
                const std::size_t bytes =
                    cmsg->cmsg_len > CMSG_LEN(0)
                        ? cmsg->cmsg_len - CMSG_LEN(0)
                        : 0;
                const std::size_t n = bytes / sizeof(int);
                if (n == 0)
                    continue;
                std::vector<int> incoming(n);
                std::memcpy(incoming.data(), CMSG_DATA(cmsg),
                            n * sizeof(int));
                for (int fd : incoming) {
#ifdef MSG_CMSG_CLOEXEC
                    (void)fd;
#else
                    if (fd >= 0)
                        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
                    fds.push_back(fd);
                }
            }
            first = false;
        }
        got += (std::size_t)received;
    }
    const std::uint32_t received_request =
        (std::uint32_t)header[0] |
        ((std::uint32_t)header[1] << 8) |
        ((std::uint32_t)header[2] << 16) |
        ((std::uint32_t)header[3] << 24);
    const std::uint32_t received_count =
        (std::uint32_t)header[4] |
        ((std::uint32_t)header[5] << 8) |
        ((std::uint32_t)header[6] << 16) |
        ((std::uint32_t)header[7] << 24);
    if (received_request != request_id ||
        received_count != count ||
        fds.size() != count) {
        capability_close_fds(fds);
        error = "capability handle batch does not match the request";
        return false;
    }
    return true;
#else
    (void)socket_fd;
    (void)request_id;
    (void)count;
    (void)error;
    return false;
#endif
}

int capability_open_channel(std::string &error) {
#ifndef _WIN32
    const char *value = std::getenv("SKI_IPC_HANDLE_FD");
    if (!value || !*value)
        return -1;
    char *end = nullptr;
    errno = 0;
    const long parsed = std::strtol(value, &end, 10);
    if (errno != 0 || !end || *end != '\0' || parsed < 0 ||
        parsed > 1000000) {
        error = "invalid native IPC capability handle channel";
        return -1;
    }
    const int fd = (int)parsed;
    if (::fcntl(fd, F_GETFD) < 0) {
        error = "native IPC capability handle channel is not inherited";
        return -1;
    }
    return fd;
#else
    (void)error;
    return -1;
#endif
}

void capability_close_channel(int fd) {
#ifndef _WIN32
    if (fd >= 0)
        ::close(fd);
#else
    (void)fd;
#endif
}

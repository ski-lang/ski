#include "capability_handle.h"

#include "control_runtime.h"
#include "dict.h"
#include "filetype.h"
#include "platform.h"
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

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

using ski::ipc::HandleKind;

constexpr std::size_t kMaxPassedHandles = 64;

#ifdef _WIN32
std::string windows_error_text(const char *what, DWORD code) {
    return std::string(what) + " (windows error " +
           std::to_string((unsigned long long)code) + ")";
}

HANDLE as_win_handle(capability_native_handle handle) {
    return reinterpret_cast<HANDLE>(
        static_cast<std::uintptr_t>(handle));
}

using cancel_io_ex_fn = BOOL(WINAPI *)(HANDLE, LPOVERLAPPED);

cancel_io_ex_fn cancel_io_ex() {
    static cancel_io_ex_fn fn = [] {
        FARPROC proc = GetProcAddress(GetModuleHandleW(L"kernel32.dll"),
                                      "CancelIoEx");
        cancel_io_ex_fn result = nullptr;
        static_assert(sizeof(result) == sizeof(proc),
                      "unexpected function pointer size");
        std::memcpy(&result, &proc, sizeof result);
        return result;
    }();
    return fn;
}

void cancel_overlapped_io(HANDLE handle, LPOVERLAPPED overlapped) {
    if (cancel_io_ex_fn fn = cancel_io_ex())
        fn(handle, overlapped);
}
#endif

bool native_handle_valid(capability_native_handle handle) {
#ifdef _WIN32
    return handle != 0 &&
           as_win_handle(handle) != INVALID_HANDLE_VALUE;
#else
    return handle >= 0;
#endif
}

void native_handle_close(capability_native_handle &handle) {
#ifdef _WIN32
    if (native_handle_valid(handle))
        CloseHandle(as_win_handle(handle));
    handle = kInvalidCapabilityHandle;
#else
    if (handle >= 0)
        ::close(handle);
    handle = kInvalidCapabilityHandle;
#endif
}

struct capability_state {
    HandleKind kind = HandleKind::Stream;
    capability_native_handle handle = kInvalidCapabilityHandle;
    std::string name;
    bool eof = false;
#ifdef _WIN32
    bool overlapped = false;
    bool handle_type_checked = false;
    DWORD file_type = FILE_TYPE_UNKNOWN;
#endif
    std::mutex mutex;

    ~capability_state() { native_handle_close(handle); }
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
           (native_handle_valid(state->handle) ? "" : " closed") + ">";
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
        return newboolval(!native_handle_valid(state->handle));
    }
    yyerror("capability has no field %s", name);
    return nullptr;
}

bool capability_read(void *data, std::size_t max_bytes, long long timeout_ms,
                     std::string &out, bool &eof, std::string &error) {
    out.clear();
    eof = false;
    capability_state *state = static_cast<capability_state *>(data);
    if (!state) {
        error = "capability stream is closed";
        return false;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!native_handle_valid(state->handle)) {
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
    auto remaining_wait = [&](int &wait_ms) -> bool {
        wait_ms = 50;
        if (timeout_ms <= 0)
            return true;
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
            wait_ms = static_cast<int>(remaining);
        return true;
    };

#ifndef _WIN32
    const int fd = state->handle;
    for (;;) {
        if (runtime_interrupted())
            return false;
        int wait_ms = 50;
        if (!remaining_wait(wait_ms))
            return false;
        struct pollfd pfd;
        pfd.fd = fd;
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
        if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 &&
            (pfd.revents & POLLIN) == 0 && pfd.revents != POLLHUP) {
            error = "capability stream error";
            return false;
        }
        char buffer[64 * 1024];
        const ssize_t got = ::read(fd, buffer, request);
        if (got > 0) {
            out.assign(buffer, static_cast<std::size_t>(got));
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
    HANDLE handle = as_win_handle(state->handle);
    if (!state->handle_type_checked) {
        state->file_type = GetFileType(handle);
        if (state->file_type == FILE_TYPE_UNKNOWN &&
            GetLastError() != NO_ERROR) {
            error = windows_error_text("cannot inspect capability handle",
                                       GetLastError());
            return false;
        }
        state->handle_type_checked = true;
    }
    if (state->file_type == FILE_TYPE_PIPE && !state->overlapped) {
        for (;;) {
            if (runtime_interrupted())
                return false;
            DWORD available = 0;
            if (!PeekNamedPipe(handle, nullptr, 0, nullptr, &available,
                               nullptr)) {
                const DWORD code = GetLastError();
                if (code == ERROR_BROKEN_PIPE) {
                    state->eof = true;
                    eof = true;
                    return true;
                }
                error = windows_error_text("cannot inspect capability pipe",
                                           code);
                return false;
            }
            if (available > 0)
                break;
            int wait_ms = 50;
            if (!remaining_wait(wait_ms))
                return false;
            const DWORD waited = WaitForSingleObject(handle, (DWORD)wait_ms);
            if (waited == WAIT_FAILED) {
                error = windows_error_text("cannot wait for capability pipe",
                                           GetLastError());
                return false;
            }
        }
        std::vector<char> buffer(request);
        DWORD got = 0;
        if (ReadFile(handle, buffer.data(), (DWORD)request, &got, nullptr)) {
            if (got == 0) {
                state->eof = true;
                eof = true;
                return true;
            }
            out.assign(buffer.data(), static_cast<std::size_t>(got));
            return true;
        }
        const DWORD code = GetLastError();
        if (code == ERROR_BROKEN_PIPE || code == ERROR_HANDLE_EOF) {
            state->eof = true;
            eof = true;
            return true;
        }
        if (code != ERROR_INVALID_PARAMETER) {
            error = windows_error_text("cannot read capability", code);
            return false;
        }
        state->overlapped = true;
    }
    if (state->file_type == FILE_TYPE_PIPE && state->overlapped) {
        HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!event) {
            error = windows_error_text("cannot create capability event",
                                       GetLastError());
            return false;
        }
        OVERLAPPED overlapped = {};
        overlapped.hEvent = event;
        std::vector<char> buffer(request);
        DWORD got = 0;
        BOOL ok = ReadFile(handle, buffer.data(), (DWORD)request, &got,
                           &overlapped);
        if (!ok) {
            const DWORD code = GetLastError();
            if (code != ERROR_IO_PENDING) {
                CloseHandle(event);
                if (code == ERROR_HANDLE_EOF || code == ERROR_BROKEN_PIPE) {
                    state->eof = true;
                    eof = true;
                    return true;
                }
                error = windows_error_text("cannot read capability", code);
                return false;
            }
            for (;;) {
                if (runtime_interrupted()) {
                    cancel_overlapped_io(handle, &overlapped);
                    CloseHandle(event);
                    return false;
                }
                int wait_ms = 50;
                if (!remaining_wait(wait_ms)) {
                    cancel_overlapped_io(handle, &overlapped);
                    CloseHandle(event);
                    return false;
                }
                const DWORD waited =
                    WaitForSingleObject(event, (DWORD)wait_ms);
                if (waited == WAIT_OBJECT_0)
                    break;
                if (waited != WAIT_TIMEOUT) {
                    cancel_overlapped_io(handle, &overlapped);
                    CloseHandle(event);
                    error = windows_error_text("cannot wait for capability read",
                                               GetLastError());
                    return false;
                }
            }
            if (!GetOverlappedResult(handle, &overlapped, &got, FALSE)) {
                const DWORD code = GetLastError();
                CloseHandle(event);
                if (code == ERROR_HANDLE_EOF || code == ERROR_BROKEN_PIPE) {
                    state->eof = true;
                    eof = true;
                    return true;
                }
                error = windows_error_text("cannot read capability", code);
                return false;
            }
        }
        CloseHandle(event);
        if (got == 0) {
            state->eof = true;
            eof = true;
            return true;
        }
        out.assign(buffer.data(), static_cast<std::size_t>(got));
        return true;
    }
    std::vector<char> buffer(request);
    DWORD got = 0;
    if (!ReadFile(handle, buffer.data(), (DWORD)request, &got, nullptr)) {
        const DWORD code = GetLastError();
        if (code == ERROR_HANDLE_EOF) {
            state->eof = true;
            eof = true;
            return true;
        }
        error = windows_error_text("cannot read capability", code);
        return false;
    }
    if (got == 0) {
        state->eof = true;
        eof = true;
        return true;
    }
    out.assign(buffer.data(), static_cast<std::size_t>(got));
    return true;
#endif
}

bool capability_write(void *data, const std::string &bytes,
                      long long timeout_ms, std::size_t &written,
                      std::string &error) {
    written = 0;
    capability_state *state = static_cast<capability_state *>(data);
    if (!state) {
        error = "capability stream is closed";
        return false;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!native_handle_valid(state->handle)) {
        error = "capability stream is closed";
        return false;
    }
    const auto started = std::chrono::steady_clock::now();
    auto remaining_wait = [&](int &wait_ms) -> bool {
        wait_ms = 50;
        if (timeout_ms <= 0)
            return true;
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
            wait_ms = static_cast<int>(remaining);
        return true;
    };

#ifndef _WIN32
    const int fd = state->handle;
    while (written < bytes.size()) {
        if (runtime_interrupted())
            return false;
        int wait_ms = 50;
        if (!remaining_wait(wait_ms))
            return false;
        struct pollfd pfd;
        pfd.fd = fd;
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
        if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            error = "capability stream error";
            return false;
        }
        const ssize_t sent =
            ::write(fd, bytes.data() + written, bytes.size() - written);
        if (sent > 0) {
            written += static_cast<std::size_t>(sent);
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
    HANDLE handle = as_win_handle(state->handle);
    if (!state->handle_type_checked) {
        state->file_type = GetFileType(handle);
        if (state->file_type == FILE_TYPE_UNKNOWN &&
            GetLastError() != NO_ERROR) {
            error = windows_error_text("cannot inspect capability handle",
                                       GetLastError());
            return false;
        }
        state->handle_type_checked = true;
    }
    if (state->file_type == FILE_TYPE_PIPE && !state->overlapped) {
        while (written < bytes.size()) {
            if (runtime_interrupted())
                return false;
            const std::size_t chunk =
                std::min<std::size_t>(bytes.size() - written, 64 * 1024);
            DWORD sent = 0;
            if (!WriteFile(handle, bytes.data() + written, (DWORD)chunk,
                           &sent, nullptr)) {
                const DWORD code = GetLastError();
                if (code == ERROR_INVALID_PARAMETER) {
                    state->overlapped = true;
                    break;
                }
                error = windows_error_text("cannot write capability", code);
                return false;
            }
            if (sent == 0) {
                error = "write returned 0 bytes";
                return false;
            }
            written += static_cast<std::size_t>(sent);
            state->eof = false;
        }
        if (written >= bytes.size())
            return true;
    }
    if (state->file_type == FILE_TYPE_PIPE && state->overlapped) {
        HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!event) {
            error = windows_error_text("cannot create capability event",
                                       GetLastError());
            return false;
        }
        while (written < bytes.size()) {
            if (runtime_interrupted()) {
                CloseHandle(event);
                return false;
            }
            int wait_ms = 50;
            if (!remaining_wait(wait_ms)) {
                CloseHandle(event);
                return false;
            }
            const std::size_t chunk =
                std::min<std::size_t>(bytes.size() - written, 64 * 1024);
            OVERLAPPED overlapped = {};
            overlapped.hEvent = event;
            DWORD sent = 0;
            BOOL ok = WriteFile(handle, bytes.data() + written,
                                (DWORD)chunk, &sent, &overlapped);
            if (!ok) {
                const DWORD code = GetLastError();
                if (code != ERROR_IO_PENDING) {
                    CloseHandle(event);
                    error = windows_error_text("cannot write capability",
                                               code);
                    return false;
                }
                for (;;) {
                    wait_ms = 50;
                    if (!remaining_wait(wait_ms)) {
                        cancel_overlapped_io(handle, &overlapped);
                        CloseHandle(event);
                        return false;
                    }
                    const DWORD waited =
                        WaitForSingleObject(event, (DWORD)wait_ms);
                    if (waited == WAIT_OBJECT_0)
                        break;
                    if (waited != WAIT_TIMEOUT) {
                        cancel_overlapped_io(handle, &overlapped);
                        CloseHandle(event);
                        error = windows_error_text(
                            "cannot wait for capability write",
                            GetLastError());
                        return false;
                    }
                }
                if (!GetOverlappedResult(handle, &overlapped, &sent,
                                         FALSE)) {
                    const DWORD code = GetLastError();
                    CloseHandle(event);
                    error = windows_error_text("cannot write capability",
                                               code);
                    return false;
                }
            }
            if (sent == 0) {
                CloseHandle(event);
                error = "write returned 0 bytes";
                return false;
            }
            written += static_cast<std::size_t>(sent);
            state->eof = false;
            ResetEvent(event);
        }
        CloseHandle(event);
        return true;
    }
    while (written < bytes.size()) {
        if (runtime_interrupted())
            return false;
        const std::size_t chunk =
            std::min<std::size_t>(bytes.size() - written, 64 * 1024);
        DWORD sent = 0;
        if (!WriteFile(handle, bytes.data() + written, (DWORD)chunk, &sent,
                       nullptr)) {
            const DWORD code = GetLastError();
            error = windows_error_text("cannot write capability", code);
            return false;
        }
        if (sent == 0) {
            error = "write returned 0 bytes";
            return false;
        }
        written += static_cast<std::size_t>(sent);
        state->eof = false;
    }
    return true;
#endif
}

bool capability_flush(void *data, std::string &error) {
    capability_state *state = static_cast<capability_state *>(data);
    if (!state) {
        error = "capability stream is closed";
        return false;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!native_handle_valid(state->handle)) {
        error = "capability stream is closed";
        return false;
    }
#ifdef _WIN32
    if (state->file_type == FILE_TYPE_DISK) {
        if (!FlushFileBuffers(as_win_handle(state->handle))) {
            error = windows_error_text("cannot flush capability",
                                       GetLastError());
            return false;
        }
    }
#endif
    return true;
}

bool capability_close(void *data, bool &was_open, std::string &error) {
    (void)error;
    capability_state *state = static_cast<capability_state *>(data);
    if (!state) {
        was_open = false;
        return true;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    was_open = native_handle_valid(state->handle);
    native_handle_close(state->handle);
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
    if (!native_handle_valid(state->handle)) {
        error = "capability stream is closed";
        return false;
    }
    eof = state->eof;
    return true;
}

bool capability_seekable(void *data) {
    capability_state *state = static_cast<capability_state *>(data);
    if (!state)
        return false;
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!native_handle_valid(state->handle))
        return false;
#ifdef _WIN32
    return GetFileType(as_win_handle(state->handle)) == FILE_TYPE_DISK;
#else
    return ::lseek(state->handle, 0, SEEK_CUR) >= 0;
#endif
}

bool capability_seek(void *data, long long offset, int whence,
                     long long &position, std::string &error) {
    capability_state *state = static_cast<capability_state *>(data);
    if (!state) {
        error = "capability stream is closed";
        return false;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!native_handle_valid(state->handle)) {
        error = "capability stream is closed";
        return false;
    }
#ifdef _WIN32
    DWORD method = FILE_BEGIN;
    if (whence == 1)
        method = FILE_CURRENT;
    else if (whence == 2)
        method = FILE_END;
    else if (whence != 0) {
        error = "invalid whence";
        return false;
    }
    LARGE_INTEGER distance;
    distance.QuadPart = offset;
    LARGE_INTEGER result;
    if (!SetFilePointerEx(as_win_handle(state->handle), distance, &result,
                          method)) {
        error = windows_error_text("cannot seek capability",
                                   GetLastError());
        return false;
    }
    state->eof = false;
    position = result.QuadPart;
    return true;
#else
    const off_t result = ::lseek(state->handle, (off_t)offset, whence);
    if (result < 0) {
        error = std::strerror(errno);
        return false;
    }
    state->eof = false;
    position = (long long)result;
    return true;
#endif
}

bool capability_tell(void *data, long long &position, std::string &error) {
    capability_state *state = static_cast<capability_state *>(data);
    if (!state) {
        error = "capability stream is closed";
        return false;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!native_handle_valid(state->handle)) {
        error = "capability stream is closed";
        return false;
    }
#ifdef _WIN32
    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    LARGE_INTEGER result;
    if (!SetFilePointerEx(as_win_handle(state->handle), zero, &result,
                          FILE_CURRENT)) {
        error = windows_error_text("cannot tell capability",
                                   GetLastError());
        return false;
    }
    position = result.QuadPart;
    return true;
#else
    const off_t result = ::lseek(state->handle, 0, SEEK_CUR);
    if (result < 0) {
        error = std::strerror(errno);
        return false;
    }
    position = (long long)result;
    return true;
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

bool validate_received_handle(HandleKind kind,
                              capability_native_handle handle,
                              std::string &error) {
    if (!native_handle_valid(handle)) {
        error = "invalid capability handle";
        return false;
    }
#ifdef _WIN32
    DWORD flags = 0;
    if (!GetHandleInformation(as_win_handle(handle), &flags)) {
        error = windows_error_text("invalid capability handle",
                                   GetLastError());
        return false;
    }
    const DWORD type = GetFileType(as_win_handle(handle));
    if (kind == HandleKind::File && type != FILE_TYPE_DISK) {
        error = "capability handle kind mismatch: expected file";
        return false;
    }
    if (kind == HandleKind::Pipe && type != FILE_TYPE_PIPE) {
        error = "capability handle kind mismatch: expected pipe/stream";
        return false;
    }
    if (kind == HandleKind::Stream && type != FILE_TYPE_DISK &&
        type != FILE_TYPE_PIPE && type != FILE_TYPE_CHAR) {
        error = "capability handle kind is not a stream";
        return false;
    }
    return true;
#else
    struct stat info;
    if (::fstat(handle, &info) != 0) {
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
#endif
}

#ifdef _WIN32
bool write_all_pipe(HANDLE pipe, const std::string &data,
                    std::string &error) {
    std::size_t done = 0;
    while (done < data.size()) {
        DWORD written = 0;
        if (!WriteFile(pipe, data.data() + done,
                       (DWORD)(data.size() - done), &written, nullptr)) {
            error = windows_error_text("cannot send capability handles",
                                       GetLastError());
            return false;
        }
        if (written == 0) {
            error = "capability handle channel closed";
            return false;
        }
        done += (std::size_t)written;
    }
    return true;
}

bool read_all_pipe(HANDLE pipe, char *data, std::size_t count,
                   std::string &error) {
    std::size_t done = 0;
    while (done < count) {
        DWORD got = 0;
        if (!ReadFile(pipe, data + done, (DWORD)(count - done), &got,
                      nullptr)) {
            const DWORD code = GetLastError();
            if (code == ERROR_BROKEN_PIPE)
                error = "capability handle channel closed";
            else
                error = windows_error_text(
                    "cannot receive capability handles", code);
            return false;
        }
        if (got == 0) {
            error = "capability handle channel closed";
            return false;
        }
        done += (std::size_t)got;
    }
    return true;
}
#endif

} // namespace

bool capability_is_value(const struct value_t *value) {
    if (!value || value->type != T_userdata)
        return false;
    const userdata_value_t *userdata =
        (const userdata_value_t *)value;
    return userdata->meta == &kCapabilityType;
}

struct value_t *capability_import_value(ski::ipc::HandleKind kind,
                                        capability_native_handle handle,
                                        const std::string &name,
                                        std::string &error) {
    if (!supported_import_kind(kind)) {
        error = "capability handle kind is not supported: " +
                capability_kind_name(kind);
        native_handle_close(handle);
        return nullptr;
    }
    if (!validate_received_handle(kind, handle, error)) {
        native_handle_close(handle);
        return nullptr;
    }
    auto state = std::make_shared<capability_state>();
    state->kind = kind;
    state->handle = handle;
    state->name = name;
    return newuserdataval(&kCapabilityType, std::move(state));
}

bool capability_export_value(struct value_t *value,
                             ski::ipc::HandleKind &kind,
                             capability_native_handle &handle,
                             std::string &error) {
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
        const int fd = platform_file_fd(resource->file);
        if (fd < 0) {
            error = "file capability has no descriptor";
            return false;
        }
#ifdef _WIN32
        const intptr_t os_handle = _get_osfhandle(fd);
        if (os_handle == -1) {
            error = "file capability has no OS handle";
            return false;
        }
        handle = static_cast<capability_native_handle>(os_handle);
#else
        handle = fd;
#endif
        kind = HandleKind::File;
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
        if (!native_handle_valid(state->handle)) {
            error = "capability handle is closed";
            return false;
        }
        kind = state->kind;
        handle = state->handle;
        return true;
    }
    std::intptr_t pipe_handle = kInvalidCapabilityHandle;
    if (process_pipe_native_handle(value, pipe_handle)) {
        kind = HandleKind::Pipe;
        handle = static_cast<capability_native_handle>(pipe_handle);
        return true;
    }
    error = "only OS-backed capability handles can cross a process boundary";
    return false;
}

bool capability_build_handles(
    const std::vector<std::uint32_t> &kinds,
    const std::vector<std::string> &names,
    std::vector<capability_native_handle> &handles,
    struct value_t *&handles_dict, std::string &error) {
    handles_dict = (struct value_t *)newdictval();
    if (kinds.size() != handles.size() ||
        (!names.empty() && names.size() != kinds.size())) {
        capability_close_handles(handles);
        freeval(handles_dict);
        handles_dict = nullptr;
        error = "invoke handle table is inconsistent";
        return false;
    }
    if (names.empty() && !kinds.empty()) {
        capability_close_handles(handles);
        freeval(handles_dict);
        handles_dict = nullptr;
        error = "invoke capability handles are missing names";
        return false;
    }
    std::vector<std::string> seen;
    seen.reserve(names.size());
    for (std::size_t i = 0; i < kinds.size(); ++i) {
        if (names[i].empty() ||
            std::find(seen.begin(), seen.end(), names[i]) != seen.end()) {
            capability_close_handles(handles);
            freeval(handles_dict);
            handles_dict = nullptr;
            error = "invoke capability handle name is invalid or duplicated";
            return false;
        }
        seen.push_back(names[i]);
        const auto kind = static_cast<ski::ipc::HandleKind>(kinds[i]);
        value_t *capability =
            capability_import_value(kind, handles[i], names[i], error);
        if (!capability) {
            handles[i] = kInvalidCapabilityHandle;
            capability_close_handles(handles);
            freeval(handles_dict);
            handles_dict = nullptr;
            return false;
        }
        handles[i] = kInvalidCapabilityHandle; /* ownership moved */
        dict_append_item((dict_value_t *)handles_dict,
                         newstrval(names[i].c_str()), capability);
    }
    handles.clear();
    return true;
}

void capability_close_handles(
    std::vector<capability_native_handle> &handles) {
    for (capability_native_handle &handle : handles)
        native_handle_close(handle);
    handles.clear();
}

bool capability_send_handles(
    capability_channel_handle channel, void *target_process,
    std::uint32_t request_id,
    const std::vector<capability_native_handle> &handles,
    std::string &error) {
    if (!capability_channel_valid(channel)) {
        error = "native worker has no capability handle channel";
        return false;
    }
    if (handles.size() > kMaxPassedHandles) {
        error = "too many capability handles in one request";
        return false;
    }
#ifdef _WIN32
    if (!target_process) {
        error = "native worker child process handle is unavailable";
        return false;
    }
    HANDLE pipe = (HANDLE)channel;
    HANDLE target = (HANDLE)target_process;
    std::vector<HANDLE> duplicates;
    duplicates.reserve(handles.size());
    auto close_remote = [&]() {
        for (HANDLE duplicated : duplicates) {
            if (!duplicated)
                continue;
            HANDLE local = nullptr;
            if (DuplicateHandle(target, duplicated, GetCurrentProcess(),
                                &local, 0, FALSE,
                                DUPLICATE_CLOSE_SOURCE)) {
                if (local)
                    CloseHandle(local);
            }
        }
        duplicates.clear();
    };
    for (capability_native_handle handle : handles) {
        if (!native_handle_valid(handle)) {
            error = "capability handle is invalid";
            close_remote();
            return false;
        }
        HANDLE duplicated = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), as_win_handle(handle),
                             target, &duplicated, 0, FALSE,
                             DUPLICATE_SAME_ACCESS)) {
            error = windows_error_text(
                "cannot duplicate capability handle", GetLastError());
            close_remote();
            return false;
        }
        duplicates.push_back(duplicated);
    }
    std::string payload;
    payload.resize(8 + duplicates.size() * sizeof(std::uint64_t));
    auto put_u32 = [&](std::size_t offset, std::uint32_t value) {
        for (int i = 0; i < 4; ++i)
            payload[offset + (std::size_t)i] =
                (char)((value >> (8 * i)) & 0xffu);
    };
    put_u32(0, request_id);
    put_u32(4, static_cast<std::uint32_t>(duplicates.size()));
    for (std::size_t i = 0; i < duplicates.size(); ++i) {
        const std::uint64_t value = static_cast<std::uint64_t>(
            reinterpret_cast<std::uintptr_t>(duplicates[i]));
        for (std::size_t b = 0; b < 8; ++b)
            payload[8 + i * 8 + b] =
                (char)((value >> (8 * b)) & 0xffu);
    }
    if (!write_all_pipe(pipe, payload, error)) {
        close_remote();
        return false;
    }
    return true;
#else
    (void)target_process;
    const int socket_fd = channel;
    std::vector<int> raw_fds(handles.begin(), handles.end());
    unsigned char header[8];
    for (int i = 0; i < 4; ++i) {
        header[i] = (unsigned char)((request_id >> (8 * i)) & 0xffu);
        const std::uint32_t count =
            static_cast<std::uint32_t>(raw_fds.size());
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
    if (!raw_fds.empty()) {
        control.resize(CMSG_SPACE(raw_fds.size() * sizeof(int)));
        std::memset(control.data(), 0, control.size());
        message.msg_control = control.data();
        message.msg_controllen = control.size();
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&message);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(raw_fds.size() * sizeof(int));
        std::memcpy(CMSG_DATA(cmsg), raw_fds.data(),
                    raw_fds.size() * sizeof(int));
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
#endif
}

bool capability_recv_handles(
    capability_channel_handle channel, std::uint32_t request_id,
    std::size_t count, std::vector<capability_native_handle> &handles,
    std::string &error) {
    handles.clear();
    if (!capability_channel_valid(channel)) {
        error = "native worker has no capability handle channel";
        return false;
    }
    if (count > kMaxPassedHandles) {
        error = "too many capability handles in one request";
        return false;
    }
#ifdef _WIN32
    HANDLE pipe = (HANDLE)channel;
    unsigned char header[8];
    if (!read_all_pipe(pipe, reinterpret_cast<char *>(header),
                       sizeof(header), error))
        return false;
    const std::uint32_t received_request =
        (std::uint32_t)header[0] | ((std::uint32_t)header[1] << 8) |
        ((std::uint32_t)header[2] << 16) |
        ((std::uint32_t)header[3] << 24);
    const std::uint32_t received_count =
        (std::uint32_t)header[4] | ((std::uint32_t)header[5] << 8) |
        ((std::uint32_t)header[6] << 16) |
        ((std::uint32_t)header[7] << 24);
    if (received_count > kMaxPassedHandles) {
        error = "capability handle batch exceeds the transfer limit";
        return false;
    }
    std::vector<unsigned char> payload(
        (std::size_t)received_count * sizeof(std::uint64_t));
    if (!payload.empty() &&
        !read_all_pipe(pipe, reinterpret_cast<char *>(payload.data()),
                       payload.size(), error))
        return false;
    std::vector<capability_native_handle> incoming;
    incoming.reserve(received_count);
    for (std::uint32_t i = 0; i < received_count; ++i) {
        std::uint64_t value = 0;
        for (std::size_t b = 0; b < 8; ++b) {
            value |= static_cast<std::uint64_t>(
                         static_cast<unsigned char>(
                             payload[i * 8 + b]))
                     << (8 * b);
        }
        const capability_native_handle handle =
            static_cast<capability_native_handle>(
                static_cast<std::uintptr_t>(value));
        if (!native_handle_valid(handle)) {
            for (capability_native_handle &prior : incoming)
                native_handle_close(prior);
            error = "invalid capability handle in transfer batch";
            return false;
        }
        incoming.push_back(handle);
    }
    if (received_request != request_id || received_count != count) {
        for (capability_native_handle &handle : incoming)
            native_handle_close(handle);
        error = "capability handle batch does not match the request";
        return false;
    }
    handles = std::move(incoming);
    return true;
#else
    const int socket_fd = channel;
    unsigned char header[8];
    std::size_t got = 0;
    std::vector<unsigned char> control(
        CMSG_SPACE(kMaxPassedHandles * sizeof(int)), 0);
    bool first = true;
    std::vector<int> raw_fds;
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
            for (int fd : raw_fds)
                if (fd >= 0)
                    ::close(fd);
            return false;
        }
        if (received == 0) {
            error = "capability handle channel closed";
            for (int fd : raw_fds)
                if (fd >= 0)
                    ::close(fd);
            return false;
        }
        if (first) {
            if ((message.msg_flags & MSG_CTRUNC) != 0) {
                error = "capability handle control data was truncated";
                for (int fd : raw_fds)
                    if (fd >= 0)
                        ::close(fd);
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
#ifndef MSG_CMSG_CLOEXEC
                    if (fd >= 0)
                        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
                    raw_fds.push_back(fd);
                }
            }
            first = false;
        }
        got += (std::size_t)received;
    }
    const std::uint32_t received_request =
        (std::uint32_t)header[0] | ((std::uint32_t)header[1] << 8) |
        ((std::uint32_t)header[2] << 16) |
        ((std::uint32_t)header[3] << 24);
    const std::uint32_t received_count =
        (std::uint32_t)header[4] | ((std::uint32_t)header[5] << 8) |
        ((std::uint32_t)header[6] << 16) |
        ((std::uint32_t)header[7] << 24);
    if (received_request != request_id ||
        received_count != count ||
        raw_fds.size() != count) {
        for (int fd : raw_fds)
            if (fd >= 0)
                ::close(fd);
        error = "capability handle batch does not match the request";
        return false;
    }
    handles.assign(raw_fds.begin(), raw_fds.end());
    return true;
#endif
}

capability_channel_handle capability_open_channel(std::string &error) {
#ifdef _WIN32
    std::string name;
    if (!platform_get_env("SKI_IPC_HANDLE_PIPE", name) || name.empty())
        return kInvalidCapabilityChannel;
    std::wstring wide_name;
    if (!platform_utf8_to_wide(name, wide_name)) {
        error = "invalid native IPC capability handle pipe name";
        return kInvalidCapabilityChannel;
    }
    for (int attempt = 0; attempt < 100; ++attempt) {
        HANDLE channel = CreateFileW(
            wide_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (channel != INVALID_HANDLE_VALUE)
            return (capability_channel_handle)channel;
        const DWORD code = GetLastError();
        if (code == ERROR_PIPE_BUSY) {
            WaitNamedPipeW(wide_name.c_str(), 50);
            continue;
        }
        if (code == ERROR_FILE_NOT_FOUND) {
            Sleep(1);
            continue;
        }
        error = windows_error_text(
            "cannot open native IPC capability handle pipe", code);
        return kInvalidCapabilityChannel;
    }
    error = "cannot open native IPC capability handle pipe";
    return kInvalidCapabilityChannel;
#else
    std::string value;
    if (!platform_get_env("SKI_IPC_HANDLE_FD", value) || value.empty())
        return kInvalidCapabilityChannel;
    char *end = nullptr;
    errno = 0;
    const long parsed = std::strtol(value.c_str(), &end, 10);
    if (errno != 0 || !end || *end != '\0' || parsed < 0 ||
        parsed > 1000000) {
        error = "invalid native IPC capability handle channel";
        return kInvalidCapabilityChannel;
    }
    const int fd = (int)parsed;
    if (::fcntl(fd, F_GETFD) < 0) {
        error = "native IPC capability handle channel is not inherited";
        return kInvalidCapabilityChannel;
    }
    return fd;
#endif
}

void capability_close_channel(capability_channel_handle channel) {
    if (!capability_channel_valid(channel))
        return;
#ifdef _WIN32
    CloseHandle((HANDLE)channel);
#else
    ::close(channel);
#endif
}

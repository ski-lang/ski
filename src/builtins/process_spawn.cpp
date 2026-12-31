#include "process_spawn.h"
#include "capability_handle.h"
#include "io_options.h"
#include "ipc_native_protocol.h"

#include "ast.h"
#include "async_support.h"
#include "builtin_enum.h"
#include "builtin_ids.h"
#include "builtins_io.h"
#include "dict.h"
#include "event_loop.h"
#include "path.h"
#include "platform.h"
#include "runtime_state.h"
#include "structtype.h"
#include "task.h"
#include "thread_channel.h"
#include "valuetype.h"
#include "vm.h"

#include <uv.h>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#elif defined(__linux__)
#include <cctype>
#include <filesystem>
#include <fstream>
#elif defined(__APPLE__)
#include <libproc.h>
#endif

namespace {

/* Internal-only inheritance channel for native IPC capability handles.  On
 * POSIX a value >= 0 is passed to the spawned child as fd 3; on Windows the
 * child connects to the named pipe by name.  These never come from
 * script-controlled spawn options. */
SKI_THREAD_LOCAL int g_internal_inherit_fd = -1;
SKI_THREAD_LOCAL std::string g_internal_handle_pipe_name;

struct process_resource;
struct process_pipe;

struct pipe_owner {
    std::shared_ptr<process_resource> process;
    process_pipe *pipe = nullptr;
};

struct pipe_async_op;

struct process_pipe {
    uv_pipe_t handle;
    process_resource *process = nullptr;
    int kind = 0;  // 0 = stdin, 1 = stdout, 2 = stderr
    bool open = true;
    bool reading = false;
    bool read_done = false;
    bool read_eof = false;
    int read_status = 0;
    std::size_t read_requested = 0;
    std::string read_buffer;
    std::string read_result;
    bool writing = false;
    bool write_done = false;
    int write_status = 0;
    uv_write_t write_request;
    std::string write_data;
    pipe_async_op *pending_read = nullptr;
    pipe_async_op *pending_write = nullptr;
};

struct pipe_async_op : ski_async::state {
    std::shared_ptr<process_resource> process;
    process_pipe *pipe = nullptr;
    bool is_write = false;
    std::size_t requested = 0;
    bool eof = false;
    int status = 0;
    std::string buffer;
    std::string result;
    std::string write_data;
    uv_write_t write_request;
};

struct pipe_write_context {
    process_pipe *pipe = nullptr;
    pipe_async_op *op = nullptr;
};

struct process_resource {
    uv_process_t process;
    bool process_initialized = false;
    bool exited = false;
    /* Points at the active std.process.wait completion flag so the exit
     * callback can release a wait that uses a local flag for timeout. */
    bool *active_wait_done = nullptr;
    long long exit_status = -1;
    int term_signal = 0;
    process_pipe *stdin_pipe = nullptr;
    process_pipe *stdout_pipe = nullptr;
    process_pipe *stderr_pipe = nullptr;
    /* Result channel uses the streaming SKNP worker framing instead of the
     * SKPR bytecode-entry all-of-stdout envelope. */
    bool native_worker_result = false;
    /* Long-lived SKNP worker (std.process.spawn_worker). */
    bool persistent_worker = false;
    bool persistent_worker_closed = false;
    bool persistent_worker_draining = false;
    std::uint32_t persistent_worker_request_id = 1;
    std::unordered_map<std::uint32_t, std::string> pending_results;
    /* Out-of-band capability handle side channel (parent end). */
    capability_channel_handle handle_channel = kInvalidCapabilityChannel;
#ifdef _WIN32
    void *handle_target_process = nullptr; /* child process HANDLE */
#endif
    bool handle_pass_enabled = false;

    ~process_resource() {
        delete stdin_pipe;
        delete stdout_pipe;
        delete stderr_pipe;
        if (capability_channel_valid(handle_channel))
            capability_close_channel(handle_channel);
        handle_channel = kInvalidCapabilityChannel;
#ifdef _WIN32
        if (handle_target_process) {
            CloseHandle((HANDLE)handle_target_process);
            handle_target_process = nullptr;
        }
#endif
    }
};

bool process_memory_rss(long long pid, unsigned long long &rss) {
#if defined(_WIN32)
    if (pid <= 0)
        return false;
    HANDLE handle =
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!handle)
        return false;
    PROCESS_MEMORY_COUNTERS counters{};
    counters.cb = sizeof(counters);
    using get_info_fn =
        BOOL(WINAPI *)(HANDLE, PROCESS_MEMORY_COUNTERS *, DWORD);
    static get_info_fn get_info = []() -> get_info_fn {
        HMODULE module = GetModuleHandleW(L"kernel32.dll");
        FARPROC address = module
                              ? GetProcAddress(module,
                                               "K32GetProcessMemoryInfo")
                              : nullptr;
        get_info_fn function = nullptr;
        static_assert(sizeof(function) == sizeof(address),
                      "function pointer size mismatch");
        std::memcpy(&function, &address, sizeof(function));
        return function;
    }();
    const bool ok =
        get_info &&
        get_info(handle, &counters, (DWORD)sizeof(counters)) != 0;
    CloseHandle(handle);
    if (!ok)
        return false;
    rss = (unsigned long long)counters.WorkingSetSize;
    return true;
#elif defined(__linux__)
    if (pid <= 0)
        return false;
    std::ifstream status("/proc/" + std::to_string(pid) + "/status");
    if (!status)
        return false;
    std::string line;
    while (std::getline(status, line)) {
        if (line.rfind("VmRSS:", 0) != 0)
            continue;
        long long kb = 0;
        if (std::sscanf(line.c_str(), "VmRSS: %lld kB", &kb) != 1)
            return false;
        rss = (unsigned long long)kb * 1024ULL;
        return true;
    }
    return false;
#elif defined(__APPLE__)
    struct proc_taskinfo info;
    const int size = proc_pidinfo((int)pid, PROC_PIDTASKINFO, 0, &info,
                                  (int)sizeof(info));
    if (size != (int)sizeof(info))
        return false;
    rss = (unsigned long long)info.pti_resident_size;
    return true;
#else
    (void)pid;
    (void)rss;
    return false;
#endif
}

bool process_child_pids(long long pid, std::vector<long long> &children) {
#if defined(_WIN32)
    if (pid <= 0)
        return false;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return false;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if ((long long)entry.th32ParentProcessID == pid)
                children.push_back((long long)entry.th32ProcessID);
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return true;
#elif defined(__linux__)
    if (pid <= 0)
        return false;
    namespace fs = std::filesystem;
    std::error_code error;
    fs::directory_iterator it("/proc", error);
    fs::directory_iterator end;
    while (!error && it != end) {
        const std::string name = ski::path_to_utf8(it->path().filename());
        const bool numeric =
            !name.empty() &&
            std::all_of(name.begin(), name.end(), [](unsigned char ch) {
                return std::isdigit(ch) != 0;
            });
        if (numeric) {
            std::ifstream stat_file(it->path() / "stat");
            std::string stat;
            if (stat_file && std::getline(stat_file, stat)) {
                const size_t close = stat.rfind(')');
                if (close != std::string::npos && close + 2 < stat.size()) {
                    char state = 0;
                    long long ppid = 0;
                    if (std::sscanf(stat.c_str() + close + 2, "%c %lld",
                                    &state, &ppid) == 2 &&
                        ppid == pid)
                        children.push_back(std::stoll(name));
                }
            }
        }
        it.increment(error);
    }
    return true;
#elif defined(__APPLE__)
    if (pid <= 0)
        return false;
    int count = proc_listchildpids((int)pid, nullptr, 0);
    if (count <= 0)
        return count == 0;
    std::vector<pid_t> pids((size_t)count);
    const int bytes = (int)(pids.size() * sizeof(pid_t));
    count = proc_listchildpids((int)pid, pids.data(), bytes);
    if (count < 0)
        return false;
    for (int i = 0; i < count; ++i)
        children.push_back((long long)pids[(size_t)i]);
    return true;
#else
    (void)pid;
    (void)children;
    return false;
#endif
}

std::vector<std::shared_ptr<process_resource>> &process_registry() {
    static SKI_THREAD_LOCAL std::vector<std::shared_ptr<process_resource>> registry;
    return registry;
}

std::string describe_process(const void *data) {
    const process_resource *process =
        static_cast<const process_resource *>(data);
    if (!process || !process->process_initialized)
        return "<process>";
    return "<process: " + std::to_string((long long)process->process.pid) +
           (process->exited ? " exited>" : ">");
}

std::string describe_pipe(const void *data) {
    const process_pipe *pipe = static_cast<const process_pipe *>(data);
    if (!pipe || !pipe->open)
        return "<process pipe closed>";
    return pipe->kind == 0 ? "<process stdin>"
                           : (pipe->kind == 1 ? "<process stdout>"
                                              : "<process stderr>");
}

const native_type kProcessType = {
    "process", describe_process, nullptr,
    nullptr, nullptr, nullptr, nullptr,
    nullptr, nullptr, nullptr, nullptr,
    &kProcessCapability,
};

void close_pipe(process_pipe *pipe) {
    if (!pipe || !pipe->open)
        return;
    pipe->open = false;
    pipe->reading = false;
    pipe->writing = false;
    if (pipe->pending_read) {
        pipe_async_op *op = pipe->pending_read;
        pipe->pending_read = nullptr;
        op->pipe = nullptr;
        ski_async::async_fail(op, "read_async: pipe closed");
    }
    if (pipe->pending_write) {
        pipe_async_op *op = pipe->pending_write;
        pipe->pending_write = nullptr;
        op->pipe = nullptr;
        ski_async::async_fail(op, "write_async: pipe closed");
    }
    if (!uv_is_closing((uv_handle_t *)&pipe->handle))
        uv_close((uv_handle_t *)&pipe->handle, nullptr);
}

void close_process_handles(process_resource *process) {
    if (!process)
        return;
    close_pipe(process->stdin_pipe);
    close_pipe(process->stdout_pipe);
    close_pipe(process->stderr_pipe);
    if (process->process_initialized &&
        !uv_is_closing((uv_handle_t *)&process->process)) {
        uv_close((uv_handle_t *)&process->process, nullptr);
    }
}

void on_process_exit(uv_process_t *handle, int64_t exit_status,
                     int term_signal) {
    process_resource *process =
        static_cast<process_resource *>(handle->data);
    if (!process)
        return;
    process->exited = true;
    if (process->active_wait_done)
        *process->active_wait_done = true;
    process->exit_status = (long long)exit_status;
    process->term_signal = term_signal;
}

void on_pipe_alloc(uv_handle_t *handle, std::size_t suggested_size,
                   uv_buf_t *buffer) {
    process_pipe *pipe = static_cast<process_pipe *>(handle->data);
    if (!pipe || !pipe->reading) {
        buffer->base = nullptr;
        buffer->len = 0;
        return;
    }
    std::size_t size = suggested_size;
    if (pipe->read_requested > 0 && size > pipe->read_requested)
        size = pipe->read_requested;
    if (size == 0)
        size = 1;
    pipe->read_buffer.resize(size);
    buffer->base = pipe->read_buffer.data();
    buffer->len = pipe->read_buffer.size();
}

void on_pipe_read(uv_stream_t *stream, ssize_t nread,
                  const uv_buf_t *buffer) {
    (void)buffer;
    process_pipe *pipe = static_cast<process_pipe *>(stream->data);
    if (!pipe || !pipe->reading)
        return;
    if (nread == 0)
        return;
    pipe_async_op *op = pipe->pending_read;
    if (op) {
        if (nread > 0) {
            std::size_t size = (std::size_t)nread;
            if (op->requested > 0 && size > op->requested)
                size = op->requested;
            op->result.assign(pipe->read_buffer.data(), size);
            op->status = 0;
        } else if (nread == UV_EOF) {
            op->result.clear();
            op->status = 0;
            op->eof = true;
        } else {
            op->result.clear();
            op->status = (int)nread;
        }
        pipe->reading = false;
        pipe->pending_read = nullptr;
        uv_read_stop(stream);
        op->pipe = nullptr;
        if (op->status < 0) {
            ski_async::async_fail(
                op, std::string("read_async: ") +
                        uv_strerror(op->status));
        } else if (op->eof && op->result.empty()) {
            ski_async::async_complete(op, newnull());
        } else {
            ski_async::async_complete(
                op, newbytesval(std::move(op->result)));
        }
        return;
    }

    if (nread > 0) {
        std::size_t size = (std::size_t)nread;
        if (pipe->read_requested > 0 && size > pipe->read_requested)
            size = pipe->read_requested;
        pipe->read_result.assign(pipe->read_buffer.data(), size);
        pipe->read_status = 0;
    } else if (nread == UV_EOF) {
        pipe->read_result.clear();
        pipe->read_status = 0;
        pipe->read_eof = true;
    } else {
        pipe->read_result.clear();
        pipe->read_status = (int)nread;
    }
    pipe->reading = false;
    uv_read_stop(stream);
    pipe->read_done = true;
}

void on_pipe_write(uv_write_t *request, int status) {
    pipe_write_context *context =
        static_cast<pipe_write_context *>(request->data);
    if (!context)
        return;
    process_pipe *pipe = context->pipe;
    pipe_async_op *op = context->op;
    delete context;
    if (!pipe)
        return;

    if (op) {
        pipe->pending_write = nullptr;
        pipe->writing = false;
        op->pipe = nullptr;
        const bool finished = op->finished;
        if (finished) {
            delete op;
            return;
        }
        if (status < 0) {
            ski_async::async_fail(
                op, std::string("write_async: ") + uv_strerror(status));
        } else {
            ski_async::async_complete(
                op, newintval((long long)op->write_data.size()));
        }
        return;
    }

    pipe->write_status = status;
    pipe->writing = false;
    pipe->write_done = true;
}

bool pipe_read(process_pipe *pipe, std::size_t max_bytes,
               long long timeout_ms, std::string &output, bool &eof,
               std::string &error) {
    if (!pipe || !pipe->open) {
        error = "process pipe is closed";
        return false;
    }
    if (pipe->reading) {
        error = "process pipe already has a pending read";
        return false;
    }
    if (pipe->read_eof) {
        output.clear();
        eof = true;
        return true;
    }
    if (max_bytes == 0) {
        output.clear();
        eof = false;
        return true;
    }
    pipe->read_requested = max_bytes;
    pipe->read_done = false;
    pipe->read_result.clear();
    pipe->read_buffer.clear();
    pipe->reading = true;
    const int rc = uv_read_start((uv_stream_t *)&pipe->handle, on_pipe_alloc,
                                 on_pipe_read);
    if (rc < 0) {
        pipe->reading = false;
        error = uv_strerror(rc);
        return false;
    }
    event_timeout timeout = make_event_timeout(timeout_ms);
    const event_wait_result result = event_wait(
        pipe->read_done,
        [pipe] {
            uv_read_stop((uv_stream_t *)&pipe->handle);
            pipe->reading = false;
            pipe->read_done = true;
        },
        timeout);
    pipe->reading = false;
    if (result == EVENT_WAIT_TIMEOUT) {
        error = "read timed out";
        return false;
    }
    if (result != EVENT_WAIT_OK)
        return false;
    if (pipe->read_status < 0) {
        error = uv_strerror(pipe->read_status);
        return false;
    }
    output = std::move(pipe->read_result);
    eof = pipe->read_eof && output.empty();
    return true;
}

bool pipe_write(process_pipe *pipe, const std::string &data,
                long long timeout_ms, std::size_t &written,
                std::string &error) {
    if (!pipe || !pipe->open) {
        error = "process pipe is closed";
        return false;
    }
    if (pipe->writing) {
        error = "process pipe already has a pending write";
        return false;
    }
    if (data.empty()) {
        written = 0;
        return true;
    }
    pipe->write_data = data;
    pipe->write_done = false;
    pipe->write_status = 0;
    pipe->writing = true;
    uv_buf_t buffer = uv_buf_init(pipe->write_data.data(),
                                  (unsigned int)pipe->write_data.size());
    pipe_write_context *context = new pipe_write_context;
    context->pipe = pipe;
    context->op = nullptr;
    pipe->write_request.data = context;
    const int rc = uv_write(&pipe->write_request,
                            (uv_stream_t *)&pipe->handle, &buffer, 1,
                            on_pipe_write);
    if (rc < 0) {
        delete context;
        pipe->writing = false;
        error = uv_strerror(rc);
        return false;
    }
    event_timeout timeout = make_event_timeout(timeout_ms);
    const event_wait_result result = event_wait(
        pipe->write_done,
        [pipe] {
            uv_cancel((uv_req_t *)&pipe->write_request);
            pipe->writing = false;
            pipe->write_done = true;
        },
        timeout);
    pipe->writing = false;
    if (result == EVENT_WAIT_TIMEOUT) {
        error = "write timed out";
        return false;
    }
    if (result != EVENT_WAIT_OK)
        return false;
    if (pipe->write_status < 0) {
        error = uv_strerror(pipe->write_status);
        return false;
    }
    written = data.size();
    return true;
}

value_t *pipe_read_async(process_pipe *pipe,
                         const std::shared_ptr<process_resource> &process,
                         std::size_t max_bytes, long long timeout_ms,
                         std::string &error) {
    if (!pipe || !pipe->open) {
        error = "process pipe is closed";
        return nullptr;
    }
    if (pipe->reading || pipe->pending_read) {
        error = "process pipe already has a pending read";
        return nullptr;
    }
    pipe_async_op *op = new pipe_async_op;
    task_ptr task;
    if (!ski_async::prepare_async(
            op, task, timeout_ms,
            ski_async::async_timeout_error("read_async", timeout_ms))) {
        delete op;
        error = "read_async: cannot initialize event loop";
        return nullptr;
    }
    op->process = process;
    op->pipe = pipe;
    op->requested = max_bytes;
    op->callback_after_cancel = false;
    op->cancel_operation = [op] {
        if (op->pipe) {
            uv_read_stop((uv_stream_t *)&op->pipe->handle);
            op->pipe->reading = false;
            op->pipe->pending_read = nullptr;
            op->pipe = nullptr;
        }
    };
    pipe->pending_read = op;
    pipe->reading = true;
    pipe->read_requested = max_bytes;
    pipe->read_buffer.clear();
    const int rc = uv_read_start((uv_stream_t *)&pipe->handle, on_pipe_alloc,
                                 on_pipe_read);
    if (rc < 0) {
        pipe->pending_read = nullptr;
        pipe->reading = false;
        op->pipe = nullptr;
        ski_async::async_fail(op, std::string("read_async: ") +
                                       uv_strerror(rc));
    }
    return new_task_value(std::move(task));
}

value_t *pipe_write_async(process_pipe *pipe,
                          const std::shared_ptr<process_resource> &process,
                          const std::string &bytes, long long timeout_ms,
                          std::string &error) {
    if (!pipe || !pipe->open) {
        error = "process pipe is closed";
        return nullptr;
    }
    if (pipe->writing || pipe->pending_write) {
        error = "process pipe already has a pending write";
        return nullptr;
    }
    if (bytes.empty()) {
        task_ptr task = task_create();
        task_complete(task, newintval(0));
        return new_task_value(std::move(task));
    }
    pipe_async_op *op = new pipe_async_op;
    task_ptr task;
    if (!ski_async::prepare_async(
            op, task, timeout_ms,
            ski_async::async_timeout_error("write_async", timeout_ms))) {
        delete op;
        error = "write_async: cannot initialize event loop";
        return nullptr;
    }
    op->process = process;
    op->pipe = pipe;
    op->is_write = true;
    op->write_data = bytes;
    op->callback_after_cancel = true;
    op->cancel_operation = [op] {
        if (op->pipe) {
            uv_cancel((uv_req_t *)&op->write_request);
            op->pipe->writing = false;
            op->pipe->pending_write = nullptr;
            op->pipe = nullptr;
        }
    };
    pipe->pending_write = op;
    pipe->writing = true;
    uv_buf_t buffer = uv_buf_init(op->write_data.data(),
                                  (unsigned int)op->write_data.size());
    pipe_write_context *context = new pipe_write_context;
    context->pipe = pipe;
    context->op = op;
    op->write_request.data = context;
    const int rc = uv_write(&op->write_request, (uv_stream_t *)&pipe->handle,
                            &buffer, 1, on_pipe_write);
    if (rc < 0) {
        delete context;
        pipe->pending_write = nullptr;
        pipe->writing = false;
        op->pipe = nullptr;
        ski_async::async_fail(op, std::string("write_async: ") +
                                       uv_strerror(rc));
    }
    return new_task_value(std::move(task));
}

bool pipe_stream_read(void *data, std::size_t max_bytes,
                      long long timeout_ms, std::string &out, bool &eof,
                      std::string &error) {
    pipe_owner *owner = static_cast<pipe_owner *>(data);
    return pipe_read(owner ? owner->pipe : nullptr, max_bytes, timeout_ms,
                     out, eof, error);
}

bool pipe_stream_write(void *data, const std::string &bytes,
                       long long timeout_ms, std::size_t &written,
                       std::string &error) {
    pipe_owner *owner = static_cast<pipe_owner *>(data);
    return pipe_write(owner ? owner->pipe : nullptr, bytes, timeout_ms,
                      written, error);
}

bool pipe_stream_flush(void *data, std::string &error) {
    (void)data;
    error.clear();
    return true;
}

bool pipe_stream_close(void *data, bool &was_open, std::string &error) {
    pipe_owner *owner = static_cast<pipe_owner *>(data);
    process_pipe *pipe = owner ? owner->pipe : nullptr;
    was_open = pipe && pipe->open;
    close_pipe(pipe);
    error.clear();
    return true;
}

bool pipe_stream_eof(void *data, bool &eof, std::string &error) {
    pipe_owner *owner = static_cast<pipe_owner *>(data);
    process_pipe *pipe = owner ? owner->pipe : nullptr;
    if (!pipe || !pipe->open) {
        error = "process pipe is closed";
        return false;
    }
    eof = pipe->read_eof;
    return true;
}

bool pipe_stream_seekable(void *data) {
    (void)data;
    return false;
}

bool pipe_stream_seek(void *data, long long offset, int whence,
                      long long &position, std::string &error) {
    (void)data;
    (void)offset;
    (void)whence;
    (void)position;
    error = "process pipe is not seekable";
    return false;
}

bool pipe_stream_tell(void *data, long long &position, std::string &error) {
    (void)data;
    (void)position;
    error = "process pipe is not seekable";
    return false;
}

value_t *pipe_stream_read_async(void *data,
                                const std::shared_ptr<void> &owner,
                                std::size_t max_bytes, long long timeout_ms,
                                std::string &error) {
    (void)owner;
    pipe_owner *pipe_owner_value = static_cast<pipe_owner *>(data);
    if (!pipe_owner_value)
        return nullptr;
    return pipe_read_async(pipe_owner_value->pipe,
                           pipe_owner_value->process, max_bytes, timeout_ms,
                           error);
}

value_t *pipe_stream_write_async(void *data,
                                 const std::shared_ptr<void> &owner,
                                 const std::string &bytes,
                                 long long timeout_ms,
                                 std::string &error) {
    (void)owner;
    pipe_owner *pipe_owner_value = static_cast<pipe_owner *>(data);
    if (!pipe_owner_value)
        return nullptr;
    return pipe_write_async(pipe_owner_value->pipe,
                            pipe_owner_value->process, bytes, timeout_ms,
                            error);
}

#ifdef _WIN32
static bool windows_pipe_ready(uv_os_fd_t raw, int kind, bool &readable,
                               bool &writable, bool &closed,
                               std::string &error) {
    HANDLE handle = (HANDLE)raw;
    if (!handle || handle == INVALID_HANDLE_VALUE) {
        closed = true;
        return true;
    }
    if (kind == 0) {
        /* Child stdin: a named-pipe write end has no portable readiness
         * probe; report it writable while open. */
        writable = true;
        return true;
    }
    DWORD available = 0;
    if (!PeekNamedPipe(handle, NULL, 0, NULL, &available, NULL)) {
        const DWORD code = GetLastError();
        if (code == ERROR_BROKEN_PIPE || code == ERROR_PIPE_NOT_CONNECTED ||
            code == ERROR_NO_DATA) {
            closed = true;
            return true;
        }
        error = "process pipe readiness failed (windows error " +
                std::to_string((unsigned long long)code) + ")";
        return false;
    }
    if (available > 0)
        readable = true;
    return true;
}
#endif

bool pipe_stream_ready(void *data, bool &readable, bool &writable,
                       bool &closed, std::string &error) {
    readable = false;
    writable = false;
    closed = false;
    error.clear();
    pipe_owner *owner = static_cast<pipe_owner *>(data);
    process_pipe *pipe = owner ? owner->pipe : nullptr;
    if (!pipe || !pipe->open) {
        closed = true;
        return true;
    }
    if (pipe->reading || pipe->pending_read) {
        error = "process pipe already has a pending read";
        return false;
    }
    if (pipe->read_eof) {
        closed = true;
        return true;
    }
    uv_os_fd_t fd{};
    if (uv_fileno((uv_handle_t *)&pipe->handle, &fd) != 0) {
        error = "process pipe has no file descriptor";
        return false;
    }
#ifdef _WIN32
    return windows_pipe_ready(fd, pipe->kind, readable, writable, closed,
                              error);
#else
    if (!stream_fd_ready(static_cast<std::intptr_t>(fd), readable, writable,
                         closed, error))
        return false;
    if (pipe->kind == 0) {
        readable = false;
    } else {
        writable = false;
    }
    return true;
#endif
}

const stream_ops kPipeStreamOps = {
    pipe_stream_read,
    pipe_stream_write,
    pipe_stream_flush,
    pipe_stream_close,
    pipe_stream_eof,
    pipe_stream_seekable,
    pipe_stream_seek,
    pipe_stream_tell,
    pipe_stream_read_async,
    pipe_stream_write_async,
    pipe_stream_ready,
};

const native_type kProcessPipeStreamType = {
    "process_pipe", describe_pipe, &kPipeStreamOps,
};

value_t *new_process_value(std::shared_ptr<process_resource> process) {
    userdata_value_t *value = new userdata_value_t;
    value->type = T_userdata;
    value->meta = &kProcessType;
    value->data = std::move(process);
    return (value_t *)value;
}

value_t *new_pipe_value(std::shared_ptr<process_resource> process,
                        process_pipe *pipe) {
    userdata_value_t *value = new userdata_value_t;
    value->type = T_userdata;
    value->meta = &kProcessPipeStreamType;
    value->data = std::make_shared<pipe_owner>(
        pipe_owner{std::move(process), pipe});
    return (value_t *)value;
}

const char *process_name(int functype) {
    switch (functype) {
        case B_process_spawn_command: return "std.process.spawn_command";
        case B_process_spawn_entry: return "std.process.spawn_entry";
        case B_process_run_entry: return "std.process.run_entry";
        case B_process_spawn_function: return "std.process.spawn_function";
        case B_process_run_function: return "std.process.run_function";
        case B_process_result: return "std.process.result";
        case B_process_wait: return "std.process.wait";
        case B_process_kill: return "std.process.kill";
        case B_process_close: return "std.process.close";
        case B_process_pid: return "std.process.pid";
        case B_process_rss: return "std.process.rss";
        case B_process_children: return "std.process.children";
        case B_process_tree_rss: return "std.process.tree_rss";
        case B_process_stderr_mode: return "std.process.stderr_mode";
        case B_process_spawn_worker: return "std.process.spawn_worker";
        case B_process_worker_call: return "std.process.worker_call";
        case B_process_worker_submit: return "std.process.worker_submit";
        case B_process_worker_result: return "std.process.worker_result";
        case B_process_worker_cancel: return "std.process.worker_cancel";
        case B_process_worker_drain: return "std.process.worker_drain";
        case B_process_worker_ping: return "std.process.worker_ping";
        case B_process_worker_shutdown: return "std.process.worker_shutdown";
        default: return "std.process";
    }
}

bool get_process(const value_t *value, std::shared_ptr<process_resource> &out) {
    if (!value)
        return false;
    if (value->type == T_userdata) {
        const userdata_value_t *userdata = (const userdata_value_t *)value;
        if (userdata->meta == &kProcessType) {
            out = std::static_pointer_cast<process_resource>(userdata->data);
            return true;
        }
    }
    if (value->type == T_dict) {
        const dict_value_t *dict = (const dict_value_t *)value;
        for (const auto &entry : dict->payload->items) {
            if (entry.first->type == T_string &&
                std::strcmp(((const string_value_t *)entry.first)->value,
                            "handle") == 0) {
                return get_process(entry.second, out);
            }
        }
    }
    return false;
}

bool resolve_process_target(const value_t *value, const char *name,
                            long long &pid, bool &exited) {
    exited = false;
    if (!value) {
        yyerror("%s expects a process handle or pid", name);
        return false;
    }
    if (value->type == T_int) {
        pid = ((const int_value_t *)value)->value;
        if (pid <= 0) {
            yyerror("%s expects a positive pid", name);
            return false;
        }
        return true;
    }
    if (value->type == T_dict || value->type == T_userdata) {
        std::shared_ptr<process_resource> process;
        if (get_process(value, process) && process &&
            process->process_initialized) {
            pid = (long long)process->process.pid;
            exited = process->exited;
            return true;
        }
    }
    yyerror("%s expects a process handle or pid", name);
    return false;
}

void append_u32(std::string &out, uint32_t value) {
    out.push_back((char)(value & 0xFF));
    out.push_back((char)((value >> 8) & 0xFF));
    out.push_back((char)((value >> 16) & 0xFF));
    out.push_back((char)((value >> 24) & 0xFF));
}

void free_value_list(std::vector<value_t *> &values) {
    for (value_t *value : values)
        freeval(value);
    values.clear();
}

bool pipe_write_bytes(value_t *pipe, const std::string &data,
                      long long timeout_ms) {
    std::vector<value_t *> args{dupval(pipe), newbytesval(data),
                                io_timeout_options(timeout_ms)};
    value_t *result = call_io_builtin(B_io_write_all, args);
    free_value_list(args);
    if (!result)
        return false;
    freeval(result);
    return true;
}

bool pipe_read_exact_bytes(value_t *pipe, std::size_t count,
                           std::string &out, long long timeout_ms) {
    out.clear();
    std::vector<value_t *> args{dupval(pipe), newintval((long long)count),
                                io_timeout_options(timeout_ms)};
    value_t *result = call_io_builtin(B_io_read_exact, args);
    free_value_list(args);
    if (!result)
        return false;
    if (result->type != T_bytes) {
        freeval(result);
        return false;
    }
    out = ((bytes_value_t *)result)->value.read();
    freeval(result);
    return out.size() == count;
}

std::uint32_t frame_le32(const char *data) {
    std::uint32_t value = 0;
    for (int i = 0; i < 4; ++i)
        value |= static_cast<std::uint32_t>(
                     static_cast<unsigned char>(data[i]))
                 << (8 * i);
    return value;
}

std::uint64_t frame_le64(const char *data) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i)
        value |= static_cast<std::uint64_t>(
                     static_cast<unsigned char>(data[i]))
                 << (8 * i);
    return value;
}

bool read_process_frame(value_t *pipe, std::string &frame,
                        long long timeout_ms, std::string &error) {
    frame.clear();
    std::string header;
    if (!pipe_read_exact_bytes(pipe, ski::ipc::kFrameHeaderSize, header,
                               timeout_ms)) {
        error = "native worker closed before sending a response frame";
        return false;
    }
    if (std::memcmp(header.data(), ski::ipc::kFrameMagic,
                    sizeof(ski::ipc::kFrameMagic)) != 0) {
        error = "native worker sent an invalid protocol frame";
        return false;
    }
    const std::uint32_t meta_len = frame_le32(header.data() + 16);
    const std::uint64_t body_len = frame_le64(header.data() + 24);
    if (meta_len > ski::ipc::kDefaultMaxMetaBytes ||
        body_len > ski::ipc::kDefaultMaxBodyBytes ||
        body_len > static_cast<std::uint64_t>(
                       std::numeric_limits<std::size_t>::max())) {
        error = "native worker response exceeds protocol limits";
        return false;
    }
    frame = header;
    if (meta_len != 0) {
        std::string meta;
        if (!pipe_read_exact_bytes(pipe, meta_len, meta, timeout_ms)) {
            error = "native worker response metadata is truncated";
            return false;
        }
        frame += meta;
    }
    if (body_len != 0) {
        std::string body;
        if (!pipe_read_exact_bytes(pipe, static_cast<std::size_t>(body_len),
                                   body, timeout_ms)) {
            error = "native worker response body is truncated";
            return false;
        }
        frame += body;
    }
    return true;
}

#if defined(_WIN32)
constexpr int kForceKillSignal = 9;
#else
constexpr int kForceKillSignal = SIGKILL;
#endif

value_t *process_dict_get(value_t *dict, const char *key) {
    if (!dict || dict->type != T_dict)
        return nullptr;
    for (const auto &entry :
         ((dict_value_t *)dict)->payload->items) {
        if (entry.first->type == T_string &&
            std::strcmp(((string_value_t *)entry.first)->value, key) == 0)
            return entry.second;
    }
    return nullptr;
}

void process_dict_set(value_t *dict, const char *key, value_t *value) {
    if (!dict || dict->type != T_dict)
        return;
    dict_append_item((dict_value_t *)dict, newstrval(key), value);
}

long long process_option_timeout(value_t *options) {
    if (!options || options->type != T_dict)
        return 0;
    value_t *timeout = process_dict_get(options, "timeout_ms");
    if (!timeout || timeout->type != T_int)
        return 0;
    return ((int_value_t *)timeout)->value;
}

bool process_option_terminate_on_timeout(value_t *options, bool &value) {
    if (!options || options->type != T_dict)
        return true;
    value_t *flag = process_dict_get(options, "terminate_on_timeout");
    if (!flag)
        return true;
    if (flag->type != T_bool)
        return false;
    value = ((bool_value_t *)flag)->value;
    return true;
}

struct encoded_process_handles {
    std::vector<native_ipc_handle_binding> bindings;
    std::vector<capability_native_handle> handles;
};

bool collect_process_handles(value_t *message,
                             encoded_process_handles &out,
                             std::string &error) {
    out = encoded_process_handles{};
    value_t *handles = thread_message_handles(message);
    if (!handles) {
        error = "expected a Message";
        return false;
    }
    if (handles->type != T_dict) {
        freeval(handles);
        error = "Message handles must be a dict";
        return false;
    }
    dict_value_t *dict = (dict_value_t *)handles;
    for (const auto &entry : dict->payload->items) {
        if (entry.first->type != T_string) {
            freeval(handles);
            error = "Message handle names must be strings";
            return false;
        }
        ski::ipc::HandleKind kind = ski::ipc::HandleKind::Stream;
        capability_native_handle handle = kInvalidCapabilityHandle;
        if (!capability_export_value(entry.second, kind, handle, error)) {
            freeval(handles);
            return false;
        }
        if (out.handles.size() >= 64) {
            freeval(handles);
            error = "too many capability handles in one request";
            return false;
        }
        native_ipc_handle_binding binding;
        binding.name = ((string_value_t *)entry.first)->value;
        binding.kind = static_cast<std::uint32_t>(kind);
        out.bindings.push_back(std::move(binding));
        out.handles.push_back(handle);
    }
    freeval(handles);
    return true;
}

value_t *spawn_worker_child(value_t *options, std::string &error);

value_t *spawn_entry_process(const value_t *entry, const value_t *message,
                               value_t *options, std::string &error) {
    if (!entry || entry->type != T_bytes) {
        error = "expected encoded entry bytes";
        return nullptr;
    }
    value_t *payload = thread_message_payload((value_t *)message);
    if (!payload) {
        error = "expected a Message";
        return nullptr;
    }
    const std::string &entry_bytes =
        ((const bytes_value_t *)entry)->value.read();
    const bool native_entry = thread_entry_is_native(entry_bytes);
    if (!native_entry && !ski_vm_skpr_bytecode_entry_allowed()) {
        freeval(payload);
        error = "ipc.native_code_unavailable: SKPR Bytecode Entry "
                "Transport entry blobs are disabled; build a --level=native "
                "entry descriptor";
        return nullptr;
    }

    if (native_entry) {
        encoded_process_handles handles;
        if (!collect_process_handles((value_t *)message, handles, error)) {
            freeval(payload);
            return nullptr;
        }
        std::string hello_frame;
        std::string invoke_frame;
        if (!ski_vm_native_worker_prepare_frames(
                entry_bytes, payload, 1, hello_frame, invoke_frame, error,
                handles.bindings.empty() ? nullptr : &handles.bindings)) {
            freeval(payload);
            return nullptr;
        }
        freeval(payload);

        value_t *process = spawn_worker_child(options, error);
        if (!process) {
            error = "cannot spawn encoded process";
            return nullptr;
        }
        auto fail_process = [&](const std::string &message) -> value_t * {
            std::vector<value_t *> kill{dupval(process)};
            call_process_spawn_builtin(B_process_kill, kill);
            free_value_list(kill);
            freeval(process);
            error = message;
            return nullptr;
        };
        std::shared_ptr<process_resource> resource;
        if (!get_process(process, resource) || !resource)
            return fail_process("invalid native worker resource");
        value_t *stdin_pipe = process_dict_get(process, "stdin");
        value_t *stdout_pipe = process_dict_get(process, "stdout");
        if (!stdin_pipe)
            return fail_process("encoded process has no stdin pipe");
        if (!stdout_pipe)
            return fail_process("encoded process has no stdout pipe");
        if (!pipe_write_bytes(stdin_pipe, hello_frame, 0))
            return fail_process("cannot write native worker HELLO");
        std::string ack_frame;
        std::string frame_error;
        if (!read_process_frame(stdout_pipe, ack_frame, 0, frame_error))
            return fail_process(frame_error);
        ski::ipc::FrameHeader ack_header;
        std::string_view ack_meta;
        std::string_view ack_body;
        if (!ski::ipc::decode_frame(ack_frame, ack_header, ack_meta,
                                    ack_body, frame_error))
            return fail_process(frame_error);
        if (ack_header.type == ski::ipc::FrameType::Error) {
            ski::ipc::ErrorMessage ack_error;
            if (ski::ipc::decode_error(ack_frame, ack_error, frame_error))
                return fail_process(ack_error.message);
            return fail_process("native worker rejected HELLO");
        }
        if (ack_header.type != ski::ipc::FrameType::HelloAck)
            return fail_process("native worker sent an unexpected handshake "
                                "frame");
        ski::ipc::HelloAckMessage ack;
        if (!ski::ipc::decode_hello_ack(ack_frame, ack, frame_error))
            return fail_process(frame_error);
        if (ack.error_code != 0 || !ack.error_message.empty())
            return fail_process(ack.error_message.empty()
                                    ? "native worker handshake failed"
                                    : ack.error_message);
        const bool handle_pass =
            (ack.capabilities & ski::ipc::kCapHandlePass) != 0 &&
            capability_channel_valid(resource->handle_channel);
        resource->handle_pass_enabled = handle_pass;
        if (!handles.handles.empty() && !handle_pass)
            return fail_process(
                "native worker did not negotiate capability handle passing");
        if (!pipe_write_bytes(stdin_pipe, invoke_frame, 0))
            return fail_process("cannot write native worker INVOKE");
        if (!handles.handles.empty() &&
            !capability_send_handles(resource->handle_channel,
#ifdef _WIN32
                                     resource->handle_target_process,
#else
                                     nullptr,
#endif
                                     1, handles.handles, frame_error))
            return fail_process(frame_error);
        std::vector<value_t *> close_args{dupval(stdin_pipe)};
        value_t *closed = call_io_builtin(B_io_close, close_args);
        free_value_list(close_args);
        freeval(closed);
        resource->native_worker_result = true;
        return process;
    }

    /* SKPR Bytecode Entry Transport compatibility path (bytecode images and
     * source CLI development mode). */
    {
        std::string payload_bytes;
        if (!ski_vm_serialize_message_payload(payload, payload_bytes,
                                              error)) {
            freeval(payload);
            return nullptr;
        }
        std::string type_bytes;
        if (!ski_vm_serialize_message_types(payload, type_bytes, error)) {
            freeval(payload);
            return nullptr;
        }
        freeval(payload);
        std::string request;
        append_u32(request, 0x52504B53u); /* SKPR */
        append_u32(request, 2u);
        append_u32(request, (uint32_t)entry_bytes.size());
        request += entry_bytes;
        append_u32(request, (uint32_t)type_bytes.size());
        request += type_bytes;
        append_u32(request, (uint32_t)payload_bytes.size());
        request += payload_bytes;

        value_t *spawn_options = (value_t *)newdictval();
        value_t *arguments = (value_t *)newlistval();
        ((list_value_t *)arguments)->payload->items.push_back(
            newstrval("--run-entry"));
        process_dict_set(spawn_options, "args", arguments);
        bool has_stderr = false;
        if (options && options->type == T_dict) {
            const char *keys[] = {"env", "cwd", "stderr"};
            for (const char *key : keys) {
                value_t *value = process_dict_get(options, key);
                if (value) {
                    if (std::strcmp(key, "stderr") == 0)
                        has_stderr = true;
                    process_dict_set(spawn_options, key, dupval(value));
                }
            }
        }
        if (!has_stderr) {
            value_t *inherit_mode =
                builtin_enum_value("std.process", "StderrMode", "Inherit");
            if (!inherit_mode) {
                freeval(spawn_options);
                error = "std.process.StderrMode is not registered";
                return nullptr;
            }
            process_dict_set(spawn_options, "stderr", inherit_mode);
        }
        std::string executable = platform_executable_path();
        if (executable.empty()) {
            freeval(spawn_options);
            error = "cannot locate the interpreter executable";
            return nullptr;
        }
        value_t *file = newstrval(executable.c_str());
        std::vector<value_t *> spawn_args{file, spawn_options};
        value_t *process =
            call_process_spawn_builtin(B_process_spawn_command, spawn_args);
        free_value_list(spawn_args);
        if (!process) {
            error = "cannot spawn encoded process";
            return nullptr;
        }
        auto fail_process = [&](const std::string &message) -> value_t * {
            std::vector<value_t *> kill{dupval(process)};
            call_process_spawn_builtin(B_process_kill, kill);
            free_value_list(kill);
            freeval(process);
            error = message;
            return nullptr;
        };
        value_t *stdin_pipe = process_dict_get(process, "stdin");
        if (!stdin_pipe)
            return fail_process("encoded process has no stdin pipe");
        std::vector<value_t *> write_args{dupval(stdin_pipe),
                                          newbytesval(request),
                                          io_timeout_options(0)};
        value_t *written = call_io_builtin(B_io_write_all, write_args);
        free_value_list(write_args);
        if (!written)
            return fail_process("cannot write encoded process request");
        freeval(written);
        std::vector<value_t *> close_args{dupval(stdin_pipe)};
        value_t *closed = call_io_builtin(B_io_close, close_args);
        free_value_list(close_args);
        freeval(closed);
        return process;
    }
}

value_t *read_process_encoded_result(value_t *process, long long timeout_ms) {
    std::shared_ptr<process_resource> resource;
    const bool native_worker =
        get_process(process, resource) && resource &&
        resource->native_worker_result;
    if (resource && resource->persistent_worker)
        return newerrorval("process",
                           "persistent worker requires "
                           "std.process.worker_call");
    value_t *stdout_pipe = process_dict_get(process, "stdout");
    if (!stdout_pipe)
        return newerrorval("process", "process has no stdout pipe");
    if (native_worker) {
        std::string frame;
        std::string frame_error;
        if (!read_process_frame(stdout_pipe, frame, timeout_ms,
                                frame_error)) {
            std::vector<value_t *> wait_args{dupval(process)};
            if (timeout_ms > 0)
                wait_args.push_back(newintval(timeout_ms));
            value_t *status =
                call_process_spawn_builtin(B_process_wait, wait_args);
            free_value_list(wait_args);
            freeval(status);
            return newerrorval("process", frame_error.c_str());
        }
        struct value_t *envelope = nullptr;
        std::string decode_error;
        const bool decoded = ski_vm_native_worker_decode_result_frame(
            frame, envelope, decode_error);
        std::vector<value_t *> wait_args{dupval(process)};
        if (timeout_ms > 0)
            wait_args.push_back(newintval(timeout_ms));
        value_t *status = call_process_spawn_builtin(B_process_wait, wait_args);
        free_value_list(wait_args);
        freeval(status);
        if (!decoded) {
            freeval(envelope);
            return newerrorval("process", decode_error.c_str());
        }
        return envelope;
    }
    std::vector<value_t *> read_args{dupval(stdout_pipe),
                                     io_limit_options(64 * 1024 * 1024)};
    value_t *data = call_io_builtin(B_io_read_all, read_args);
    free_value_list(read_args);
    std::vector<value_t *> wait_args{dupval(process)};
    if (timeout_ms > 0)
        wait_args.push_back(newintval(timeout_ms));
    value_t *status = call_process_spawn_builtin(B_process_wait, wait_args);
    free_value_list(wait_args);
    if (!data || data->type != T_bytes) {
        freeval(data);
        freeval(status);
        return newerrorval("process",
                           "process did not return an encoded result");
    }
    std::string bytes = ((bytes_value_t *)data)->value.read();
    freeval(data);
    freeval(status);
    value_t *envelope = nullptr;
    std::string error;
    if (!ski_vm_deserialize_message_payload(bytes, envelope, error))
        return newerrorval("process", error.c_str());
    return envelope;
}

value_t *spawn_worker_child(value_t *options, std::string &error) {
    value_t *spawn_options = (value_t *)newdictval();
    value_t *arguments = (value_t *)newlistval();
    ((list_value_t *)arguments)->payload->items.push_back(
        newstrval("--ipc-native-worker"));
    process_dict_set(spawn_options, "args", arguments);
    bool has_stderr = false;
    if (options && options->type == T_dict) {
        const char *keys[] = {"env", "cwd", "stderr"};
        for (const char *key : keys) {
            value_t *value = process_dict_get(options, key);
            if (value) {
                if (std::strcmp(key, "stderr") == 0)
                    has_stderr = true;
                process_dict_set(spawn_options, key, dupval(value));
            }
        }
    }
    if (!has_stderr) {
        value_t *inherit_mode =
            builtin_enum_value("std.process", "StderrMode", "Inherit");
        if (!inherit_mode) {
            freeval(spawn_options);
            error = "std.process.StderrMode is not registered";
            return nullptr;
        }
        process_dict_set(spawn_options, "stderr", inherit_mode);
    }
    std::string executable = platform_executable_path();
    if (executable.empty()) {
        freeval(spawn_options);
        error = "cannot locate the interpreter executable";
        return nullptr;
    }
    int sockets[2] = {-1, -1};
#ifndef _WIN32
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0) {
        freeval(spawn_options);
        error = std::string("cannot create capability handle channel: ") +
                std::strerror(errno);
        return nullptr;
    }
    ::fcntl(sockets[0], F_SETFD, FD_CLOEXEC);
#else
    static std::atomic<unsigned long long> pipe_counter{1};
    std::string pipe_name =
        "\\\\.\\pipe\\ski-ipc-" +
        std::to_string((unsigned long long)GetCurrentProcessId()) + "-" +
        std::to_string((unsigned long long)GetTickCount64()) + "-" +
        std::to_string(pipe_counter.fetch_add(1));
    std::wstring wide_pipe_name;
    if (!platform_utf8_to_wide(pipe_name, wide_pipe_name)) {
        freeval(spawn_options);
        error = "cannot encode capability handle pipe name";
        return nullptr;
    }
    DWORD pipe_open_mode = PIPE_ACCESS_DUPLEX;
    DWORD pipe_type = PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT;
#ifdef PIPE_REJECT_REMOTE_CLIENTS
    pipe_type |= PIPE_REJECT_REMOTE_CLIENTS;
#endif
    HANDLE pipe = CreateNamedPipeW(
        wide_pipe_name.c_str(), pipe_open_mode, pipe_type, 1, 64 * 1024,
        64 * 1024, 0, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
        freeval(spawn_options);
        error = "cannot create capability handle channel (windows error " +
                std::to_string((unsigned long long)GetLastError()) + ")";
        return nullptr;
    }
    sockets[0] = -1;
#endif
    struct inherit_guard {
#ifndef _WIN32
        int previous_fd;
        ~inherit_guard() { g_internal_inherit_fd = previous_fd; }
#else
        std::string previous_pipe;
        ~inherit_guard() { g_internal_handle_pipe_name = previous_pipe; }
#endif
    } guard{
#ifndef _WIN32
        g_internal_inherit_fd
#else
        g_internal_handle_pipe_name
#endif
    };
#ifndef _WIN32
    g_internal_inherit_fd = sockets[1];
#else
    g_internal_handle_pipe_name = pipe_name;
#endif
    value_t *file = newstrval(executable.c_str());
    std::vector<value_t *> spawn_args{file, spawn_options};
    value_t *process =
        call_process_spawn_builtin(B_process_spawn_command, spawn_args);
    free_value_list(spawn_args);
#ifndef _WIN32
    g_internal_inherit_fd = guard.previous_fd;
    if (sockets[1] >= 0) {
        ::close(sockets[1]);
        sockets[1] = -1;
    }
    if (!process) {
        if (sockets[0] >= 0)
            ::close(sockets[0]);
        error = "cannot spawn native worker";
        return nullptr;
    }
    {
        std::shared_ptr<process_resource> resource;
        if (get_process(process, resource) && resource) {
            resource->handle_channel = sockets[0];
            sockets[0] = -1;
        }
    }
    if (sockets[0] >= 0)
        ::close(sockets[0]);
#else
    g_internal_handle_pipe_name = guard.previous_pipe;
    if (!process) {
        CloseHandle(pipe);
        error = "cannot spawn native worker";
        return nullptr;
    }
    auto fail_process = [&](const std::string &message) -> value_t * {
        std::vector<value_t *> kill{dupval(process)};
        call_process_spawn_builtin(B_process_kill, kill);
        free_value_list(kill);
        freeval(process);
        error = message;
        return nullptr;
    };
    std::shared_ptr<process_resource> resource;
    if (!get_process(process, resource) || !resource) {
        CloseHandle(pipe);
        return fail_process("invalid native worker resource");
    }
    const BOOL connected = ConnectNamedPipe(pipe, nullptr);
    const DWORD connect_error = connected ? 0 : GetLastError();
    if (!connected && connect_error != ERROR_PIPE_CONNECTED) {
        CloseHandle(pipe);
        return fail_process("cannot connect capability handle channel "
                            "(windows error " +
                            std::to_string((unsigned long long)connect_error) +
                            ")");
    }
    HANDLE child =
        OpenProcess(PROCESS_DUP_HANDLE, FALSE, (DWORD)resource->process.pid);
    if (!child) {
        CloseHandle(pipe);
        return fail_process("cannot open child process for handle passing "
                            "(windows error " +
                            std::to_string((unsigned long long)GetLastError()) +
                            ")");
    }
    resource->handle_channel = (capability_channel_handle)pipe;
    resource->handle_target_process = (void *)child;
    (void)sockets;
#endif
    return process;
}

bool worker_read_hello_ack(value_t *stdout_pipe, uint32_t &capabilities,
                           std::string &error) {
    capabilities = 0;
    std::string ack_frame;
    if (!read_process_frame(stdout_pipe, ack_frame, 0, error))
        return false;
    ski::ipc::FrameHeader ack_header;
    std::string_view ack_meta;
    std::string_view ack_body;
    if (!ski::ipc::decode_frame(ack_frame, ack_header, ack_meta, ack_body,
                                error))
        return false;
    if (ack_header.type == ski::ipc::FrameType::Error) {
        ski::ipc::ErrorMessage message;
        if (ski::ipc::decode_error(ack_frame, message, error)) {
            error = message.message;
            return false;
        }
        error = "native worker rejected HELLO";
        return false;
    }
    if (ack_header.type != ski::ipc::FrameType::HelloAck) {
        error = "native worker sent an unexpected handshake frame";
        return false;
    }
    ski::ipc::HelloAckMessage ack;
    if (!ski::ipc::decode_hello_ack(ack_frame, ack, error))
        return false;
    if (ack.error_code != 0 || !ack.error_message.empty()) {
        error = ack.error_message.empty() ? "native worker handshake failed"
                                          : ack.error_message;
        return false;
    }
    capabilities = ack.capabilities;
    return true;
}

value_t *spawn_worker_process(const value_t *entry, value_t *options,
                              std::string &error) {
    if (!entry || entry->type != T_bytes) {
        error = "expected encoded entry bytes";
        return nullptr;
    }
    const std::string &entry_bytes =
        ((const bytes_value_t *)entry)->value.read();
    if (!thread_entry_is_native(entry_bytes)) {
        error = "native worker requires a native SKNP entry descriptor";
        return nullptr;
    }
    std::string hello_frame;
    std::string ignored_invoke;
    if (!ski_vm_native_worker_prepare_frames(
            entry_bytes, nullptr, 1, hello_frame, ignored_invoke, error))
        return nullptr;
    value_t *process = spawn_worker_child(options, error);
    if (!process)
        return nullptr;
    auto fail_process = [&](const std::string &message) -> value_t * {
        std::vector<value_t *> kill{dupval(process)};
        call_process_spawn_builtin(B_process_kill, kill);
        free_value_list(kill);
        freeval(process);
        error = message;
        return nullptr;
    };
    value_t *stdin_pipe = process_dict_get(process, "stdin");
    value_t *stdout_pipe = process_dict_get(process, "stdout");
    if (!stdin_pipe)
        return fail_process("native worker has no stdin pipe");
    if (!stdout_pipe)
        return fail_process("native worker has no stdout pipe");
    if (!pipe_write_bytes(stdin_pipe, hello_frame, 0))
        return fail_process("cannot write native worker HELLO");
    uint32_t ack_capabilities = 0;
    if (!worker_read_hello_ack(stdout_pipe, ack_capabilities, error)) {
        std::string message = error;
        return fail_process(message);
    }
    std::shared_ptr<process_resource> resource;
    if (!get_process(process, resource) || !resource)
        return fail_process("invalid native worker resource");
    resource->native_worker_result = true;
    resource->persistent_worker = true;
    resource->persistent_worker_closed = false;
    resource->persistent_worker_request_id = 1;
    resource->handle_pass_enabled =
        (ack_capabilities & ski::ipc::kCapHandlePass) != 0 &&
        capability_channel_valid(resource->handle_channel);
    return process;
}

uint32_t next_worker_request_id(process_resource &resource) {
    uint32_t id = resource.persistent_worker_request_id++;
    if (resource.persistent_worker_request_id == 0)
        resource.persistent_worker_request_id = 1;
    if (id == 0)
        id = resource.persistent_worker_request_id++;
    return id;
}

bool worker_ready(process_resource &resource, std::string &error) {
    if (!resource.persistent_worker) {
        error = "process is not a persistent native worker";
        return false;
    }
    if (resource.persistent_worker_closed || resource.exited) {
        error = "native worker is closed";
        return false;
    }
    if (!resource.stdin_pipe || !resource.stdout_pipe) {
        error = "native worker has no protocol pipes";
        return false;
    }
    return true;
}

value_t *worker_submit_process(value_t *worker, const value_t *entry,
                               const value_t *message, uint32_t &request_id,
                               std::string &error) {
    std::shared_ptr<process_resource> resource;
    if (!get_process(worker, resource) || !resource) {
        error = "expected a process handle";
        return nullptr;
    }
    if (!worker_ready(*resource, error))
        return nullptr;
    if (resource->persistent_worker_draining) {
        error = "native worker is draining";
        return nullptr;
    }
    if (!entry || entry->type != T_bytes) {
        error = "expected encoded entry bytes";
        return nullptr;
    }
    value_t *payload = thread_message_payload((value_t *)message);
    if (!payload) {
        error = "expected a Message";
        return nullptr;
    }
    encoded_process_handles handles;
    if (!collect_process_handles((value_t *)message, handles, error)) {
        freeval(payload);
        return nullptr;
    }
    if (!handles.handles.empty()) {
        if (!resource->handle_pass_enabled ||
            !capability_channel_valid(resource->handle_channel)) {
            freeval(payload);
            error = "native worker does not support capability handle passing";
            return nullptr;
        }
    }
    const std::string &entry_bytes =
        ((const bytes_value_t *)entry)->value.read();
    request_id = next_worker_request_id(*resource);
    std::string invoke_frame;
    if (!ski_vm_native_worker_prepare_invoke(
            entry_bytes, payload, request_id, invoke_frame, error,
            handles.bindings.empty() ? nullptr : &handles.bindings)) {
        freeval(payload);
        return nullptr;
    }
    freeval(payload);
    value_t *stdin_pipe = process_dict_get(worker, "stdin");
    if (!stdin_pipe) {
        error = "native worker has no protocol pipes";
        return nullptr;
    }
    if (!pipe_write_bytes(stdin_pipe, invoke_frame, 0)) {
        error = "cannot write native worker INVOKE";
        return nullptr;
    }
    if (!handles.handles.empty() &&
        !capability_send_handles(resource->handle_channel,
#ifdef _WIN32
                                 resource->handle_target_process,
#else
                                 nullptr,
#endif
                                 request_id, handles.handles, error)) {
        return nullptr;
    }
    return newboolval(true);
}

bool worker_take_response_frame(value_t *worker, process_resource &resource,
                                std::uint32_t request_id,
                                long long timeout_ms, std::string &frame,
                                std::string &error) {
    frame.clear();
    auto pending = resource.pending_results.find(request_id);
    if (pending != resource.pending_results.end()) {
        frame = std::move(pending->second);
        resource.pending_results.erase(pending);
        return true;
    }
    if (!worker_ready(resource, error))
        return false;
    value_t *stdout_pipe = process_dict_get(worker, "stdout");
    if (!stdout_pipe) {
        error = "native worker has no protocol pipes";
        return false;
    }
    for (;;) {
        if (!read_process_frame(stdout_pipe, frame, timeout_ms, error))
            return false;
        ski::ipc::FrameHeader header;
        std::string_view meta;
        std::string_view body;
        if (!ski::ipc::decode_frame(frame, header, meta, body, error))
            return false;
        if (header.request_id == request_id)
            return true;
        if (resource.pending_results.size() >= 4096u) {
            error = "native worker has too many pending responses";
            return false;
        }
        resource.pending_results.emplace(header.request_id,
                                         std::move(frame));
    }
}

value_t *worker_decode_response_frame(const std::string &frame,
                                      std::string &error) {
    ski::ipc::FrameHeader header;
    std::string_view meta;
    std::string_view body;
    if (!ski::ipc::decode_frame(frame, header, meta, body, error))
        return nullptr;
    if (header.type == ski::ipc::FrameType::Error) {
        ski::ipc::ErrorMessage message;
        if (!ski::ipc::decode_error(frame, message, error))
            return nullptr;
        if (message.code == ski::ipc::ErrorCode::Canceled ||
            message.code == ski::ipc::ErrorCode::BudgetExceeded) {
            const bool canceled =
                message.code == ski::ipc::ErrorCode::Canceled;
            const std::string default_message =
                canceled ? "request canceled"
                         : "native worker budget exceeded";
            value_t *envelope = (value_t *)newdictval();
            dict_append_item((dict_value_t *)envelope, newstrval("ok"),
                             newboolval(false));
            dict_append_item(
                (dict_value_t *)envelope, newstrval("error"),
                newerrorval(canceled ? "canceled" : "budget_exceeded",
                            message.message.empty()
                                ? default_message.c_str()
                                : message.message.c_str()));
            return envelope;
        }
        error = message.message.empty() ? "native worker reported an error"
                                        : message.message;
        return nullptr;
    }
    if (header.type != ski::ipc::FrameType::Result) {
        error = "unexpected native worker response frame";
        return nullptr;
    }
    value_t *envelope = nullptr;
    if (!ski_vm_native_worker_decode_result_frame(frame, envelope, error)) {
        freeval(envelope);
        return nullptr;
    }
    return envelope;
}

value_t *worker_result_process(value_t *worker, std::uint32_t request_id,
                               long long timeout_ms, std::string &error) {
    std::shared_ptr<process_resource> resource;
    if (!get_process(worker, resource) || !resource) {
        error = "expected a process handle";
        return nullptr;
    }
    std::string frame;
    if (!worker_take_response_frame(worker, *resource, request_id,
                                    timeout_ms, frame, error))
        return nullptr;
    return worker_decode_response_frame(frame, error);
}

value_t *worker_call_process(value_t *worker, const value_t *entry,
                             const value_t *message, long long timeout_ms,
                             std::string &error) {
    uint32_t request_id = 0;
    if (!worker_submit_process(worker, entry, message, request_id, error))
        return nullptr;
    return worker_result_process(worker, request_id, timeout_ms, error);
}

bool worker_cancel_process(value_t *worker, std::uint32_t request_id,
                           std::string &error) {
    std::shared_ptr<process_resource> resource;
    if (!get_process(worker, resource) || !resource) {
        error = "expected a process handle";
        return false;
    }
    if (!worker_ready(*resource, error))
        return false;
    value_t *stdin_pipe = process_dict_get(worker, "stdin");
    if (!stdin_pipe) {
        error = "native worker has no protocol pipes";
        return false;
    }
    ski::ipc::FrameHeader header;
    header.type = ski::ipc::FrameType::Cancel;
    header.request_id = request_id;
    std::string frame;
    if (!ski::ipc::encode_frame(header, std::string_view(),
                                std::string_view(), frame, error))
        return false;
    if (!pipe_write_bytes(stdin_pipe, frame, 0)) {
        error = "cannot write native worker CANCEL frame";
        return false;
    }
    return true;
}

bool worker_drain_process(value_t *worker, long long timeout_ms,
                          std::string &error) {
    std::shared_ptr<process_resource> resource;
    if (!get_process(worker, resource) || !resource) {
        error = "expected a process handle";
        return false;
    }
    if (!worker_ready(*resource, error))
        return false;
    value_t *stdin_pipe = process_dict_get(worker, "stdin");
    if (!stdin_pipe) {
        error = "native worker has no protocol pipes";
        return false;
    }
    ski::ipc::FrameHeader header;
    header.type = ski::ipc::FrameType::Drain;
    header.request_id = next_worker_request_id(*resource);
    std::string frame;
    if (!ski::ipc::encode_frame(header, std::string_view(),
                                std::string_view(), frame, error))
        return false;
    if (!pipe_write_bytes(stdin_pipe, frame, timeout_ms)) {
        error = "cannot write native worker DRAIN frame";
        return false;
    }
    resource->persistent_worker_draining = true;
    return true;
}

bool worker_send_control(value_t *worker, process_resource &resource,
                         ski::ipc::FrameType request_type,
                         ski::ipc::FrameType response_type,
                         long long timeout_ms, std::string &error) {
    if (!worker_ready(resource, error))
        return false;
    value_t *stdin_pipe = process_dict_get(worker, "stdin");
    if (!stdin_pipe) {
        error = "native worker has no protocol pipes";
        return false;
    }
    const uint32_t request_id = next_worker_request_id(resource);
    ski::ipc::FrameHeader header;
    header.type = request_type;
    header.request_id = request_id;
    std::string frame;
    if (!ski::ipc::encode_frame(header, std::string_view(),
                                std::string_view(), frame, error))
        return false;
    if (!pipe_write_bytes(stdin_pipe, frame, timeout_ms)) {
        error = "cannot write native worker control frame";
        return false;
    }
    std::string reply;
    if (!worker_take_response_frame(worker, resource, request_id,
                                    timeout_ms, reply, error))
        return false;
    ski::ipc::FrameHeader reply_header;
    std::string_view meta;
    std::string_view body;
    if (!ski::ipc::decode_frame(reply, reply_header, meta, body, error))
        return false;
    if (reply_header.type == ski::ipc::FrameType::Error) {
        ski::ipc::ErrorMessage message;
        if (ski::ipc::decode_error(reply, message, error))
            error = message.message;
        return false;
    }
    if (reply_header.type != response_type ||
        reply_header.request_id != request_id) {
        error = "native worker control response mismatch";
        return false;
    }
    return true;
}

void wait_worker_exit(value_t *worker, long long timeout_ms) {
    std::vector<value_t *> wait_args{dupval(worker)};
    if (timeout_ms > 0)
        wait_args.push_back(newintval(timeout_ms));
    value_t *status = call_process_spawn_builtin(B_process_wait, wait_args);
    free_value_list(wait_args);
    freeval(status);
}

value_t *worker_shutdown_process(value_t *worker, long long timeout_ms,
                                 std::string &error) {
    std::shared_ptr<process_resource> resource;
    if (!get_process(worker, resource) || !resource) {
        error = "expected a process handle";
        return nullptr;
    }
    if (!resource->persistent_worker) {
        error = "process is not a persistent native worker";
        return nullptr;
    }
    if (resource->persistent_worker_closed || resource->exited) {
        resource->persistent_worker_closed = true;
        return newboolval(true);
    }
    if (!worker_send_control(worker, *resource,
                             ski::ipc::FrameType::Shutdown,
                             ski::ipc::FrameType::ShutdownAck, timeout_ms,
                             error))
        return nullptr;
    value_t *stdin_pipe = process_dict_get(worker, "stdin");
    if (stdin_pipe) {
        std::vector<value_t *> close_args{dupval(stdin_pipe)};
        value_t *closed =
            call_io_builtin(B_io_close, close_args);
        free_value_list(close_args);
        freeval(closed);
    }
    wait_worker_exit(worker, timeout_ms);
    if (capability_channel_valid(resource->handle_channel))
        capability_close_channel(resource->handle_channel);
    resource->handle_channel = kInvalidCapabilityChannel;
#ifdef _WIN32
    if (resource->handle_target_process) {
        CloseHandle((HANDLE)resource->handle_target_process);
        resource->handle_target_process = nullptr;
    }
#endif
    resource->handle_pass_enabled = false;
    resource->persistent_worker_closed = true;
    return newboolval(true);
}
}  // namespace

bool process_pipe_native_handle(struct value_t *value,
                                std::intptr_t &handle) {
#ifdef _WIN32
    handle = 0;
#else
    handle = -1;
#endif
    if (!value || value->type != T_userdata)
        return false;
    const userdata_value_t *userdata =
        (const userdata_value_t *)value;
    if (userdata->meta != &kProcessPipeStreamType || !userdata->data)
        return false;
    pipe_owner *owner = static_cast<pipe_owner *>(userdata->data.get());
    if (!owner || !owner->pipe || !owner->pipe->open)
        return false;
    uv_os_fd_t raw{};
    if (uv_fileno((uv_handle_t *)&owner->pipe->handle, &raw) != 0)
        return false;
#ifdef _WIN32
    if (!raw || raw == INVALID_HANDLE_VALUE)
        return false;
    handle = reinterpret_cast<std::intptr_t>(raw);
#else
    if (raw < 0)
        return false;
    handle = raw;
#endif
    return true;
}

bool process_try_wait(struct value_t *value, long long &status) {
    std::shared_ptr<process_resource> process;
    if (!get_process(value, process) || !process)
        return false;
    if (!process->exited && event_loop_initialized())
        uv_run(event_loop_handle(), UV_RUN_NOWAIT);
    if (!process->exited)
        return false;
    status = process->term_signal != 0
                 ? 128 + (long long)process->term_signal
                 : process->exit_status;
    return true;
}

static bool stderr_mode_from_value(value_t *value, bool &inherit,
                                   const char *name) {
    inherit = false;
    if (!value || value->type != T_enum) {
        yyerror("%s stderr must be std.process.StderrMode", name);
        return false;
    }
    const enum_value_t *instance = (const enum_value_t *)value;
    if (!instance->def || instance->def->package != "std.process" ||
        instance->def->name != "StderrMode" || instance->variant < 0 ||
        (size_t)instance->variant >= instance->def->variants.size()) {
        yyerror("%s stderr must be std.process.StderrMode", name);
        return false;
    }
    const std::string &variant =
        instance->def->variants[(size_t)instance->variant].name;
    if (variant == "Pipe") {
        inherit = false;
        return true;
    }
    if (variant == "Inherit") {
        inherit = true;
        return true;
    }
    yyerror("%s stderr must be std.process.StderrMode", name);
    return false;
}

value_t *call_process_spawn_builtin(
    int functype, const std::vector<value_t *> &args) {
    const char *name = process_name(functype);
    if (functype == B_process_stderr_mode) {
        if (args.size() != 1 || args[0]->type != T_string) {
            yyerror("std.process.stderr_mode expects 1 string argument");
            return NULL;
        }
        const std::string text = ((string_value_t *)args[0])->value;
        const char *variant = text == "pipe"      ? "Pipe"
                              : text == "inherit" ? "Inherit"
                                                  : nullptr;
        if (!variant) {
            yyerror("std.process.stderr_mode must be \"pipe\" or \"inherit\"");
            return NULL;
        }
        enum_def *def = structtype_find_enum_by_name(
            "std.process", "StderrMode", nullptr);
        if (!def) {
            yyerror("std.process.StderrMode is not registered");
            return NULL;
        }
        int index = structtype_variant_index(def, variant);
        if (index < 0) {
            yyerror("std.process.StderrMode is not registered");
            return NULL;
        }
        return newenumval(def, index, nullptr);
    }
    if (functype == B_process_spawn_command) {
        if (args.empty() || args.size() > 2) {
            yyerror("%s expects 1 or 2 arguments, got %d", name,
                    (int)args.size());
            return NULL;
        }
        if (args[0]->type != T_string) {
            yyerror("%s expects a file string, got %s", name,
                    typename_of(args[0]));
            return NULL;
        }
        std::vector<std::string> arguments;
        std::vector<std::string> environment;
        std::vector<std::pair<std::string, std::string>> env_overrides;
        std::string cwd;
        bool inherit_stderr = false;
        if (args.size() == 2) {
            if (args[1]->type != T_dict) {
                yyerror("%s options must be a dict", name);
                return NULL;
            }
            dict_value_t *options = (dict_value_t *)args[1];
            for (const auto &entry : options->payload->items) {
                if (entry.first->type != T_string)
                    continue;
                const std::string key =
                    ((string_value_t *)entry.first)->value;
                if (key == "args") {
                    if (entry.second->type != T_list) {
                        yyerror("%s args must be a list", name);
                        return NULL;
                    }
                    for (value_t *item :
                         ((list_value_t *)entry.second)->payload->items) {
                        if (item->type != T_string) {
                            yyerror("%s args must contain strings", name);
                            return NULL;
                        }
                        arguments.push_back(
                            ((string_value_t *)item)->value);
                    }
                } else if (key == "env") {
                    if (entry.second->type != T_dict) {
                        yyerror("%s env must be a dict", name);
                        return NULL;
                    }
                    for (const auto &env_entry :
                         ((dict_value_t *)entry.second)->payload->items) {
                        if (env_entry.first->type != T_string ||
                            env_entry.second->type != T_string) {
                            yyerror("%s env keys and values must be strings",
                                    name);
                            return NULL;
                        }
                        env_overrides.emplace_back(
                            ((string_value_t *)env_entry.first)->value,
                            ((string_value_t *)env_entry.second)->value);
                    }
                } else if (key == "cwd") {
                    if (entry.second->type != T_string) {
                        yyerror("%s cwd must be a string", name);
                        return NULL;
                    }
                    cwd = ((string_value_t *)entry.second)->value;
                } else if (key == "stderr") {
                    if (!stderr_mode_from_value(entry.second, inherit_stderr,
                                                name))
                        return NULL;
                }
            }
        }
        {
            std::vector<std::pair<std::string, std::string>> merged;
            thread_env_all(merged);
            for (const auto &override : env_overrides) {
                bool replaced = false;
                for (auto &entry : merged) {
                    if (entry.first == override.first) {
                        entry.second = override.second;
                        replaced = true;
                        break;
                    }
                }
                if (!replaced)
                    merged.push_back(override);
            }
            environment.reserve(merged.size() + 1);
            for (const auto &entry : merged)
                environment.push_back(entry.first + "=" + entry.second);
            auto remove_env = [&](const char *prefix) {
                environment.erase(
                    std::remove_if(environment.begin(), environment.end(),
                                   [prefix](const std::string &entry) {
                                       return entry.rfind(prefix, 0) == 0;
                                   }),
                    environment.end());
            };
            auto replace_env = [&](const char *prefix, const std::string &value) {
                bool replaced = false;
                for (std::string &entry : environment) {
                    if (entry.rfind(prefix, 0) == 0) {
                        entry = prefix + value;
                        replaced = true;
                        break;
                    }
                }
                if (!replaced)
                    environment.push_back(prefix + value);
            };
            if (g_internal_inherit_fd >= 0) {
                replace_env("SKI_IPC_HANDLE_FD=", "3");
                remove_env("SKI_IPC_HANDLE_PIPE=");
            } else if (!g_internal_handle_pipe_name.empty()) {
                replace_env("SKI_IPC_HANDLE_PIPE=",
                            g_internal_handle_pipe_name);
                remove_env("SKI_IPC_HANDLE_FD=");
            } else {
                remove_env("SKI_IPC_HANDLE_FD=");
                remove_env("SKI_IPC_HANDLE_PIPE=");
            }
        }
        if (cwd.empty())
            cwd = thread_cwd();
        else
            cwd = thread_resolve_path(cwd);
        const std::string file = ((string_value_t *)args[0])->value;
        /* libuv converts these narrow strings to UTF-16 on Windows, so reject
         * invalid UTF-8 before handing them over. */
        const bool utf8_ok =
            ski::is_valid_utf8(file) && ski::is_valid_utf8(cwd) &&
            std::all_of(arguments.begin(), arguments.end(),
                        [](const std::string &item) {
                            return ski::is_valid_utf8(item);
                        }) &&
            std::all_of(environment.begin(), environment.end(),
                        [](const std::string &item) {
                            return ski::is_valid_utf8(item);
                        });
        if (!utf8_ok) {
            yyerror("%s: file, args, cwd, and env must be valid UTF-8", name);
            return NULL;
        }
        if (!event_loop_init()) {
            yyerror("%s: cannot initialize event loop", name);
            return NULL;
        }

        std::shared_ptr<process_resource> process =
            std::make_shared<process_resource>();
        process->process.data = process.get();
        process->stdin_pipe = new process_pipe;
        process->stdout_pipe = new process_pipe;
        process->stderr_pipe = inherit_stderr ? nullptr : new process_pipe;
        process->stdin_pipe->process = process.get();
        process->stdout_pipe->process = process.get();
        process->stdin_pipe->kind = 0;
        process->stdout_pipe->kind = 1;
        if (process->stderr_pipe) {
            process->stderr_pipe->process = process.get();
            process->stderr_pipe->kind = 2;
        }

        arguments.insert(arguments.begin(), file);
        std::vector<char *> argv;
        argv.reserve(arguments.size() + 1);
        for (std::string &argument : arguments)
            argv.push_back(argument.data());
        argv.push_back(nullptr);
        std::vector<char *> envp;
        for (std::string &entry : environment)
            envp.push_back(entry.data());
        envp.push_back(nullptr);

        uv_pipe_t *pipes[3] = {&process->stdin_pipe->handle,
                               &process->stdout_pipe->handle,
                               process->stderr_pipe
                                   ? &process->stderr_pipe->handle
                                   : nullptr};
        for (int i = 0; i < 3; ++i) {
            if (!pipes[i])
                continue;
            if (uv_pipe_init(event_loop_handle(), pipes[i], 0) != 0) {
                close_process_handles(process.get());
                yyerror("%s: cannot create pipe", name);
                return NULL;
            }
        }
        process->stdin_pipe->handle.data = process->stdin_pipe;
        process->stdout_pipe->handle.data = process->stdout_pipe;
        if (process->stderr_pipe)
            process->stderr_pipe->handle.data = process->stderr_pipe;

        uv_stdio_container_t stdio[4];
        std::memset(stdio, 0, sizeof(stdio));
        stdio[0].flags = (uv_stdio_flags)(UV_CREATE_PIPE | UV_READABLE_PIPE);
        stdio[0].data.stream = (uv_stream_t *)&process->stdin_pipe->handle;
        stdio[1].flags = (uv_stdio_flags)(UV_CREATE_PIPE | UV_WRITABLE_PIPE);
        stdio[1].data.stream = (uv_stream_t *)&process->stdout_pipe->handle;
        if (inherit_stderr) {
            stdio[2].flags = UV_INHERIT_FD;
            stdio[2].data.fd = 2;
        } else {
            stdio[2].flags =
                (uv_stdio_flags)(UV_CREATE_PIPE | UV_WRITABLE_PIPE);
            stdio[2].data.stream =
                (uv_stream_t *)&process->stderr_pipe->handle;
        }

        uv_process_options_t options = {};
        options.exit_cb = on_process_exit;
        options.file = file.c_str();
        options.args = argv.data();
        options.env = environment.empty() ? nullptr : envp.data();
        options.cwd = cwd.empty() ? nullptr : cwd.c_str();
        options.stdio_count = 3;
        if (g_internal_inherit_fd >= 0) {
            stdio[3].flags = UV_INHERIT_FD;
            stdio[3].data.fd = g_internal_inherit_fd;
            options.stdio_count = 4;
        }
        options.stdio = stdio;

        const int rc = uv_spawn(event_loop_handle(), &process->process,
                                &options);
        if (rc != 0) {
            close_process_handles(process.get());
            yyerror("%s: %s", name, uv_strerror(rc));
            return NULL;
        }
        process->process_initialized = true;
        process_registry().push_back(process);

        dict_value_t *result = newdictval();
        result->payload->items.push_back(std::make_pair(
            newstrval("pid"),
            newintval((long long)process->process.pid)));
        result->payload->items.push_back(std::make_pair(
            newstrval("stdin"),
            new_pipe_value(process, process->stdin_pipe)));
        result->payload->items.push_back(std::make_pair(
            newstrval("stdout"),
            new_pipe_value(process, process->stdout_pipe)));
        result->payload->items.push_back(std::make_pair(
            newstrval("stderr"),
            process->stderr_pipe
                ? new_pipe_value(process, process->stderr_pipe)
                : newnull()));
        result->payload->items.push_back(std::make_pair(
            newstrval("handle"), new_process_value(process)));
        return (value_t *)result;
    }

    if (functype == B_process_spawn_entry ||
        functype == B_process_run_entry) {
        if (args.size() < 2 || args.size() > 3 ||
            args[0]->type != T_bytes || args[1]->type != T_userdata) {
            yyerror("%s expects encoded bytes, Message, and optional options",
                    name);
            return NULL;
        }
        value_t *options = args.size() == 3 ? args[2] : nullptr;
        if (options && options->type != T_dict) {
            yyerror("%s options must be a dict", name);
            return NULL;
        }
        std::string error;
        value_t *process = spawn_entry_process(args[0], args[1], options,
                                                 error);
        if (!process) {
            yyerror("%s: %s", name, error.c_str());
            return NULL;
        }
        if (functype == B_process_spawn_entry)
            return process;
        value_t *envelope = read_process_encoded_result(
            process, process_option_timeout(options));
        freeval(process);
        return envelope;
    }

    if (functype == B_process_spawn_worker) {
        if (args.size() < 1 || args.size() > 2 ||
            args[0]->type != T_bytes) {
            yyerror("%s expects encoded bytes and optional options", name);
            return NULL;
        }
        value_t *options = args.size() == 2 ? args[1] : nullptr;
        if (options && options->type != T_dict) {
            yyerror("%s options must be a dict", name);
            return NULL;
        }
        std::string error;
        value_t *worker = spawn_worker_process(args[0], options, error);
        if (!worker) {
            yyerror("%s: %s", name, error.c_str());
            return NULL;
        }
        return worker;
    }

    if (functype == B_process_worker_call) {
        if (args.size() < 3 || args.size() > 4 ||
            args[1]->type != T_bytes || args[2]->type != T_userdata) {
            yyerror("%s expects worker, entry bytes, Message, and optional "
                    "timeout", name);
            return NULL;
        }
        long long timeout_ms = 0;
        if (args.size() == 4) {
            if (args[3]->type != T_int ||
                ((int_value_t *)args[3])->value < 0) {
                yyerror("%s timeout must be a non-negative integer", name);
                return NULL;
            }
            timeout_ms = ((int_value_t *)args[3])->value;
        }
        std::string error;
        value_t *envelope = worker_call_process(
            args[0], args[1], args[2], timeout_ms, error);
        if (!envelope) {
            yyerror("%s: %s", name, error.c_str());
            return NULL;
        }
        return envelope;
    }

    if (functype == B_process_worker_ping) {
        if (args.size() < 1 || args.size() > 2) {
            yyerror("%s expects worker and optional timeout", name);
            return NULL;
        }
        long long timeout_ms = 0;
        if (args.size() == 2) {
            if (args[1]->type != T_int ||
                ((int_value_t *)args[1])->value < 0) {
                yyerror("%s timeout must be a non-negative integer", name);
                return NULL;
            }
            timeout_ms = ((int_value_t *)args[1])->value;
        }
        std::shared_ptr<process_resource> resource;
        if (!get_process(args[0], resource) || !resource) {
            yyerror("%s expects a process handle", name);
            return NULL;
        }
        std::string error;
        if (!worker_send_control(args[0], *resource,
                                 ski::ipc::FrameType::Ping,
                                 ski::ipc::FrameType::Pong, timeout_ms,
                                 error)) {
            yyerror("%s: %s", name, error.c_str());
            return NULL;
        }
        return newboolval(true);
    }

    if (functype == B_process_worker_shutdown) {
        if (args.size() < 1 || args.size() > 2) {
            yyerror("%s expects worker and optional timeout", name);
            return NULL;
        }
        long long timeout_ms = 0;
        if (args.size() == 2) {
            if (args[1]->type != T_int ||
                ((int_value_t *)args[1])->value < 0) {
                yyerror("%s timeout must be a non-negative integer", name);
                return NULL;
            }
            timeout_ms = ((int_value_t *)args[1])->value;
        }
        std::string error;
        value_t *result =
            worker_shutdown_process(args[0], timeout_ms, error);
        if (!result) {
            yyerror("%s: %s", name, error.c_str());
            return NULL;
        }
        return result;
    }

    if (functype == B_process_worker_submit) {
        if (args.size() != 3 || args[1]->type != T_bytes ||
            args[2]->type != T_userdata) {
            yyerror("%s expects worker, entry bytes, and Message", name);
            return NULL;
        }
        std::string error;
        std::uint32_t request_id = 0;
        value_t *submitted = worker_submit_process(
            args[0], args[1], args[2], request_id, error);
        if (!submitted) {
            yyerror("%s: %s", name, error.c_str());
            return NULL;
        }
        freeval(submitted);
        return newintval((long long)request_id);
    }

    if (functype == B_process_worker_result) {
        if (args.size() < 2 || args.size() > 3 ||
            args[1]->type != T_int ||
            ((int_value_t *)args[1])->value <= 0) {
            yyerror("%s expects worker, request id, and optional timeout",
                    name);
            return NULL;
        }
        long long timeout_ms = 0;
        if (args.size() == 3) {
            if (args[2]->type != T_int ||
                ((int_value_t *)args[2])->value < 0) {
                yyerror("%s timeout must be a non-negative integer", name);
                return NULL;
            }
            timeout_ms = ((int_value_t *)args[2])->value;
        }
        std::string error;
        value_t *envelope = worker_result_process(
            args[0], static_cast<std::uint32_t>(
                         ((int_value_t *)args[1])->value),
            timeout_ms, error);
        if (!envelope) {
            yyerror("%s: %s", name, error.c_str());
            return NULL;
        }
        return envelope;
    }

    if (functype == B_process_worker_cancel) {
        if (args.size() != 2 || args[1]->type != T_int ||
            ((int_value_t *)args[1])->value <= 0) {
            yyerror("%s expects worker and a positive request id", name);
            return NULL;
        }
        std::string error;
        if (!worker_cancel_process(
                args[0], static_cast<std::uint32_t>(
                             ((int_value_t *)args[1])->value),
                error)) {
            yyerror("%s: %s", name, error.c_str());
            return NULL;
        }
        return newboolval(true);
    }

    if (functype == B_process_worker_drain) {
        if (args.size() < 1 || args.size() > 2) {
            yyerror("%s expects worker and optional timeout", name);
            return NULL;
        }
        long long timeout_ms = 0;
        if (args.size() == 2) {
            if (args[1]->type != T_int ||
                ((int_value_t *)args[1])->value < 0) {
                yyerror("%s timeout must be a non-negative integer", name);
                return NULL;
            }
            timeout_ms = ((int_value_t *)args[1])->value;
        }
        std::string error;
        if (!worker_drain_process(args[0], timeout_ms, error)) {
            yyerror("%s: %s", name, error.c_str());
            return NULL;
        }
        return newboolval(true);
    }

    if (functype == B_process_run_function ||
        functype == B_process_spawn_function) {
        if (args.size() < 2 || args.size() > 3 ||
            args[1]->type != T_userdata) {
            yyerror("%s expects a function, Message, and optional options",
                    name);
            return NULL;
        }
        std::string bytes;
        std::string error;
        if (!thread_entry_encode(args[0], bytes, error)) {
            yyerror("%s: %s", name, error.c_str());
            return NULL;
        }
        value_t *blob = newbytesval(std::move(bytes));
        std::vector<value_t *> entry_args{blob, dupval(args[1])};
        if (args.size() == 3) {
            if (args[2]->type != T_dict) {
                yyerror("%s options must be a dict", name);
                free_value_list(entry_args);
                return NULL;
            }
            entry_args.push_back(dupval(args[2]));
        }
        value_t *result = call_process_spawn_builtin(
            functype == B_process_run_function ? B_process_run_entry
                                               : B_process_spawn_entry,
            entry_args);
        free_value_list(entry_args);
        return result;
    }

    if (functype == B_process_result) {
        if (args.empty() || args.size() > 2) {
            yyerror("%s expects a process and optional timeout", name);
            return NULL;
        }
        long long timeout_ms = 0;
        if (args.size() == 2) {
            if (args[1]->type != T_int ||
                ((int_value_t *)args[1])->value < 0) {
                yyerror("%s timeout must be a non-negative integer", name);
                return NULL;
            }
            timeout_ms = ((int_value_t *)args[1])->value;
        }
        return read_process_encoded_result(args[0], timeout_ms);
    }

    if (functype == B_process_wait) {
        if (args.empty() || args.size() > 3) {
            yyerror("%s expects 1 to 3 arguments, got %d", name,
                    (int)args.size());
            return NULL;
        }
        std::shared_ptr<process_resource> process;
        if (!get_process(args[0], process) || !process) {
            yyerror("%s expects a process handle", name);
            return NULL;
        }
        long long timeout_ms = 0;
        if (args.size() >= 2) {
            if (args[1]->type != T_int ||
                ((int_value_t *)args[1])->value < 0) {
                yyerror("%s timeout must be a non-negative integer", name);
                return NULL;
            }
            timeout_ms = ((int_value_t *)args[1])->value;
        }
        bool terminate_on_timeout = false;
        if (args.size() == 3) {
            if (args[2]->type != T_dict) {
                yyerror("%s options must be a dict", name);
                return NULL;
            }
            if (!process_option_terminate_on_timeout(
                    args[2], terminate_on_timeout)) {
                yyerror("%s terminate_on_timeout must be a bool", name);
                return NULL;
            }
        }
        /* Use a local completion flag so a timeout can return promptly even
         * when the caller declines to terminate the child.  The exit callback
         * also signals this flag so ordinary waits still complete. */
        bool wait_done = process->exited;
        process->active_wait_done = &wait_done;
        event_timeout timeout = make_event_timeout(timeout_ms);
        const event_wait_result result = event_wait(
            wait_done,
            [&wait_done, process, terminate_on_timeout] {
                if (terminate_on_timeout && process->process_initialized &&
                    !process->exited)
                    uv_process_kill(&process->process, SIGTERM);
                wait_done = true;
            },
            timeout);
        process->active_wait_done = nullptr;
        if (result == EVENT_WAIT_TIMEOUT) {
            yyerror("%s timed out", name);
            return NULL;
        }
        if (result != EVENT_WAIT_OK)
            return NULL;
        if (process->term_signal != 0)
            return newintval(128 + process->term_signal);
        return newintval(process->exit_status);
    }

    if (functype == B_process_kill) {
        if (args.empty() || args.size() > 2) {
            yyerror("%s expects 1 or 2 arguments, got %d", name,
                    (int)args.size());
            return NULL;
        }
        std::shared_ptr<process_resource> process;
        if (!get_process(args[0], process) || !process) {
            yyerror("%s expects a process handle", name);
            return NULL;
        }
        int signal = SIGTERM;
        if (args.size() == 2) {
            if (args[1]->type != T_int) {
                yyerror("%s signal must be an integer", name);
                return NULL;
            }
            signal = (int)((int_value_t *)args[1])->value;
        }
        if (!process->process_initialized || process->exited) {
            return newnull();
        }
        uv_process_kill(&process->process, signal);
        return newnull();
    }

    if (functype == B_process_close) {
        if (args.size() != 1) {
            yyerror("%s expects 1 argument, got %d", name,
                    (int)args.size());
            return NULL;
        }
        std::shared_ptr<process_resource> process;
        if (!get_process(args[0], process) || !process) {
            yyerror("%s expects a process handle", name);
            return NULL;
        }
        close_process_handles(process.get());
        return newnull();
    }

    if (functype == B_process_pid) {
        if (args.size() != 1) {
            yyerror("%s expects 1 argument, got %d", name,
                    (int)args.size());
            return NULL;
        }
        std::shared_ptr<process_resource> process;
        if (!get_process(args[0], process) || !process ||
            !process->process_initialized) {
            yyerror("%s expects a process handle", name);
            return NULL;
        }
        return newintval((long long)process->process.pid);
    }

    if (functype == B_process_rss) {
        if (args.size() != 1) {
            yyerror("%s expects 1 argument, got %d", name,
                    (int)args.size());
            return NULL;
        }
        long long pid = 0;
        bool exited = false;
        if (!resolve_process_target(args[0], name, pid, exited))
            return NULL;
        if (exited)
            return newintval(0);
        unsigned long long rss = 0;
        if (!process_memory_rss(pid, rss)) {
            yyerror("%s: cannot read memory for process %lld", name, pid);
            return NULL;
        }
        return newintval((long long)rss);
    }

    if (functype == B_process_children) {
        if (args.size() != 1) {
            yyerror("%s expects 1 argument, got %d", name,
                    (int)args.size());
            return NULL;
        }
        long long pid = 0;
        bool exited = false;
        if (!resolve_process_target(args[0], name, pid, exited))
            return NULL;
        std::vector<long long> children;
        if (!exited && !process_child_pids(pid, children)) {
            yyerror("%s: cannot enumerate children of process %lld", name,
                    pid);
            return NULL;
        }
        struct list_value_t *list = newlistval();
        for (long long child : children)
            list->payload->items.push_back(newintval(child));
        return (value_t *)list;
    }

    if (functype == B_process_tree_rss) {
        if (args.size() != 1) {
            yyerror("%s expects 1 argument, got %d", name,
                    (int)args.size());
            return NULL;
        }
        long long pid = 0;
        bool exited = false;
        if (!resolve_process_target(args[0], name, pid, exited))
            return NULL;
        if (exited)
            return newintval(0);
        unsigned long long total = 0;
        std::vector<long long> pending{pid};
        std::unordered_set<long long> visited;
        while (!pending.empty()) {
            const long long current = pending.back();
            pending.pop_back();
            if (!visited.insert(current).second)
                continue;
            if (visited.size() > 4096)
                break;
            unsigned long long rss = 0;
            if (process_memory_rss(current, rss))
                total += rss;
            std::vector<long long> children;
            if (process_child_pids(current, children)) {
                for (long long child : children)
                    if (!visited.contains(child))
                        pending.push_back(child);
            }
        }
        return newintval((long long)total);
    }

    yyerror("unknown process function");
    return NULL;
}

void process_spawn_shutdown() {
    auto &registry = process_registry();
    if (registry.empty())
        return;

    auto any_alive = [&registry]() {
        for (const auto &process : registry) {
            if (!process->process_initialized || process->exited)
                continue;
            if (uv_is_closing((uv_handle_t *)&process->process))
                continue;
            return true;
        }
        return false;
    };
    auto pump = []() {
        if (event_loop_initialized())
            uv_run(event_loop_handle(), UV_RUN_NOWAIT);
    };
    auto wait_until = [&any_alive, &pump](
                          std::chrono::steady_clock::time_point deadline) {
        while (any_alive()) {
            pump();
            if (deadline != std::chrono::steady_clock::time_point::max() &&
                std::chrono::steady_clock::now() >= deadline)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };

    for (const auto &process : registry) {
        if (process->process_initialized && !process->exited &&
            !uv_is_closing((uv_handle_t *)&process->process))
            uv_process_kill(&process->process, SIGTERM);
    }

    /*
     * Ski children treat SIGTERM as a drain request, so they may outlive a
     * plain SIGTERM.  Wait for the drain deadline when one is configured and
     * use a short grace period otherwise, then force-kill whatever remains.
     */
    constexpr long long kExitGraceMs = 500;
    long long grace_ms = kExitGraceMs;
    bool unbounded = false;
    if (drain_requested()) {
        const long long remaining = drain_remaining_ms();
        if (remaining < 0)
            unbounded = true;
        else
            grace_ms = remaining;
    }
    const auto deadline =
        unbounded ? std::chrono::steady_clock::time_point::max()
                  : std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(grace_ms);
    wait_until(deadline);

    if (any_alive()) {
        /* Never leave child processes behind when the interpreter exits. */
        for (const auto &process : registry) {
            if (process->process_initialized && !process->exited &&
                !uv_is_closing((uv_handle_t *)&process->process))
                uv_process_kill(&process->process, kForceKillSignal);
        }
        wait_until(std::chrono::steady_clock::now() +
                   std::chrono::milliseconds(1000));
    }

    for (const auto &process : registry)
        close_process_handles(process.get());
    // Keep resources alive until the event loop is shut down; uv_close()
    // callbacks may still reference the handles.
}

void process_spawn_finish() {
    process_registry().clear();
}

#ifndef SKI_PROCESS_IO_H
#define SKI_PROCESS_IO_H

#include <cstddef>
#include <string>
#include <vector>

struct value_t;

/* Builtin constructor entry points for std.process.spawn_pipe / std.process.io. */
struct value_t *call_process_io_builtin(
    int functype, const std::vector<struct value_t *> &args);

/*
 * Byte-level I/O adapter over an existing child process's stdin/stdout.
 *
 * The process and its underlying stdio pipes stay owned by std.process
 * (process_resource).  This adapter only borrows the already-bound stream
 * handles, buffers bytes read past a line, and exposes
 * write/flush/read_line/read_exact/close.  It deliberately does not spawn,
 * wait for, kill, or expose the process; lifecycle control belongs to the
 * process handle returned by spawn_pipe / spawn_command.
 */
struct process_io {
    value_t *stdin_stream = nullptr;
    value_t *stdout_stream = nullptr;
    std::string pending;
    bool read_eof = false;

    process_io() = default;
    ~process_io() = default;

    process_io(const process_io &) = delete;
    process_io &operator=(const process_io &) = delete;
    process_io(process_io &&other) noexcept;
    process_io &operator=(process_io &&other) noexcept;

    /* Attach to an existing std.process.spawn_command result. */
    bool attach(value_t *process, std::string &error);
    bool usable() const;
    bool write(const std::string &data);
    bool flush();
    /* Append one chunk (up to max_bytes) of stdout to pending.  Returns
     * false with empty error on EOF, or false with error on failure. */
    bool fill_pending(long long timeout_ms, std::string &error,
                      const char *timeout_message,
                      std::size_t max_bytes = 65536);
    value_t *read_line(long long timeout_ms, std::string &error,
                       std::size_t limit = 0);
    value_t *read_exact(std::size_t size, long long timeout_ms,
                        std::string &error);
    /* Close the stdin side and drop borrows.  Process lifetime stays with
     * std.process. */
    void close_streams();
};

#endif

#ifndef SKI_RUNTIME_STATE_H
#define SKI_RUNTIME_STATE_H

#include <atomic>
#include <csignal>
#include <memory>
#include <string>
#include <utility>
#include <vector>

/*
 * Process-level runtime flags shared by the platform layer, the interpreter
 * and the REPL.  Kept in a small standalone translation unit so the platform
 * library does not depend on the CLI/REPL layer.
 */

extern volatile std::sig_atomic_t g_interrupted;
extern volatile std::sig_atomic_t g_stdin_eof;

/*
 * Graceful shutdown request (SIGTERM).  The signal handler only sets
 * `g_drain_requested`; evaluation continues so that in-flight work can
 * finish.  Use the helpers below to poll for a drain and its deadline.
 */
extern volatile std::sig_atomic_t g_drain_requested;

void drain_request();
bool drain_requested();

/*
 * Drain deadline in milliseconds, read from SKI_DRAIN_TIMEOUT_MS once.
 * Defaults to 20000.  `0` means no deadline.
 */
long long drain_timeout_ms();
/*
 * Remaining drain time in milliseconds.  Returns -1 when no drain has been
 * requested or when no deadline is configured, and 0 once the deadline has
 * passed.  The first call starts the clock.
 */
long long drain_remaining_ms();
bool drain_expired();

/*
 * Resolve the effective drain timeout for an operation.  An explicit positive
 * timeout is returned unchanged.  With an active drain and no explicit
 * timeout, the remaining deadline is used; -1 means no deadline and 0 means
 * the deadline has already expired (callers should run their force path).
 */
long long drain_effective_timeout(long long timeout_ms);

/*
 * Marks runtime shutdown as finished.  The Windows console handler waits for
 * this before returning so the process survives long enough to drain.
 */
void drain_finish();
bool drain_finished();

/*
 * Per-thread execution budget (wall clock).  A positive budget installs a
 * deadline checked at VM/JIT/AST safepoints; zero clears it.  The budget is
 * thread-local and is not inherited by spawned threads.  SKI_EXEC_BUDGET_MS
 * provides the initial value when nothing was set explicitly.
 *
 * The deadline/initialized flags are exposed so hot JIT helpers can skip the
 * cross-TU budget check while no budget is active.
 */
extern constinit SKI_THREAD_LOCAL long long g_exec_deadline_ms;
extern constinit SKI_THREAD_LOCAL bool g_exec_budget_initialized;
void exec_budget_set_ms(long long ms);
void exec_budget_clear();
bool exec_budget_active();
bool exec_budget_expired();
/* True exactly once per budget after it expires, for one-time reporting. */
bool exec_budget_take_report();

/*
 * Per-thread cooperative request cancellation.  A long-lived worker installs
 * a token before executing one request; another thread can request
 * cancellation through the shared token.  The flag is intentionally
 * thread-local rather than reusing process-wide g_interrupted so concurrent
 * worker requests can be canceled independently.
 */
struct exec_cancel_token {
    std::atomic<bool> canceled{false};
};
void exec_cancel_install(exec_cancel_token *token);
void exec_cancel_clear();
void exec_cancel_request(exec_cancel_token *token);
bool exec_cancel_requested();
void *exec_cancel_token_slot_address();

extern constinit SKI_THREAD_LOCAL bool g_interactive;
extern constinit SKI_THREAD_LOCAL bool g_show_prompt;
extern constinit SKI_THREAD_LOCAL int g_package_loading;
extern constinit SKI_THREAD_LOCAL bool g_keep_going;
extern constinit SKI_THREAD_LOCAL bool g_script_stop;
extern constinit SKI_THREAD_LOCAL bool g_statement_invalid;

/*
 * Per-thread environment and working directory overlays.  Reads fall back to
 * the process environment/cwd; writes only affect the calling thread.
 */
bool thread_env_valid_name(const std::string &name);
bool thread_env_get(const std::string &name, std::string &value);
void thread_env_set(const std::string &name, const std::string &value);
void thread_env_unset(const std::string &name);
void thread_env_all(
    std::vector<std::pair<std::string, std::string>> &entries);
void thread_env_overrides(
    std::vector<std::pair<std::string, std::string>> &entries);
void thread_env_unsets(std::vector<std::string> &names);

std::string thread_cwd();
const std::string &thread_cwd_override();
bool thread_chdir(const std::string &path, std::string &error);
std::string thread_resolve_path(const std::string &path);

struct thread_env_snapshot;
std::shared_ptr<const thread_env_snapshot> thread_env_capture();
void thread_env_install(
    const std::shared_ptr<const thread_env_snapshot> &snapshot);

/*
 * Script invocation metadata captured by the CLI.  Arguments after the script
 * path belong to the script; interpreter flags before it are not included.
 */
void sys_invocation_set(std::vector<std::string> args, std::string script,
                        std::string executable);
const std::vector<std::string> &sys_args();
const std::string &sys_script();
const std::string &sys_executable();

/*
 * Script-requested exit: g_interrupted stops evaluation, and the CLI reports
 * the recorded code instead of the generic interrupted status.
 */
void sys_exit_request(int code);
bool sys_exit_requested();
int sys_exit_code();

#endif

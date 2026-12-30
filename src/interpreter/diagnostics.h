#ifndef SKI_DIAGNOSTICS_H
#define SKI_DIAGNOSTICS_H

#include <array>
#include <cstddef>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

#include "diag_collect.h"
#include "error_info.h"

struct error_value_t;
struct function_code;

#if (defined(__GNUC__) || defined(__clang__)) && defined(__ELF__)
#define SKI_DIAG_TLS_DECL __attribute__((tls_model("global-dynamic")))
#else
#define SKI_DIAG_TLS_DECL
#endif

/* Location of the most recently scanned token. */
extern constinit SKI_THREAD_LOCAL int g_token_line SKI_DIAG_TLS_DECL;
extern constinit SKI_THREAD_LOCAL int g_token_column SKI_DIAG_TLS_DECL;

/* Current runtime error location, set while evaluating an AST node. */
extern constinit SKI_THREAD_LOCAL int g_error_line SKI_DIAG_TLS_DECL;
extern constinit SKI_THREAD_LOCAL int g_error_column SKI_DIAG_TLS_DECL;

/* Location of the most recent break/continue value. */
extern constinit SKI_THREAD_LOCAL int g_flow_line SKI_DIAG_TLS_DECL;
extern constinit SKI_THREAD_LOCAL int g_flow_column SKI_DIAG_TLS_DECL;

void diag_set_flow_location(int line, int column);

/* Called by the scanner before each rule action. */
void diag_scan_token(const char *text, int length);

/* Undo column advancement for text that the scanner returns to the input
 * with yyless(). */
void diag_scan_rewind(const char *text, int length);

/* Remember a physical source line for snippets. */
void diag_record_line(int line, std::string_view text);

/* Return source text between two 1-based line/column positions.  The end
 * position is exclusive.  Returns an empty string when the range is not
 * recorded. */
std::string diag_source_text(int start_line, int start_column,
                             int end_line, int end_column);

/* Runtime location handling. */
void diag_set_location(int line, int column);
int diag_current_line();
int diag_current_column();
void diag_start_input_line();

/* Report an error and print the source snippet and call stack. */
void diag_report(int line, int column, const char *category,
                 const char *message);
/* Like diag_report(), but carries secondary locations (for example a macro
 * definition point) through structured diagnostics and printed output. */
void diag_report_with_related(
    int line, int column, const char *category, const char *message,
    const std::vector<diagnostic_related> &related);

/* Report an error value using the location and call stack captured when it
 * was raised.  Falls back to the live location when the error carries none. */
void diag_report_error(const struct error_value_t &error, const char *category,
                       const char *message);

/* Suppress diagnostic output/counting during speculative compiler probes.
 * Nestable; always paired by push/pop on the same thread. */
void diag_suppress_push();
void diag_suppress_pop();
bool diag_suppressed();

/* Print a warning without counting it as an error or stopping the script. */
void diag_warning(const char *message);
/* Location-aware warning used by the static type checker. */
void diag_report_warning(int line, int column, const char *category,
                         const char *message);
void diag_report_warning_with_related(
    int line, int column, const char *category, const char *message,
    const std::vector<diagnostic_related> &related);
void diag_set_source_name(const std::string &name);
const std::string &diag_current_source_name();
void diag_set_package_name(const std::string &name);
const std::string &diag_current_package_name();
void diag_set_module_name(const std::string &name);
const std::string &diag_current_module_name();
bool diag_lexical_error_on_line(int line);
void diag_mark_script_failure();

/* Lexical error with printf-style formatting. */
void diag_report_lexical(int line, int column, const char *fmt, ...);

/* Runtime call stack.  `source` identifies the file containing the call and
 * must be interned with diag_intern_source(). */
const std::string *diag_intern_source(const std::string &source);
/* Cached interned pointer for the current source name; invalidated whenever
 * the current source changes. */
const std::string *diag_current_interned_source();


/* Innermost call's source location (the caller's site). */
bool diag_current_call_site(int &line, int &column);

/* Copy the live call stack into `frames`, innermost frame first. */
void diag_snapshot_trace(std::vector<error_frame> &frames,
                         std::size_t limit = 64);

/* Total number of reported errors. */
int diag_error_count();

/* Reset the accumulated error counter before starting an independent analysis
 * (for example a new LSP document version in the same process). */
void diag_reset_errors();

/* Save/restore diagnostics state while parsing an imported source file. */
struct diag_source_checkpoint {
    int current_line;
    int current_column;
    int token_line;
    int token_column;
    int error_line;
    int error_column;
    int flow_line;
    int flow_column;
    int lexical_line;
    std::string source_name;
    std::string package_name;
    std::string module_name;
    std::vector<std::string> lines;
};

void diag_save_source(diag_source_checkpoint &checkpoint);
void diag_restore_source(const diag_source_checkpoint &checkpoint);
void diag_start_source();

struct diag_call_frame {
    const char *name;
    const std::string *source;
    int line;
    int column;
};

/* Fixed inline storage for the common call depth, with a rare overflow
 * vector so deep or artificial stacks still behave like a vector. */
#if defined(_MSC_VER)
#define SKI_DIAG_INLINE __forceinline
#elif defined(__GNUC__) || defined(__clang__)
#define SKI_DIAG_INLINE inline __attribute__((always_inline))
#else
#define SKI_DIAG_INLINE inline
#endif

struct diag_call_stack {
    static constexpr std::size_t kInlineCapacity = 128;
    std::array<diag_call_frame, kInlineCapacity> inline_frames;
    std::vector<diag_call_frame> overflow;
    std::size_t count = 0;

    void overflow_push_back(const diag_call_frame &frame);
    std::size_t size() const { return count; }
    bool empty() const { return count == 0; }
    diag_call_frame &operator[](std::size_t index) {
        return index < kInlineCapacity
                   ? inline_frames[index]
                   : overflow[index - kInlineCapacity];
    }
    const diag_call_frame &operator[](std::size_t index) const {
        return index < kInlineCapacity
                   ? inline_frames[index]
                   : overflow[index - kInlineCapacity];
    }
    diag_call_frame &back() { return (*this)[count - 1]; }
    const diag_call_frame &back() const { return (*this)[count - 1]; }
    SKI_DIAG_INLINE void push_back(const diag_call_frame &frame) {
        if (count < kInlineCapacity) {
            inline_frames[count++] = frame;
            return;
        }
        overflow_push_back(frame);
        ++count;
    }
    /* Caller has already verified count < 64 (< kInlineCapacity). */
    SKI_DIAG_INLINE void push_back_inline(const diag_call_frame &frame) {
        inline_frames[count++] = frame;
    }
    SKI_DIAG_INLINE void pop_back() {
        if (count == 0)
            return;
        --count;
        if (count >= kInlineCapacity)
            overflow.pop_back();
    }
    /* Caller owns a frame pushed by a <=64-depth inline fast path. */
    SKI_DIAG_INLINE void pop_back_inline() { --count; }
    void clear() {
        count = 0;
        overflow.clear();
    }
    void reserve(std::size_t capacity) {
        if (capacity > kInlineCapacity)
            overflow.reserve(capacity - kInlineCapacity);
    }
};

/* Hot per-thread diagnostics state.  JIT call frameworks cache a pointer to
 * this state in thread_state so frame entry/exit avoid repeated TLS lookups
 * and cross-TU calls. */
struct diag_runtime_state {
    std::string source_name;
    std::string package_name;
    std::deque<std::string> interned_sources;
    const std::string *interned_current_source = nullptr;
    bool interned_current_source_valid = false;
    diag_call_stack call_stack;
    const std::string *cached_jit_package_ptr = nullptr;
    const std::string *cached_jit_source_ptr = nullptr;
};
extern SKI_THREAD_LOCAL diag_runtime_state diag_hot_state_instance
    SKI_DIAG_TLS_DECL;
diag_runtime_state *diag_current_hot_state();

void diag_push_call(const char *name, const std::string *source, int line,
                    int column);
void diag_pop_call();
int diag_call_depth();

struct diag_state {
    int current_line = 1;
    int current_column = 1;
    int token_line = 1;
    int token_column = 1;
    int error_line = 0;
    int error_column = 0;
    int flow_line = 0;
    int flow_column = 0;
    int error_count = 0;
    int lexical_line = 0;
    std::string source_name;
    std::string package_name;
    std::string module_name;
    std::vector<std::string> lines;
    diag_call_stack call_stack;
};

void diag_capture(diag_state &state);
void diag_restore(const diag_state &state);

#endif

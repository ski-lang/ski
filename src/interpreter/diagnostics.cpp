#include "diagnostics.h"
#include "diag_collect.h"
#include "runtime_state.h"
#include "unicode_ident.h"
#include "valuetype.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <vector>

#if (defined(__GNUC__) || defined(__clang__)) && defined(__ELF__)
#define SKI_DIAG_TLS_MODEL __attribute__((tls_model("global-dynamic")))
#else
#define SKI_DIAG_TLS_MODEL
#endif

constinit SKI_THREAD_LOCAL SKI_DIAG_TLS_MODEL int g_token_line = 1;
constinit SKI_THREAD_LOCAL SKI_DIAG_TLS_MODEL int g_token_column = 1;
constinit SKI_THREAD_LOCAL SKI_DIAG_TLS_MODEL int g_error_line = 0;
constinit SKI_THREAD_LOCAL SKI_DIAG_TLS_MODEL int g_error_column = 0;
constinit SKI_THREAD_LOCAL SKI_DIAG_TLS_MODEL int g_flow_line = 0;
constinit SKI_THREAD_LOCAL SKI_DIAG_TLS_MODEL int g_flow_column = 0;

static SKI_THREAD_LOCAL int current_line = 1;
static SKI_THREAD_LOCAL int current_column = 1;
static SKI_THREAD_LOCAL int error_count = 0;
static SKI_THREAD_LOCAL int diag_suppress_depth = 0;

void diag_suppress_push() { ++diag_suppress_depth; }
void diag_suppress_pop() {
    if (diag_suppress_depth > 0)
        --diag_suppress_depth;
}
bool diag_suppressed() { return diag_suppress_depth > 0; }
static SKI_THREAD_LOCAL int lexical_error_line = 0;
static SKI_THREAD_LOCAL std::string module_name;
static SKI_THREAD_LOCAL std::vector<std::string> source_lines;
static const size_t MAX_REPORTED_FRAMES = 8;

SKI_THREAD_LOCAL SKI_DIAG_TLS_MODEL diag_runtime_state diag_hot_state_instance;

diag_runtime_state *diag_current_hot_state() {
    return &diag_hot_state_instance;
}

static SKI_THREAD_LOCAL std::string &source_name =
    diag_hot_state_instance.source_name;
static SKI_THREAD_LOCAL std::string &package_name =
    diag_hot_state_instance.package_name;
/* Source paths are interned so call frames only store a pointer.  std::deque
 * keeps addresses stable as more files are loaded. */
static SKI_THREAD_LOCAL std::deque<std::string> &interned_sources =
    diag_hot_state_instance.interned_sources;
static SKI_THREAD_LOCAL const std::string *&interned_current_source =
    diag_hot_state_instance.interned_current_source;
static SKI_THREAD_LOCAL bool &interned_current_source_valid =
    diag_hot_state_instance.interned_current_source_valid;
static SKI_THREAD_LOCAL diag_call_stack &diag_call_stack =
    diag_hot_state_instance.call_stack;

const std::string *diag_intern_source(const std::string &source) {
    for (const std::string &existing : interned_sources) {
        if (existing == source)
            return &existing;
    }
    interned_sources.push_back(source);
    return &interned_sources.back();
}

const std::string *diag_current_interned_source() {
    if (!interned_current_source_valid) {
        interned_current_source = diag_intern_source(source_name);
        interned_current_source_valid = true;
    }
    return interned_current_source;
}

void diag_scan_token(const char *text, int length) {
    g_token_line = current_line;
    g_token_column = current_column;
    int i = 0;
    while (i < length) {
        unsigned char c = (unsigned char)text[i];
        if (c == '\n') {
            ++current_line;
            current_column = 1;
            ++i;
        } else if (c < 0x80) {
            ++current_column;
            ++i;
        } else {
            unicode_ident::decode_result decoded =
                unicode_ident::decode(text + i, (size_t)(length - i));
            if (!decoded.valid) {
                ++current_column;
                ++i;
            } else {
                current_column +=
                    (int)unicode_ident::display_width(decoded.codepoint);
                i += (int)decoded.length;
            }
        }
    }
}

void diag_scan_rewind(const char *text, int length) {
    int i = 0;
    while (i < length) {
        unsigned char c = (unsigned char)text[i];
        if (c == '\n') {
            if (current_line > 1)
                --current_line;
            current_column = 1;
            ++i;
        } else if (c < 0x80) {
            if (current_column > 1)
                --current_column;
            ++i;
        } else {
            unicode_ident::decode_result decoded =
                unicode_ident::decode(text + i, (size_t)(length - i));
            if (!decoded.valid) {
                if (current_column > 1)
                    --current_column;
                ++i;
            } else {
                size_t width = unicode_ident::display_width(decoded.codepoint);
                current_column -= (int)width;
                if (current_column < 1)
                    current_column = 1;
                i += (int)decoded.length;
            }
        }
    }
}

void diag_record_line(int line, std::string_view text) {
    if (line <= 0)
        return;
    if ((size_t)line > source_lines.size())
        source_lines.resize((size_t)line);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
        text.remove_suffix(1);
    source_lines[(size_t)line - 1].assign(text.data(), text.size());
}

static void diagnostic_offsets(int line, int column, std::size_t &byte_offset,
                               std::size_t &utf16_offset) {
    byte_offset = 0;
    utf16_offset = 0;
    if (line <= 0 || (std::size_t)line > source_lines.size())
        return;
    const std::string &text = source_lines[(std::size_t)line - 1];
    std::size_t pos = 0;
    int col = 1;
    while (pos < text.size() && col < column) {
        unsigned char c = (unsigned char)text[pos];
        if (c == '\n')
            break;
        if (c < 0x80) {
            ++pos;
            ++col;
            ++utf16_offset;
        } else {
            unicode_ident::decode_result decoded =
                unicode_ident::decode(text.data() + pos, text.size() - pos);
            if (!decoded.valid) {
                ++pos;
                ++col;
                ++utf16_offset;
            } else {
                std::size_t width =
                    unicode_ident::display_width(decoded.codepoint);
                pos += decoded.length;
                col += (int)width;
                utf16_offset += decoded.codepoint > 0xffff ? 2 : 1;
            }
        }
    }
    byte_offset = pos;
}

std::string diag_source_text(int start_line, int start_column,
                             int end_line, int end_column) {
    if (start_line <= 0 || end_line < start_line ||
        (std::size_t)start_line > source_lines.size())
        return std::string();
    if ((std::size_t)end_line > source_lines.size())
        end_line = (int)source_lines.size();
    if (start_line == end_line) {
        std::size_t start = 0;
        std::size_t end = 0;
        std::size_t ignored = 0;
        diagnostic_offsets(start_line, start_column, start, ignored);
        diagnostic_offsets(end_line, end_column, end, ignored);
        const std::string &text = source_lines[(std::size_t)start_line - 1];
        if (start > text.size())
            start = text.size();
        if (end > text.size())
            end = text.size();
        if (end < start)
            end = start;
        return text.substr(start, end - start);
    }

    std::string out;
    std::size_t start = 0;
    std::size_t ignored = 0;
    diagnostic_offsets(start_line, start_column, start, ignored);
    const std::string &first = source_lines[(std::size_t)start_line - 1];
    if (start < first.size())
        out.append(first.data() + start, first.size() - start);
    for (int line = start_line + 1; line < end_line; ++line) {
        out.push_back('\n');
        out.append(source_lines[(std::size_t)line - 1]);
    }
    std::size_t end = 0;
    diagnostic_offsets(end_line, end_column, end, ignored);
    const std::string &last = source_lines[(std::size_t)end_line - 1];
    if (end > last.size())
        end = last.size();
    out.push_back('\n');
    out.append(last.data(), end);
    return out;
}

void diag_set_location(int line, int column) {
    g_error_line = line;
    g_error_column = column;
}

void diag_set_flow_location(int line, int column) {
    g_flow_line = line;
    g_flow_column = column;
}

int diag_current_line() {
    return current_line;
}

int diag_current_column() {
    return current_column;
}

void diag_start_input_line() {
    current_column = 1;
}

static void print_snippet(int line, int column) {
    if (line <= 0 || (size_t)line > source_lines.size())
        return;
    const std::string &text = source_lines[(size_t)line - 1];
    if (text.empty())
        return;
    std::fprintf(stderr, "  %s\n", text.c_str());
    if (column <= 0)
        return;
    std::fputs("  ", stderr);
    size_t pos = 0;
    int col = 1;
    while (pos < text.size() && col < column) {
        unsigned char c = (unsigned char)text[pos];
        if (c == '\n')
            break;
        if (c == '\t') {
            std::fputc('\t', stderr);
            ++col;
            ++pos;
        } else if (c < 0x80) {
            std::fputc(' ', stderr);
            ++col;
            ++pos;
        } else {
            unicode_ident::decode_result decoded =
                unicode_ident::decode(text.data() + pos, text.size() - pos);
            if (!decoded.valid) {
                std::fputc(' ', stderr);
                ++col;
                ++pos;
            } else {
                size_t width =
                    unicode_ident::display_width(decoded.codepoint);
                for (size_t i = 0; i < width; ++i)
                    std::fputc(' ', stderr);
                col += (int)width;
                pos += decoded.length;
            }
        }
    }
    while (col < column) {
        std::fputc(' ', stderr);
        ++col;
    }
    std::fputs("^\n", stderr);
}

static void print_trace(const std::vector<error_frame> &frames) {
    if (frames.empty())
        return;
    size_t shown = frames.size();
    if (shown > MAX_REPORTED_FRAMES) {
        std::fprintf(stderr, "  ... %zu more call(s)\n",
                     shown - MAX_REPORTED_FRAMES);
        shown = MAX_REPORTED_FRAMES;
    }
    for (size_t i = 0; i < shown; ++i) {
        const error_frame &frame = frames[i];
        if (frame.line > 0)
            std::fprintf(stderr, "  in %s() called from line %d\n",
                         frame.function.c_str(), frame.line);
        else
            std::fprintf(stderr, "  in %s()\n", frame.function.c_str());
    }
}

void diag_mark_script_failure() {
    if (!g_interactive && !g_keep_going && g_package_loading == 0)
        g_script_stop = true;
}

static void diag_report_at(const std::string &source, int line, int column,
                           const char *category, const char *message,
                           const std::vector<error_frame> &trace,
                           const std::vector<diagnostic_related> &related) {
    if (g_interrupted || diag_suppressed())
        return;

    ++error_count;
    diag_mark_script_failure();

    if (line <= 0)
        line = g_token_line;
    if (column <= 0)
        column = g_token_column;

    if (diag_collect_active()) {
        diagnostic_record record;
        record.source = source;
        record.line = line;
        record.column = column;
        diagnostic_offsets(line, column, record.byte_offset,
                           record.utf16_offset);
        record.severity = DiagnosticSeverity::Error;
        record.code = diag_code_for_category(category);
        record.category = category ? category : "";
        record.message = message ? message : "";
        record.related = related;
        for (diagnostic_related &item : record.related)
            diagnostic_offsets(item.line, item.column, item.byte_offset,
                               item.utf16_offset);
        diag_collect_push(record);
        if (diag_collect_suppress_text())
            return;
    }

    std::fflush(stdout);
    if (!source.empty()) {
        if (column > 0)
            std::fprintf(stderr, "%s:%d:%d: %s: %s\n", source.c_str(),
                         line, column, category, message);
        else
            std::fprintf(stderr, "%s:%d: %s: %s\n", source.c_str(),
                         line, category, message);
    } else if (column > 0) {
        std::fprintf(stderr, "%d:%d: %s: %s\n", line, column, category,
                     message);
    } else {
        std::fprintf(stderr, "%d: %s: %s\n", line, category, message);
    }

    /* The snippet belongs to the file that is currently loaded; skip it when
       the error was raised in a different source. */
    if (source == source_name)
        print_snippet(line, column);
    for (const diagnostic_related &item : related) {
        if (item.line <= 0)
            continue;
        if (item.source.empty() || item.source == source_name) {
            std::fprintf(stderr, "  defined at %d:%d: %s\n", item.line,
                         item.column, item.message.c_str());
            if (item.source == source_name)
                print_snippet(item.line, item.column);
        } else {
            std::fprintf(stderr, "  defined at %s:%d:%d: %s\n",
                         item.source.c_str(), item.line, item.column,
                         item.message.c_str());
        }
    }
    print_trace(trace);
    std::fflush(stderr);
}

void diag_report(int line, int column, const char *category,
                 const char *message) {
    std::vector<error_frame> trace;
    diag_snapshot_trace(trace);
    diag_report_at(source_name, line, column, category, message, trace, {});
}

void diag_report_with_related(
    int line, int column, const char *category, const char *message,
    const std::vector<diagnostic_related> &related) {
    std::vector<error_frame> trace;
    diag_snapshot_trace(trace);
    diag_report_at(source_name, line, column, category, message, trace,
                   related);
}

void diag_report_error(const struct error_value_t &error, const char *category,
                       const char *message) {
    const bool has_location = error.line > 0;
    const std::string &source =
        error.source.empty() ? source_name : error.source;
    diag_report_at(source, has_location ? error.line : g_error_line,
                   has_location ? error.column : g_error_column, category,
                   message, error.trace, {});
}

void diag_warning(const char *message) {
    if (g_interrupted || diag_suppressed())
        return;

    std::fflush(stdout);
    if (!source_name.empty())
        std::fprintf(stderr, "%s: warning: %s\n", source_name.c_str(),
                     message);
    else
        std::fprintf(stderr, "warning: %s\n", message);
    std::fflush(stderr);
}

static void diag_report_warning_at(
    int line, int column, const char *category, const char *message,
    const std::vector<diagnostic_related> &related) {
    if (g_interrupted || diag_suppressed())
        return;

    if (line <= 0)
        line = g_token_line;
    if (column <= 0)
        column = g_token_column;

    if (diag_collect_active()) {
        diagnostic_record record;
        record.source = source_name;
        record.line = line;
        record.column = column;
        diagnostic_offsets(line, column, record.byte_offset,
                           record.utf16_offset);
        record.severity = DiagnosticSeverity::Warning;
        record.code = diag_code_for_category(category);
        record.category = category && *category ? category : "warning";
        record.message = message ? message : "";
        record.related = related;
        for (diagnostic_related &item : record.related)
            diagnostic_offsets(item.line, item.column, item.byte_offset,
                               item.utf16_offset);
        diag_collect_push(record);
        if (diag_collect_suppress_text())
            return;
    }

    std::fflush(stdout);
    const char *kind = category && *category ? category : "warning";
    if (!source_name.empty()) {
        if (column > 0)
            std::fprintf(stderr, "%s:%d:%d: %s: %s\n", source_name.c_str(),
                         line, column, kind, message);
        else
            std::fprintf(stderr, "%s:%d: %s: %s\n", source_name.c_str(),
                         line, kind, message);
    } else if (column > 0) {
        std::fprintf(stderr, "%d:%d: %s: %s\n", line, column, kind,
                     message);
    } else {
        std::fprintf(stderr, "%d: %s: %s\n", line, kind, message);
    }
    for (const diagnostic_related &item : related) {
        if (item.line <= 0)
            continue;
        if (item.source.empty() || item.source == source_name)
            std::fprintf(stderr, "  defined at %d:%d: %s\n", item.line,
                         item.column, item.message.c_str());
        else
            std::fprintf(stderr, "  defined at %s:%d:%d: %s\n",
                         item.source.c_str(), item.line, item.column,
                         item.message.c_str());
    }
    std::fflush(stderr);
}

void diag_report_warning(int line, int column, const char *category,
                         const char *message) {
    diag_report_warning_at(line, column, category, message, {});
}

void diag_report_warning_with_related(
    int line, int column, const char *category, const char *message,
    const std::vector<diagnostic_related> &related) {
    diag_report_warning_at(line, column, category, message, related);
}

void diag_report_lexical(int line, int column, const char *fmt, ...) {
    if (line <= 0)
        line = g_token_line;
    if (lexical_error_line == line)
        return;
    lexical_error_line = line;
    g_statement_invalid = true;

    char buffer[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buffer, sizeof(buffer), fmt, ap);
    va_end(ap);
    diag_report(line, column, "lexical error", buffer);
}

bool diag_lexical_error_on_line(int line) {
    return line > 0 && lexical_error_line == line;
}


void diag_call_stack::overflow_push_back(const diag_call_frame &frame) {
    overflow.push_back(frame);
}

void diag_push_call(const char *name, const std::string *source, int line,
                    int column) {
    diag_call_frame frame;
    frame.name = name ? name : "<anonymous>";
    frame.source = source;
    frame.line = line;
    frame.column = column;
    diag_call_stack.push_back(frame);
}

void diag_pop_call() {
    if (!diag_call_stack.empty())
        diag_call_stack.pop_back();
}

int diag_call_depth() { return static_cast<int>(diag_call_stack.size()); }
bool diag_current_call_site(int &line, int &column) {
    if (diag_call_stack.empty())
        return false;
    const diag_call_frame &frame = diag_call_stack.back();
    line = frame.line;
    column = frame.column;
    return true;
}

void diag_snapshot_trace(std::vector<error_frame> &frames, std::size_t limit) {
    frames.clear();
    if (diag_call_stack.empty())
        return;
    std::size_t shown = diag_call_stack.size();
    if (limit > 0 && shown > limit)
        shown = limit;
    frames.reserve(shown);
    for (std::size_t i = diag_call_stack.size(); i > diag_call_stack.size() - shown;
         --i) {
        const diag_call_frame &frame = diag_call_stack[i - 1];
        error_frame entry;
        entry.source = frame.source ? *frame.source : std::string();
        entry.function = frame.name ? frame.name : "<anonymous>";
        entry.line = frame.line;
        entry.column = frame.column;
        frames.push_back(std::move(entry));
    }
}

int diag_error_count() {
    return error_count;
}

void diag_reset_errors() { error_count = 0; }

void diag_set_source_name(const std::string &name) {
    source_name = name;
    interned_current_source_valid = false;
    diag_hot_state_instance.cached_jit_source_ptr = nullptr;
}

const std::string &diag_current_source_name() {
    return source_name;
}

void diag_set_package_name(const std::string &name) {
    package_name = name;
    diag_hot_state_instance.cached_jit_package_ptr = nullptr;
}

const std::string &diag_current_package_name() {
    return package_name;
}

void diag_set_module_name(const std::string &name) {
    module_name = name;
}

const std::string &diag_current_module_name() {
    return module_name;
}

void diag_save_source(diag_source_checkpoint &checkpoint) {
    checkpoint.current_line = current_line;
    checkpoint.current_column = current_column;
    checkpoint.token_line = g_token_line;
    checkpoint.token_column = g_token_column;
    checkpoint.error_line = g_error_line;
    checkpoint.error_column = g_error_column;
    checkpoint.flow_line = g_flow_line;
    checkpoint.flow_column = g_flow_column;
    checkpoint.lexical_line = lexical_error_line;
    checkpoint.source_name = source_name;
    checkpoint.package_name = package_name;
    checkpoint.module_name = module_name;
    checkpoint.lines = source_lines;
}

void diag_restore_source(const diag_source_checkpoint &checkpoint) {
    current_line = checkpoint.current_line;
    current_column = checkpoint.current_column;
    g_token_line = checkpoint.token_line;
    g_token_column = checkpoint.token_column;
    g_error_line = checkpoint.error_line;
    g_error_column = checkpoint.error_column;
    g_flow_line = checkpoint.flow_line;
    g_flow_column = checkpoint.flow_column;
    lexical_error_line = checkpoint.lexical_line;
    source_name = checkpoint.source_name;
    interned_current_source_valid = false;
    diag_hot_state_instance.cached_jit_source_ptr = nullptr;
    package_name = checkpoint.package_name;
    diag_hot_state_instance.cached_jit_package_ptr = nullptr;
    module_name = checkpoint.module_name;
    source_lines = checkpoint.lines;
}

void diag_capture(diag_state &state) {
    state.current_line = current_line;
    state.current_column = current_column;
    state.token_line = g_token_line;
    state.token_column = g_token_column;
    state.error_line = g_error_line;
    state.error_column = g_error_column;
    state.flow_line = g_flow_line;
    state.flow_column = g_flow_column;
    state.error_count = error_count;
    state.lexical_line = lexical_error_line;
    state.source_name = source_name;
    state.package_name = package_name;
    state.module_name = module_name;
    state.lines = source_lines;
    state.call_stack = diag_call_stack;
}

void diag_restore(const diag_state &state) {
    current_line = state.current_line;
    current_column = state.current_column;
    g_token_line = state.token_line;
    g_token_column = state.token_column;
    g_error_line = state.error_line;
    g_error_column = state.error_column;
    g_flow_line = state.flow_line;
    g_flow_column = state.flow_column;
    error_count = state.error_count;
    lexical_error_line = state.lexical_line;
    source_name = state.source_name;
    interned_current_source_valid = false;
    diag_hot_state_instance.cached_jit_source_ptr = nullptr;
    package_name = state.package_name;
    diag_hot_state_instance.cached_jit_package_ptr = nullptr;
    module_name = state.module_name;
    source_lines = state.lines;
    diag_call_stack = state.call_stack;
}

void diag_start_source() {
    current_line = 1;
    current_column = 1;
    g_token_line = 1;
    g_token_column = 1;
    g_error_line = 0;
    g_error_column = 0;
    g_flow_line = 0;
    g_flow_column = 0;
    lexical_error_line = 0;
    source_name.clear();
    interned_current_source_valid = false;
    diag_hot_state_instance.cached_jit_source_ptr = nullptr;
    source_lines.clear();
}

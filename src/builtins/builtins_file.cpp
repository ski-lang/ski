#include "builtins_internal.h"
#include "builtin_enum.h"
#include "dict.h"
#include "fs_api.h"
#include "runtime_state.h"
#include "control_runtime.h"

static bool collect_command_env(
    const std::vector<struct value_t *> &args, size_t index,
    const char *who,
    std::vector<std::pair<std::string, std::string>> &env) {
    if (index >= args.size())
        return true;

    struct value_t *value = args[index];
    if (value->type != T_dict) {
        yyerror("%s env must be a dict, got %s", who, typename_of(value));
        return false;
    }

    struct dict_value_t *dict = (struct dict_value_t *)value;
    for (size_t i = 0; i < dict->payload->items.size(); ++i) {
        struct value_t *key = dict->payload->items[i].first;
        struct value_t *val = dict->payload->items[i].second;
        if (key->type != T_string) {
            yyerror("%s env keys must be strings", who);
            return false;
        }
        if (val->type != T_string) {
            yyerror("%s env values must be strings", who);
            return false;
        }
        const char *name = ((struct string_value_t *)key)->value;
        if (!name[0] || std::strchr(name, '=') != NULL) {
            yyerror("invalid environment variable name");
            return false;
        }
        env.emplace_back(name,
                         ((struct string_value_t *)val)->value);
    }
    return true;
}

static std::string quote_shell(const std::string &text) {
#ifdef _WIN32
    std::string out = "\"";
    for (char c : text) {
        if (c == '"')
            out += "\\\"";
        else
            out.push_back(c);
    }
    out += "\"";
    return out;
#else
    std::string out = "'";
    for (char c : text) {
        if (c == '\'')
            out += "'\\''";
        else
            out.push_back(c);
    }
    out += "'";
    return out;
#endif
}

static std::string command_in_thread_cwd(const std::string &command) {
    if (thread_cwd_override().empty())
        return command;
    const std::string cwd = thread_cwd();
    if (cwd.empty())
        return command;
#ifdef _WIN32
    return "cd /d " + quote_shell(cwd) + " && " + command;
#else
    return "cd " + quote_shell(cwd) + " && " + command;
#endif
}

static void merge_thread_env(
    std::vector<std::pair<std::string, std::string>> &env) {
    std::vector<std::pair<std::string, std::string>> overrides;
    thread_env_overrides(overrides);
    for (const auto &override : overrides) {
        bool replaced = false;
        for (auto &entry : env) {
            if (entry.first == override.first) {
                entry.second = override.second;
                replaced = true;
                break;
            }
        }
        if (!replaced)
            env.push_back(override);
    }
}

static void erase_last_utf8_character(std::string &line) {
    if (line.empty())
        return;
    size_t pos = line.size() - 1;
    while (pos > 0 && (((unsigned char)line[pos]) & 0xC0) == 0x80)
        --pos;
    line.erase(pos);
}

static struct value_t *console_line_result(std::string &line, bool at_eof) {
    if (at_eof && line.empty())
        return newnull();
    if (line.find('\0') != std::string::npos) {
        yyerror("input: line contains NUL byte");
        return NULL;
    }
    return newstrval(line.c_str());
}

static bool read_console_line(const char *prompt, std::string &line,
                              bool &at_eof) {
    line.clear();
    at_eof = false;

    if (prompt) {
        std::fputs(prompt, stdout);
        std::fflush(stdout);
    }

    for (;;) {
        int c = std::fgetc(stdin);
        if (c == EOF) {
            if (runtime_interrupted()) {
                std::clearerr(stdin);
                return false;
            }
            if (std::ferror(stdin)) {
                std::clearerr(stdin);
                yyerror("input: read error");
                return false;
            }
            at_eof = true;
            return true;
        }
        if (c == '\n')
            return true;
        if (c == '\r')
            continue;
        if (c == '\b' || c == 0x7f) {
            erase_last_utf8_character(line);
            continue;
        }
        line.push_back((char)c);
    }
}

static bool file_errors_option(value_t *options, std::string &errors,
                               const char *who) {
    (void)who;
    errors = "strict";
    if (!options || options->type != T_dict)
        return true;
    value_t *value = ski_fs::dict_get(options, "errors");
    if (!value)
        return true;
    std::string name;
    if (!builtin_enum_arg_name(value, "std.encoding", "ErrorMode", name)) {
        ski_fs::raise_error("fs.invalid_option",
                              "option errors must be std.encoding.ErrorMode");
        return false;
    }
    if (name == "Strict") errors = "strict";
    else if (name == "Replace") errors = "replace";
    else if (name == "Ignore") errors = "ignore";
    else {
        ski_fs::raise_error("fs.invalid_option",
                              "option errors must be std.encoding.ErrorMode");
        return false;
    }
    return true;
}

static bool parse_text_options(const std::vector<struct value_t *> &args,
                               std::size_t index, const char *who, bool task,
                               std::string &encoding, std::string &errors,
                               long long &timeout_ms) {
    struct value_t *options = NULL;
    timeout_ms = 0;
    if (!ski_fs::get_options_arg(args, index, options, who) ||
        !ski_fs::option_string(options, "encoding", "utf-8", encoding, who) ||
        !file_errors_option(options, errors, who))
        return false;
    if (task && !ski_fs::timeout_option(options, timeout_ms, who))
        return false;
    if (task) {
        return ski_fs::validate_options(
            options, who, {"encoding", "errors", "timeout_ms"});
    }
    return ski_fs::validate_options(options, who, {"encoding", "errors"});
}

static struct value_t *do_read_text(const std::string &resolved_path,
                                    const std::string &encoding,
                                    const std::string &errors) {
    std::string data;
    if (!ski_fs::read_file_data(resolved_path, data))
        return NULL;
    std::string text;
    std::string error;
    if (!decode_text(data, encoding, errors, text, error)) {
        ski_fs::raise_error("encoding.error",
                              error.empty() ? "text decoding failed" : error);
        return NULL;
    }
    return newstrval(text.c_str());
}

static struct value_t *do_write_text(const std::string &resolved_path,
                                     const std::string &text,
                                     const std::string &encoding,
                                     const std::string &errors, bool append) {
    std::string data;
    std::string error;
    if (!encode_text(text, encoding, errors, data, error)) {
        ski_fs::raise_error("encoding.error",
                              error.empty() ? "text encoding failed" : error);
        return NULL;
    }
    if (!ski_fs::write_file_data(resolved_path, data, append))
        return NULL;
    return newintval((long long)data.size());
}

static bool valid_file_mode(const std::string &mode) {
    return mode == "r" || mode == "w" || mode == "a" || mode == "r+" ||
           mode == "w+" || mode == "a+";
}

static const char *file_mode_variant_name(const std::string &mode) {
    if (mode == "r") return "Read";
    if (mode == "w") return "Write";
    if (mode == "a") return "Append";
    if (mode == "r+") return "ReadUpdate";
    if (mode == "w+") return "WriteUpdate";
    if (mode == "a+") return "AppendUpdate";
    return NULL;
}

static bool file_mode_from_enum(struct value_t *value, std::string &mode) {
    int variant = -1;
    if (!builtin_enum_arg(value, "std.fs", "OpenMode", variant))
        return false;
    const std::string &name =
        ((enum_value_t *)value)->def->variants[(size_t)variant].name;
    if (name == "Read") mode = "r";
    else if (name == "Write") mode = "w";
    else if (name == "Append") mode = "a";
    else if (name == "ReadUpdate") mode = "r+";
    else if (name == "WriteUpdate") mode = "w+";
    else if (name == "AppendUpdate") mode = "a+";
    else return false;
    return true;
}


struct value_t *call_file_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    struct value_t *arg = args.empty() ? NULL : args[0];
    struct value_t *ret = NULL;
    switch (functype) {
        case B_command: {
            if (arg->type != T_string) {
                yyerror("command expects a string, got %s", typename_of(arg));
            } else {
                std::vector<std::pair<std::string, std::string>> env;
                if (!collect_command_env(args, 1, "command", env))
                    break;
                merge_thread_env(env);
                std::string output;
                int status = 0;
                if (!platform_run_command(
                        command_in_thread_cwd(
                            ((struct string_value_t *)arg)->value),
                        env, output, status))
                    yyerror("command failed to start");
                else
                    ret = newstrval(output.c_str());
            }
            break;
        }
        case B_command_status: {
            if (arg->type != T_string) {
                yyerror("command_status expects a string, got %s",
                        typename_of(arg));
            } else {
                std::vector<std::pair<std::string, std::string>> env;
                if (!collect_command_env(args, 1, "command_status", env))
                    break;
                merge_thread_env(env);
                int status = 0;
                if (!platform_run_command_status(
                        command_in_thread_cwd(
                            ((struct string_value_t *)arg)->value),
                        env, status))
                    yyerror("command_status failed to start");
                else
                    ret = newintval(status);
            }
            break;
        }
        case B_read_text: {
            std::string path;
            std::string encoding;
            std::string errors;
            long long timeout_ms = 0;
            if (!ski_fs::check_arg_count(args, 1, 2) ||
                !ski_fs::require_string(args[0], "path", path) ||
                !parse_text_options(args, 1, "std.fs.read_text", false,
                                    encoding, errors, timeout_ms))
                break;
            ret = do_read_text(thread_resolve_path(path), encoding, errors);
            break;
        }
        case B_write_text:
        case B_fs_append_text: {
            const char *who = functype == B_write_text
                                  ? "std.fs.write_text"
                                  : "std.fs.append_text";
            std::string path;
            std::string text;
            std::string encoding;
            std::string errors;
            long long timeout_ms = 0;
            if (!ski_fs::check_arg_count(args, 2, 3) ||
                !ski_fs::require_string(args[0], "path", path) ||
                !ski_fs::require_string(args[1], "text", text) ||
                !parse_text_options(args, 2, who, false, encoding, errors,
                                    timeout_ms))
                break;
            ret = do_write_text(thread_resolve_path(path), text, encoding,
                                errors, functype == B_fs_append_text);
            break;
        }
        case B_fs_exists: {
            std::string path;
            if (!ski_fs::check_arg_count(args, 1, 1) ||
                !ski_fs::require_string(args[0], "path", path))
                break;
            ret = newboolval(platform_file_exists(thread_resolve_path(path)));
            break;
        }
        case B_fs_open: {
            std::string path;
            std::string mode;
            struct value_t *options = NULL;
            if (!ski_fs::check_arg_count(args, 2, 3) ||
                !ski_fs::require_string(args[0], "path", path) ||
                !ski_fs::get_options_arg(args, 2, options, "std.fs.open") ||
                !ski_fs::validate_options(options, "std.fs.open", {}))
                break;
            if (!file_mode_from_enum(args[1], mode)) {
                ski_fs::raise_error(
                    "fs.invalid_mode",
                    "mode must be std.fs.OpenMode");
                break;
            }
            std::string error;
            const std::string open_mode = normalize_file_mode(mode, error);
            if (open_mode.empty()) {
                ski_fs::raise_error("fs.invalid_mode", error);
                break;
            }
            const std::string resolved = thread_resolve_path(path);
            platform_file_ptr file =
                platform_file_open(resolved, open_mode, error);
            if (!file)
                ski_fs::report_message_error(error, "cannot open file");
            else
                ret = new_file_value(file, resolved);
            break;
        }
        case B_fs_open_mode: {
            std::string mode;
            if (!ski_fs::check_arg_count(args, 1, 1) ||
                !ski_fs::require_string(args[0], "mode", mode))
                break;
            if (!valid_file_mode(mode)) {
                ski_fs::raise_error(
                    "fs.invalid_mode",
                    "mode must be one of r, w, a, r+, w+, a+");
                break;
            }
            ret = builtin_enum_value("std.fs", "OpenMode",
                                     file_mode_variant_name(mode));
            if (!ret)
                ski_fs::raise_error("fs.invalid_mode",
                                      "std.fs.OpenMode is not registered");
            break;
        }
        case B_fs_read_text_async: {
            std::string path;
            std::string encoding;
            std::string errors;
            long long timeout_ms = 0;
            if (!ski_fs::check_arg_count(args, 1, 2) ||
                !ski_fs::require_string(args[0], "path", path) ||
                !parse_text_options(args, 1, "std.fs.read_text_async", true,
                                    encoding, errors, timeout_ms))
                break;
            const std::string resolved = thread_resolve_path(path);
            ret = ski_fs::spawn_task(
                [resolved, encoding, errors]() -> struct value_t * {
                    return do_read_text(resolved, encoding, errors);
                });
            break;
        }
        case B_fs_write_text_async:
        case B_fs_append_text_async: {
            const char *who = functype == B_fs_write_text_async
                                  ? "std.fs.write_text_async"
                                  : "std.fs.append_text_async";
            std::string path;
            std::string text;
            std::string encoding;
            std::string errors;
            long long timeout_ms = 0;
            if (!ski_fs::check_arg_count(args, 2, 3) ||
                !ski_fs::require_string(args[0], "path", path) ||
                !ski_fs::require_string(args[1], "text", text) ||
                !parse_text_options(args, 2, who, true, encoding, errors,
                                    timeout_ms))
                break;
            const std::string resolved = thread_resolve_path(path);
            const bool append = functype == B_fs_append_text_async;
            ret = ski_fs::spawn_task(
                [resolved, text, encoding, errors,
                 append]() -> struct value_t * {
                    return do_write_text(resolved, text, encoding, errors,
                                         append);
                });
            break;
        }
        case B_fs_exists_async: {
            std::string path;
            struct value_t *options = NULL;
            long long timeout_ms = 0;
            if (!ski_fs::check_arg_count(args, 1, 2) ||
                !ski_fs::require_string(args[0], "path", path) ||
                !ski_fs::get_options_arg(args, 1, options,
                                           "std.fs.exists_async") ||
                !ski_fs::timeout_option(options, timeout_ms,
                                          "std.fs.exists_async") ||
                !ski_fs::validate_options(options, "std.fs.exists_async",
                                            {"timeout_ms"}))
                break;
            const std::string resolved = thread_resolve_path(path);
            ret = ski_fs::spawn_task(
                [resolved]() -> struct value_t * {
                    return newboolval(platform_file_exists(resolved));
                });
            break;
        }
        case B_console_read_line: {
            std::string line;
            bool at_eof = false;
            if (!read_console_line(NULL, line, at_eof))
                break;
            ret = console_line_result(line, at_eof);
            break;
        }
        case B_input: {
            const char *prompt = NULL;
            if (!args.empty()) {
                if (args[0]->type != T_string) {
                    yyerror("input prompt must be a string, got %s",
                            typename_of(args[0]));
                    break;
                }
                prompt = ((struct string_value_t *)args[0])->value;
            }
            std::string line;
            bool at_eof = false;
            if (!read_console_line(prompt, line, at_eof))
                break;
            ret = console_line_result(line, at_eof);
            break;
        }
        default:
            yyerror("unknown built-in function %d", functype);
            break;
    }
    return ret;
}

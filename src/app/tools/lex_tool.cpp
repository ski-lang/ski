#include "tools/lex_tool.h"

#include <cstdio>
#include <string>
#include <vector>

#include "diagnostics.h"
#include "parser.hpp"
#include "source_encoding.h"

int yylex(void);
extern FILE *yyin;
extern char *yytext;
extern int yyleng;

typedef struct yy_buffer_state *YY_BUFFER_STATE;
YY_BUFFER_STATE yy_scan_bytes(const char *buffer, int size);
void yy_delete_buffer(YY_BUFFER_STATE buffer);
void yyrestart(FILE *input_file);

namespace {

void print_usage(const std::string &program) {
    std::fprintf(stderr,
                 "usage: %s lex [--format=json] [--encoding name] <file|->\n",
                 program.c_str());
}

std::string json_escape(const std::string &text) {
    std::string out;
    out.reserve(text.size() + 2);
    for (unsigned char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buffer[8];
                    std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
                    out += buffer;
                } else {
                    out.push_back((char)c);
                }
        }
    }
    return out;
}

} // namespace

int run_lex_tool(const std::vector<std::string> &args,
                 const std::string &program) {
    std::string source_path;
    std::string encoding;
    for (std::size_t i = 2; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (arg == "--format=json") {
        } else if (arg == "--encoding") {
            if (i + 1 >= args.size()) { print_usage(program); return 2; }
            encoding = args[++i];
        } else if (arg.rfind("--encoding=", 0) == 0) {
            encoding = arg.substr(std::string("--encoding=").size());
        } else if (!arg.empty() && arg[0] == '-') {
            print_usage(program);
            return 2;
        } else if (source_path.empty()) {
            source_path = arg;
        } else {
            print_usage(program);
            return 2;
        }
    }
    if (source_path.empty()) { print_usage(program); return 2; }

    std::string source;
    std::string error;
    if (source_path == "-") {
        char buffer[8192];
        while (true) {
            std::size_t count = std::fread(buffer, 1, sizeof(buffer), stdin);
            source.append(buffer, count);
            if (count < sizeof(buffer)) {
                if (std::ferror(stdin)) {
                    std::fprintf(stderr, "%s: cannot read stdin\n", source_path.c_str());
                    return 2;
                }
                break;
            }
        }
        (void)encoding;
    } else {
        if (!load_source_file(source_path, encoding, source, error)) {
            std::fprintf(stderr, "%s: %s\n", source_path.c_str(), error.c_str());
            return 2;
        }
    }

    diag_set_source_name(source_path);
    yyin = NULL;
    YY_BUFFER_STATE buf = yy_scan_bytes(source.data(), (int)source.size());
    std::fputs("{\"tokens\":[", stdout);
    bool first = true;
    for (;;) {
        int tok = yylex();
        if (tok == 0) break;
        if (!first) std::fputc(',', stdout);
        first = false;
        std::string text = yytext ? std::string(yytext, yytext + yyleng) : std::string();
        std::fprintf(stdout,
                     "{\"token\":%d,\"line\":%d,\"col\":%d,\"endCol\":%d,\"text\":\"%s\"}",
                     tok,
                     g_token_line,
                     g_token_column,
                     g_token_column + yyleng,
                     json_escape(text).c_str());
    }
    std::fputs("]}\n", stdout);
    yy_delete_buffer(buf);
    yyrestart(NULL);
    return 0;
}

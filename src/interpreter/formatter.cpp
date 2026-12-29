#include "formatter.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>

#include "unicode_ident.h"

namespace ski {
namespace formatter {

namespace {

enum class TokenKind {
    Shebang,
    Comment,
    BlockComment,
    Newline,
    Whitespace,
    Word,
    Number,
    String,
    Char,
    Symbol,
    Unknown,
};

struct Token {
    TokenKind kind = TokenKind::Unknown;
    std::string raw;
    bool space_before = false;
    bool generic_open = false;
    bool generic_close = false;
};

struct Line {
    bool shebang = false;
    bool block_comment = false;
    std::vector<Token> tokens;
};

bool is_digit(unsigned char c) { return c >= '0' && c <= '9'; }

bool is_ascii_alpha(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool is_ident_start(unsigned char c) {
    return is_ascii_alpha(c) || c == '_' || c >= 0x80;
}

bool is_ident_continue(unsigned char c) {
    return is_ident_start(c) || is_digit(c);
}

bool starts_with(const std::string &text, std::size_t pos, const char *word) {
    std::size_t i = 0;
    while (word[i] && pos + i < text.size()) {
        if (text[pos + i] != word[i])
            return false;
        ++i;
    }
    return word[i] == '\0';
}

const char *const OPERATORS[] = {
    ">>>=", "**=", "<<=", ">>=", ">>>", "...", "++", "--", "+=", "-=", "*=",
    "/=",  "%=",  "&=",  "|=",  "^=",  "|>",  "->",  "=>", "::", "&&", "||",
    "<<",  ">>",  "<>",  "!=",  "==",  ">=",  "<=",  "..", "**", "+",  "-",
    "*",   "/",   "%",   "=",   ",",   ":",   ";",   "&",  "|",  "^",  "~",
    "!",   "@",   "?",   "$",   "##",  "#",
    "{",   "}",   "[",   "]",  "(",  ")",  "<",  ">",  ".",
};

bool consume_quoted(const std::string &source, std::size_t &pos, char quote,
                    std::string &error, const char *what = nullptr) {
    ++pos;
    while (pos < source.size()) {
        unsigned char c = (unsigned char)source[pos];
        if (c == '\\') {
            if (pos + 1 >= source.size()) {
                error = "unterminated escape sequence";
                return false;
            }
            pos += 2;
            continue;
        }
        if ((char)c == quote) {
            ++pos;
            return true;
        }
        if (c == '\n') {
            error = std::string("unterminated ") +
                    (what ? what : (quote == '"' ? "string literal"
                                                 : "character literal"));
            return false;
        }
        ++pos;
    }
    error = std::string("unterminated ") +
            (what ? what : (quote == '"' ? "string literal"
                                         : "character literal")) +
            " at end of input";
    return false;
}

std::size_t consume_number(const std::string &source, std::size_t pos) {
    const std::size_t start = pos;
    unsigned char c = (unsigned char)source[pos];
    if (c == '0' && pos + 1 < source.size()) {
        unsigned char prefix = (unsigned char)source[pos + 1];
        if (prefix == 'x' || prefix == 'X' || prefix == 'b' ||
            prefix == 'B' || prefix == 'o' || prefix == 'O') {
            pos += 2;
            while (pos < source.size()) {
                unsigned char d = (unsigned char)source[pos];
                if (is_digit(d) || d == '_' ||
                    (d >= 'A' && d <= 'F') || (d >= 'a' && d <= 'f')) {
                    ++pos;
                } else {
                    break;
                }
            }
            return pos;
        }
    }

    while (pos < source.size()) {
        unsigned char d = (unsigned char)source[pos];
        if (is_digit(d) || d == '_')
            ++pos;
        else
            break;
    }
    if (pos + 1 < source.size() && source[pos] == '.' &&
        is_digit((unsigned char)source[pos + 1])) {
        ++pos;
        while (pos < source.size()) {
            unsigned char d = (unsigned char)source[pos];
            if (is_digit(d) || d == '_')
                ++pos;
            else
                break;
        }
    }
    if (pos < source.size() &&
        (source[pos] == 'e' || source[pos] == 'E')) {
        std::size_t j = pos + 1;
        if (j < source.size() && (source[j] == '+' || source[j] == '-'))
            ++j;
        if (j < source.size() && is_digit((unsigned char)source[j])) {
            pos = j;
            while (pos < source.size()) {
                unsigned char d = (unsigned char)source[pos];
                if (is_digit(d) || d == '_')
                    ++pos;
                else
                    break;
            }
        }
    }
    return pos > start ? pos : start + 1;
}

bool tokenize(const std::string &source, std::vector<Token> &tokens,
              std::string &error) {
    tokens.clear();
    bool space_before = false;
    std::size_t pos = 0;
    while (pos < source.size()) {
        std::size_t start = pos;
        unsigned char c = (unsigned char)source[pos];

        if (c == ' ' || c == '\t' || c == '\v' || c == '\f') {
            ++pos;
            space_before = true;
            continue;
        }
        if (c == '\r') {
            if (pos + 1 < source.size() && source[pos + 1] == '\n') {
                tokens.push_back(
                    Token{TokenKind::Newline, source.substr(pos, 2), false});
                pos += 2;
            } else {
                tokens.push_back(
                    Token{TokenKind::Whitespace, source.substr(pos, 1), false});
                ++pos;
            }
            space_before = true;
            continue;
        }
        if (c == '\n') {
            tokens.push_back(
                Token{TokenKind::Newline, source.substr(pos, 1), false});
            ++pos;
            space_before = true;
            continue;
        }
        if (start == 0 && c == '#' && pos + 1 < source.size() &&
            source[pos + 1] == '!') {
            while (pos < source.size() && source[pos] != '\n' &&
                   source[pos] != '\r')
                ++pos;
            tokens.push_back(
                Token{TokenKind::Shebang, source.substr(start, pos - start),
                      false});
            space_before = true;
            continue;
        }
        if (c == '/' && pos + 1 < source.size() && source[pos + 1] == '/') {
            while (pos < source.size() && source[pos] != '\n' &&
                   source[pos] != '\r')
                ++pos;
            tokens.push_back(
                Token{TokenKind::Comment, source.substr(start, pos - start),
                      space_before});
            space_before = true;
            continue;
        }
        if (c == '/' && pos + 1 < source.size() && source[pos + 1] == '*') {
            std::size_t comment_start = start;
            pos += 2;
            bool closed = false;
            while (pos + 1 < source.size()) {
                if (source[pos] == '*' && source[pos + 1] == '/') {
                    pos += 2;
                    closed = true;
                    break;
                }
                ++pos;
            }
            if (!closed) {
                error = "unterminated block comment";
                return false;
            }
            std::string raw;
            for (std::size_t i = comment_start; i < pos; ++i) {
                if (source[i] == '\r') {
                    if (i + 1 < pos && source[i + 1] == '\n')
                        ++i;
                    raw.push_back('\n');
                } else {
                    raw.push_back(source[i]);
                }
            }
            tokens.push_back(
                Token{TokenKind::BlockComment, raw, space_before});
            space_before = true;
            continue;
        }
        if (c == 'b' && pos + 1 < source.size() &&
            source[pos + 1] == '\'') {
            std::size_t qpos = pos + 1;
            if (!consume_quoted(source, qpos, '\'', error, "byte literal"))
                return false;
            pos = qpos;
            tokens.push_back(Token{TokenKind::Char,
                                   source.substr(start, pos - start),
                                   space_before});
            space_before = false;
            continue;
        }
        if (c == '"' || c == '\'') {
            if (!consume_quoted(source, pos, (char)c, error))
                return false;
            tokens.push_back(Token{c == '"' ? TokenKind::String
                                             : TokenKind::Char,
                                   source.substr(start, pos - start),
                                   space_before});
            space_before = false;
            continue;
        }
        if (is_digit(c)) {
            pos = consume_number(source, pos);
            tokens.push_back(Token{TokenKind::Number,
                                   source.substr(start, pos - start),
                                   space_before});
            space_before = false;
            continue;
        }
        if (is_ident_start(c)) {
            ++pos;
            while (pos < source.size() &&
                   is_ident_continue((unsigned char)source[pos]))
                ++pos;
            tokens.push_back(Token{TokenKind::Word,
                                   source.substr(start, pos - start),
                                   space_before});
            space_before = false;
            continue;
        }

        const char *matched = NULL;
        for (const char *op : OPERATORS) {
            if (starts_with(source, pos, op)) {
                matched = op;
                break;
            }
        }
        if (matched) {
            pos += std::strlen(matched);
            tokens.push_back(Token{TokenKind::Symbol, matched, space_before});
        } else {
            ++pos;
            tokens.push_back(Token{TokenKind::Unknown,
                                   source.substr(start, 1), space_before});
        }
        space_before = false;
    }
    return true;
}

bool is_trivia(TokenKind kind) {
    return kind == TokenKind::Whitespace || kind == TokenKind::Newline ||
           kind == TokenKind::Comment || kind == TokenKind::BlockComment ||
           kind == TokenKind::Shebang;
}

/* Mark C++-style generic `<...>` spans so the formatter can keep them compact
 * like `[]` type arguments instead of spacing them as comparison operators.
 * The marker mirrors the parser's generic-name discovery: builtin generic
 * names plus generic functions/structs/enums/protocols declared in the file. */
void mark_generic_angles(std::vector<Token> &tokens) {
    static const char *const builtin_generic_names[] = {
        "list", "dict", "deque", "heap", "set", "result", "task",
        "generator", "pair", "union", "tuple", "Shared", "Locked",
        "LockedGuard", "ref", "weak",
    };
    std::unordered_set<std::string> generic_names;
    for (const char *name : builtin_generic_names)
        generic_names.insert(name);

    std::vector<std::size_t> sig;
    sig.reserve(tokens.size());
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        if (!is_trivia(tokens[i].kind))
            sig.push_back(i);
    }
    auto is_decl_keyword = [](const std::string &word) {
        return word == "func" || word == "struct" || word == "enum" ||
               word == "proto";
    };
    for (std::size_t k = 0; k + 2 < sig.size(); ++k) {
        const Token &keyword = tokens[sig[k]];
        const Token &name = tokens[sig[k + 1]];
        const Token &open = tokens[sig[k + 2]];
        if (keyword.kind != TokenKind::Word ||
            !is_decl_keyword(keyword.raw) ||
            name.kind != TokenKind::Word || open.raw != "<")
            continue;
        generic_names.insert(name.raw);
    }

    auto fallback_open = [&](std::size_t k) {
        if (k == 0)
            return false;
        const Token &prev_tok = tokens[sig[k - 1]];
        if (prev_tok.kind != TokenKind::Word || prev_tok.raw.empty())
            return false;
        const unsigned char first =
            (unsigned char)prev_tok.raw[0];
        const bool upper = std::isupper(first) != 0;
        if (!upper && tokens[sig[k]].space_before)
            return false;
        int depth = 1;
        std::size_t close_pos = sig.size();
        for (std::size_t j = k + 1; j < sig.size(); ++j) {
            const Token &t = tokens[sig[j]];
            if (t.raw == "<") {
                ++depth;
                continue;
            }
            int closes = 0;
            while (closes < (int)t.raw.size() &&
                   t.raw[(std::size_t)closes] == '>')
                ++closes;
            if (closes > 0) {
                depth -= closes;
                if (depth <= 0) {
                    close_pos = j;
                    break;
                }
                continue;
            }
            bool type_token =
                t.kind == TokenKind::Word || t.raw == "," || t.raw == "." ||
                t.raw == "|" || t.raw == "&" || t.raw == "?" ||
                t.raw == "(" || t.raw == ")" || t.raw == "->" ||
                t.raw == "#" || t.raw == "##" || t.raw == "[" ||
                t.raw == "]";
            if (!type_token)
                return false;
        }
        if (close_pos >= sig.size())
            return false;
        if (close_pos + 1 >= sig.size())
            return true;
        const Token &next = tokens[sig[close_pos + 1]];
        if (next.raw == "(" || next.raw == "{" || next.raw == "[" ||
            next.raw == "." || next.raw == ")" || next.raw == "]" ||
            next.raw == "}" || next.raw == "," || next.raw == ";" ||
            next.raw == "=" || next.raw == ":" || next.raw == "?" ||
            next.raw == "->" || next.raw == "|" || next.raw == "&")
            return true;
        for (std::size_t i = sig[close_pos] + 1;
             i < sig[close_pos + 1]; ++i) {
            if (tokens[i].kind == TokenKind::Newline)
                return true;
        }
        return false;
    };
    std::unordered_set<std::size_t> fallback_opens;
    for (std::size_t k = 0; k < sig.size(); ++k) {
        if (tokens[sig[k]].raw == "<" && fallback_open(k))
            fallback_opens.insert(sig[k]);
    }

    std::vector<Token> marked;
    marked.reserve(tokens.size());
    Token prev;
    Token prev2;
    int depth = 0;
    auto note_sig = [&](const Token &token) {
        prev2 = prev;
        prev = token;
    };
    for (std::size_t token_index = 0; token_index < tokens.size();
         ++token_index) {
        const Token &token = tokens[token_index];
        if (is_trivia(token.kind)) {
            marked.push_back(token);
            continue;
        }
        if (token.raw == "<") {
            bool declaration = prev.kind == TokenKind::Word &&
                               prev2.kind == TokenKind::Word &&
                               is_decl_keyword(prev2.raw);
            bool known = prev.kind == TokenKind::Word &&
                         generic_names.count(prev.raw) != 0;
            if (depth > 0 || declaration || known ||
                fallback_opens.count(token_index) != 0) {
                Token open = token;
                open.generic_open = true;
                marked.push_back(open);
                note_sig(open);
                ++depth;
                continue;
            }
        }
        int closes = 0;
        if (depth > 0) {
            while (closes < (int)token.raw.size() &&
                   token.raw[(std::size_t)closes] == '>')
                ++closes;
        }
        if (closes == 0) {
            marked.push_back(token);
            note_sig(token);
            continue;
        }
        /* A run of `>` tokens may also carry a trailing `=` when the source
         * is written compactly (`Box<int>=...`).  Split it so the formatter
         * can put normal assignment spacing after the closing angles. */
        const int take = closes < depth ? closes : depth;
        if (take == closes && closes == (int)token.raw.size()) {
            Token close = token;
            close.generic_close = true;
            marked.push_back(close);
            note_sig(close);
            depth -= closes;
            continue;
        }
        Token close = token;
        close.raw.assign((std::size_t)take, '>');
        close.generic_close = true;
        marked.push_back(close);
        note_sig(close);
        depth -= take;
        Token rest = token;
        rest.raw = token.raw.substr((std::size_t)take);
        rest.space_before = false;
        rest.generic_close = false;
        marked.push_back(rest);
        note_sig(rest);
    }
    tokens.swap(marked);
}

bool is_open(const std::string &text) {
    return text == "(" || text == "[" || text == "{";
}

bool is_close(const std::string &text) {
    return text == ")" || text == "]" || text == "}";
}

bool is_atom(const Token &token) {
    return token.kind == TokenKind::Word ||
           token.kind == TokenKind::Number ||
           token.kind == TokenKind::String ||
           token.kind == TokenKind::Char || is_close(token.raw);
}

bool is_assignment(const std::string &text) {
    return text == "=" || text == "+=" || text == "-=" || text == "*=" ||
           text == "/=" || text == "%=" || text == "&=" || text == "|=" ||
           text == "^=" || text == "<<=" || text == ">>=" ||
           text == ">>>=" || text == "**=";
}

bool is_pair_operator(const std::string &text) {
    return is_assignment(text) || text == "+" || text == "-" ||
           text == "*" || text == "/" || text == "%" || text == "&" ||
           text == "|" || text == "^" || text == "<<" || text == ">>" ||
           text == ">>>" || text == "**" ||
           text == "==" || text == "!=" || text == "<>" || text == "<" ||
           text == ">" || text == "<=" || text == ">=" || text == "&&" ||
           text == "||" || text == "|>" || text == "=>" || text == "->" ||
           text == "##";
}

bool is_prefix_candidate(const std::string &text) {
    return text == "+" || text == "-" || text == "!" || text == "~" ||
           text == "++" || text == "--" || text == "@" || text == "$";
}

bool is_join_word(const std::string &text) {
    return text == "else" || text == "while" || text == "in" ||
           text == "is" || text == "as" || text == "from" ||
           text == "on" || text == "and" || text == "or" ||
           text == "not";
}

bool is_word_operator(const std::string &text) {
    return text == "and" || text == "or" || text == "not" ||
           text == "in";
}

bool is_control_keyword(const std::string &text) {
    return text == "if" || text == "else" || text == "while" ||
           text == "for" || text == "switch" || text == "match" ||
           text == "do" || text == "case";
}

bool should_space(const Token &prev, const Token &cur, bool expect_operand,
                  bool prev_unary, bool ternary_pending) {
    const std::string &p = prev.raw;
    const std::string &c = cur.raw;

    if (prev_unary)
        return false;
    if (cur.generic_open || prev.generic_open)
        return false;
    if (cur.generic_close)
        return false;
    if (prev.generic_close) {
        if (c == "(" || c == "[" || c == "." || c == "::" || c == "?")
            return false;
        if (c == "{")
            return true;
        if (is_pair_operator(c))
            return true;
        return cur.space_before;
    }
    if (c == "," || c == ";" || c == ")" || c == "]" || c == "." ||
        c == "::" || c == "++" || c == "--")
        return false;
    if (p == "(" || p == "[" || p == "." || p == "::" || p == "@" ||
        p == "$" || p == "..." || p == "..")
        return false;
    if (c == "(" && prev.kind == TokenKind::Word)
        return is_control_keyword(p) || is_word_operator(p);
    if (c == "[" &&
        (prev.kind == TokenKind::Word || prev.kind == TokenKind::Number ||
         p == ")" || p == "]"))
        return is_word_operator(p);
    if (c == "?" || p == "?")
        return cur.space_before;
    if (c == ":")
        return ternary_pending;
    if (p == ":")
        return true;
    if (c == "{")
        return true;
    if (c == "}")
        return p == ";";
    if (p == "{")
        return c != "}";
    if (p == "," || p == ";")
        return true;
    if (is_close(p))
        return is_join_word(c) || is_pair_operator(c);
    if (is_pair_operator(c))
        return !expect_operand ? true : cur.space_before;
    if (is_pair_operator(p))
        return true;
    if (is_atom(prev) && is_atom(cur))
        return true;
    return cur.space_before;
}

std::string render_tokens(const std::vector<Token> &code) {
    std::string out;
    bool expect_operand = true;
    bool prev_unary = false;
    std::vector<bool> operand_stack;
    const Token *prev = NULL;
    bool ternary_pending = false;
    bool import_brace_pending = false;
    bool in_import_selection = false;

    for (std::size_t i = 0; i < code.size(); ++i) {
        const Token &cur = code[i];
        const bool compact_braces =
            in_import_selection && prev &&
            (prev->raw == "{" || cur.raw == "}");
        if (prev && !compact_braces &&
            should_space(*prev, cur, expect_operand, prev_unary,
                         ternary_pending))
            out.push_back(' ');
        out += cur.raw;

        if (cur.raw == "import" && i + 1 < code.size() &&
            code[i + 1].raw == "{") {
            import_brace_pending = true;
        } else if (import_brace_pending && cur.raw == "{") {
            in_import_selection = true;
            import_brace_pending = false;
        } else if (in_import_selection && cur.raw == "}") {
            in_import_selection = false;
        }

        if (cur.raw == "?") {
            ternary_pending = true;
        } else if (cur.raw == ":" && ternary_pending) {
            ternary_pending = false;
        } else if (cur.raw == ";" || cur.raw == "{" || cur.raw == "}") {
            ternary_pending = false;
        }

        if (cur.generic_open) {
            operand_stack.push_back(expect_operand);
            expect_operand = true;
            prev_unary = false;
        } else if (cur.generic_close) {
            expect_operand = false;
            if (!operand_stack.empty()) {
                expect_operand = operand_stack.back();
                operand_stack.pop_back();
            }
            prev_unary = false;
        } else if (is_open(cur.raw)) {
            operand_stack.push_back(expect_operand);
            expect_operand = true;
            prev_unary = false;
        } else if (is_close(cur.raw)) {
            expect_operand = false;
            if (!operand_stack.empty()) {
                expect_operand = operand_stack.back();
                operand_stack.pop_back();
            }
            prev_unary = false;
        } else if (cur.kind == TokenKind::Symbol &&
                   is_pair_operator(cur.raw)) {
            bool postfix = !expect_operand &&
                           (cur.raw == "++" || cur.raw == "--");
            prev_unary = expect_operand && is_prefix_candidate(cur.raw);
            expect_operand = !postfix;
        } else if (cur.kind == TokenKind::Symbol &&
                   is_prefix_candidate(cur.raw)) {
            prev_unary = expect_operand;
            expect_operand = true;
        } else {
            expect_operand = false;
            prev_unary = false;
        }
        prev = &cur;
    }
    return out;
}

std::vector<Line> split_lines(const std::vector<Token> &tokens) {
    std::vector<Line> lines;
    Line current;
    bool block_comment_just_ended = false;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const Token &token = tokens[i];
        if (block_comment_just_ended) {
            block_comment_just_ended = false;
            /* The newline that terminates the comment line is the line break,
             * not an extra empty line after the block comment. */
            if (token.kind == TokenKind::Newline)
                continue;
        }
        switch (token.kind) {
            case TokenKind::Whitespace:
                break;
            case TokenKind::Newline:
                lines.push_back(current);
                current = Line{};
                break;
            case TokenKind::Shebang: {
                Line shebang_line;
                shebang_line.shebang = true;
                shebang_line.tokens.push_back(token);
                lines.push_back(shebang_line);
                break;
            }
            case TokenKind::BlockComment: {
                if (!current.tokens.empty())
                    lines.push_back(current);
                current = Line{};
                Line comment_line;
                comment_line.block_comment = true;
                comment_line.tokens.push_back(token);
                lines.push_back(comment_line);
                block_comment_just_ended = true;
                break;
            }
            default:
                current.tokens.push_back(token);
                break;
        }
    }
    if (!current.tokens.empty())
        lines.push_back(current);
    return lines;
}

const Token *first_code(const Line &line) {
    for (const Token &token : line.tokens) {
        if (is_trivia(token.kind))
            continue;
        return &token;
    }
    return NULL;
}

const Token *last_code(const Line &line) {
    for (std::size_t i = line.tokens.size(); i > 0; --i) {
        const Token &token = line.tokens[i - 1];
        if (is_trivia(token.kind))
            continue;
        return &token;
    }
    return NULL;
}

bool line_opens_body(const Line &line) {
    const Token *first = first_code(line);
    return first && first->raw == "{";
}

bool line_is_close_brace(const Line &line) {
    const Token *first = first_code(line);
    if (!first || first->raw != "}")
        return false;
    for (const Token &token : line.tokens) {
        if (is_trivia(token.kind))
            continue;
        if (token.raw != "}")
            return false;
    }
    return true;
}

/* Only a completed header may take a body brace on the next line.  Requiring
 * a `)` / `do` / `->` / word tail avoids swallowing braces that belong to a
 * multi-line expression (e.g. `let x =\n{ ... }`). */
bool line_ends_header(const Line &line) {
    const Token *last = last_code(line);
    if (!last)
        return false;
    if (last->raw == ")" || last->raw == "do" || last->raw == "->")
        return true;
    return last->kind == TokenKind::Word;
}

std::vector<const Token *> code_tokens(const Line &line) {
    std::vector<const Token *> code;
    for (const Token &token : line.tokens) {
        if (is_trivia(token.kind))
            continue;
        code.push_back(&token);
    }
    return code;
}

bool line_has_comment(const Line &line) {
    for (const Token &token : line.tokens) {
        if (token.kind == TokenKind::Comment ||
            token.kind == TokenKind::BlockComment)
            return true;
    }
    return false;
}

bool is_expression_end_word(const std::string &text) {
    static const char *const excluded[] = {
        "let",    "const",  "return", "yield",  "break",  "continue",
        "if",     "else",   "while",  "for",    "do",     "func",
        "macro",  "postfix", "struct", "enum", "proto", "import", "export",
        "from",   "in",     "is",     "as",     "match",  "case",
        "switch", "throw",  "defer",  "launch", "await",  "and",
        "or",     "not",
    };
    for (const char *word : excluded) {
        if (text == word)
            return false;
    }
    return true;
}

bool token_ends_expression(const Token &token) {
    if (is_close(token.raw))
        return true;
    switch (token.kind) {
        case TokenKind::Word:
            return is_expression_end_word(token.raw);
        case TokenKind::Number:
        case TokenKind::String:
        case TokenKind::Char:
            return true;
        default:
            return false;
    }
}

bool line_ends_with_on(const Line &line) {
    std::vector<const Token *> code = code_tokens(line);
    if (code.size() < 2)
        return false;
    const Token &last = *code.back();
    return last.kind == TokenKind::Word && last.raw == "on" &&
           token_ends_expression(*code[code.size() - 2]);
}

bool line_starts_with_error(const Line &line) {
    std::vector<const Token *> code = code_tokens(line);
    return code.size() >= 2 && code[0]->kind == TokenKind::Word &&
           code[0]->raw == "error" && code[1]->kind == TokenKind::Symbol &&
           code[1]->raw == "(";
}

/* The language lexer only recognizes `on error` when both words are on the
 * same physical line.  Merge a line break made only of whitespace so the
 * formatter can repair that spelling.  Comments stop the merge: their line
 * position is meaningful to the user and is preserved verbatim. */
std::vector<Line> compact_on_error_lines(const std::vector<Line> &lines) {
    std::vector<Line> out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        Line line = lines[i];
        if (line_ends_with_on(line) && !line_has_comment(line)) {
            std::size_t next = i + 1;
            while (next < lines.size() && lines[next].tokens.empty())
                ++next;
            if (next < lines.size() && !line_has_comment(lines[next]) &&
                line_starts_with_error(lines[next])) {
                line.tokens.insert(line.tokens.end(),
                                   lines[next].tokens.begin(),
                                   lines[next].tokens.end());
                i = next;
            }
        }
        out.push_back(line);
    }
    return out;
}

/* Keep braces compact: `{` belongs to the header line and `}` joins a
 * following `else` or `while`, so C-style brace-only lines become K&R style. */
std::vector<Line> compact_brace_lines(const std::vector<Line> &lines) {
    std::vector<Line> out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        Line line = lines[i];
        if (!line.shebang && line_opens_body(line) && !out.empty()) {
            Line &prev = out.back();
            if (!prev.shebang && !line_has_comment(prev) &&
                line_ends_header(prev)) {
                prev.tokens.insert(prev.tokens.end(), line.tokens.begin(),
                                   line.tokens.end());
                continue;
            }
        }
        if (!line.shebang && line_is_close_brace(line) &&
            !line_has_comment(line)) {
            std::size_t next = i + 1;
            while (next < lines.size() && lines[next].tokens.empty())
                ++next;
            if (next < lines.size() && !line_has_comment(lines[next])) {
                const Token *first = first_code(lines[next]);
                if (first && (first->raw == "else" || first->raw == "while")) {
                    line.tokens.insert(line.tokens.end(),
                                       lines[next].tokens.begin(),
                                       lines[next].tokens.end());
                    i = next;
                }
            }
        }
        out.push_back(line);
    }
    return out;
}

std::size_t display_width(const std::string &text) {
    return unicode_ident::display_width(text.data(), text.size());
}

enum class WrapSeparator {
    None,
    Comma,
    Semicolon,
};

/* A `{` is wrappable when it is a dict/collection literal expression or a
 * `do { ... }` block.  Headers and ordinary statement bodies keep their
 * existing one-line shape. */
WrapSeparator brace_wrap_separator(const std::vector<Token> &code,
                                   std::size_t open) {
    if (open == 0)
        return WrapSeparator::None;
    const Token &prev = code[open - 1];
    if (prev.raw == "do")
        return WrapSeparator::Semicolon;
    if (prev.raw == "->" || is_control_keyword(prev.raw) ||
        is_close(prev.raw) || prev.raw == ";" || prev.raw == "{" ||
        prev.raw == "}")
        return WrapSeparator::None;
    if (prev.kind == TokenKind::Word && prev.raw != "return" &&
        prev.raw != "yield")
        return WrapSeparator::None;
    return WrapSeparator::Comma;
}

WrapSeparator open_wrap_separator(const std::vector<Token> &code,
                                  std::size_t open) {
    const std::string &raw = code[open].raw;
    if (raw == "(" || raw == "[")
        return WrapSeparator::Comma;
    if (raw == "{")
        return brace_wrap_separator(code, open);
    return WrapSeparator::None;
}

std::size_t find_matching_close(const std::vector<Token> &code,
                                std::size_t open) {
    int depth = 0;
    for (std::size_t i = open; i < code.size(); ++i) {
        if (is_open(code[i].raw)) {
            ++depth;
        } else if (is_close(code[i].raw)) {
            --depth;
            if (depth == 0)
                return i;
        }
    }
    return code.size();
}

std::vector<std::size_t> collect_break_points(const std::vector<Token> &code,
                                              std::size_t open,
                                              std::size_t close,
                                              WrapSeparator separator) {
    std::vector<std::size_t> breaks;
    if (open >= close || close == code.size())
        return breaks;
    breaks.push_back(open);
    int depth = 0;
    for (std::size_t i = open + 1; i < close; ++i) {
        if (is_open(code[i].raw)) {
            ++depth;
            continue;
        }
        if (is_close(code[i].raw)) {
            --depth;
            continue;
        }
        if (depth != 0 || code[i].kind != TokenKind::Symbol)
            continue;
        bool is_break =
            separator == WrapSeparator::Comma ? code[i].raw == ","
                                              : code[i].raw == ";";
        /* A trailing comma must not create an empty segment before `)`, but a
         * trailing `;` should leave `}` on its own line in a `do` block. */
        bool trailing_separator = i + 1 == close;
        if (is_break &&
            (!trailing_separator ||
             separator == WrapSeparator::Semicolon))
            breaks.push_back(i);
    }
    if (close < code.size())
        breaks.push_back(close);
    return breaks;
}

struct WrapCandidate {
    std::size_t open = 0;
    std::size_t close = 0;
    WrapSeparator separator = WrapSeparator::None;
    std::vector<std::size_t> breaks;
};

WrapCandidate find_wrap_candidate(const std::vector<Token> &code) {
    for (std::size_t i = 0; i < code.size(); ++i) {
        WrapSeparator separator = open_wrap_separator(code, i);
        if (separator == WrapSeparator::None)
            continue;
        std::size_t close = find_matching_close(code, i);
        if (close == code.size())
            continue;
        std::vector<std::size_t> breaks =
            collect_break_points(code, i, close, separator);
        /* `open` + at least one real separator + `close`.  Empty groups and
         * single-item groups must not be split just to meet the width. */
        if (breaks.size() >= 3)
            return WrapCandidate{i, close, separator, breaks};
    }
    return WrapCandidate{};
}

bool split_line_for_wrap(const Line &line, std::vector<Line> &segments) {
    std::vector<Token> code;
    std::vector<Token> comments;
    for (const Token &token : line.tokens) {
        if (token.kind == TokenKind::Comment)
            comments.push_back(token);
        else
            code.push_back(token);
    }

    WrapCandidate candidate = find_wrap_candidate(code);
    if (candidate.breaks.empty())
        return false;

    segments.clear();
    std::size_t start = 0;
    for (std::size_t end : candidate.breaks) {
        Line segment;
        /* Everything after the matching closer belongs to the same physical
         * line (e.g. the `;` in `call(a, b);`).  Never strand it on a line of
         * its own: that would break statement parsing. */
        std::size_t last = end == candidate.close ? code.size() - 1 : end;
        for (std::size_t i = start; i <= last && i < code.size(); ++i)
            segment.tokens.push_back(code[i]);
        if (!segment.tokens.empty())
            segments.push_back(segment);
        if (end == candidate.close) {
            start = code.size();
            break;
        }
        start = end + 1;
    }
    if (start < code.size()) {
        Line segment;
        for (std::size_t i = start; i < code.size(); ++i)
            segment.tokens.push_back(code[i]);
        if (!segment.tokens.empty())
            segments.push_back(segment);
    }
    if (segments.size() < 2)
        return false;
    for (const Token &token : comments)
        segments.back().tokens.push_back(token);
    return true;
}

/* Wrap only at separators inside delimiters, where line breaks are trivia.
 * Each segment is processed again so nested literals can wrap independently. */
std::vector<Line> wrap_long_lines(const std::vector<Line> &lines,
                                  std::size_t max_width) {
    if (max_width == 0)
        return lines;

    std::vector<Line> pending(lines.rbegin(), lines.rend());
    std::vector<Line> out;
    int depth = 0;
    while (!pending.empty()) {
        Line line = pending.back();
        pending.pop_back();
        if (line.shebang || line.block_comment || line.tokens.empty()) {
            out.push_back(line);
            continue;
        }

        std::vector<Token> code;
        std::string comment;
        bool has_comment = false;
        for (const Token &token : line.tokens) {
            if (token.kind == TokenKind::Comment) {
                comment = token.raw;
                has_comment = true;
            } else {
                code.push_back(token);
            }
        }

        int leading_closers = 0;
        for (const Token &token : code) {
            if (!is_close(token.raw))
                break;
            ++leading_closers;
        }
        int line_indent = std::max(0, depth - leading_closers);
        std::size_t width = (std::size_t)line_indent * 2 +
                            display_width(render_tokens(code));
        if (!comment.empty())
            width += 2 + display_width(comment);

        /* A `//` comment is pinned to the end of its physical line.  Moving
         * it to a wrapped segment would change its line relationship. */
        if (width > max_width && !has_comment) {
            std::vector<Line> segments;
            if (split_line_for_wrap(line, segments)) {
                for (std::vector<Line>::reverse_iterator it = segments.rbegin();
                     it != segments.rend(); ++it)
                    pending.push_back(*it);
                continue;
            }
        }

        out.push_back(line);
        int net = 0;
        for (const Token &token : code) {
            if (is_open(token.raw))
                ++net;
            else if (is_close(token.raw))
                --net;
        }
        depth = std::max(0, depth + net);
    }
    return out;
}

std::string with_newlines(const std::string &text, const char *newline) {
    if (std::strcmp(newline, "\n") == 0)
        return text;
    std::string out;
    for (char c : text) {
        if (c == '\n')
            out += newline;
        else
            out.push_back(c);
    }
    return out;
}

bool semantic_equal(const std::vector<Token> &a, const std::vector<Token> &b,
                    std::string &error) {
    std::vector<Token> filtered_a;
    std::vector<Token> filtered_b;
    std::vector<std::string> comments_a;
    std::vector<std::string> comments_b;
    std::vector<std::string> shebangs_a;
    std::vector<std::string> shebangs_b;

    for (const Token &token : a) {
        if (token.kind == TokenKind::Comment ||
            token.kind == TokenKind::BlockComment)
            comments_a.push_back(token.raw);
        else if (token.kind == TokenKind::Shebang)
            shebangs_a.push_back(token.raw);
        else if (!is_trivia(token.kind))
            filtered_a.push_back(token);
    }
    for (const Token &token : b) {
        if (token.kind == TokenKind::Comment ||
            token.kind == TokenKind::BlockComment)
            comments_b.push_back(token.raw);
        else if (token.kind == TokenKind::Shebang)
            shebangs_b.push_back(token.raw);
        else if (!is_trivia(token.kind))
            filtered_b.push_back(token);
    }

    if (filtered_a.size() != filtered_b.size()) {
        error = "formatter would change the token stream";
        return false;
    }
    for (std::size_t i = 0; i < filtered_a.size(); ++i) {
        if (filtered_a[i].kind != filtered_b[i].kind ||
            filtered_a[i].raw != filtered_b[i].raw) {
            error = "formatter would change token '" + filtered_a[i].raw +
                    "' to '" + filtered_b[i].raw + "'";
            return false;
        }
    }
    if (comments_a != comments_b || shebangs_a != shebangs_b) {
        error = "formatter would change comments or shebang";
        return false;
    }
    return true;
}

} // namespace

bool format_source(const std::string &source, std::string &formatted,
                   std::string &error, const FormatOptions &options) {
    std::vector<Token> tokens;
    if (!tokenize(source, tokens, error))
        return false;
    mark_generic_angles(tokens);

    std::size_t crlf_count = 0;
    std::size_t lf_count = 0;
    for (std::size_t i = 0; i < source.size(); ++i) {
        if (source[i] != '\n')
            continue;
        if (i > 0 && source[i - 1] == '\r')
            ++crlf_count;
        else
            ++lf_count;
    }
    const char *newline = crlf_count > 0 && crlf_count >= lf_count
                              ? "\r\n"
                              : "\n";

    std::vector<Line> lines =
        compact_brace_lines(compact_on_error_lines(split_lines(tokens)));
    std::vector<Line> normalized;
    for (Line &line : lines) {
        bool empty = line.tokens.empty();
        if (empty && (normalized.empty() || normalized.back().tokens.empty()))
            continue;
        normalized.push_back(line);
    }
    normalized = wrap_long_lines(normalized, options.max_width);

    std::string output;
    int depth = 0;
    for (const Line &line : normalized) {
        if (line.shebang) {
            output += line.tokens.front().raw;
            output += newline;
            continue;
        }
        if (line.block_comment) {
            output.append((std::size_t)depth * 2, ' ');
            output += with_newlines(line.tokens.front().raw, newline);
            output += newline;
            continue;
        }
        if (line.tokens.empty()) {
            output += newline;
            continue;
        }

        std::vector<Token> code;
        std::string comment;
        bool has_comment = false;
        for (const Token &token : line.tokens) {
            if (token.kind == TokenKind::Comment) {
                comment = token.raw;
                has_comment = true;
            } else {
                code.push_back(token);
            }
        }

        int leading_closers = 0;
        for (const Token &token : code) {
            if (!is_close(token.raw))
                break;
            ++leading_closers;
        }
        int line_indent = std::max(0, depth - leading_closers);
        int net = 0;
        for (const Token &token : code) {
            if (is_open(token.raw))
                ++net;
            else if (is_close(token.raw))
                --net;
        }
        depth = std::max(0, depth + net);

        output.append((std::size_t)line_indent * 2, ' ');
        output += render_tokens(code);
        if (has_comment) {
            if (!code.empty())
                output += "  ";
            output += comment;
        }
        output += newline;
    }

    std::vector<Token> output_tokens;
    std::string output_error;
    if (!tokenize(output, output_tokens, output_error)) {
        error = "formatted output cannot be tokenized: " + output_error;
        return false;
    }
    mark_generic_angles(output_tokens);
    if (!semantic_equal(tokens, output_tokens, error))
        return false;

    formatted = output;
    return true;
}

} // namespace formatter
} // namespace ski

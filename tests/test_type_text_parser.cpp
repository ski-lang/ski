#include "type_text_parser.h"

#include "static_type.h"
#include "symbol.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>

using ski::typecheck::parse_type_list_text;
using ski::typecheck::type_from_constraint;
using ski::typecheck::type_display;

static int failures = 0;

static void expect(bool condition, const char *message) {
    if (condition)
        return;
    std::fprintf(stderr, "FAIL: %s\n", message);
    ++failures;
}

static void free_types(std::vector<struct type_constraint *> &types) {
    for (struct type_constraint *type : types)
        free_type_constraint(type);
    types.clear();
}

static void check(const char *text, const char *expected,
                  bool allow_named_generic = false) {
    std::vector<struct type_constraint *> types;
    std::string error;
    bool ok = parse_type_list_text(text, "test.ski", types, error,
                                   allow_named_generic);
    if (!ok) {
        std::fprintf(stderr, "FAIL: parse %s: %s\n", text, error.c_str());
        ++failures;
        free_types(types);
        return;
    }
    expect(types.size() == 1, "expected one parsed type");
    if (types.size() == 1) {
        const char *display = type_display(type_from_constraint(types[0]));
        if (std::strcmp(display, expected) != 0) {
            std::fprintf(stderr, "FAIL: %s -> %s, expected %s\n", text,
                         display, expected);
            ++failures;
        }
    }
    free_types(types);
}

static void check_list(const char *text, size_t expected_count) {
    std::vector<struct type_constraint *> types;
    std::string error;
    bool ok = parse_type_list_text(text, "test.ski", types, error);
    expect(ok, "type list should parse");
    expect(types.size() == expected_count, "unexpected type count");
    free_types(types);
}

static bool contains_type_var(const ski::typecheck::TypeNode *node) {
    if (!node)
        return false;
    if (node->kind == TYPE_VAR)
        return true;
    for (const ski::typecheck::TypeNode *arg : node->args) {
        if (contains_type_var(arg))
            return true;
    }
    return contains_type_var(node->rest);
}

static void check_type_vars(
    const char *text, const std::unordered_set<std::string> &vars) {
    std::vector<struct type_constraint *> types;
    std::string error;
    bool ok =
        parse_type_list_text(text, "test.ski", types, error, false, &vars);
    expect(ok, "type text with variables should parse");
    if (ok && types.size() == 1) {
        const ski::typecheck::TypeNode *node =
            type_from_constraint(types[0]);
        expect(contains_type_var(node),
               "expected a nested type variable");
    }
    free_types(types);
}

static void check_error(const char *text) {
    std::vector<struct type_constraint *> types;
    std::string error;
    bool ok = parse_type_list_text(text, "test.ski", types, error);
    if (ok)
        std::fprintf(stderr, "FAIL: invalid type accepted: %s\n", text);
    expect(!ok, "invalid type text should fail");
    if (error.empty())
        std::fprintf(stderr, "FAIL: invalid type without error: %s\n", text);
    expect(!error.empty(), "invalid type text should report an error");
    free_types(types);
}

int main() {
    check("int", "int");
    check("string", "string");
    check("Foo", "Foo");
    check("pkg.Foo", "pkg.Foo");
    check("list[int]", "list[int]");
    check("dict[string, list[int]]", "dict[string, list[int]]");
    check("list<int>", "list[int]");
    check("dict<string, list<int>>", "dict[string, list[int]]");
    check("Box<dict<string, list<int>>>", "Box[dict[string, list[int]]]", true);
    check("list[int]?", "list[int]?");
    check("Box[int]?", "Box[int]?", true);
    check("ref Foo", "ref Foo");
    check("weak Foo", "weak Foo");
    check("(int, string) -> bool", "(int, string) -> bool");
    check("(list[int]) -> dict[string, int]", "(list[int]) -> dict[string, int]");
    check("int | string", "union[int, string]");
    check("int | string | bool", "union[int, string, bool]");
    check("(int | string)?", "union[int, string, null]");
    check("int | string?", "union[int, string, null]");
    check("list[int | string]", "list[union[int, string]]");
    check("((int | string) -> bool)", "(union[int, string]) -> bool");
    check_list("int, string, bool", 3);
    check_list("int | string, bool", 2);
    check_list("/* comment */ int, // line\n string", 2);

    check_type_vars("list[T]", {"T"});
    check_type_vars("dict[string, list[U]]", {"U"});

    check_error("");
    check_error("list[]");
    check_error("list[int");
    check_error("int string");
    check_error("(int -> bool");
    check_error("(int, string)");

    if (failures == 0)
        std::printf("ok\n");
    return failures == 0 ? 0 : 1;
}

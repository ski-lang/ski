"""Smoke tests for the extras/test framework prototype."""

from harness import check


def run_cases():
    check(
        "test framework records failures",
        "import testing.test as t;\n"
        't.test("passes", func() { t.expect(1).to_equal(1); });\n'
        't.test("fails", func() { t.expect(1).to_equal(2); });\n'
        "std.console.write_line(str(t.finish()));\n",
        stdout_all=[
            "FAIL fails: expected 2, got 1",
            "failed: 1 failure(s), 2 case(s), 0 skipped",
            "1",
        ],
    )
    check(
        "test framework passes and skips",
        "import testing.test as t;\n"
        't.test("ok", func() { t.expect([1, 2]).to_contain(2); });\n'
        't.skip("later", func() { t.expect(0).to_equal(1); });\n'
        "std.console.write_line(str(t.finish()));\n",
        stdout_all=["ok: 1 case(s), 1 skipped", "0"],
    )
    check(
        "test framework catches errors",
        "import testing.test as t;\n"
        't.test("boom", func() { std.error.fail!("kaboom"); });\n'
        "std.console.write_line(str(t.finish()));\n",
        stdout_all=[
            "FAIL boom: unexpected error: kaboom",
            "failed: 1 failure(s), 1 case(s), 0 skipped",
        ],
    )
    check(
        "test framework fixtures",
        "import testing.test as t;\n"
        "let order = [];\n"
        't.group("g", func() {\n'
        '  t.before_each(func() { order = std.list.append(order, "before"); });\n'
        '  t.after_each(func() { order = std.list.append(order, "after"); });\n'
        '  t.test("a", func() { order = std.list.append(order, "body"); });\n'
        "});\n"
        't.test("order", func() { t.expect(order).to_equal(["before", "body", "after"]); });\n'
        "std.console.write_line(str(t.finish()));\n",
        stdout_all=["ok: 2 case(s), 0 skipped", "0"],
    )
    check(
        "test framework after_each runs on error",
        "import testing.test as t;\n"
        "let ran = false;\n"
        't.group("g", func() {\n'
        '  t.after_each(func() { ran = true; });\n'
        '  t.test("boom", func() { std.error.fail!("x"); });\n'
        "});\n"
        't.test("after", func() { t.expect(ran).to_be_true(); });\n'
        "std.console.write_line(str(t.finish()));\n",
        stdout_all=["FAIL g / boom: unexpected error: x",
                    "failed: 1 failure(s), 2 case(s), 0 skipped"],
    )
    check(
        "test framework length and close matchers",
        "import testing.test as t;\n"
        't.test("m", func() { t.expect([1, 2]).to_have_length(2);'
        " t.expect(1.0).to_close(1.05, 0.1); });\n"
        "std.console.write_line(str(t.finish()));\n",
        stdout_all=["ok: 1 case(s), 0 skipped", "0"],
    )
    check(
        "test framework groups",
        "import testing.test as t;\n"
        't.group("g", func() { t.test("x", func() { t.expect(1).to_equal(2); }); });\n'
        "std.console.write_line(str(t.finish()));\n",
        stdout_all=["FAIL g / x: expected 2, got 1"],
    )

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
        "test framework groups",
        "import testing.test as t;\n"
        't.group("g", func() { t.test("x", func() { t.expect(1).to_equal(2); }); });\n'
        "std.console.write_line(str(t.finish()));\n",
        stdout_all=["FAIL g / x: expected 2, got 1"],
    )

"""Smoke tests for the extras/testing framework prototype."""

import os
import subprocess
import tempfile

from harness import BIN, check


def write(path, source):
    with open(path, "w", encoding="utf-8") as handle:
        handle.write(source)


def run_runner(args):
    return subprocess.run([BIN, *args], capture_output=True, text=True,
                          timeout=120)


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
        "test framework before_all and after_all",
        "import testing.test as t;\n"
        "let order = [];\n"
        't.group("g", func() {\n'
        '  t.before_all(func() { order = std.list.append(order, "B"); });\n'
        '  t.after_all(func() { order = std.list.append(order, "A"); });\n'
        '  t.before_each(func() { order = std.list.append(order, "b"); });\n'
        '  t.after_each(func() { order = std.list.append(order, "a"); });\n'
        '  t.test("one", func() { order = std.list.append(order, "1"); });\n'
        '  t.test("two", func() { order = std.list.append(order, "2"); });\n'
        "});\n"
        't.test("order", func() {\n'
        '  t.expect(order).to_equal(["B", "b", "1", "a", "b", "2", "a", "A"]);\n'
        "});\n"
        "std.console.write_line(str(t.finish()));\n",
        stdout_all=["ok: 3 case(s), 0 skipped", "0"],
    )
    check(
        "test framework only runs selected cases",
        "import testing.test as t;\n"
        't.only("a", func() { t.expect(1).to_equal(1); });\n'
        't.test("b", func() { t.expect(1).to_equal(2); });\n'
        "std.console.write_line(str(t.finish()));\n",
        stdout_all=["ok: 1 case(s), 0 skipped", "0"],
    )
    check(
        "test framework result matchers",
        "import testing.test as t;\n"
        't.test("m", func() {\n'
        '  t.expect(std.result.capture(func() { return 1; })).to_be_ok();\n'
        '  t.expect(std.result.capture(func() '
        '{ std.error.fail!("x"); })).to_be_err();\n'
        '  t.expect({"a": 1}).to_contain("a");\n'
        "});\n"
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

    check(
        "test framework regex matcher",
        "import testing.test as t;\n"
        't.test("m", func() { t.expect("abc").to_match("a.c"); });\n'
        "std.console.write_line(str(t.finish()));\n",
        stdout_all=["ok: 1 case(s), 0 skipped", "0"],
    )

    with tempfile.TemporaryDirectory() as snap_tmp:
        source = ("import testing.test as t;\n"
                  't.test("s", func() { t.snapshot("v", {"a": 1}); });\n'
                  "std.console.write_line(str(t.finish()));\n")
        update_env = dict(os.environ, SKI_SNAPSHOT_DIR=snap_tmp,
                          SKI_UPDATE_SNAPSHOTS="1")
        check("test framework snapshot creates", source,
              stdout_all=["ok: 1 case(s), 0 skipped"], env=update_env)
        read_env = dict(os.environ, SKI_SNAPSHOT_DIR=snap_tmp)
        check("test framework snapshot matches", source,
              stdout_all=["ok: 1 case(s), 0 skipped"], env=read_env)
        check("test framework snapshot mismatch",
              source.replace('{"a": 1}', '{"a": 2}'),
              stdout_all=["snapshot v mismatch"], env=read_env)

    with tempfile.TemporaryDirectory() as snap_project:
        tests = os.path.join(snap_project, "tests")
        os.makedirs(tests)
        write(os.path.join(tests, "snap_test.ski"),
              "import testing.test as t;\n"
              't.test("s", func() { t.snapshot("x", [1, 2]); });\n'
              "std.sys.exit(t.finish());\n")
        update = run_runner(["test", "--update-snapshots", snap_project])
        assert update.returncode == 0, update.stdout + update.stderr
        again = run_runner(["test", snap_project])
        assert again.returncode == 0, again.stdout + again.stderr

    with tempfile.TemporaryDirectory() as tmp:
        tests = os.path.join(tmp, "tests")
        os.makedirs(tests)
        write(os.path.join(tests, "good_test.ski"),
              "import testing.test as t;\n"
              't.test("ok", func() { t.expect(1).to_equal(1); });\n'
              "std.sys.exit(t.finish());\n")
        write(os.path.join(tests, "bad_test.ski"),
              "import testing.test as t;\n"
              't.test("bad", func() { t.expect(1).to_equal(2); });\n'
              "std.sys.exit(t.finish());\n")
        write(os.path.join(tests, "slow_test.ski"),
              "import testing.test as t;\n"
              't.test("slow", func() { while (true) { } });\n'
              "std.sys.exit(t.finish());\n")

        listed = run_runner(["test", "--list", tmp])
        assert listed.returncode == 0, listed.stderr
        assert "good_test.ski" in listed.stdout
        assert "bad_test.ski" in listed.stdout

        filtered = run_runner(["test", "--filter", "good", tmp])
        assert filtered.returncode == 0, filtered.stdout + filtered.stderr
        assert "1 passed, 0 failed" in filtered.stdout

        jobs = run_runner(["test", "--jobs", "2", tmp])
        assert jobs.returncode == 2, jobs.stdout
        assert "--jobs" in jobs.stderr

        all_tests = run_runner(["test", "--timeout", "200", tmp])
        assert all_tests.returncode == 1, all_tests.stdout
        assert "1 passed, 2 failed" in all_tests.stdout
        assert "FAIL bad: expected 2, got 1" in all_tests.stdout
        assert "slow_test.ski (timeout)" in all_tests.stdout

        tap = run_runner(["test", "--timeout", "200", "--format", "tap", tmp])
        assert tap.returncode == 1, tap.stdout
        assert "TAP version 13" in tap.stdout
        assert "1..3" in tap.stdout

        json_out = run_runner(
            ["test", "--timeout", "200", "--format", "json", tmp])
        assert json_out.returncode == 1, json_out.stdout
        assert '"failed":2' in json_out.stdout
        assert '"ok":true' in json_out.stdout
        assert '"timeout":true' in json_out.stdout

        junit = run_runner(
            ["test", "--timeout", "200", "--format", "junit", tmp])
        assert junit.returncode == 1, junit.stdout
        assert "<failure" in junit.stdout
        assert 'tests="3"' in junit.stdout

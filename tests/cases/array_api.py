from harness import check


PREAMBLE = "import std;\n"


def run_cases():
    check(
        "array construct and inspect",
        PREAMBLE +
        'let a = std.array.new([1, -2, 32767], std.tensor.DType.I16);\n'
        "std.console.write_line(std.array.dtype_name(a));\n"
        "std.console.write_line(str(std.array.len(a)));\n"
        "std.console.write_line(str(std.array.to_list(a)));\n"
        "std.console.write_line(str(a.get(1)));\n",
        stdout_all=["i16", "3", "[1, -2, 32767]", "-2"],
    )
    check(
        "array int16 alias",
        PREAMBLE +
        'let a = std.array.new([1, 2], std.tensor.dtype_from_string("int16"));\n'
        "std.console.write_line(std.array.dtype_name(a));\n",
        stdout="i16",
    )
    check(
        "array set is value based",
        PREAMBLE +
        'let a = std.array.new([1, 2, 3], std.tensor.DType.I16);\n'
        "let b = a.set(1, 9);\n"
        "std.console.write_line(str(a.to_list()));\n"
        "std.console.write_line(str(b.to_list()));\n",
        stdout_all=["[1, 2, 3]", "[1, 9, 3]"],
    )
    check(
        "array batch set_many",
        PREAMBLE +
        'let a = std.array.new([1, 2, 3, 4], std.tensor.DType.I16);\n'
        "let b = a.set_many([0, 2, 2], [9, 7, 6]);\n"
        "std.console.write_line(str(a.to_list()));\n"
        "std.console.write_line(str(b.to_list()));\n"
        'let c = std.array.set_many(a, std.tensor.from_list([1, 3], '
        "std.tensor.DType.I32), [5, 8]);\n"
        "std.console.write_line(str(c.to_list()));\n",
        stdout_all=["[1, 2, 3, 4]", "[9, 2, 6, 4]", "[1, 5, 3, 8]"],
    )
    check(
        "array batch set_slice",
        PREAMBLE +
        'let a = std.array.new([1, 2, 3, 4], std.tensor.DType.I16);\n'
        "let b = a.set_slice(1, 3, [8, 9]);\n"
        "std.console.write_line(str(a.to_list()));\n"
        "std.console.write_line(str(b.to_list()));\n"
        "let values = std.array.new([6, 7], std.tensor.DType.I16);\n"
        "let c = std.array.set_slice(a, 0, 2, values);\n"
        "std.console.write_line(str(c.to_list()));\n",
        stdout_all=["[1, 2, 3, 4]", "[1, 8, 9, 4]", "[6, 7, 3, 4]"],
    )
    check(
        "array batch set_slice range check",
        PREAMBLE +
        'let a = std.array.new([1, 2, 3], std.tensor.DType.I16);\n'
        'let r = std.result.capture(func() { a.set_slice(2, 1, [9]); });\n'
        "std.console.write_line(std.error.kind(std.result.error(r)));\n",
        stdout="tensor.index",
    )
    check(
        "array zeros full slice astype copy",
        PREAMBLE +
        'let z = std.array.zeros(4, std.tensor.DType.I16);\n'
        "std.console.write_line(std.array.dtype_name(z));\n"
        "std.console.write_line(str(z.to_list()));\n"
        'let f = std.array.full(3, 7, std.tensor.DType.I16);\n'
        "std.console.write_line(str(f.slice(1, 3).to_list()));\n"
        'let x = f.astype(std.tensor.DType.F32);\n'
        "std.console.write_line(std.array.dtype_name(x));\n"
        "std.console.write_line(str(x.to_list()));\n"
        "let c = f.copy();\n"
        "std.console.write_line(str(c.to_list()));\n",
        stdout_all=["i16", "[0, 0, 0, 0]", "[7, 7]", "f32",
                    "[7.0, 7.0, 7.0]", "[7, 7, 7]"],
    )
    check(
        "array iteration returns scalar int and float",
        PREAMBLE +
        'let a = std.array.new([1, 2, 3], std.tensor.DType.I16);\n'
        "let total = 0;\n"
        "for (let x in a) { total += x; }\n"
        "std.console.write_line(str(total));\n"
        'let b = std.array.new([1.5, 2.5], std.tensor.DType.F32);\n'
        "let sum = 0.0;\n"
        "for (let y in b) { sum += y; }\n"
        "std.console.write_line(str(sum));\n",
        stdout_all=["6", "4.0"],
    )
    check(
        "array to_tensor preserves dtype",
        PREAMBLE +
        'let a = std.array.new([1, 2], std.tensor.DType.I16);\n'
        'let t = std.array.to_tensor(a);\n'
        "std.console.write_line(std.tensor.dtype_name(t));\n"
        "std.console.write_line(str(std.tensor.rank(t)));\n",
        stdout_all=["i16", "1"],
    )
    check(
        "array from_tensor rank check",
        PREAMBLE +
        'let r = std.result.capture(func() {\n'
        '  std.array.from_tensor(std.tensor.zeros([2, 2], std.tensor.DType.F64));\n'
        "});\n"
        "std.console.write_line(std.error.kind(std.result.error(r)));\n",
        stdout="tensor.rank",
    )
    check(
        "array rejects complex dtype",
        PREAMBLE +
        'let r = std.result.capture(func() {\n'
        '  std.array.new([1, 2], std.tensor.DType.C64);\n'
        "});\n"
        "std.console.write_line(std.error.kind(std.result.error(r)));\n",
        stdout="tensor.unsupported_dtype",
    )
    check(
        "array negative size",
        PREAMBLE +
        'let r = std.result.capture(func() {\n'
        '  std.array.zeros(-1, std.tensor.DType.I16);\n'
        "});\n"
        "std.console.write_line(std.error.kind(std.result.error(r)));\n",
        stdout="tensor.shape",
    )
    check(
        "array index out of range",
        PREAMBLE +
        'let a = std.array.new([1, 2], std.tensor.DType.I16);\n'
        'let r = std.result.capture(func() { a.get(2); });\n'
        "std.console.write_line(std.error.kind(std.result.error(r)));\n",
        stdout="tensor.index",
    )
    check(
        "array i16 overflow",
        PREAMBLE + 'std.array.new([32768], std.tensor.DType.I16);\n',
        stderr="does not fit i16",
        code=1,
    )

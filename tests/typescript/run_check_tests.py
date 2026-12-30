#!/usr/bin/env python3
"""Run the type checker tests in check/<area>/<name>.<ext> against a tsc-compatible command.

usage: run_check_tests.py <command...> [--update] [--filter text] [-j N] [--show]

  --update       write the .out files from the output of the command (use the real tsc)
  --filter text  run only the tests whose path contains the text
  -j N           number of tests to run at the same time
  --show         print the output of each test

Test format:
  - Lines "// @name: value" at the top of a test set compiler options. They become flags.
  - A line "// @filename: a.ts" starts another file. Such a line belongs to no file. Text before
    the first such line also belongs to no file.
  - A test without such lines is one file, which has the name of the test. Its option lines stay.
  - All TypeScript files outside node_modules are roots. JavaScript files are roots if allowJs or
    checkJs is set. A test without a tsconfig.json gets one that lists them.
The .out file has the output of the command, then a line "exit N". In the output the test
directory is "/test", and the files of the standard library have no directory. Errors in them come
last: in the output of the command their place depends on the directory of the library.
"""
import concurrent.futures
import difflib
import json
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "check")
EXTENSIONS = (".ts", ".tsx", ".mts", ".cts", ".js", ".jsx", ".mjs", ".cjs")
OPTION = re.compile(r"^//\s*@(\w+)\s*:\s*(.*?)\s*$")
LIB_ERROR = re.compile(r"^lib\.[\w.]+\.d\.ts\(.*\n(?:[ \t].*\n)*", re.MULTILINE)
LIB_PATH = re.compile(r"[^\s'\"]*/(lib\.[\w.]+\.d\.ts)")
TIMEOUT = 60
# On GitHub's runners the compiler prints each error a second time, as an annotation.
ENVIRONMENT = {name: value for name, value in os.environ.items() if name != "GITHUB_ACTIONS"}


def out_path(test):
    for ext in (".d.ts",) + EXTENSIONS:
        if test.endswith(ext):
            return test[: -len(ext)] + ".out"
    raise ValueError(test)


def parse(test):
    """Returns the options and the files of a test."""
    with open(test, encoding="utf-8", newline="") as f:
        text = f.read()
    options, files, current, in_header = [], [], None, True
    for line in text.splitlines(keepends=True):
        match = OPTION.match(line.rstrip("\r\n"))
        if match and match.group(1).lower() == "filename":
            current = []
            files.append((match.group(2), current))
            in_header = False
        elif current is not None:
            current.append(line)
        elif match and in_header:
            options.append((match.group(1), match.group(2)))
        elif line.strip():
            in_header = False
    if not files:
        return options, [(os.path.basename(test), text)]
    return options, [(name, "".join(lines)) for name, lines in files]


def arguments(options, files):
    names = [name for name, _ in files]
    args = ["--noEmit", "--pretty", "false"]
    for name, value in options:
        args += ["--" + name, value]
    if "tsconfig.json" in names:
        return ["-p", "."] + args
    with_js = any(n.lower() in ("allowjs", "checkjs") and v == "true" for n, v in options)
    roots = [
        n for n in names
        if n.endswith(EXTENSIONS) and "node_modules/" not in n
        and (with_js or not n.endswith((".js", ".jsx", ".mjs", ".cjs")))
    ]
    # With a tsconfig.json there is no question which options are the defaults: "bun check" has its own ones without it.
    files.append(("tsconfig.json", json.dumps({"files": roots})))
    return ["-p", "."] + args


def run(command, test):
    """Returns the text that belongs in the .out file."""
    options, files = parse(test)
    args = arguments(options, files)
    with tempfile.TemporaryDirectory(prefix="check-") as tmp:
        tmp = os.path.realpath(tmp)
        for name, text in files:
            path = os.path.join(tmp, name)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", encoding="utf-8", newline="") as f:
                f.write(text)
        try:
            done = subprocess.run(
                command + args, cwd=tmp, env=ENVIRONMENT, stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=TIMEOUT)
        except subprocess.TimeoutExpired:
            return "timeout\nexit -1\n"
        output = done.stdout.decode("utf-8", "replace")
        # The compiler prints some paths in lower case if the file system ignores case.
        output = re.sub(re.escape(tmp), "/test", output, flags=re.IGNORECASE)
        output = LIB_PATH.sub(r"\1", output)
        if output and not output.endswith("\n"):
            output += "\n"
        output = LIB_ERROR.sub("", output) + "".join(LIB_ERROR.findall(output))
        return output + "exit %d\n" % done.returncode


def same(expected, actual):
    """The output must be equal. The exit codes must both be 0, or both be not 0."""
    expected_text, _, expected_code = expected.rstrip("\n").rpartition("exit ")
    actual_text, _, actual_code = actual.rstrip("\n").rpartition("exit ")
    return expected_text == actual_text and (expected_code == "0") == (actual_code == "0")


def find_tests(text):
    tests, outs = [], {}
    for folder, _, names in os.walk(ROOT):
        for name in names:
            path = os.path.join(folder, name)
            if not name.endswith(EXTENSIONS):
                continue
            out = out_path(path)
            if out in outs:
                sys.exit("two tests share one .out file: %s, %s" % (outs[out], path))
            outs[out] = path
            if text in os.path.relpath(path, ROOT):
                tests.append(path)
    return sorted(tests)


def main():
    command, update, show, text, jobs = [], False, False, "", os.cpu_count() or 4
    args = iter(sys.argv[1:])
    for arg in args:
        if arg == "--update":
            update = True
        elif arg == "--show":
            show = True
        elif arg == "--filter":
            text = next(args, "")
        elif arg == "-j":
            jobs = int(next(args, "1"))
        else:
            command.append(arg)
    if not command:
        sys.exit(__doc__)
    if os.path.exists(command[0]):
        command[0] = os.path.abspath(command[0])

    tests, passed = find_tests(text), 0
    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        for test, actual in zip(tests, pool.map(lambda t: run(command, t), tests)):
            name, out = os.path.relpath(test, ROOT), out_path(test)
            if show:
                print("== %s\n%s" % (name, actual), end="")
            if update:
                with open(out, "w", encoding="utf-8", newline="") as f:
                    f.write(actual)
                passed += 1
                continue
            expected = ""
            if os.path.exists(out):
                with open(out, encoding="utf-8", newline="") as f:
                    expected = f.read()
            if same(expected, actual):
                passed += 1
                continue
            print("FAIL %s" % name)
            diff = list(difflib.unified_diff(
                expected.splitlines(), actual.splitlines(), "expected", "actual", "", "", 1))
            print("\n".join(diff[:30]))
            if len(diff) > 30:
                print("... %d more lines" % (len(diff) - 30))
    print("%d/%d" % (passed, len(tests)))
    return 0 if passed == len(tests) else 1


if __name__ == "__main__":
    sys.exit(main())

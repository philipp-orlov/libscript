#!/usr/bin/env python3
"""TypeScript's own library files have no errors, whatever the compiler options are. libraryHasNoErrors (check.cpp) relies on
this. The file that is checked adds an empty "interface Array<T>" to them, so that the library files are checked too.

usage: library_errors.py <command...>
"""
import concurrent.futures
import os
import subprocess
import sys
import tempfile

SWITCHES = """allowJs allowUnreachableCode allowUnusedLabels checkJs declaration erasableSyntaxOnly exactOptionalPropertyTypes
experimentalDecorators isolatedModules noFallthroughCasesInSwitch noImplicitAny noImplicitOverride noImplicitReturns
noImplicitThis noPropertyAccessFromIndexSignature noUncheckedIndexedAccess noUncheckedSideEffectImports noUnusedLocals
noUnusedParameters stableTypeOrdering strict strictBindCallApply strictBuiltinIteratorReturn
strictFunctionTypes strictNullChecks strictPropertyInitialization useDefineForClassFields useUnknownInCatchVariables
verbatimModuleSyntax""".split()
YEARS = ["es5"] + [f"es{y}" for y in range(2015, 2027)] + ["esnext"]
HOSTS = ["", ",dom", ",dom,dom.iterable,dom.asynciterable", ",webworker", ",webworker,webworker.iterable,webworker.importscripts",
         ",dom,scripthost,decorators,decorators.legacy"]


def main():
    runs = [["--target", t] + s for t in ("es2015", "es2020", "esnext")
            for s in [[]] + [["--" + name, value] for name in SWITCHES for value in ("true", "false")]]
    runs += [["--target", "esnext", "--lib", year + host] for year in YEARS for host in HOSTS]
    with tempfile.TemporaryDirectory() as directory:
        with open(os.path.join(directory, "a.ts"), "w") as f:
            f.write("export {};\ndeclare global { interface Array<T> {} }\n")

        def run(flags):
            command = sys.argv[1:] + ["--noEmit", "--pretty", "false", "--module", "esnext", "--skipLibCheck", "false"] + flags + ["a.ts"]
            r = subprocess.run(command, cwd=directory, stdin=subprocess.DEVNULL, capture_output=True, text=True)
            return flags, r.returncode, r.stdout

        with concurrent.futures.ThreadPoolExecutor(os.cpu_count() // 2) as pool:
            bad = [r for r in pool.map(run, runs) if r[1]]
    for flags, _, output in bad:
        print(" ".join(flags), "|", output.split("\n")[0])
    print(f"{len(runs) - len(bad)}/{len(runs)}")
    sys.exit(bool(bad))


main()

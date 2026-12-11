// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// libscript -- run, check, compile and inspect a program in any language the
// build contains. The language comes from the file's extension or `--lang`.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <iostream>
#include <string>
#include <vector>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

#include "base/status.hpp"
#include "script/script.hpp"
#include "script/transpile.hpp"
#include "sys/file.hpp"
#if SCRIPT_ENGINE_TYPED
#include "script/internal/typed/bytecode.hpp"
#include "script/internal/typed/metadata.hpp"
#endif

namespace {

void usage()
{
    std::printf("libscript %s -- one engine, several languages (%s)\n\n", script::version(),
                [] {
                    std::string names;
                    for (script::Language l : script::supportedLanguages())
                        names += (names.empty() ? "" : ", ") + std::string(script::toString(l));
                    return names;
                }()
                    .c_str());
    std::puts("usage: libscript [options] <file> [args...]");
    std::puts("       libscript [options] -e <source>");
    std::puts("       libscript --lang <l>            a REPL for a dynamic language (Ctrl-D to leave)");
    std::puts("");
    std::puts("  --lang <cs|ts|js|py|c|cpp|lua>  the language, when the file name does not say");
    std::puts("  -e <source>        run the source given on the command line");
    std::puts("  --check            compile and report diagnostics, run nothing");
    std::puts("  -c <out.sxa>       compile a C#, C or C++ program to an assembly image");
    std::puts("  -r <in.sxa>        run a previously written image");
    std::puts("  --dump             disassemble every method of a C# assembly");
    std::puts("  --stats            print heap statistics when the program ends");
    std::puts("  --strict           TypeScript: strictNullChecks and noImplicitAny");
    std::puts("  --no-check         TypeScript: skip type checking");
    std::puts("  --no-eval          JavaScript: eval and new Function are errors, as in an embedding by default");
    std::puts("  --transpile        JavaScript, TypeScript: print the source as plain JavaScript (--transpile-min: minified)");
    std::puts("  --interpret        C#: no native code at all");
    std::puts("  --jit              C#: compile a method to native code once it gets hot (the default)");
    std::puts("  --native           C#: compile every method it can up front");
    std::puts("  --dump-native      with --jit or --native: print the machine code of what gets compiled");
    std::puts("  --stack <n>        maximum call depth (default 512)");
    std::puts("  --memory <mb>      heap ceiling in megabytes");
    std::puts("  --version          print the library version");
}

std::string readFile(const std::string& path)
{
    try {
        return sys::readWholeFile(path);
    } catch (const base::Error&) {
        std::fprintf(stderr, "libscript: cannot open '%s'\n", path.c_str());
        std::exit(2);
    }
}

void report(const script::CompileError& error)
{
    for (const script::Diagnostic& diagnostic : error.diagnostics())
        std::fprintf(stderr, "%s\n", diagnostic.toString().c_str());
}

void report(const script::Exception& error)
{
    std::fprintf(stderr, "Unhandled exception: %s\n", error.what());
    if (!error.stack().empty())
        std::fputs(error.stack().c_str(), stderr);
}

void printStats(script::Context& ctx)
{
    const script::Context::Stats s = ctx.stats();
    std::fprintf(stderr,
                 "heap %llu bytes, %llu objects, %llu strings, %llu gc runs, %llu pooled, "
                 "backend %s, %llu methods native (%llu bytes), %llu jobs pending\n",
                 (unsigned long long)s.heapBytes, (unsigned long long)s.liveObjects,
                 (unsigned long long)s.liveStrings, (unsigned long long)s.gcRuns,
                 (unsigned long long)s.reservedBytes, ctx.jitBackend(),
                 (unsigned long long)s.methodsCompiled, (unsigned long long)s.nativeCodeBytes,
                 (unsigned long long)s.pendingJobs);
}

void printResult(const script::Value& result)
{
    if (!result.isNullish())
        std::printf("%s\n", result.inspect().c_str());
}

int repl(script::Context& ctx, script::Language language)
{
    std::printf("libscript %s (%s) -- Ctrl-D to exit\n", script::version(),
                script::toString(language));
    std::string line;
    while (std::fputs("> ", stdout), std::fflush(stdout), std::getline(std::cin, line)) {
        if (line.empty())
            continue;
        try {
            printResult(ctx.eval(line, "<repl>", language));
            ctx.runJobs();
        } catch (const script::CompileError& e) {
            report(e);
        } catch (const script::Exception& e) {
            report(e);
        } catch (const script::Error& e) {
            std::fprintf(stderr, "%s\n", e.what());
        }
    }
    std::printf("\n");
    return 0;
}

}  // namespace

/// `setTimeout`'s queue: run once the program and its promise jobs are done, earliest first, each followed by the jobs it
/// makes, as an event loop would.
struct Timer
{
    double due;
    std::uint64_t id;
    script::Value fn;
    std::vector<script::Value> args;
};
std::vector<Timer> gTimers;
std::uint64_t gNextTimer = 1;

double nowMs()
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void runTimers(script::Context& ctx)
{
    while (!gTimers.empty()) {
        std::size_t next = 0;
        for (std::size_t i = 1; i < gTimers.size(); ++i) {
            if (gTimers[i].due < gTimers[next].due || (gTimers[i].due == gTimers[next].due && gTimers[i].id < gTimers[next].id))
                next = i;
        }
        Timer timer = std::move(gTimers[next]);
        gTimers.erase(gTimers.begin() + std::ptrdiff_t(next));
        timer.fn.call(timer.args);
        ctx.runJobs();
    }
}

/// What a JavaScript shell such as JavaScriptCore's `jsc` has, which programs made for shells look for: `read(path)`, a
/// file's text, or with "binary" its bytes as a string of char codes 0 to 255; `load(path)` and `loadString(source)`,
/// each run as a script of its own in the global scope; `print`, `printErr`, `preciseTime()` in seconds, and `gc()`.
void installShell(script::Context& ctx, script::Language language)
{
    const auto fileText = [](script::CallInfo& ci, const std::string& path) {
        std::ifstream in(path, std::ios::binary);
        if (!in)
            ci.fail(script::ErrorCode::TypeError, "cannot read " + path);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };
    ctx.global().set("read", ctx.function("read", [fileText](script::CallInfo& ci) -> script::Value {
        const std::string text = fileText(ci, ci.arg(0).toString());
        if (ci.size() > 1 && ci.arg(1).toString() == "binary") {
            // Each byte a character of its own: Latin-1, spelled in UTF-8.
            std::string latin1;
            latin1.reserve(text.size() * 2);
            for (const char c : text) {
                const auto b = static_cast<unsigned char>(c);
                if (b < 0x80) {
                    latin1 += char(b);
                } else {
                    latin1 += char(0xC0 | (b >> 6));
                    latin1 += char(0x80 | (b & 0x3F));
                }
            }
            return ci.context().str(latin1);
        }
        return ci.context().str(text);
    }, 1));
    ctx.global().set("readFile", ctx.function("readFile", [fileText](script::CallInfo& ci) -> script::Value {
        return ci.context().str(fileText(ci, ci.arg(0).toString()));
    }, 1));
    if (language != script::Language::JavaScript)
        return;
    ctx.global().set("load", ctx.function("load", [fileText](script::CallInfo& ci) -> script::Value {
        const std::string path = ci.arg(0).toString();
        return ci.context().eval(fileText(ci, path), path, script::Language::JavaScript);
    }, 1));
    ctx.global().set("loadString", ctx.function("loadString", [](script::CallInfo& ci) -> script::Value {
        return ci.context().eval(ci.arg(0).toString(), "<loadString>", script::Language::JavaScript);
    }, 1));
    ctx.global().set("print", ctx.function("print", [](script::CallInfo& ci) -> script::Value {
        std::string line;
        for (std::size_t i = 0; i < ci.size(); ++i)
            line += (i ? " " : "") + ci.arg(i).toString();
        std::printf("%s\n", line.c_str());
        return script::Value();
    }, 0));
    ctx.global().set("printErr", ctx.function("printErr", [](script::CallInfo& ci) -> script::Value {
        std::string line;
        for (std::size_t i = 0; i < ci.size(); ++i)
            line += (i ? " " : "") + ci.arg(i).toString();
        std::fprintf(stderr, "%s\n", line.c_str());
        return script::Value();
    }, 0));
    ctx.global().set("preciseTime", ctx.function("preciseTime", [](script::CallInfo&) -> script::Value {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        return script::Value(std::chrono::duration<double>(now).count());
    }, 0));
    ctx.global().set("setTimeout", ctx.function("setTimeout", [](script::CallInfo& ci) -> script::Value {
        if (!ci.arg(0).isFunction())
            ci.fail(script::ErrorCode::TypeError, "setTimeout: not a function");
        const double delay = ci.size() > 1 ? ci.arg(1).toDouble() : 0;
        std::vector<script::Value> rest(ci.args().begin() + std::min<std::size_t>(ci.size(), 2), ci.args().end());
        const std::uint64_t id = gNextTimer++;
        gTimers.push_back({nowMs() + (delay > 0 ? delay : 0), id, ci.arg(0), std::move(rest)});
        return script::Value(double(id));
    }, 2));
    ctx.global().set("clearTimeout", ctx.function("clearTimeout", [](script::CallInfo& ci) -> script::Value {
        const auto id = std::uint64_t(ci.arg(0).isNumber() ? ci.arg(0).toDouble() : 0);
        gTimers.erase(std::remove_if(gTimers.begin(), gTimers.end(), [id](const Timer& t) { return t.id == id; }), gTimers.end());
        return script::Value();
    }, 1));
    ctx.global().set("gc", ctx.function("gc", [](script::CallInfo& ci) -> script::Value {
        ci.context().collectGarbage();
        return script::Value();
    }, 0));
    // One line of memory figures on stderr, for a soak (tools/perf/soak.sh): the resident size and what `stats()` counts.
    ctx.global().set("memoryReport", ctx.function("memoryReport", [](script::CallInfo& ci) -> script::Value {
        unsigned long long pages = 0, resident = 0;
        if (std::FILE* f = std::fopen("/proc/self/statm", "r")) {
            if (std::fscanf(f, "%llu %llu", &pages, &resident) != 2)
                resident = 0;
            std::fclose(f);
        }
        const script::Context::Stats s = ci.context().stats();
        unsigned long long mallocUsed = 0, mallocFree = 0;
#if defined(__GLIBC__)
        const struct mallinfo2 mi = mallinfo2();
        mallocUsed = mi.uordblks + mi.hblkhd;  // in use: from the arenas, and mapped blocks
        mallocFree = mi.fordblks;              // free inside the arenas, not given back
#endif
        std::fprintf(stderr,
                     "MEM %s rss %llu heap %llu objects %llu strings %llu reserved %llu code %llu malloc %llu mfree %llu "
                     "shapes %llu shapeids %llu retired %llu codeholes %llu codelost %llu coderetired %llu payload %llu "
                     "payloadidle %llu tables %llu\n",
                     ci.size() ? ci.arg(0).toString().c_str() : "-", resident * 4096ull, (unsigned long long)s.heapBytes,
                     (unsigned long long)s.liveObjects, (unsigned long long)s.liveStrings,
                     (unsigned long long)s.reservedBytes, (unsigned long long)s.nativeCodeBytes, mallocUsed, mallocFree,
                     (unsigned long long)s.shapesAlive, (unsigned long long)s.shapeIdsUsed, (unsigned long long)s.shapeIdsRetired,
                     (unsigned long long)s.codeHoleBytes, (unsigned long long)s.codeLostBytes,
                     (unsigned long long)s.codeRetiredBytes, (unsigned long long)s.payloadMappedBytes,
                     (unsigned long long)s.payloadRetainedBytes, (unsigned long long)s.tableBytes);
        return script::Value();
    }, 1));
}

int main(int argc, char** argv)
{
    script::Context::Options options;
    // A command line runs the source it is given, and whatever that source makes of strings.
    options.runtimeCode = true;
    script::Language language = script::Language::Auto;
    std::string source;
    std::string sourceName;
    std::string compileTo;
    std::string imagePath;
    std::vector<std::string> args;
    bool checkOnly = false;
    bool dump = false;
    bool stats = false;
    bool haveSource = false;
    int transpileMode = 0;  // 1: --transpile, 2: --transpile-min

    // Options may come in any order; everything after the program's file name
    // belongs to the program.
    bool fileGiven = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (fileGiven) {
            args.push_back(arg);
            continue;
        }
        if (arg == "-h" || arg == "--help") {
            usage();
            return 0;
        }
        if (arg == "--version") {
            std::printf("libscript %s\n", script::version());
            return 0;
        }
        if (arg == "--lang" && i + 1 < argc) {
            language = script::languageNamed(argv[++i]);
            if (language == script::Language::Auto) {
                std::fprintf(stderr, "libscript: unknown language '%s'\n", argv[i]);
                return 2;
            }
            continue;
        }
        if (arg == "-e" && i + 1 < argc) {
            source = argv[++i];
            sourceName = "<command line>";
            haveSource = true;
            continue;
        }
        if (arg == "-c" && i + 1 < argc) {
            compileTo = argv[++i];
            continue;
        }
        if (arg == "-r" && i + 1 < argc) {
            imagePath = argv[++i];
            continue;
        }
        if (arg == "--transpile" || arg == "--transpile-min") {
            transpileMode = arg == "--transpile" ? 1 : 2;
            continue;
        }
        if (arg == "--check") {
            checkOnly = true;
            continue;
        }
        if (arg == "--dump") {
            dump = true;
            continue;
        }
        if (arg == "--stats") {
            stats = true;
            continue;
        }
        if (arg == "--strict") {
            options.check = script::CheckOptions::strict();
            continue;
        }
        if (arg == "--no-check") {
            options.check.enabled = false;
            continue;
        }
        if (arg == "--no-eval") {
            options.runtimeCode = false;
            continue;
        }
        if (arg == "--interpret") {
            options.jit.mode = script::JitOptions::Mode::Off;
            continue;
        }
        if (arg == "--jit") {
            options.jit.mode = script::JitOptions::Mode::Tiered;
            continue;
        }
        if (arg == "--dump-native") {
            options.jit.dumpCode = true;
            continue;
        }
        if (arg == "--native") {
            options.compile.native = true;
            options.jit.mode = script::JitOptions::Mode::Eager;
            continue;
        }
        if (arg == "--stack" && i + 1 < argc) {
            options.stackLimit = std::size_t(std::strtoul(argv[++i], nullptr, 10));
            continue;
        }
        if (arg == "--memory" && i + 1 < argc) {
            options.memoryLimit = std::size_t(std::strtoul(argv[++i], nullptr, 10)) << 20;
            continue;
        }
        if (!arg.empty() && arg[0] == '-') {
            std::fprintf(stderr, "libscript: unknown option '%s'\n", arg.c_str());
            return 2;
        }
        sourceName = arg;
        source = readFile(arg);
        haveSource = true;
        fileGiven = true;
    }

    if (language == script::Language::Auto && haveSource)
        language = script::languageOfFile(sourceName);
    if (transpileMode && haveSource) {
        try {
            script::TranspileOptions o;
            o.typescript = language == script::Language::TypeScript;
            o.minify = transpileMode == 2;
            std::fputs(script::transpile(source, sourceName, o).code.c_str(), stdout);
            return 0;
        } catch (const script::Error& e) {
            std::fprintf(stderr, "%s\n", e.what());
            return 1;
        }
    }
    if (language != script::Language::Auto && !script::supported(language)) {
        std::fprintf(stderr, "libscript: this build has no %s support\n",
                     script::toString(language));
        return 2;
    }
    options.language = language;
    script::Context ctx(options);
    ctx.setReadLineHandler([](std::string& line) { return bool(std::getline(std::cin, line)); });

    try {
        if (!haveSource && imagePath.empty()) {
            if (language == script::Language::Auto || language == script::Language::CSharp ||
                language == script::Language::C || language == script::Language::Cpp) {
                usage();
                return 2;
            }
            return repl(ctx, language);
        }

        std::vector<script::Value> argv2;
        for (const std::string& a : args)
            argv2.push_back(ctx.str(a));
        if (script::supported(script::Language::JavaScript) ||
            script::supported(script::Language::TypeScript) ||
            script::supported(script::Language::Python)) {
            try {
                ctx.global().set("argv", ctx.array(argv2));
                installShell(ctx, language);
            } catch (const script::Error&) {
            }
        }

        script::Assembly assembly;
        if (!imagePath.empty()) {
            const std::string bytes = readFile(imagePath);
            assembly = ctx.load(bytes.data(), bytes.size());
        } else {
            assembly = ctx.compile(source, sourceName, language);
        }

        if (dump) {
#if SCRIPT_ENGINE_TYPED
            if (auto* image = dynamic_cast<script::internal::typed::AssemblyImpl*>(assembly.impl())) {
                for (const auto& method : image->methodTable) {
                    if (!method->body.code.empty())
                        std::fputs(script::internal::typed::disassemble(*method).c_str(), stdout);
                }
            } else
#endif
            {
                for (const std::string& name : assembly.methods())
                    std::printf("%s\n", name.c_str());
            }
        }
        if (!compileTo.empty()) {
            const std::vector<std::uint8_t> image = assembly.serialize();
            std::ofstream out(compileTo, std::ios::binary);
            out.write(reinterpret_cast<const char*>(image.data()), std::streamsize(image.size()));
            std::printf("wrote %s (%zu bytes, %zu methods)\n", compileTo.c_str(), image.size(),
                        assembly.methods().size());
            return 0;
        }
        if (checkOnly) {
            std::puts("ok");
            return 0;
        }

        printResult(ctx.run(assembly, argv2));
        ctx.runJobs();
        runTimers(ctx);
        gTimers.clear();
        if (stats)
            printStats(ctx);
        return 0;
    } catch (const script::CompileError& error) {
        report(error);
        return 1;
    } catch (const script::Exception& error) {
        report(error);
        return 1;
    } catch (const script::Error& error) {
        std::fprintf(stderr, "libscript: %s\n", error.what());
        return 1;
    }
}

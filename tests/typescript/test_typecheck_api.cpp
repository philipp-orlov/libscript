// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The type checker as a library: what "--check" of another command asks, and what it gets.

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>

#include "script/internal/tsc/program.hpp"
#include "script/internal/tsc/utilities.hpp"
#include "script/typecheck.hpp"
#include "tests/test_util.hpp"

namespace {

namespace fs = std::filesystem;

/// A directory with files, which goes away at the end. The checker's messages are collected.
struct Project
{
    fs::path root;
    std::string output, messages;

    explicit Project(const char* name)
        : root(fs::canonical(fs::temp_directory_path()) / (std::string("libscript-typecheck-") + name))
    {
        fs::remove_all(root);
        fs::create_directories(root);
    }
    ~Project()
    {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }
    Project(const Project&) = delete;
    Project& operator=(const Project&) = delete;

    void add(const std::string& name, const std::string& text) const
    {
        fs::create_directories((root / name).parent_path());
        std::ofstream(root / name, std::ios::binary) << text;
    }
    std::string path(const std::string& name) const { return (root / name).generic_string(); }

    script::TypeCheckHost host()
    {
        script::TypeCheckHost h;
        h.currentDirectory = root.generic_string();
        h.out = [this](std::string_view text) { output += text; };
        h.err = [this](std::string_view text) { messages += text; };
        h.environment = [](const char*) { return std::string(); };  // that of an agent would change the format
        return h;
    }
    script::TypeCheckResult check(const script::TypeCheckRequest& request) { return script::typeCheck(request, host()); }
};

script::TypeCheckRequest request(std::vector<std::string> entries)
{
    script::TypeCheckRequest r;
    r.entries = std::move(entries);
    r.print = false;
    return r;
}

bool contains(const std::vector<std::string>& list, const std::string& item)
{
    return std::find(list.begin(), list.end(), item) != list.end();
}

/// The first difference of two trees; empty when they are the same.
std::string differenceOf(const script::internal::tsc::Node* a, const script::internal::tsc::Node* b, const script::internal::tsc::Node* parentA,
                         const script::internal::tsc::Node* parentB, std::size_t& count)
{
    using namespace script::internal::tsc;
    ++count;
    if (a->kind != b->kind || a->pos != b->pos || a->end != b->end || a->flags != b->flags || a->modifierFlags != b->modifierFlags ||
        a->text != b->text || a->parent != parentA || b->parent != parentB)
        return "at " + std::to_string(a->pos) + " and " + std::to_string(b->pos);
    std::vector<const Node*> of[2];
    for (int i = 0; i < 2; ++i)
        forEachChild(i ? b : a, [&, i](Node* child) {
            of[i].push_back(child);
            return false;
        });
    if (of[0].size() != of[1].size())
        return "children at " + std::to_string(a->pos);
    for (std::size_t i = 0; i < of[0].size(); ++i)
        if (std::string d = differenceOf(of[0][i], of[1][i], a, b, count); !d.empty())
            return d;
    return {};
}

constexpr const char* kConfig = R"({ "compilerOptions": { "strict": true, "target": "es2022", "module": "esnext",
    "moduleResolution": "bundler", "lib": ["es2022"], "types": [], "noEmit": true } })";

}  // namespace

TEST(libraryFilesAreBuiltIn)
{
    CHECK(script::typecheckLibrary("lib.es5.d.ts").find("interface Array<T>") != std::string::npos);
    CHECK(script::typecheckLibrary("lib.none.d.ts").empty());
}

TEST(entriesAreCheckedWithTheirImports)
{
    Project p("entries");
    p.add("tsconfig.json", kConfig);
    p.add("main.ts", "import { count } from './count';\nexport const twice: number = count * 2;\n");
    p.add("count.ts", "export const count: number = 'one';\n");
    p.add("other.ts", "export const wrong: string = 1;\n");

    const script::TypeCheckResult r = p.check(request({"main.ts"}));
    CHECK(!r.ok);
    CHECK(!r.canceled);
    CHECK_EQ(r.checkedFiles, std::size_t(2));
    CHECK_EQ(r.errors.size(), std::size_t(1));
    CHECK_EQ(r.errors.at(0).file, p.path("count.ts"));
    CHECK_EQ(r.errors.at(0).code, std::string("TS2322"));
    CHECK_EQ(r.errors.at(0).message, std::string("Type 'string' is not assignable to type 'number'."));
    // Another run is needed when one of these changes.
    for (const char* name : {"main.ts", "count.ts", "tsconfig.json"})
        CHECK(contains(r.files, p.path(name)));
    CHECK(!contains(r.files, p.path("other.ts")));
    CHECK(p.output.empty());

    p.add("count.ts", "export const count: number = 1;\n");
    CHECK(p.check(request({"main.ts"})).ok);
}

TEST(errorsHavePlaces)
{
    Project p("places");
    p.add("tsconfig.json", kConfig);
    // The smiling face takes two UTF-16 units.
    p.add("main.ts", "interface Point { x: number; y: number }\n/* \xF0\x9F\x98\x80 */ export const p: Point = { x: 1 };\n");

    const script::TypeCheckResult r = p.check(request({p.path("main.ts")}));
    CHECK_EQ(r.errors.size(), std::size_t(1));
    const script::TypeCheckError& e = r.errors.at(0);
    CHECK_EQ(e.code, std::string("TS2741"));
    CHECK_EQ(e.line, 2u);
    CHECK_EQ(e.column, 23u);
    CHECK_EQ(e.endLine, 2u);
    CHECK_EQ(e.endColumn, 24u);
    CHECK_EQ(e.lineText, std::string("/* \xF0\x9F\x98\x80 */ export const p: Point = { x: 1 };"));
    CHECK_EQ(e.related.size(), std::size_t(1));
    CHECK_EQ(e.related.at(0).message, std::string("'y' is declared here."));
    CHECK_EQ(e.related.at(0).line, 1u);
    CHECK_EQ(e.related.at(0).column, 30u);
}

TEST(sourcesReplaceTheDisk)
{
    Project p("sources");
    p.add("tsconfig.json", kConfig);
    p.add("main.ts", "export const a: number = 'on the disk';\n");
    p.add("lib.ts", "export const n = 1;\n");

    script::TypeCheckRequest r = request({"main.ts"});
    r.sources = {{"main.ts", "export const a: number = 1;\n"}};
    CHECK(p.check(r).ok);

    // A program that is in no file
    r = request({"[eval]"});
    r.sources = {{"[eval]", "import { n } from './lib';\nconst s: string = n;\n"}};
    const script::TypeCheckResult result = p.check(r);
    CHECK_EQ(result.errors.size(), std::size_t(1));
    CHECK_EQ(result.errors.at(0).code, std::string("TS2322"));
    CHECK_EQ(result.errors.at(0).line, 2u);
    CHECK_EQ(result.errors.at(0).column, 7u);
}

TEST(wholeProjectIsWhatTheConfigSays)
{
    Project p("whole");
    p.add("tsconfig.json", kConfig);
    p.add("src/a.ts", "export const a: number = '';\n");
    p.add("src/b.ts", "export const b: number = '';\n");

    script::TypeCheckRequest r = request({"src/a.ts"});
    CHECK_EQ(p.check(r).errors.size(), std::size_t(1));
    r.wholeProject = true;
    CHECK_EQ(p.check(r).errors.size(), std::size_t(2));
}

TEST(tsconfigCanBeNamed)
{
    Project p("config");
    p.add("tsconfig.json", kConfig);
    p.add("loose.json", R"({ "extends": "./tsconfig.json", "compilerOptions": { "strict": false } })");
    p.add("main.ts", "export const n: number = null;\n");

    script::TypeCheckRequest r = request({"main.ts"});
    CHECK_EQ(p.check(r).errors.size(), std::size_t(1));
    r.tsconfig = "loose.json";
    CHECK(p.check(r).ok);
}

TEST(conditionsChooseTheExport)
{
    Project p("conditions");
    p.add("tsconfig.json", kConfig);
    p.add("node_modules/pkg/package.json",
          R"({ "name": "pkg", "version": "1.0.0", "exports": { "special": "./special.d.ts", "default": "./index.d.ts" } })");
    p.add("node_modules/pkg/special.d.ts", "export declare const kind: 'special';\n");
    p.add("node_modules/pkg/index.d.ts", "export declare const kind: 'default';\n");
    p.add("main.ts", "import { kind } from 'pkg';\nexport const k: 'special' = kind;\n");

    script::TypeCheckRequest r = request({"main.ts"});
    CHECK_EQ(p.check(r).errors.size(), std::size_t(1));
    r.conditions = {"special"};
    CHECK(p.check(r).ok);
}

TEST(loadersSayHowAFileIsRead)
{
    Project p("loaders");
    p.add("tsconfig.json", kConfig);
    p.add("main.js", "export const n: number = '';\n");

    script::TypeCheckRequest r = request({"main.js"});
    r.loaders = {{".js", "ts"}};
    const script::TypeCheckResult result = p.check(r);
    CHECK_EQ(result.errors.size(), std::size_t(1));
    CHECK_EQ(result.errors.at(0).code, std::string("TS2322"));
}

TEST(aCheckCanBeCanceled)
{
    Project p("cancel");
    p.add("tsconfig.json", kConfig);
    p.add("main.ts", "export const n: number = '';\n");

    const std::atomic<bool> stop{true};
    script::TypeCheckRequest r = request({"main.ts"});
    r.cancel = &stop;
    r.print = true;
    const script::TypeCheckResult result = p.check(r);
    CHECK(result.canceled);
    CHECK(!result.ok);
    CHECK(result.errors.empty());
    CHECK(p.output.empty());
}

TEST(errorsArePrintedOnRequest)
{
    Project p("print");
    p.add("tsconfig.json", kConfig);
    p.add("main.ts", "export const n: number = '';\n");

    script::TypeCheckRequest r = request({"main.ts"});
    r.print = true;
    CHECK(!p.check(r).ok);
    CHECK_EQ(p.output, std::string("main.ts(1,14): error TS2322: Type 'string' is not assignable to type 'number'.\n"));
    CHECK(p.messages.find("Found 1 error in 1 file") != std::string::npos);
}

TEST(theCommandAnswersWithAnExitCode)
{
    Project p("command");
    p.add("tsconfig.json", kConfig);
    p.add("main.ts", "export const n: number = 1;\n");
    CHECK_EQ(script::typeCheckCommand({}, p.host()), 0);
    p.add("main.ts", "export const n: number = '';\n");
    CHECK_EQ(script::typeCheckCommand({}, p.host()), 1);
    CHECK_EQ(p.output, std::string("main.ts(1,14): error TS2322: Type 'string' is not assignable to type 'number'.\n"));
}

TEST(aProjectWithoutFilesSaysSo)
{
    Project p("no-files");
    p.add("tsconfig.json", R"({ "compilerOptions": { "types": [] }, "include": ["src"] })");
    CHECK_EQ(script::typeCheckCommand({}, p.host()), 1);
    CHECK_EQ(p.output, "error TS18003: No inputs were found in config file '" + p.path("tsconfig.json") +
                           "'. Specified 'include' paths were '[\"src\"]' and 'exclude' paths were '[]'.\n");
}

TEST(aMissingGlobalTypeStopsTheCheck)
{
    Project p("no-library");
    p.add("tsconfig.json", R"({ "compilerOptions": { "noLib": true, "types": [] } })");
    for (int i = 0; i < 20; ++i)
        p.add("m" + std::to_string(i) + ".ts", "export const n: number = '';\n");
    CHECK_EQ(script::typeCheckCommand({}, p.host()), 1);
    CHECK_EQ(std::count(p.output.begin(), p.output.end(), '\n'), 10);  // once each, and nothing about the files
    CHECK(p.output.find("error TS2318: Cannot find global type 'Array'.\n") != std::string::npos);
    CHECK(p.output.find("TS2322") == std::string::npos);
}

TEST(aLibraryFileInPartsIsTheSameTree)
{
    using namespace script::internal::tsc;
    for (const char* name : {"lib.dom.d.ts", "lib.webworker.d.ts", "lib.es5.d.ts"}) {
        const PoolMemory memory;
        const CompilerOptions options;
        SourceFile whole, parts;
        for (SourceFile* f : {&whole, &parts}) {
            f->ownedText = script::typecheckLibrary(name);
            f->text = f->ownedText;
            f->fileName = f->path = std::string("bundled:///libs/") + name;
            f->isDefaultLib = true;
            f->scriptKind = ScriptKind::TS;
        }
        parseSourceFile(whole, options);
        std::size_t runs = 0;
        // The last part first: no part may need what another one leaves.
        parseLibraryFile(parts, options, [&](std::vector<std::function<void()>>& work) {
            runs = work.size();
            for (auto w = work.rbegin(); w != work.rend(); ++w)
                (*w)();
        });
        if (std::string(name) != "lib.es5.d.ts")
            CHECK(runs > 4);
        std::size_t count = 0;
        CHECK_EQ(differenceOf(whole.node, parts.node, nullptr, nullptr, count), std::string());
        CHECK(count > 10000);
        CHECK_EQ(whole.parseDiagnostics.size(), parts.parseDiagnostics.size());
        CHECK(whole.lineStarts == parts.lineStarts);
        CHECK_EQ(whole.referencedFiles.size(), parts.referencedFiles.size());
        CHECK_EQ(whole.libReferenceDirectives.size(), parts.libReferenceDirectives.size());
        CHECK_EQ(whole.nodes.size() - 1, [&] {
            std::size_t n = parts.nodes.size() - 1;
            for (const auto& p : parts.parts)
                n += p->nodes.size() - 1;
            return n;
        }());
    }
}

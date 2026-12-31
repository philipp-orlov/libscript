// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The check of one script before it runs: a program of the library, what the host declares, and the script.
#include "script/internal/tsc/single.hpp"

#include <algorithm>
#include <unordered_set>

#include "script/internal/tsc/erase.hpp"
#include "script/internal/tsc/loader.hpp"
#include "script/internal/tsc/utilities.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace {

/// The names that a script declares outside of functions and blocks.
std::unordered_set<std::string> declaredNames(std::string_view source, const CompilerOptions& options)
{
    SourceFile file;
    file.fileName = "/source.ts";
    file.text = source;
    file.scriptKind = ScriptKind::TS;
    parseSourceFile(file, options);
    bindSourceFile(file, options);
    std::unordered_set<std::string> names;
    if (const SymbolTable* const locals = file.node->locals)
        for (const auto& entry : *locals)
            names.emplace(str(entry.first));
    return names;
}

bool isPlainName(std::string_view name)
{
    return !name.empty() && !(name[0] >= '0' && name[0] <= '9') && std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$';
    });
}

}  // namespace

bool checkSingleSource(std::string_view source, std::string_view fileName, const script::CheckOptions& options,
                       const std::vector<std::string>& hostGlobals, std::string_view ambientDeclarations,
                       std::vector<script::Diagnostic>& diagnostics)
{
    PoolMemory memory;
    const auto config = std::make_shared<ParsedConfig>();
    CompilerOptions& o = config->options;
    o.target = ScriptTarget::ESNext;
    o.module = ModuleKind::ESNext;
    o.moduleResolution = ModuleResolutionKind::Bundler;
    o.moduleDetection = ModuleDetectionKind::Legacy;
    o.lib = {"lib.esnext.d.ts"};
    o.hasLib = o.hasTypes = true;
    o.noEmit = o.skipLibCheck = Tri::True;
    o.strict = Tri::False;
    o.strictNullChecks = tri(options.strictNullChecks);
    o.noImplicitAny = tri(options.noImplicitAny);
    o.experimentalDecorators = tri(legacyDecorators(source));

    // No directory of this name is on the disk: nothing is looked up there. An earlier file's declaration of a name counts
    // (the library's, then the host's), and only the errors of the script are taken.
    const std::string directory = "/__libscript__", script = directory + "/source.ts";
    config->directory = directory;
    config->fileNames = {directory + "/host.d.ts", directory + "/globals.d.ts", script};
    const std::unordered_set<std::string> declared = declaredNames(source, o);
    std::string globals;
    for (const std::string& name : hostGlobals)
        if (isPlainName(name) && !declared.count(name))
            globals += "declare var " + name + ": any;\n";
    const auto fs = std::make_shared<FileSystem>(directory);
    fs->addFile(config->fileNames[0], std::string(ambientDeclarations));
    fs->addFile(config->fileNames[1], std::move(globals));
    fs->addFile(script, std::string(source));

    LoadOptions load;
    load.config = config;
    load.bundledLibs = true;
    const std::unique_ptr<Program> program = loadProgram(fs, std::make_shared<Resolver>(*fs), load);
    CheckOptions check;
    check.only = true;
    check.onlyFiles = {fs->key(script)};
    for (const Diagnostic& d : checkProgram(*program, check).diagnostics) {
        const DiagnosticPlace place = placeOfDiagnostic(program.get(), d);
        // (What a module name stands for is the engine's to say.)
        if (!place.inFile || place.fileName != script || d.code == Diagnostics::Cannot_find_module_0_or_its_corresponding_type_declarations.code)
            continue;
        script::Diagnostic out;
        out.language = Language::TypeScript;
        out.file = std::string(fileName);
        out.line = place.line + 1;
        out.column = place.column + 1;
        out.code = std::uint32_t(d.code);
        out.message = flattenDiagnosticMessageText(d);
        diagnostics.push_back(std::move(out));
    }
    return diagnostics.empty();
}

}  // namespace tsc
}  // namespace internal

}  // namespace script

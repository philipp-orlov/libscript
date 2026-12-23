// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What is checked: the options, the files, and which file each module name stands for.
#pragma once

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "script/internal/tsc/syntax.hpp"

namespace script {
namespace internal {
namespace tsc {

/// An option that may be left out.
enum class Tri : std::int8_t { Unset = -1, False = 0, True = 1 };
inline bool isTrue(Tri t) noexcept { return t == Tri::True; }
inline Tri tri(bool b) noexcept { return b ? Tri::True : Tri::False; }

enum class ScriptTarget : std::int16_t
{
    None = -1, ES3 = 0, ES5 = 1, ES2015 = 2, ES2016 = 3, ES2017 = 4, ES2018 = 5, ES2019 = 6, ES2020 = 7, ES2021 = 8, ES2022 = 9,
    ES2023 = 10, ES2024 = 11, ES2025 = 12, ES2026 = 13, ESNext = 99, JSON = 100, Latest = ESNext, LatestStandard = ES2026,
};
enum class ModuleKind : std::int16_t
{
    Unset = -1, None = 0, CommonJS = 1, AMD = 2, UMD = 3, System = 4, ES2015 = 5, ES2020 = 6, ES2022 = 7, ESNext = 99,
    Node16 = 100, Node18 = 101, Node20 = 102, NodeNext = 199, Preserve = 200,
};
enum class ModuleResolutionKind : std::int16_t { Unset = 0, Classic = 1, Node10 = 2, Node16 = 3, NodeNext = 99, Bundler = 100 };
enum class ModuleDetectionKind : std::int8_t { Unset = 0, Legacy = 1, Auto = 2, Force = 3 };
enum class JsxEmit : std::int8_t { None = 0, Preserve = 1, React = 2, ReactNative = 3, ReactJSX = 4, ReactJSXDev = 5 };

struct CompilerOptions
{
    // (Every boolean option of TypeScript 7 under its own name; "Unset" is TypeScript's "undefined".)
    Tri allowArbitraryExtensions = Tri::Unset, allowImportingTsExtensions = Tri::Unset, allowJs = Tri::Unset,
        allowSyntheticDefaultImports = Tri::Unset, allowUmdGlobalAccess = Tri::Unset, allowUnreachableCode = Tri::Unset,
        allowUnusedLabels = Tri::Unset, alwaysStrict = Tri::Unset, assumeChangesOnlyAffectDirectDependencies = Tri::Unset,
        checkJs = Tri::Unset, composite = Tri::Unset, declaration = Tri::Unset, declarationMap = Tri::Unset,
        deduplicatePackages = Tri::Unset, disableDynamicImportExtensionRewriting = Tri::Unset,
        disableReferencedProjectLoad = Tri::Unset, disableSizeLimit = Tri::Unset,
        disableSolutionSearching = Tri::Unset, disableSourceOfProjectReferenceRedirect = Tri::Unset,
        downlevelIteration = Tri::Unset, emitBOM = Tri::Unset, emitDeclarationOnly = Tri::Unset, emitDecoratorMetadata = Tri::Unset,
        erasableSyntaxOnly = Tri::Unset, esModuleInterop = Tri::Unset, exactOptionalPropertyTypes = Tri::Unset,
        experimentalDecorators = Tri::Unset, explainFiles = Tri::Unset, forceConsistentCasingInFileNames = Tri::Unset,
        importHelpers = Tri::Unset, incremental = Tri::Unset, inlineSourceMap = Tri::Unset, inlineSources = Tri::Unset,
        isolatedDeclarations = Tri::Unset, isolatedModules = Tri::Unset, keyofStringsOnly = Tri::Unset, libReplacement = Tri::Unset,
        listEmittedFiles = Tri::Unset, listFiles = Tri::Unset, listFilesOnly = Tri::Unset, noCheck = Tri::Unset, noEmit = Tri::Unset,
        noEmitHelpers = Tri::Unset, noEmitOnError = Tri::Unset, noErrorTruncation = Tri::Unset, noFallthroughCasesInSwitch = Tri::Unset,
        noImplicitAny = Tri::Unset, noImplicitOverride = Tri::Unset, noImplicitReturns = Tri::Unset, noImplicitThis = Tri::Unset,
        noLib = Tri::Unset, noPropertyAccessFromIndexSignature = Tri::Unset, noResolve = Tri::Unset,
        noUncheckedIndexedAccess = Tri::Unset, noUncheckedSideEffectImports = Tri::Unset, noUnusedLocals = Tri::Unset,
        noUnusedParameters = Tri::Unset, preserveConstEnums = Tri::Unset, preserveSymlinks = Tri::Unset, removeComments = Tri::Unset,
        resolveJsonModule = Tri::Unset, resolvePackageJsonExports = Tri::Unset, resolvePackageJsonImports = Tri::Unset,
        rewriteRelativeImportExtensions = Tri::Unset, skipDefaultLibCheck = Tri::Unset, skipLibCheck = Tri::Unset, sourceMap = Tri::Unset,
        strict = Tri::Unset, strictBindCallApply = Tri::Unset, strictBuiltinIteratorReturn = Tri::Unset, strictFunctionTypes = Tri::Unset,
        strictNullChecks = Tri::Unset, strictPropertyInitialization = Tri::Unset, stripInternal = Tri::Unset,
        traceResolution = Tri::Unset, useDefineForClassFields = Tri::Unset, useUnknownInCatchVariables = Tri::Unset,
        verbatimModuleSyntax = Tri::Unset;
    ScriptTarget target = ScriptTarget::None;
    ModuleKind module = ModuleKind::Unset;
    ModuleResolutionKind moduleResolution = ModuleResolutionKind::Unset;
    ModuleDetectionKind moduleDetection = ModuleDetectionKind::Unset;
    JsxEmit jsx = JsxEmit::None;
    int maxNodeModuleJsDepth = 0;
    std::string baseUrl, configFilePath, declarationDir, ignoreDeprecations, jsxFactory, jsxFragmentFactory, jsxImportSource,
        mapRoot, outDir, outFile, reactNamespace, rootDir, sourceRoot, tsBuildInfoFile, pathsBasePath, project;
    std::vector<std::string> lib, types, typeRoots, rootDirs, moduleSuffixes, customConditions;
    bool hasLib = false, hasTypes = false, hasTypeRoots = false;  ///< given, if only as []
    std::vector<std::pair<std::string, std::vector<std::string>>> paths;
    bool hasPaths = false;
};

// ---- the options that follow from others (TypeScript's utilities of these names) ----
ScriptTarget getEmitScriptTarget(const CompilerOptions& o);
ModuleKind getEmitModuleKind(const CompilerOptions& o);
ModuleResolutionKind getEmitModuleResolutionKind(const CompilerOptions& o);
ModuleDetectionKind getEmitModuleDetectionKind(const CompilerOptions& o);
bool getIsolatedModules(const CompilerOptions& o);
bool getAllowSyntheticDefaultImports(const CompilerOptions& o);
bool getResolveJsonModule(const CompilerOptions& o);
bool getEmitDeclarations(const CompilerOptions& o);
bool getAllowJSCompilerOption(const CompilerOptions& o);
bool getUseDefineForClassFields(const CompilerOptions& o);
bool getEmitStandardClassFields(const CompilerOptions& o);
bool shouldPreserveConstEnums(const CompilerOptions& o);
/// "strictNullChecks" and the rest of the strict family: the option itself, else "strict", which is on when unset.
bool getStrictOptionValue(const CompilerOptions& o, Tri CompilerOptions::*flag);
bool getJSXImplicitImportBase(const CompilerOptions& o, const SourceFile* file, std::string& base);
std::string getJSXRuntimeImport(const std::string& base, const CompilerOptions& o);
bool moduleResolutionSupportsPackageJsonExportsAndImports(ModuleResolutionKind kind);
bool importSyntaxAffectsModuleResolution(const CompilerOptions& o);

struct ResolvedModule
{
    std::string resolvedFileName;      ///< empty: not found
    std::string originalPath;          ///< before symbolic links were followed, when that differs
    std::string extension;             ///< ".ts", ".tsx", ".d.ts", ".js", ".json"..., with the dot
    std::string alternateResult;       ///< a file that would have been found without "exports" (for the message)
    std::string packageName;           ///< of "packageId"
    std::string packageSubModule;
    std::string packageVersion;
    std::string packagePeerDependencies;
    std::string unbuiltOutput;         ///< what a referenced project would write for this file of a content mapper, and has not
    bool isExternalLibraryImport = false;
    bool resolvedUsingTsExtension = false;
    bool resolvedUsingExtraExtensions = false;
    const Message* resolutionDiagnostic = nullptr;  ///< getResolutionDiagnostic: found, and yet not usable
    SourceFile* file = nullptr;        ///< null: not found, or not in the program
};

/// The program, made once and then only read. Thread safe after "Program::load".
class Program
{
public:
    CompilerOptions options;
    std::vector<std::unique_ptr<SourceFile>> files;  ///< in TypeScript's order: libraries first, a file after what it imports
    std::vector<Diagnostic> programDiagnostics;      ///< about files and options (getOptionsDiagnostics, getConfigFileParsingDiagnostics)
    std::string currentDirectory;
    bool useCaseSensitiveFileNames = true;
    std::atomic<std::uint32_t> nodeCount{0};    ///< every Node::id of the files is below it
    std::uint32_t symbolCount = 0;  ///< every Symbol::id of the files is below it
    std::atomic<std::uint32_t> flowCount{0};

    SourceFile* getSourceFile(std::string_view fileName) const;
    /// What "specifier" stands for in "file" when it is imported as "mode"; null when it was never looked up.
    const ResolvedModule* getResolvedModule(const SourceFile* file, std::string_view specifier, ModuleFormat mode) const;
    /// How the specifier "usage" is resolved (getModeForUsageLocation).
    ModuleFormat getModeForUsageLocation(const SourceFile* file, const Node* usage) const;
    ModuleFormat getEmitSyntaxForUsageLocation(const SourceFile* file, const Node* usage) const;
    /// CommonJS, ESNext, ES2015 ...: what the file would be written as (getEmitModuleFormatOfFile).
    ModuleKind getEmitModuleFormatOfFile(const SourceFile* file) const;
    ModuleFormat getImpliedNodeFormatForEmit(const SourceFile* file) const;
    bool isSourceFileDefaultLibrary(const SourceFile* file) const;
    bool isSourceFileFromExternalLibrary(const SourceFile* file) const;
    /// True when the file's own errors are not wanted: skipLibCheck, skipDefaultLibCheck, noCheck, JavaScript without checkJs.
    bool skipTypeChecking(const SourceFile* file) const;
    /// True when a file with this path exists on disk (for "Did you mean" messages).
    bool fileExists(const std::string& path) const;
    /// True when a "types" or "typeRoots" package of that name exists, and other packages "import" messages ask about.
    bool packageBundlesTypes(const std::string& packageName) const;
    bool typesPackageExists(const std::string& packageName) const;

    struct Loader;
    std::shared_ptr<Loader> loader;  ///< the parts only program.cpp knows
};

/// Parses "file->text" into "file->node" and the fields that follow from the text alone. Never throws for bad source:
/// the errors are in "parseDiagnostics".
void parseSourceFile(SourceFile& file, const CompilerOptions& options);
/// The same tree for a large declaration file, parsed in parts that "run" may do at the same time; it returns when all are
/// done. Only for a library file of TypeScript: there a line that is "}" ends a statement of the file.
void parseLibraryFile(SourceFile& file, const CompilerOptions& options,
                      const std::function<void(std::vector<std::function<void()>>&)>& run);
/// Makes the symbols, the containers' locals and the flow nodes of a parsed file.
void bindSourceFile(SourceFile& file, const CompilerOptions& options);

}  // namespace tsc
}  // namespace internal
}  // namespace script

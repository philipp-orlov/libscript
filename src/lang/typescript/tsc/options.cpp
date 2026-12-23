// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The compiler options: their table, how values become a CompilerOptions, and the options that follow from others.
#include "script/internal/tsc/loader.hpp"

#include <algorithm>

#include "script/internal/tsc/utilities.hpp"

namespace script {
namespace internal {
namespace tsc {

// ------------------------------------------------------------ the options that follow ---

ScriptTarget getEmitScriptTarget(const CompilerOptions& o)
{
    return o.target == ScriptTarget::None ? ScriptTarget::LatestStandard : o.target;
}

ModuleKind getEmitModuleKind(const CompilerOptions& o)
{
    if (o.module != ModuleKind::Unset)
        return o.module;
    const ScriptTarget target = getEmitScriptTarget(o);
    if (target == ScriptTarget::ESNext)
        return ModuleKind::ESNext;
    if (target >= ScriptTarget::ES2022)
        return ModuleKind::ES2022;
    if (target >= ScriptTarget::ES2020)
        return ModuleKind::ES2020;
    if (target >= ScriptTarget::ES2015)
        return ModuleKind::ES2015;
    return ModuleKind::CommonJS;
}

ModuleResolutionKind getEmitModuleResolutionKind(const CompilerOptions& o)
{
    // (The removed ones count as not given: the check goes no further than to say so.)
    if (o.moduleResolution != ModuleResolutionKind::Unset && o.moduleResolution != ModuleResolutionKind::Classic &&
        o.moduleResolution != ModuleResolutionKind::Node10)
        return o.moduleResolution;
    switch (getEmitModuleKind(o)) {
    case ModuleKind::Node16:
    case ModuleKind::Node18:
    case ModuleKind::Node20: return ModuleResolutionKind::Node16;
    case ModuleKind::NodeNext: return ModuleResolutionKind::NodeNext;
    default: return ModuleResolutionKind::Bundler;
    }
}

static bool isNodeModuleKind(ModuleKind kind)
{
    return kind >= ModuleKind::Node16 && kind <= ModuleKind::NodeNext;
}

ModuleDetectionKind getEmitModuleDetectionKind(const CompilerOptions& o)
{
    if (o.moduleDetection != ModuleDetectionKind::Unset)
        return o.moduleDetection;
    return isNodeModuleKind(getEmitModuleKind(o)) ? ModuleDetectionKind::Force : ModuleDetectionKind::Auto;
}

bool getIsolatedModules(const CompilerOptions& o)
{
    return isTrue(o.isolatedModules) || isTrue(o.verbatimModuleSyntax);
}

bool getAllowSyntheticDefaultImports(const CompilerOptions&)
{
    return true;
}

bool getResolveJsonModule(const CompilerOptions& o)
{
    if (o.resolveJsonModule != Tri::Unset)
        return isTrue(o.resolveJsonModule);
    const ModuleKind module = getEmitModuleKind(o);
    return module == ModuleKind::Node20 || module == ModuleKind::NodeNext ||
           getEmitModuleResolutionKind(o) == ModuleResolutionKind::Bundler;
}

bool getEmitDeclarations(const CompilerOptions& o)
{
    return isTrue(o.declaration) || isTrue(o.composite);
}

bool getAllowJSCompilerOption(const CompilerOptions& o)
{
    return o.allowJs == Tri::Unset ? isTrue(o.checkJs) : isTrue(o.allowJs);
}

bool getUseDefineForClassFields(const CompilerOptions& o)
{
    return o.useDefineForClassFields == Tri::Unset ? getEmitScriptTarget(o) >= ScriptTarget::ES2022 : isTrue(o.useDefineForClassFields);
}

bool getEmitStandardClassFields(const CompilerOptions& o)
{
    return o.useDefineForClassFields != Tri::False && getEmitScriptTarget(o) >= ScriptTarget::ES2022;
}

bool shouldPreserveConstEnums(const CompilerOptions& o)
{
    return isTrue(o.preserveConstEnums) || getIsolatedModules(o);
}

bool getStrictOptionValue(const CompilerOptions& o, Tri CompilerOptions::* flag)
{
    return o.*flag == Tri::Unset ? o.strict != Tri::False : isTrue(o.*flag);
}

bool getJSXImplicitImportBase(const CompilerOptions& o, const SourceFile* file, std::string& base)
{
    static const std::string kNone;
    const std::string& source = file ? file->jsxImportSourcePragma : kNone;
    const std::string& runtime = file ? file->jsxRuntimePragma : kNone;
    if (runtime == "classic")
        return false;
    if (o.jsx != JsxEmit::ReactJSX && o.jsx != JsxEmit::ReactJSXDev && o.jsxImportSource.empty() && source.empty() && runtime != "automatic")
        return false;
    base = !source.empty() ? source : !o.jsxImportSource.empty() ? o.jsxImportSource : "react";
    return true;
}

std::string getJSXRuntimeImport(const std::string& base, const CompilerOptions& o)
{
    return base.empty() ? base : base + (o.jsx == JsxEmit::ReactJSXDev ? "/jsx-dev-runtime" : "/jsx-runtime");
}

bool moduleResolutionSupportsPackageJsonExportsAndImports(ModuleResolutionKind kind)
{
    return (kind >= ModuleResolutionKind::Node16 && kind <= ModuleResolutionKind::NodeNext) || kind == ModuleResolutionKind::Bundler;
}

static bool usesPackageJsonMap(const CompilerOptions& o, Tri CompilerOptions::* flag)
{
    if (!moduleResolutionSupportsPackageJsonExportsAndImports(getEmitModuleResolutionKind(o)))
        return false;
    return o.*flag != Tri::False;
}

bool importSyntaxAffectsModuleResolution(const CompilerOptions& o)
{
    const ModuleResolutionKind kind = getEmitModuleResolutionKind(o);
    return (kind >= ModuleResolutionKind::Node16 && kind <= ModuleResolutionKind::NodeNext) ||
           usesPackageJsonMap(o, &CompilerOptions::resolvePackageJsonExports) ||
           usesPackageJsonMap(o, &CompilerOptions::resolvePackageJsonImports);
}

// ------------------------------------------------------------------ names ---

namespace {

template <class T>
struct EnumName
{
    const char* name;   // as written in tsconfig.json
    T value;
    const char* shown;  // as in messages; the last one with a value counts
};
constexpr EnumName<ScriptTarget> kTargets[] = {
    {"es5", ScriptTarget::ES5, "ES5"},          {"es6", ScriptTarget::ES2015, "ES2015"},    {"es2015", ScriptTarget::ES2015, "ES2015"},
    {"es2016", ScriptTarget::ES2016, "ES2016"}, {"es2017", ScriptTarget::ES2017, "ES2017"}, {"es2018", ScriptTarget::ES2018, "ES2018"},
    {"es2019", ScriptTarget::ES2019, "ES2019"}, {"es2020", ScriptTarget::ES2020, "ES2020"}, {"es2021", ScriptTarget::ES2021, "ES2021"},
    {"es2022", ScriptTarget::ES2022, "ES2022"}, {"es2023", ScriptTarget::ES2023, "ES2023"}, {"es2024", ScriptTarget::ES2024, "ES2024"},
    {"es2025", ScriptTarget::ES2025, "ES2025"}, {"es2026", ScriptTarget::ES2026, "ES2026"}, {"esnext", ScriptTarget::ESNext, "ESNext"},
};
constexpr EnumName<ModuleKind> kModules[] = {
    {"commonjs", ModuleKind::CommonJS, "CommonJS"}, {"es6", ModuleKind::ES2015, "ES2015"},   {"es2015", ModuleKind::ES2015, "ES2015"},
    {"es2020", ModuleKind::ES2020, "ES2020"},       {"es2022", ModuleKind::ES2022, "ES2022"}, {"esnext", ModuleKind::ESNext, "ESNext"},
    {"node16", ModuleKind::Node16, "Node16"},       {"node18", ModuleKind::Node18, "Node18"}, {"node20", ModuleKind::Node20, "Node20"},
    {"nodenext", ModuleKind::NodeNext, "NodeNext"}, {"preserve", ModuleKind::Preserve, "Preserve"},
    {"amd", ModuleKind::AMD, "AMD"},                {"system", ModuleKind::System, "System"}, {"umd", ModuleKind::UMD, "UMD"},
};
constexpr EnumName<ModuleResolutionKind> kResolutions[] = {
    {"node16", ModuleResolutionKind::Node16, "Node16"},    {"nodenext", ModuleResolutionKind::NodeNext, "NodeNext"},
    {"bundler", ModuleResolutionKind::Bundler, "Bundler"}, {"classic", ModuleResolutionKind::Classic, "Classic"},
    {"node", ModuleResolutionKind::Node10, "node10"},      {"node10", ModuleResolutionKind::Node10, "node10"},
};
constexpr EnumName<ModuleDetectionKind> kDetections[] = {
    {"auto", ModuleDetectionKind::Auto, "auto"}, {"legacy", ModuleDetectionKind::Legacy, "legacy"}, {"force", ModuleDetectionKind::Force, "force"}};
constexpr EnumName<JsxEmit> kJsx[] = {{"preserve", JsxEmit::Preserve, "preserve"},
                                      {"react-native", JsxEmit::ReactNative, "react-native"},
                                      {"react-jsx", JsxEmit::ReactJSX, "react-jsx"},
                                      {"react-jsxdev", JsxEmit::ReactJSXDev, "react-jsxdev"},
                                      {"react", JsxEmit::React, "react"}};

template <class T, std::size_t N>
const char* shownName(const EnumName<T> (&names)[N], T value)
{
    for (const EnumName<T>& n : names)
        if (n.value == value)
            return n.shown;
    return "";
}
template <class T, std::size_t N>
void setEnum(T& out, const EnumName<T> (&names)[N], std::string_view text)
{
    for (const EnumName<T>& n : names)
        if (text == n.name)
            out = n.value;
}

// The names an error lists (first), and those it leaves out: they are read, and then reported as removed.
const char* const kTargetNames[] = {"es6",    "es2015", "es2016", "es2017", "es2018", "es2019", "es2020", "es2021",
                                    "es2022", "es2023", "es2024", "es2025", "es2026", "esnext", nullptr,  "es5", nullptr};
const char* const kModuleNames[] = {"commonjs", "es6",    "es2015",   "es2020",   "es2022", "esnext", "node16", "node18",
                                    "node20",   "nodenext", "preserve", nullptr,  "amd",    "system", "umd",    nullptr};
const char* const kResolutionNames[] = {"node16", "nodenext", "bundler", nullptr, "classic", "node", "node10", nullptr};
const char* const kDetectionNames[] = {"auto", "legacy", "force", nullptr, nullptr};
const char* const kJsxNames[] = {"preserve", "react-native", "react-jsx", "react-jsxdev", "react", nullptr, nullptr};
const char* const kNewLineNames[] = {"crlf", "lf", nullptr, nullptr};
const char* const kLibNames[] = {
    "es5", "es6", "es2015", "es7", "es2016", "es2017", "es2018", "es2019", "es2020", "es2021", "es2022", "es2023",
    "es2024", "es2025", "es2026", "esnext", "dom", "dom.iterable", "dom.asynciterable", "webworker",
    "webworker.importscripts", "webworker.iterable", "webworker.asynciterable", "scripthost", "es2015.core",
    "es2015.collection", "es2015.generator", "es2015.iterable", "es2015.promise", "es2015.proxy", "es2015.reflect",
    "es2015.symbol", "es2015.symbol.wellknown", "es2016.array.include", "es2016.intl", "es2017.arraybuffer",
    "es2017.date", "es2017.object", "es2017.sharedmemory", "es2017.string", "es2017.intl", "es2017.typedarrays",
    "es2018.asyncgenerator", "es2018.asynciterable", "es2018.intl", "es2018.promise", "es2018.regexp",
    "es2019.array", "es2019.object", "es2019.string", "es2019.symbol", "es2019.intl", "es2020.bigint",
    "es2020.date", "es2020.promise", "es2020.sharedmemory", "es2020.string", "es2020.symbol.wellknown",
    "es2020.intl", "es2020.number", "es2021.promise", "es2021.string", "es2021.weakref", "es2021.intl",
    "es2022.array", "es2022.error", "es2022.intl", "es2022.object", "es2022.string", "es2022.regexp",
    "es2023.array", "es2023.collection", "es2023.intl", "es2024.arraybuffer", "es2024.collection", "es2024.object",
    "es2024.promise", "es2024.regexp", "es2024.sharedmemory", "es2024.string", "es2025.collection",
    "es2025.float16", "es2025.intl", "es2025.iterator", "es2025.promise", "es2025.regexp", "es2026.array",
    "es2026.collection", "es2026.error", "es2026.iterator", "es2026.json", "es2026.math", "es2026.typedarrays",
    "esnext.asynciterable", "esnext.symbol", "esnext.bigint", "esnext.weakref", "esnext.object", "esnext.regexp",
    "esnext.string", "esnext.float16", "esnext.array", "esnext.collection", "esnext.error", "esnext.typedarrays",
    "esnext.iterator", "esnext.promise", "esnext.date", "esnext.decorators", "esnext.disposable", "esnext.intl",
    "esnext.modulesource", "esnext.sharedmemory", "esnext.temporal", "decorators", "decorators.legacy",
    nullptr, nullptr,
};

using Type = OptionDeclaration::Type;

OptionDeclaration b(const char* name, const char* shortName, Tri CompilerOptions::* flag, bool commandLineOnly = false)
{
    OptionDeclaration d{name, shortName, Type::Boolean};
    d.flag = flag;
    d.commandLineOnly = commandLineOnly;
    return d;
}
OptionDeclaration s(const char* name, std::string CompilerOptions::* text, bool isFilePath)
{
    OptionDeclaration d{name, "", Type::String};
    d.text = text;
    d.isFilePath = isFilePath;
    return d;
}
OptionDeclaration e(const char* name, const char* shortName, const char* const* names)
{
    OptionDeclaration d{name, shortName, Type::Enum};
    d.enumNames = names;
    return d;
}
OptionDeclaration l(const char* name, std::vector<std::string> CompilerOptions::* list, bool CompilerOptions::* given, bool isFilePath)
{
    OptionDeclaration d{name, "", Type::List};
    d.list = list;
    d.given = given;
    d.isFilePath = isFilePath;
    return d;
}
// What a check accepts and has no use for.
OptionDeclaration unused(const char* name, Type type, bool commandLineOnly = false)
{
    OptionDeclaration d{name, "", type};
    d.onlyCheckedHere = true;
    d.commandLineOnly = commandLineOnly;
    return d;
}

std::vector<OptionDeclaration> makeDeclarations()
{
    std::vector<OptionDeclaration> all = {
    b("allowArbitraryExtensions", "", &CompilerOptions::allowArbitraryExtensions),
    b("allowImportingTsExtensions", "", &CompilerOptions::allowImportingTsExtensions),
    b("allowJs", "", &CompilerOptions::allowJs),
    b("allowSyntheticDefaultImports", "", &CompilerOptions::allowSyntheticDefaultImports),
    b("allowUmdGlobalAccess", "", &CompilerOptions::allowUmdGlobalAccess),
    b("allowUnreachableCode", "", &CompilerOptions::allowUnreachableCode),
    b("allowUnusedLabels", "", &CompilerOptions::allowUnusedLabels),
    b("alwaysStrict", "", &CompilerOptions::alwaysStrict),
    b("assumeChangesOnlyAffectDirectDependencies", "", &CompilerOptions::assumeChangesOnlyAffectDirectDependencies),
    b("checkJs", "", &CompilerOptions::checkJs),
    b("composite", "", &CompilerOptions::composite),
    b("declaration", "d", &CompilerOptions::declaration),
    b("declarationMap", "", &CompilerOptions::declarationMap),
    b("deduplicatePackages", "", &CompilerOptions::deduplicatePackages),
    b("disableReferencedProjectLoad", "", &CompilerOptions::disableReferencedProjectLoad),
    b("disableSizeLimit", "", &CompilerOptions::disableSizeLimit),
    b("disableSolutionSearching", "", &CompilerOptions::disableSolutionSearching),
    b("disableSourceOfProjectReferenceRedirect", "", &CompilerOptions::disableSourceOfProjectReferenceRedirect),
    b("downlevelIteration", "", &CompilerOptions::downlevelIteration),
    b("emitBOM", "", &CompilerOptions::emitBOM),
    b("emitDeclarationOnly", "", &CompilerOptions::emitDeclarationOnly),
    b("emitDecoratorMetadata", "", &CompilerOptions::emitDecoratorMetadata),
    b("erasableSyntaxOnly", "", &CompilerOptions::erasableSyntaxOnly),
    b("esModuleInterop", "", &CompilerOptions::esModuleInterop),
    b("exactOptionalPropertyTypes", "", &CompilerOptions::exactOptionalPropertyTypes),
    b("experimentalDecorators", "", &CompilerOptions::experimentalDecorators),
    b("explainFiles", "", &CompilerOptions::explainFiles),
    b("forceConsistentCasingInFileNames", "", &CompilerOptions::forceConsistentCasingInFileNames),
    b("importHelpers", "", &CompilerOptions::importHelpers),
    b("incremental", "i", &CompilerOptions::incremental),
    b("inlineSourceMap", "", &CompilerOptions::inlineSourceMap),
    b("inlineSources", "", &CompilerOptions::inlineSources),
    b("isolatedDeclarations", "", &CompilerOptions::isolatedDeclarations),
    b("isolatedModules", "", &CompilerOptions::isolatedModules),
    b("libReplacement", "", &CompilerOptions::libReplacement),
    b("listEmittedFiles", "", &CompilerOptions::listEmittedFiles),
    b("listFiles", "", &CompilerOptions::listFiles),
    b("listFilesOnly", "", &CompilerOptions::listFilesOnly, true),
    b("noCheck", "", &CompilerOptions::noCheck),
    b("noEmit", "", &CompilerOptions::noEmit),
    b("noEmitHelpers", "", &CompilerOptions::noEmitHelpers),
    b("noEmitOnError", "", &CompilerOptions::noEmitOnError),
    b("noErrorTruncation", "", &CompilerOptions::noErrorTruncation),
    b("noFallthroughCasesInSwitch", "", &CompilerOptions::noFallthroughCasesInSwitch),
    b("noImplicitAny", "", &CompilerOptions::noImplicitAny),
    b("noImplicitOverride", "", &CompilerOptions::noImplicitOverride),
    b("noImplicitReturns", "", &CompilerOptions::noImplicitReturns),
    b("noImplicitThis", "", &CompilerOptions::noImplicitThis),
    b("noLib", "", &CompilerOptions::noLib),
    b("noPropertyAccessFromIndexSignature", "", &CompilerOptions::noPropertyAccessFromIndexSignature),
    b("noResolve", "", &CompilerOptions::noResolve),
    b("noUncheckedIndexedAccess", "", &CompilerOptions::noUncheckedIndexedAccess),
    b("noUncheckedSideEffectImports", "", &CompilerOptions::noUncheckedSideEffectImports),
    b("noUnusedLocals", "", &CompilerOptions::noUnusedLocals),
    b("noUnusedParameters", "", &CompilerOptions::noUnusedParameters),
    b("preserveConstEnums", "", &CompilerOptions::preserveConstEnums),
    b("preserveSymlinks", "", &CompilerOptions::preserveSymlinks),
    b("removeComments", "", &CompilerOptions::removeComments),
    b("resolveJsonModule", "", &CompilerOptions::resolveJsonModule),
    b("resolvePackageJsonExports", "", &CompilerOptions::resolvePackageJsonExports),
    b("resolvePackageJsonImports", "", &CompilerOptions::resolvePackageJsonImports),
    b("rewriteRelativeImportExtensions", "", &CompilerOptions::rewriteRelativeImportExtensions),
    b("skipDefaultLibCheck", "", &CompilerOptions::skipDefaultLibCheck),
    b("skipLibCheck", "", &CompilerOptions::skipLibCheck),
    b("sourceMap", "", &CompilerOptions::sourceMap),
    b("strict", "", &CompilerOptions::strict),
    b("strictBindCallApply", "", &CompilerOptions::strictBindCallApply),
    b("strictBuiltinIteratorReturn", "", &CompilerOptions::strictBuiltinIteratorReturn),
    b("strictFunctionTypes", "", &CompilerOptions::strictFunctionTypes),
    b("strictNullChecks", "", &CompilerOptions::strictNullChecks),
    b("strictPropertyInitialization", "", &CompilerOptions::strictPropertyInitialization),
    b("stripInternal", "", &CompilerOptions::stripInternal),
    b("traceResolution", "", &CompilerOptions::traceResolution),
    b("useDefineForClassFields", "", &CompilerOptions::useDefineForClassFields),
    b("useUnknownInCatchVariables", "", &CompilerOptions::useUnknownInCatchVariables),
    b("verbatimModuleSyntax", "", &CompilerOptions::verbatimModuleSyntax),
    s("baseUrl", &CompilerOptions::baseUrl, true),
    s("declarationDir", &CompilerOptions::declarationDir, true),
    s("ignoreDeprecations", &CompilerOptions::ignoreDeprecations, false),
    s("jsxFactory", &CompilerOptions::jsxFactory, false),
    s("jsxFragmentFactory", &CompilerOptions::jsxFragmentFactory, false),
    s("jsxImportSource", &CompilerOptions::jsxImportSource, false),
    s("mapRoot", &CompilerOptions::mapRoot, false),
    s("outDir", &CompilerOptions::outDir, true),
    s("outFile", &CompilerOptions::outFile, true),
    s("reactNamespace", &CompilerOptions::reactNamespace, false),
    s("rootDir", &CompilerOptions::rootDir, true),
    s("sourceRoot", &CompilerOptions::sourceRoot, false),
    s("tsBuildInfoFile", &CompilerOptions::tsBuildInfoFile, true),
    e("target", "t", kTargetNames),
    e("module", "m", kModuleNames),
    e("moduleResolution", "", kResolutionNames),
    e("moduleDetection", "", kDetectionNames),
    e("jsx", "", kJsxNames),
    l("lib", &CompilerOptions::lib, &CompilerOptions::hasLib, false),
    l("types", &CompilerOptions::types, &CompilerOptions::hasTypes, false),
    l("typeRoots", &CompilerOptions::typeRoots, &CompilerOptions::hasTypeRoots, true),
    l("rootDirs", &CompilerOptions::rootDirs, nullptr, true),
    l("moduleSuffixes", &CompilerOptions::moduleSuffixes, nullptr, false),
    l("customConditions", &CompilerOptions::customConditions, nullptr, false),
    unused("maxNodeModuleJsDepth", Type::Number),
    unused("paths", Type::Object),
    unused("plugins", Type::List),
    unused("newLine", Type::Enum),
    b("disableDynamicImportExtensionRewriting", "", &CompilerOptions::disableDynamicImportExtensionRewriting),
    unused("stableTypeOrdering", Type::Boolean),
    unused("diagnostics", Type::Boolean),
    unused("extendedDiagnostics", Type::Boolean),
    unused("generateCpuProfile", Type::String),
    unused("generateTrace", Type::String),
    unused("preserveWatchOutput", Type::Boolean),
    unused("pretty", Type::Boolean),
    unused("project", Type::String),
    unused("checkers", Type::Number),
    unused("singleThreaded", Type::Boolean),
    unused("pprofDir", Type::String),
    unused("quiet", Type::Boolean),
    unused("all", Type::Boolean),
    unused("init", Type::Boolean),
    unused("version", Type::Boolean),
    unused("help", Type::Boolean, true),
    unused("ignoreConfig", Type::Boolean, true),
    unused("locale", Type::String, true),
    unused("runExternalCode", Type::Boolean, true),
    unused("showConfig", Type::Boolean, true),
    unused("watch", Type::Boolean, true),
    };
    for (OptionDeclaration& d : all) {
        const std::string_view name = d.name;
        if (name == "lib") {
            d.element = Type::Enum;
            d.enumNames = kLibNames;
        } else if (name == "newLine") {
            d.enumNames = kNewLineNames;
        } else if (name == "paths" || name == "plugins") {
            d.configOnly = true;
            d.element = Type::Object;
            d.onlyCheckedHere = name == "plugins";
        } else if (name == "maxNodeModuleJsDepth") {
            d.onlyCheckedHere = false;
        } else if (name == "rootDirs" || name == "typeRoots") {
            d.configOnly = name == "rootDirs";
        }
    }
    return all;
}

}  // namespace

const char* scriptTargetName(ScriptTarget target)
{
    return shownName(kTargets, target);
}
const char* moduleKindName(ModuleKind kind)
{
    return shownName(kModules, kind);
}
const char* moduleResolutionKindName(ModuleResolutionKind kind)
{
    return shownName(kResolutions, kind);
}
const char* jsxEmitName(JsxEmit jsx)
{
    return shownName(kJsx, jsx);
}

const std::vector<OptionDeclaration>& optionDeclarations()
{
    static const std::vector<OptionDeclaration> kAll = makeDeclarations();
    return kAll;
}

const OptionDeclaration* findOption(std::string_view name, bool ignoreCase, bool allowShort)
{
    const std::string wanted = ignoreCase ? toFileNameLowerCase(name) : std::string(name);
    for (const OptionDeclaration& d : optionDeclarations()) {
        if ((ignoreCase ? toFileNameLowerCase(d.name) : std::string(d.name)) == wanted)
            return &d;
        if (allowShort && *d.shortName && wanted == d.shortName)
            return &d;
    }
    return nullptr;
}

// -------------------------------------------------------------- libraries ---

const std::vector<std::pair<std::string, std::string>>& libraryNames()
{
    static const std::vector<std::pair<std::string, std::string>> kAll = [] {
        // Names of a proposal that became part of a standard stand for the file of that year.
        static constexpr std::pair<std::string_view, std::string_view> kOther[] = {
            {"es6", "es2015"},
            {"es7", "es2016"},
            {"esnext.asynciterable", "es2018.asynciterable"},
            {"esnext.symbol", "es2019.symbol"},
            {"esnext.bigint", "es2020.bigint"},
            {"esnext.weakref", "es2021.weakref"},
            {"esnext.object", "es2024.object"},
            {"esnext.regexp", "es2024.regexp"},
            {"esnext.string", "es2024.string"},
            {"esnext.float16", "es2025.float16"},
            {"esnext.array", "es2026.array"},
            {"esnext.collection", "es2026.collection"},
            {"esnext.error", "es2026.error"},
            {"esnext.typedarrays", "es2026.typedarrays"},
        };
        std::vector<std::pair<std::string, std::string>> all;
        for (const char* const* n = kLibNames; *n; ++n) {
            std::string_view file = *n;
            for (const auto& o : kOther)
                if (o.first == file)
                    file = o.second;
            all.emplace_back(*n, "lib." + std::string(file) + ".d.ts");
        }
        return all;
    }();
    return kAll;
}

std::string getLibFileName(std::string_view libName)
{
    const std::string name = toFileNameLowerCase(libName);
    if (startsWith(name, "lib.") && endsWith(name, ".d.ts"))
        return name;
    for (const auto& l : libraryNames())
        if (l.first == name)
            return l.second;
    return {};
}

std::string getDefaultLibFileName(const CompilerOptions& o)
{
    const ScriptTarget target = getEmitScriptTarget(o);
    if (target == ScriptTarget::ES2015)
        return "lib.es6.d.ts";
    if (target < ScriptTarget::ES2015)
        return "lib.d.ts";
    return "lib." + toFileNameLowerCase(scriptTargetName(target)) + ".full.d.ts";
}

std::size_t getDefaultLibFilePriority(std::string_view fileName)
{
    std::string_view name = getBaseFileName(fileName);
    if (name == "lib.d.ts" || name == "lib.es6.d.ts")
        return 0;
    if (startsWith(name, "lib."))
        name.remove_prefix(4);
    if (endsWith(name, ".d.ts"))
        name.remove_suffix(5);
    const auto& all = libraryNames();
    for (std::size_t i = 0; i < all.size(); ++i)
        if (all[i].first == name)
            return i + 1;
    return all.size() + 2;
}

// ----------------------------------------------------------------- values ---

void setOptionValue(OptionValues& values, OptionValue value)
{
    for (OptionValue& v : values)
        if (v.option == value.option) {
            v = std::move(value);
            return;
        }
    values.push_back(std::move(value));
}

CompilerOptions toCompilerOptions(const OptionValues& values)
{
    CompilerOptions o;
    for (const OptionValue& v : values) {
        const Json& value = v.value;
        if (value.type == Json::Type::Null || !value.present())
            continue;
        const OptionDeclaration& d = *v.option;
        const std::string_view name = d.name;
        if (d.flag) {
            o.*d.flag = tri(value.boolean);
        } else if (d.text) {
            o.*d.text = value.string;
        } else if (d.list) {
            for (const Json& item : value.items)
                (o.*d.list).push_back(item.string);
            if (d.given)
                o.*d.given = true;
        } else if (name == "target") {
            setEnum(o.target, kTargets, value.string);
        } else if (name == "module") {
            setEnum(o.module, kModules, value.string);
        } else if (name == "moduleResolution") {
            setEnum(o.moduleResolution, kResolutions, value.string);
        } else if (name == "moduleDetection") {
            setEnum(o.moduleDetection, kDetections, value.string);
        } else if (name == "jsx") {
            setEnum(o.jsx, kJsx, value.string);
        } else if (name == "maxNodeModuleJsDepth") {
            o.maxNodeModuleJsDepth = int(value.number);
        } else if (name == "paths") {
            o.hasPaths = true;
            o.pathsBasePath = v.basePath;
            for (const auto& m : value.members) {
                std::vector<std::string> targets;
                for (const Json& t : m.second.items)
                    if (t.isString())
                        targets.push_back(t.string);
                o.paths.emplace_back(m.first, std::move(targets));
            }
        }
    }
    return o;
}

Json optionsToJson(const OptionValues& values)
{
    Json out = Json::object();
    for (const OptionValue& v : values)
        if (v.value.present() && v.value.type != Json::Type::Null)
            out.set(v.option->name, v.value);
    return out;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script

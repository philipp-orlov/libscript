// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Options that contradict each other, that TypeScript 7 no longer has, or that the files of the program do not fit
// (verifyCompilerOptions of TypeScript). Each error is at the option in tsconfig.json when that file sets it.
#include <algorithm>

#include "script/internal/tsc/loader.hpp"
#include "script/internal/tsc/utilities.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace {

bool hasZeroOrOneAsterisk(std::string_view s) { return std::count(s.begin(), s.end(), '*') <= 1; }

/// "a.b.c": what "jsxFactory" may be.
bool isEntityNameText(std::string_view s)
{
    for (std::size_t at = 0;;) {
        const std::size_t dot = std::min(s.find('.', at), s.size());
        if (!isIdentifierText(s.substr(at, dot - at)))
            return false;
        if (dot == s.size())
            return true;
        at = dot + 1;
    }
}

/// A path with "./" in front unless it says already that it is one.
std::string ensurePathIsNonModuleName(const std::string& path)
{
    return pathIsRelative(path) || isRootedDiskPath(path) ? path : "./" + path;
}

class Verifier
{
public:
    explicit Verifier(Program& program)
        : program_(program), loader_(*program.loader), config_(*loader_.config), options_(program.options), fs_(*loader_.fs)
    {
        compilerOptions_ = getCompilerOptionsObject(config_.file.get(), &compilerOptionsProperty_);
    }

    void run()
    {
        verifyRemoved();
        verifyPairs();
        verifyReferences();
        verifyComposite();
        verifyPaths();
        verifyJsx();
        verifyModule();
        verifyOutput();
    }

private:
    void add(Diagnostic d) { program_.programDiagnostics.push_back(std::move(d)); }
    void addExplained(const SourceFile* file, const Message& message, const std::vector<std::string>& args)
    {
        Diagnostic d = createDiagnosticExplainingFile(program_, file, nullptr, message, args);
        if (d.file)
            loader_.fileDiagnostics[d.file].push_back(std::move(d));
        else
            add(std::move(d));
    }

    // ---- places ----

    Diagnostic at(const Node* node, const Message& message, const std::vector<std::string>& args) const
    {
        return node ? createFileDiagnostic(config_.file.get(), node->pos, node->end - node->pos, message, args)
                    : createCompilerDiagnostic(message, args);
    }
    /// At an option, or at "compilerOptions" when the file does not set it (the command line or an extended file does).
    Diagnostic atOption(bool onKey, std::string_view option, std::string_view other, const Message& message, const std::vector<std::string>& args) const
    {
        const Node* property = findProperty(compilerOptions_, option, other);
        if (property)
            return at(onKey || !property->initializer ? property->name : property->initializer, message, args);
        return at(compilerOptionsProperty_ ? compilerOptionsProperty_->name : static_cast<Node*>(nullptr), message, args);
    }
    void addForOption(const Message& message, const char* option, const char* other = "", const char* third = "")
    {
        add(atOption(true, option, other, message, {option, other, third}));
    }
    void addForValue(const char* option, const Message& message, const std::vector<std::string>& args) { add(atOption(false, option, {}, message, args)); }

    // ---- the rules ----

    void removed(const char* option, const char* value, const std::string& instead = {})
    {
        Diagnostic d = *value ? atOption(false, option, {}, Diagnostics::Option_0_1_has_been_removed_Please_remove_it_from_your_configuration, {option, value})
                              : atOption(true, option, {}, Diagnostics::Option_0_has_been_removed_Please_remove_it_from_your_configuration, {option});
        if (!instead.empty())
            d.next.push_back(createMessageChain(Diagnostics::Use_0_instead, {instead}));
        add(std::move(d));
    }

    void verifyRemoved()
    {
        const CompilerOptions& o = options_;
        if (!o.baseUrl.empty()) {
            std::string instead;
            if (!config_.fileName.empty()) {
                std::string relative = getRelativePathFromDirectory(config_.directory, o.baseUrl, fs_.caseSensitive());
                relative = relative.empty() ? "*" : combinePaths(relative, "*");
                instead = "\"paths\": {\"*\": [\"" + (startsWith(relative, "../") && relative != "../*" ? relative : "./" + relative) + "\"]}";
            }
            removed("baseUrl", "", instead);
        }
        if (!o.outFile.empty())
            removed("outFile", "");
        if (o.downlevelIteration != Tri::Unset)
            removed("downlevelIteration", "");
        if (o.target == ScriptTarget::ES5)
            removed("target", "ES5");
        if (o.module == ModuleKind::AMD || o.module == ModuleKind::UMD || o.module == ModuleKind::System)
            removed("module", moduleKindName(o.module));
        if (o.moduleResolution == ModuleResolutionKind::Classic || o.moduleResolution == ModuleResolutionKind::Node10)
            removed("moduleResolution", moduleResolutionKindName(o.moduleResolution));
        if (o.alwaysStrict == Tri::False)
            removed("alwaysStrict", "false");
        if (o.esModuleInterop == Tri::False)
            removed("esModuleInterop", "false");
        if (o.allowSyntheticDefaultImports == Tri::False)
            removed("allowSyntheticDefaultImports", "false");
    }

    void verifyPairs()
    {
        const CompilerOptions& o = options_;
        const Message& without = Diagnostics::Option_0_cannot_be_specified_without_specifying_option_1;
        const Message& with = Diagnostics::Option_0_cannot_be_specified_with_option_1;
        const Message& withoutEither = Diagnostics::Option_0_cannot_be_specified_without_specifying_option_1_or_option_2;
        const bool strictNullChecks = getStrictOptionValue(o, &CompilerOptions::strictNullChecks);
        if (isTrue(o.strictPropertyInitialization) && !strictNullChecks)
            addForOption(without, "strictPropertyInitialization", "strictNullChecks");
        if (isTrue(o.exactOptionalPropertyTypes) && !strictNullChecks)
            addForOption(without, "exactOptionalPropertyTypes", "strictNullChecks");
        if (isTrue(o.isolatedDeclarations)) {
            if (getAllowJSCompilerOption(o))
                addForOption(with, "allowJs", "isolatedDeclarations");
            if (!getEmitDeclarations(o))
                addForOption(withoutEither, "isolatedDeclarations", "declaration", "composite");
        }
        if (isTrue(o.inlineSourceMap)) {
            if (isTrue(o.sourceMap))
                addForOption(with, "sourceMap", "inlineSourceMap");
            if (!o.mapRoot.empty())
                addForOption(with, "mapRoot", "inlineSourceMap");
        }
        if (isTrue(o.composite)) {
            if (o.declaration == Tri::False)
                addForOption(Diagnostics::Composite_projects_may_not_disable_declaration_emit, "declaration");
            if (o.incremental == Tri::False)
                addForOption(Diagnostics::Composite_projects_may_not_disable_incremental_compilation, "declaration");
        }
        if (isTrue(o.incremental) && config_.fileName.empty() && o.tsBuildInfoFile.empty())
            add(createCompilerDiagnostic(Diagnostics::Option_incremental_is_only_valid_with_a_known_configuration_file_like_tsconfig_json_or_when_tsBuildInfoFile_is_explicitly_provided));
        if (!isTrue(o.sourceMap) && !isTrue(o.inlineSourceMap)) {
            const Message& needsMap = Diagnostics::Option_0_can_only_be_used_when_either_option_inlineSourceMap_or_option_sourceMap_is_provided;
            if (isTrue(o.inlineSources))
                addForOption(needsMap, "inlineSources");
            if (!o.sourceRoot.empty())
                addForOption(needsMap, "sourceRoot");
        }
        if (!o.mapRoot.empty() && !isTrue(o.sourceMap) && !isTrue(o.declarationMap))
            addForOption(withoutEither, "mapRoot", "sourceMap", "declarationMap");
        if (!getEmitDeclarations(o)) {
            if (!o.declarationDir.empty())
                addForOption(withoutEither, "declarationDir", "declaration", "composite");
            if (isTrue(o.declarationMap))
                addForOption(withoutEither, "declarationMap", "declaration", "composite");
            if (isTrue(o.emitDeclarationOnly))
                addForOption(withoutEither, "emitDeclarationOnly", "declaration", "composite");
        }
        if (o.hasLib && isTrue(o.noLib))
            addForOption(with, "lib", "noLib");
        if (o.preserveConstEnums == Tri::False) {
            const char* const option = isTrue(o.verbatimModuleSyntax) ? "verbatimModuleSyntax" : isTrue(o.isolatedModules) ? "isolatedModules" : nullptr;
            if (option)
                add(atOption(true, "preserveConstEnums", option, Diagnostics::Option_preserveConstEnums_cannot_be_disabled_when_0_is_enabled, {option}));
        }
        if (isTrue(o.checkJs) && !getAllowJSCompilerOption(o))
            addForOption(without, "checkJs", "allowJs");
        if (isTrue(o.emitDecoratorMetadata) && !isTrue(o.experimentalDecorators))
            addForOption(without, "emitDecoratorMetadata", "experimentalDecorators");
    }

    void verifyJsx()
    {
        const CompilerOptions& o = options_;
        const auto notWithJsx = [&](const char* option) {
            add(atOption(true, option, {}, Diagnostics::Option_0_cannot_be_specified_when_option_jsx_is_1, {option, jsxEmitName(o.jsx)}));
        };
        const bool automatic = o.jsx == JsxEmit::ReactJSX || o.jsx == JsxEmit::ReactJSXDev;
        if (!o.jsxFactory.empty()) {
            if (!o.reactNamespace.empty())
                addForOption(Diagnostics::Option_0_cannot_be_specified_with_option_1, "reactNamespace", "jsxFactory");
            if (automatic)
                notWithJsx("jsxFactory");
            if (!isEntityNameText(o.jsxFactory))
                addForValue("jsxFactory", Diagnostics::Invalid_value_for_jsxFactory_0_is_not_a_valid_identifier_or_qualified_name, {o.jsxFactory});
        } else if (!o.reactNamespace.empty() && !isIdentifierText(o.reactNamespace)) {
            addForValue("reactNamespace", Diagnostics::Invalid_value_for_reactNamespace_0_is_not_a_valid_identifier, {o.reactNamespace});
        }
        if (!o.jsxFragmentFactory.empty()) {
            if (o.jsxFactory.empty())
                addForOption(Diagnostics::Option_0_cannot_be_specified_without_specifying_option_1, "jsxFragmentFactory", "jsxFactory");
            if (automatic)
                notWithJsx("jsxFragmentFactory");
            if (!isEntityNameText(o.jsxFragmentFactory))
                addForValue("jsxFragmentFactory", Diagnostics::Invalid_value_for_jsxFragmentFactory_0_is_not_a_valid_identifier_or_qualified_name, {o.jsxFragmentFactory});
        }
        if (!o.reactNamespace.empty() && automatic)
            notWithJsx("reactNamespace");
        if (!o.jsxImportSource.empty() && o.jsx == JsxEmit::React)
            notWithJsx("jsxImportSource");
    }

    void verifyModule()
    {
        const CompilerOptions& o = options_;
        if (isTrue(o.allowImportingTsExtensions) && !isTrue(o.noEmit) && !isTrue(o.emitDeclarationOnly) && !isTrue(o.rewriteRelativeImportExtensions))
            addForValue("allowImportingTsExtensions",
                        Diagnostics::Option_allowImportingTsExtensions_can_only_be_used_when_one_of_noEmit_emitDeclarationOnly_or_rewriteRelativeImportExtensions_is_set, {});
        const ModuleKind module = getEmitModuleKind(o);
        const ModuleResolutionKind resolution = getEmitModuleResolutionKind(o);
        const bool nodeModule = module >= ModuleKind::Node16 && module <= ModuleKind::NodeNext;
        const bool nodeResolution = resolution >= ModuleResolutionKind::Node16 && resolution <= ModuleResolutionKind::NodeNext;
        if (resolution == ModuleResolutionKind::Bundler && !(module >= ModuleKind::ES2015 && module <= ModuleKind::ESNext) &&
            module != ModuleKind::Preserve && module != ModuleKind::CommonJS)
            addForValue("moduleResolution", Diagnostics::Option_0_can_only_be_used_when_module_is_set_to_preserve_commonjs_or_es2015_or_later, {"bundler"});
        if (nodeModule && !nodeResolution)
            addForValue("moduleResolution", Diagnostics::Option_moduleResolution_must_be_set_to_0_or_left_unspecified_when_option_module_is_set_to_1,
                        {module == ModuleKind::NodeNext ? "NodeNext" : "Node16", moduleKindName(module)});
        else if (nodeResolution && !nodeModule)
            addForValue("module", Diagnostics::Option_module_must_be_set_to_0_when_option_moduleResolution_is_set_to_1,
                        {moduleResolutionKindName(resolution), moduleResolutionKindName(resolution)});
    }

    void verifyPaths()
    {
        const Json* paths = nullptr;
        for (const OptionValue& v : config_.values)
            if (std::string_view(v.option->name) == "paths" && v.value.isObject())
                paths = &v.value;
        if (!paths)
            return;
        const Node* const property = findProperty(compilerOptions_, "paths");
        const auto report = [&](const std::string& key, bool onKey, int element, const Message& message, const std::vector<std::string>& args) {
            const Node* pattern = property ? findProperty(property->initializer, key) : nullptr;
            const Node* node = pattern ? (onKey ? pattern->name : pattern->initializer) : nullptr;
            if (node && element >= 0 && node->is(Kind::ArrayLiteralExpression) && std::size_t(element) < node->list.size())
                node = node->list[std::size_t(element)];
            add(node ? at(node, message, args) : at(compilerOptionsProperty_ ? compilerOptionsProperty_->name : static_cast<Node*>(nullptr), message, args));
        };
        for (const auto& m : paths->members) {
            if (!hasZeroOrOneAsterisk(m.first))
                report(m.first, true, -1, Diagnostics::Pattern_0_can_have_at_most_one_Asterisk_character, {m.first});
            if (!m.second.isArray()) {
                report(m.first, false, -1, Diagnostics::Substitutions_for_pattern_0_should_be_an_array, {m.first});
                continue;
            }
            int i = 0;
            for (const Json& item : m.second.items) {
                if (item.type == Json::Type::Null)  // a network path, which has its own error
                    ++i;
                if (!item.isString())
                    continue;
                if (!hasZeroOrOneAsterisk(item.string))
                    report(m.first, false, i, Diagnostics::Substitution_0_in_pattern_1_can_have_at_most_one_Asterisk_character, {item.string, m.first});
                if (!pathIsRelative(item.string) && !isRootedDiskPath(normalizeSlashes(item.string)))
                    report(m.first, false, i, Diagnostics::Non_relative_paths_are_not_allowed_Did_you_forget_a_leading_Slash, {});
                ++i;
            }
            if (i == 0)
                report(m.first, false, -1, Diagnostics::Substitutions_for_pattern_0_shouldn_t_be_an_empty_array, {m.first});
        }
    }

    /// The references of the project, and of every project that it reaches.
    void verifyReferences()
    {
        std::unordered_set<std::string> seen;
        verifyReferencesOf(config_, seen);
    }
    void verifyReferencesOf(const ParsedConfig& parent, std::unordered_set<std::string>& seen)
    {
        const Node* list = nullptr;
        if (parent.file && parent.file->node) {
            const Node* root = parent.file->node->list.empty() ? static_cast<Node*>(nullptr) : parent.file->node->list[0]->expression;
            const Node* property = findProperty(root, "references");
            list = property && property->initializer && property->initializer->is(Kind::ArrayLiteralExpression) ? property->initializer : static_cast<Node*>(nullptr);
        }
        for (std::size_t i = 0; i < parent.references.size(); ++i) {
            const ProjectReference& r = parent.references[i];
            const Node* const node = list && i < list->list.size() ? list->list[i] : nullptr;
            const auto report = [&](const Message& message) {
                add(node ? createFileDiagnostic(parent.file.get(), node->pos, node->end - node->pos, message, {r.path})
                         : createCompilerDiagnostic(message, {r.path}));
            };
            const std::string key = fs_.key(resolveProjectReferencePath(r));
            const ParsedConfig* target = key == fs_.key(config_.fileName) ? &config_ : nullptr;
            for (const auto& p : loader_.projects)
                if (fs_.key(p->fileName) == key)
                    target = p.get();
            if (!target) {
                report(Diagnostics::File_0_not_found);
                continue;
            }
            if (!parent.fileNames.empty()) {
                if (!isTrue(target->options.composite))
                    report(Diagnostics::Referenced_project_0_must_have_setting_composite_Colon_true);
                if (isTrue(target == &config_ ? toCompilerOptions(config_.values).noEmit : target->options.noEmit))
                    report(Diagnostics::Referenced_project_0_may_not_disable_emit);
            }
            if (seen.insert(key).second)
                verifyReferencesOf(*target, seen);
        }
    }

    // ---- what the files would be written to ----

    /// A file that "tsc" would write JavaScript for (sourceFileMayBeEmitted).
    bool mayBeEmitted(const SourceFile& f) const
    {
        const Program::Loader::FileInfo* info = loader_.find(&f);
        if (f.isDeclarationFile || !info || info->fromProjectReference || program_.isSourceFileFromExternalLibrary(&f))
            return false;
        if (!isJsonSourceFile(&f))
            return true;
        if (config_.fileName.empty())
            return false;
        if (options_.rootDir.empty() && !isTrue(options_.composite))
            return true;
        return !options_.outDir.empty();
    }

    void verifyComposite()
    {
        if (!isTrue(options_.composite))
            return;
        std::unordered_set<std::string> roots;
        for (const std::string& f : config_.fileNames)
            roots.insert(fs_.key(f));
        for (const auto& f : program_.files)
            if (mayBeEmitted(*f) && !roots.count(f->path))
                addExplained(f.get(), Diagnostics::File_0_is_not_listed_within_the_file_list_of_project_1_Projects_must_list_all_files_or_use_an_include_pattern,
                             {f->fileName, config_.fileName});
    }

    static std::string commonDirectory(const std::vector<const SourceFile*>& files, bool caseSensitive)
    {
        std::vector<std::string> common;
        bool first = true;
        for (const SourceFile* f : files) {
            std::vector<std::string> parts = getPathComponents(getDirectoryPath(f->fileName));
            if (first) {
                common = std::move(parts);
                first = false;
                continue;
            }
            std::size_t n = 0;
            while (n < common.size() && n < parts.size() &&
                   (caseSensitive ? common[n] == parts[n] : toFileNameLowerCase(common[n]) == toFileNameLowerCase(parts[n])))
                ++n;
            common.resize(n);
        }
        return common.empty() ? std::string() : getPathFromPathComponents(common);
    }

    void verifyOutput()
    {
        std::vector<const SourceFile*> emitted;
        for (const auto& f : program_.files)
            if (mayBeEmitted(*f))
                emitted.push_back(f.get());
        const CompilerOptions& o = options_;
        const std::string root = o.rootDir.empty() && !config_.fileName.empty() ? config_.directory : o.rootDir;
        if (!root.empty() && (!o.outDir.empty() || !o.rootDir.empty() || !o.sourceRoot.empty() || !o.mapRoot.empty() ||
                              (getEmitDeclarations(o) && !o.declarationDir.empty())))
            for (const SourceFile* f : emitted)
                if (!containsPath(root, f->fileName, fs_.caseSensitive()))
                    addExplained(f, Diagnostics::File_0_is_not_under_rootDir_1_rootDir_is_expected_to_contain_all_source_files, {f->fileName, root});
        if (isTrue(o.noEmit))
            return;
        const std::string common = commonDirectory(emitted, fs_.caseSensitive());
        if (o.rootDir.empty() && !isTrue(o.composite) && !config_.fileName.empty() && !common.empty() && (!o.outDir.empty() || !o.declarationDir.empty()) &&
            fs_.key(common) != fs_.key(config_.directory)) {
            const char* const option = !o.outDir.empty() ? "outDir" : "declarationDir";
            Diagnostic d = atOption(true, option, {},
                                    Diagnostics::The_common_source_directory_of_0_is_1_The_rootDir_setting_must_be_explicitly_set_to_this_or_another_path_to_adjust_your_output_s_file_layout,
                                    {std::string(getBaseFileName(config_.fileName)),
                                     ensurePathIsNonModuleName(getRelativePathFromDirectory(config_.directory, common, fs_.caseSensitive()))});
            d.next.push_back(createMessageChain(Diagnostics::Visit_https_Colon_Slash_Slashaka_ms_Slashts6_for_migration_information));
            add(std::move(d));
        }
        const std::string from = root.empty() ? common : root;
        std::unordered_set<std::string> written;
        for (const SourceFile* f : emitted) {
            const std::string_view extension = tryGetExtensionFromPath(f->fileName);
            const auto output = [&](const std::string& directory, const std::string& newExtension) {
                std::string name = f->fileName;
                if (!directory.empty())
                    name = getNormalizedAbsolutePath(getRelativePathFromDirectory(from, name, fs_.caseSensitive()), directory);
                return name.substr(0, name.size() - extension.size()) + newExtension;
            };
            const bool json = extension == ".json";
            if (!isTrue(o.emitDeclarationOnly) && !(json && o.outDir.empty())) {
                const char* const js = json                                                                                 ? ".json"
                                       : extension == ".mts" || extension == ".mjs"                                          ? ".mjs"
                                       : extension == ".cts" || extension == ".cjs"                                          ? ".cjs"
                                       : o.jsx == JsxEmit::Preserve && (extension == ".tsx" || extension == ".jsx") ? ".jsx"
                                                                                                                             : ".js";
                verifyOutputFile(output(o.outDir, js), written);
            }
            if (getEmitDeclarations(o) && !json) {
                const char* const dts = extension == ".mts" || extension == ".mjs" ? ".d.mts" : extension == ".cts" || extension == ".cjs" ? ".d.cts" : ".d.ts";
                verifyOutputFile(output(o.declarationDir.empty() ? o.outDir : o.declarationDir, dts), written);
            }
        }
    }
    void verifyOutputFile(const std::string& path, std::unordered_set<std::string>& written)
    {
        const std::string key = fs_.key(path);
        const auto input = loader_.byPath.find(key);
        if (input != loader_.byPath.end() && input->second->path == key)
            add(createCompilerDiagnostic(Diagnostics::Cannot_write_file_0_because_it_would_overwrite_input_file, {path}));
        if (!written.insert(key).second)
            add(createCompilerDiagnostic(Diagnostics::Cannot_write_file_0_because_it_would_be_overwritten_by_multiple_input_files, {path}));
    }

    Program& program_;
    Program::Loader& loader_;
    const ParsedConfig& config_;
    const CompilerOptions& options_;
    FileSystem& fs_;
    Node* compilerOptions_ = nullptr;
    Node* compilerOptionsProperty_ = nullptr;
};

}  // namespace

void verifyCompilerOptions(Program& program)
{
    Verifier(program).run();
}

}  // namespace tsc
}  // namespace internal
}  // namespace script

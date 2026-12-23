// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The name one file has to use for another one (TypeScript's moduleSpecifiers): "foo" for a package that can be reached,
// else a relative path. A path into the "node_modules" of another package is one that works on this computer only.
#include "module_specifiers.hpp"

#include <algorithm>

#include "script/internal/tsc/utilities.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace {

constexpr std::string_view kNodeModules = "/node_modules/";

bool containsIgnoredPath(std::string_view path)
{
    return path.find("/node_modules/.") != std::string_view::npos || path.find("/.git") != std::string_view::npos ||
           path.find("/.#") != std::string_view::npos;
}

bool isNodeModulesOrScope(const std::string& name) { return toFileNameLowerCase(name) == "node_modules" || startsWith(name, "@"); }

std::string withSlash(std::string directory)
{
    if (!endsWith(directory, "/"))
        directory += '/';
    return directory;
}

bool hasAnyExtension(std::string_view path, std::initializer_list<std::string_view> extensions)
{
    return std::any_of(extensions.begin(), extensions.end(), [&](std::string_view e) { return fileExtensionIs(path, e); });
}
bool hasTsExtension(std::string_view path) { return hasAnyExtension(path, {".ts", ".tsx", ".mts", ".cts"}); }
bool hasJsExtension(std::string_view path) { return hasAnyExtension(path, {".js", ".jsx", ".mjs", ".cjs"}); }
/// Files that no import without an extension finds.
bool needsExtension(std::string_view path) { return hasAnyExtension(path, {".mts", ".cts", ".mjs", ".cjs"}); }

/// The places in a path into "node_modules" where its names start. "packageRoot" is the end of the package's directory.
struct NodeModulePath
{
    std::size_t topNodeModules = 0, topPackageName = 0, packageRoot = 0;
};

/// False when the path is in no package.
bool getNodeModulePathParts(const std::string& path, NodeModulePath& parts)
{
    const std::size_t top = path.find(kNodeModules), last = path.rfind(kNodeModules);
    if (top == std::string::npos)
        return false;
    parts.topNodeModules = top;
    parts.topPackageName = top + kNodeModules.size() - 1;
    const std::size_t name = last + kNodeModules.size();
    parts.packageRoot = path.find('/', name);
    if (parts.packageRoot != std::string::npos && path[name] == '@')
        parts.packageRoot = path.find('/', parts.packageRoot + 1);
    return parts.packageRoot != std::string::npos;
}

/// "@types/a__b" is the package "@a/b".
std::string getPackageNameFromTypesPackageName(std::string name)
{
    if (!startsWith(name, "@types/"))
        return name;
    name.erase(0, 7);
    const std::size_t scope = name.find("__");
    return scope == std::string::npos ? name : "@" + name.substr(0, scope) + "/" + name.substr(scope + 2);
}

std::string replaceFirstStar(std::string text, const std::string& with)
{
    const std::size_t star = text.find('*');
    return star == std::string::npos ? text : text.replace(star, 1, with);
}

}  // namespace

// ------------------------------------------------------------------ symbolic links ---

void KnownSymlinks::addFromResolution(const ResolvedModule& resolved)
{
    if (resolved.originalPath.empty() || resolved.resolvedFileName.empty())
        return;
    std::vector<std::string> real = getPathComponents(resolved.resolvedFileName), link = getPathComponents(resolved.originalPath);
    bool isDirectory = false;
    while (real.size() >= 2 && link.size() >= 2 && !isNodeModulesOrScope(real[real.size() - 2]) &&
           !isNodeModulesOrScope(link[link.size() - 2]) && fs_.key(real.back()) == fs_.key(link.back())) {
        real.pop_back();
        link.pop_back();
        isDirectory = true;
    }
    if (!isDirectory)
        return;
    // (What pnpm links to each other inside of "node_modules/.pnpm" names no module.)
    const std::string directory = getPathFromPathComponents(link);
    if (containsIgnoredPath(fs_.key(directory)))
        return;
    std::vector<std::string>& links = links_[fs_.key(withSlash(getPathFromPathComponents(real)))];
    if (std::find(links.begin(), links.end(), directory) == links.end())
        links.push_back(directory);
}

const std::vector<std::string>* KnownSymlinks::linksTo(const std::string& directory) const
{
    const auto it = links_.find(fs_.key(withSlash(directory)));
    return it == links_.end() ? nullptr : &it->second;
}

// ------------------------------------------------------------------ module names ---

ModuleSpecifiers::ModuleSpecifiers(const Program& program, const SourceFile& from)
    : program_(program),
      from_(from),
      options_(program.options),
      resolver_(*program.loader->resolver),
      fs_(*program.loader->fs),
      directory_(getDirectoryPath(from.fileName)),
      defaultMode_(importSyntaxAffectsModuleResolution(program.options) ? program.getImpliedNodeFormatForEmit(&from) : ModuleFormat::None),
      nodeNext_(getEmitModuleResolutionKind(program.options) >= ModuleResolutionKind::Node16 &&
                getEmitModuleResolutionKind(program.options) <= ModuleResolutionKind::NodeNext)
{
}

const std::string& ModuleSpecifiers::ofModule(const Symbol* module, ModuleFormat mode)
{
    const auto entry = names_.emplace(std::make_pair(module, mode), std::string());
    if (entry.second)
        entry.first->second = compute(module, mode == ModuleFormat::None ? defaultMode_ : mode);
    return entry.first->second;
}

std::string ModuleSpecifiers::compute(const Symbol* module, ModuleFormat mode)
{
    const SourceFile* target = nullptr;
    for (const Node* declaration : module->declarations) {
        if (declaration->kind == Kind::SourceFile && !target)
            target = getSourceFileOfNode(declaration);
        else if (declaration->kind == Kind::ModuleDeclaration && declaration->name->kind == Kind::StringLiteral &&
                 !isExternalModuleNameRelative(str(declaration->name->text)))
            return std::string(str(declaration->name->text));
    }
    if (!target)
        return {};
    prepare();
    const std::vector<ModulePath> paths = getAllModulePaths(*target);
    std::string existing = existingSpecifier(paths, *target, mode);
    if (!existing.empty())
        return existing;
    const bool isInNodeModules = std::any_of(paths.begin(), paths.end(), [](const ModulePath& p) { return p.isInNodeModules; });
    std::string asPackage, fromPaths, fromRedirect, relative;
    const auto keepFirst = [](std::string& kept, std::string name) {
        if (kept.empty())
            kept = std::move(name);
    };
    for (const ModulePath& path : paths) {
        std::string name = path.isInNodeModules ? nameAsNodeModule(path, mode) : std::string();
        const bool hasName = !name.empty();
        keepFirst(asPackage, std::move(name));
        if (hasName && path.isRedirect)
            return asPackage;
        std::string local = localSpecifier(path, mode, /*pathsOnly*/ path.isRedirect || hasName);
        if (local.empty())
            continue;
        if (path.isRedirect)
            keepFirst(fromRedirect, std::move(local));
        else if (!pathIsRelative(local) && !isRootedDiskPath(local))
            keepFirst(local.find(kNodeModules) != std::string::npos ? relative : fromPaths, std::move(local));
        // Of a file in "node_modules" that another package can reach, the path through there counts, and not the real one.
        else if (!isInNodeModules || path.isInNodeModules)
            keepFirst(relative, std::move(local));
    }
    return !fromPaths.empty() ? fromPaths : !fromRedirect.empty() ? fromRedirect : !asPackage.empty() ? asPackage : relative;
}

/// Finds the symbolic links: those the imports of the program went through, and those to the dependencies of the package.
void ModuleSpecifiers::prepare()
{
    if (ownSymlinks_)
        return;
    ownSymlinks_ = std::make_unique<KnownSymlinks>(fs_);
    Program::Loader& loader = *program_.loader;
    std::call_once(loader.symlinksOnce, [&] {
        const auto links = std::make_shared<KnownSymlinks>(fs_);
        for (const auto& info : loader.info)
            for (const auto* resolutions : {&info.second.modules, &info.second.types})
                for (const auto& resolution : *resolutions)
                    links->addFromResolution(resolution.second);
        loader.symlinks = links;
    });
    if (from_.fileName.find(kNodeModules) != std::string::npos)
        return;
    const PackageJson* const package = resolver_.getPackageScopeForPath(directory_);
    if (!package)
        return;
    for (const char* field : {"dependencies", "peerDependencies", "optionalDependencies"})
        for (const auto& dependency : package->contents[field].members)
            ownSymlinks_->addFromResolution(resolver_.resolveModuleName(dependency.first, combinePaths(package->directory, "package.json"),
                                                                     defaultMode_, options_));
}

/// Every name the file has, through symbolic links too: first the ones that are close to the importing file.
std::vector<ModuleSpecifiers::ModulePath> ModuleSpecifiers::getAllModulePaths(const SourceFile& target) const
{
    std::vector<ModulePath> targets;
    const Program::Loader::FileInfo* const info = program_.loader->find(&target);
    if (info && info->fromProjectReference)
        for (const auto& output : program_.loader->sourceOfOutput)
            if (fs_.key(output.second) == fs_.key(target.fileName))
                targets.push_back({output.first, true, false});
    targets.push_back({target.fileName, false, false});

    std::vector<ModulePath> found;
    const auto add = [&](std::string path, bool isRedirect) {
        const bool isInNodeModules = path.find(kNodeModules) != std::string::npos;
        if (std::none_of(found.begin(), found.end(), [&](const ModulePath& p) { return p.path == path; }))
            found.push_back({std::move(path), isRedirect, isInNodeModules});
    };
    bool filtersIgnored = !std::all_of(targets.begin(), targets.end(), [](const ModulePath& t) { return containsIgnoredPath(t.path); });
    for (std::string directory = getDirectoryPath(target.fileName);;) {
        std::vector<std::string> links;
        for (const KnownSymlinks* known : {program_.loader->symlinks.get(), static_cast<const KnownSymlinks*>(ownSymlinks_.get())})
            if (const std::vector<std::string>* const some = known->linksTo(directory))
                links.insert(links.end(), some->begin(), some->end());
        // A package does not import itself through a link.
        if (!links.empty() && containsPath(directory, from_.fileName, fs_.caseSensitive()))
            break;
        for (const ModulePath& t : targets)
            if (containsPath(directory, t.path, fs_.caseSensitive()))
                for (const std::string& link : links) {
                    add(combinePaths(link, getRelativePathFromDirectory(directory, t.path, fs_.caseSensitive())), t.isRedirect);
                    filtersIgnored = true;
                }
        std::string parent = getDirectoryPath(directory);
        if (parent == directory)
            break;
        directory = std::move(parent);
    }
    for (const ModulePath& t : targets)
        if (!filtersIgnored || !containsIgnoredPath(t.path))
            add(t.path, t.isRedirect);

    const auto isBefore = [](const ModulePath& a, const ModulePath& b) {
        if (a.isRedirect != b.isRedirect)
            return b.isRedirect;
        const auto slashesA = std::count(a.path.begin(), a.path.end(), '/'), slashesB = std::count(b.path.begin(), b.path.end(), '/');
        return slashesA != slashesB ? slashesA < slashesB : a.path < b.path;
    };
    std::vector<ModulePath> sorted;
    const auto take = [&](const std::string& directory) {
        const auto first = std::stable_partition(found.begin(), found.end(), [&](const ModulePath& p) {
            return !startsWith(fs_.key(p.path), directory);
        });
        std::stable_sort(first, found.end(), isBefore);
        std::move(first, found.end(), std::back_inserter(sorted));
        found.erase(first, found.end());
    };
    for (std::string directory = fs_.key(directory_); !found.empty();) {
        take(withSlash(directory));
        std::string parent = getDirectoryPath(directory);
        if (parent == directory)
            break;
        directory = std::move(parent);
    }
    take("");
    return sorted;
}

/// What the file already imports the module as.
std::string ModuleSpecifiers::existingSpecifier(const std::vector<ModulePath>& paths, const SourceFile& target, ModuleFormat mode) const
{
    if (std::none_of(paths.begin(), paths.end(), [&](const ModulePath& p) { return fs_.key(p.path) == fs_.key(target.fileName); }))
        return {};
    for (const Node* specifier : from_.imports) {
        const ModuleFormat usage = program_.getModeForUsageLocation(&from_, specifier);
        const ResolvedModule* const resolved = program_.getResolvedModule(&from_, str(specifier->text), usage);
        if (resolved && resolved->file == &target && (usage == mode || usage == ModuleFormat::None || mode == ModuleFormat::None))
            return std::string(str(specifier->text));
    }
    return {};
}

// ------------------------------------------------------------------ endings ---

ModuleSpecifiers::Ending ModuleSpecifiers::preferredEnding(ModuleFormat mode) const
{
    const bool mayImportTs = isTrue(options_.allowImportingTsExtensions) || isTrue(options_.rewriteRelativeImportExtensions) ||
                             from_.isDeclarationFile;
    const auto fromImports = [&] {
        bool usesJs = false;
        for (const Node* specifier : from_.imports) {
            const std::string_view text = str(specifier->text);
            if (!pathIsRelative(text) || needsExtension(text) ||
                (nodeNext_ && mode == ModuleFormat::CommonJS && program_.getModeForUsageLocation(&from_, specifier) == ModuleFormat::ESM))
                continue;
            if (hasTsExtension(text))
                return Ending::Ts;
            usesJs = usesJs || hasJsExtension(text);
        }
        return usesJs ? Ending::Js : Ending::Minimal;
    };
    if (mode == ModuleFormat::ESM)
        return mayImportTs && fromImports() != Ending::Js ? Ending::Ts : Ending::Js;
    if (mayImportTs)
        return fromImports();
    for (const Node* specifier : from_.imports) {
        const std::string_view text = str(specifier->text);
        if (pathIsRelative(text) && !needsExtension(text))
            return hasJsExtension(text) || hasTsExtension(text) ? Ending::Js : Ending::Minimal;
    }
    return Ending::Minimal;
}

/// The preferred one first.
std::vector<ModuleSpecifiers::Ending> ModuleSpecifiers::allowedEndings(ModuleFormat mode) const
{
    if (mode == ModuleFormat::ESM && nodeNext_)
        return isTrue(options_.allowImportingTsExtensions) || isTrue(options_.rewriteRelativeImportExtensions)
                   ? std::vector<Ending>{Ending::Ts, Ending::Js}
                   : std::vector<Ending>{Ending::Js};
    switch (preferredEnding(mode)) {
        case Ending::Js: return {Ending::Js, Ending::Minimal, Ending::Index};
        case Ending::Ts: return {Ending::Ts, Ending::Minimal, Ending::Js, Ending::Index};
        case Ending::Index: return {Ending::Index, Ending::Minimal, Ending::Js};
        case Ending::Minimal: break;
    }
    return {Ending::Minimal, Ending::Index, Ending::Js};
}

/// The extension of what a file is compiled to; "" for none.
std::string ModuleSpecifiers::jsExtension(std::string_view fileName) const
{
    if (hasAnyExtension(fileName, {".mts", ".mjs"}))
        return ".mjs";
    if (hasAnyExtension(fileName, {".cts", ".cjs"}))
        return ".cjs";
    if (fileExtensionIs(fileName, ".tsx"))
        return options_.jsx == JsxEmit::Preserve ? ".jsx" : ".js";
    if (fileExtensionIs(fileName, ".ts"))
        return ".js";
    return hasAnyExtension(fileName, {".js", ".jsx", ".json"}) ? std::string(tryGetExtensionFromPath(fileName)) : std::string();
}

/// "directory": where "fileName" is relative to, to look for a file that the name without "/index" would find instead.
std::string ModuleSpecifiers::processEnding(const std::string& fileName, const std::vector<Ending>& endings, const std::string* directory) const
{
    const std::string withoutExtension(removeFileExtension(fileName));
    if (hasAnyExtension(fileName, {".json", ".mjs", ".cjs"}) || withoutExtension == fileName)
        return fileName;
    const auto priority = [&](Ending ending) { return std::find(endings.begin(), endings.end(), ending); };
    if (hasAnyExtension(fileName, {".mts", ".cts"})) {
        if (!isDeclarationFileName(fileName) && priority(Ending::Ts) < priority(Ending::Js))
            return fileName;
        return withoutExtension + jsExtension(fileName);
    }
    if (!fileExtensionIs(fileName, ".d.ts") && fileExtensionIs(fileName, ".ts")) {
        // "a.d.json.ts" is about "a.json".
        const std::size_t name = fileName.rfind('/') + 1, declaration = fileName.find(".d.", name);
        if (declaration != std::string::npos)
            return fileName.substr(0, declaration) + fileName.substr(declaration + 2, fileName.size() - declaration - 5);
    }
    switch (endings[0]) {
        case Ending::Minimal: {
            if (!endsWith(withoutExtension, "/index"))
                return withoutExtension;
            const std::string withoutIndex = withoutExtension.substr(0, withoutExtension.size() - 6);
            if (directory)
                for (const char* extension : {".ts", ".tsx", ".d.ts", ".js", ".jsx", ".json"})
                    if (fs_.fileExists(combinePaths(*directory, withoutIndex + extension)))
                        return withoutExtension;
            return withoutIndex;
        }
        case Ending::Index: return withoutExtension;
        case Ending::Js: return withoutExtension + jsExtension(fileName);
        case Ending::Ts: break;
    }
    if (!isDeclarationFileName(fileName))
        return fileName;
    return std::min(priority(Ending::Minimal), priority(Ending::Index)) < priority(Ending::Js)
               ? withoutExtension
               : withoutExtension + jsExtension(fileName);
}

// ------------------------------------------------------------------ packages ---

/// The name of a file in "node_modules" that the importing file can reach; "" for none.
std::string ModuleSpecifiers::nameAsNodeModule(const ModulePath& modulePath, ModuleFormat mode) const
{
    const std::string& path = modulePath.path;
    NodeModulePath parts;
    if (!getNodeModulePathParts(path, parts) || !startsWith(fs_.key(directory_), fs_.key(path.substr(0, parts.topNodeModules))))
        return {};
    const std::vector<Ending> endings = allowedEndings(mode);
    const auto packageName = [&](const std::string& specifier) {
        return getPackageNameFromTypesPackageName(specifier.substr(parts.topPackageName + 1));
    };
    std::string shortest;  // of the directories up to the file, the first that gives the file another name
    for (std::size_t root = parts.packageRoot; root != std::string::npos; root = path.find('/', root + 1)) {
        const std::string directory = path.substr(0, root);
        std::string file = path;
        if (const PackageJson& package = resolver_.getPackageJson(directory); package.exists) {
            const Json& exports = package.contents["exports"];
            if (options_.resolvePackageJsonExports != Tri::False && (exports.isString() || exports.isArray() || exports.isObject())) {
                const bool import = mode == ModuleFormat::ESM || (mode == ModuleFormat::None && !nodeNext_);
                std::vector<std::string> conditions{import ? "import" : "require", "types"};
                if (nodeNext_)
                    conditions.push_back("node");
                conditions.insert(conditions.end(), options_.customConditions.begin(), options_.customConditions.end());
                if (!exports.isObject() || exports.members.empty() || !startsWith(exports.members[0].first, "."))
                    return nameFromExports(path, directory, packageName(directory), exports, conditions, 0);
                for (const auto& entry : exports.members) {
                    const std::string name = getNormalizedAbsolutePath(combinePaths(packageName(directory), entry.first), "");
                    const char kind = endsWith(entry.first, "/") ? '/' : entry.first.find('*') != std::string::npos ? '*' : 0;
                    std::string found = nameFromExports(path, directory, name, entry.second, conditions, kind);
                    if (!found.empty())
                        return found;
                }
                return {};
            }
            bool isBlocked = false;
            if (package.hasVersionPaths) {
                const std::string name = nameFromPaths(path.substr(directory.size() + 1), package.versionPaths, endings, directory);
                isBlocked = name.empty();
                if (!isBlocked)
                    file = combinePaths(directory, name);
            }
            const Json* main = nullptr;
            for (const char* field : {"typings", "types", "main"})
                if (!main && package.contents[field].present() && package.contents[field].string != "")
                    main = &package.contents[field];
            const std::string mainName = main ? main->string : "index.js";
            const bool isMapped = isBlocked && std::any_of(package.versionPaths.begin(), package.versionPaths.end(), [&](const auto& p) {
                const std::size_t star = p.first.find('*');
                return star == std::string::npos ? p.first == mainName
                                                 : mainName.size() + 1 >= p.first.size() && startsWith(mainName, p.first.substr(0, star)) &&
                                                       endsWith(mainName, p.first.substr(star + 1));
            });
            if (!isMapped && !mainName.empty()) {
                const std::string mainFile = fs_.key(getNormalizedAbsolutePath(mainName, directory)), candidate = fs_.key(file);
                if (removeFileExtension(mainFile) == removeFileExtension(candidate))
                    return packageName(directory);
                if (package.contents["type"].string != "module" && !needsExtension(candidate) &&
                    getDirectoryPath(candidate) == removeTrailingSlash(mainFile) &&
                    removeFileExtension(getBaseFileName(candidate)) == "index")
                    return packageName(directory);
            }
        } else {
            const std::string name = fs_.key(file.substr(parts.packageRoot + 1));
            if (name == "index.d.ts" || name == "index.js" || name == "index.ts" || name == "index.tsx")
                return packageName(directory);
        }
        if (shortest.empty())
            shortest = file;
    }
    return modulePath.isRedirect ? std::string() : packageName(processEnding(shortest, endings));
}

/// The name that "exports" gives a file. "kind": '/' for the name of a directory, '*' for a pattern, 0 for one name.
std::string ModuleSpecifiers::nameFromExports(const std::string& target, const std::string& directory, const std::string& name,
                                              const Json& exports, const std::vector<std::string>& conditions, char kind) const
{
    if (exports.isArray()) {
        for (const Json& item : exports.items)
            if (std::string found = nameFromExports(target, directory, name, item, conditions, kind); !found.empty())
                return found;
        return {};
    }
    if (exports.isObject()) {
        for (const auto& condition : exports.members) {
            const std::string& key = condition.first;
            if (key != "default" && std::find(conditions.begin(), conditions.end(), key) == conditions.end() &&
                !(startsWith(key, "types@") && versionRangeContainsTypeScript(std::string_view(key).substr(6))))
                continue;
            if (std::string found = nameFromExports(target, directory, name, condition.second, conditions, kind); !found.empty())
                return found;
        }
        return {};
    }
    // (A "/" at the end stands for a directory, and that is no module.)
    if (!exports.isString() || (kind != '/' && endsWith(exports.string, "/")))
        return {};
    const std::string pattern = getNormalizedAbsolutePath(combinePaths(directory, exports.string), "");
    const std::size_t star = pattern.find('*');
    const std::string written = hasTsExtension(target) ? std::string(removeFileExtension(target)) + jsExtension(target) : std::string();
    for (const std::string& file : {written, target}) {
        if (file.empty())
            continue;
        if (kind == 0 && fs_.key(file) == fs_.key(pattern))
            return name;
        if (kind == '/' && containsPath(pattern, file, fs_.caseSensitive()))
            return getNormalizedAbsolutePath(combinePaths(combinePaths(name, exports.string),
                                                          getRelativePathFromDirectory(pattern, file, /*caseSensitive*/ true)), "");
        if (kind == '*' && star != std::string::npos && file.size() + 1 >= pattern.size() &&
            startsWith(fs_.key(file), fs_.key(pattern.substr(0, star))) && endsWith(fs_.key(file), fs_.key(pattern.substr(star + 1))))
            return replaceFirstStar(name, file.substr(star, file.size() + 1 - pattern.size()));
    }
    return {};
}

/// The name that "paths" gives a file, which is relative to "base"; "" for none.
std::string ModuleSpecifiers::nameFromPaths(const std::string& relative,
                                            const std::vector<std::pair<std::string, std::vector<std::string>>>& paths,
                                            const std::vector<Ending>& endings, const std::string& base) const
{
    for (const auto& entry : paths)
        for (const std::string& written : entry.second) {
            std::string pattern = getRelativePathFromDirectory(base, getNormalizedAbsolutePath(written, base), fs_.caseSensitive());
            const std::size_t star = pattern.find('*');
            std::vector<std::pair<std::string, bool>> candidates;  // with true: the name is without "/index"
            for (const Ending ending : endings)
                candidates.emplace_back(processEnding(relative, {ending}), ending == Ending::Minimal);
            if (!tryGetExtensionFromPath(pattern).empty())
                candidates.emplace_back(relative, false);
            for (const auto& candidate : candidates) {
                const std::string& value = candidate.first;
                std::string matched;
                if (star == std::string::npos) {
                    if (value != pattern)
                        continue;
                } else {
                    if (value.size() + 1 < pattern.size() || !startsWith(value, pattern.substr(0, star)) ||
                        !endsWith(value, pattern.substr(star + 1)))
                        continue;
                    matched = value.substr(star, value.size() + 1 - pattern.size());
                    if (pathIsRelative(matched))
                        continue;
                }
                if (!candidate.second || value == processEnding(relative, {Ending::Minimal}, &base))
                    return replaceFirstStar(entry.first, matched);
            }
        }
    return {};
}

/// The name from "paths", or the relative path; "pathsOnly": no relative path.
std::string ModuleSpecifiers::localSpecifier(const ModulePath& modulePath, ModuleFormat mode, bool pathsOnly) const
{
    if (pathsOnly && !options_.hasPaths)
        return {};
    const std::vector<Ending> endings = allowedEndings(mode);
    std::string relative = getRelativePathFromDirectory(directory_, modulePath.path, fs_.caseSensitive());
    if (!pathIsRelative(relative) && !isRootedDiskPath(relative))
        relative.insert(0, "./");
    relative = processEnding(relative, endings);
    if (!options_.hasPaths)
        return relative;
    const std::string base = !options_.pathsBasePath.empty() ? options_.pathsBasePath : fs_.currentDirectory();
    const std::string name = nameFromPaths(getRelativePathFromDirectory(base, modulePath.path, fs_.caseSensitive()), options_.paths, endings, base);
    if (pathsOnly)
        return name;
    if (name.empty() || pathIsRelative(name))
        return relative;
    // Inside of one package the relative path is the better one.
    const std::string project = options_.configFilePath.empty() ? fs_.currentDirectory() : getDirectoryPath(options_.configFilePath);
    if (containsPath(project, directory_, fs_.caseSensitive()) != containsPath(project, modulePath.path, fs_.caseSensitive()))
        return name;
    const PackageJson* const ofTarget = resolver_.getPackageScopeForPath(getDirectoryPath(modulePath.path));
    return ofTarget == resolver_.getPackageScopeForPath(directory_) ? relative : name;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script

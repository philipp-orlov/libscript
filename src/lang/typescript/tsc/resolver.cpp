// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Which file a module name stands for: module resolution as TypeScript 7.1 does it (moduleNameResolver.ts), for "bundler",
// "node16" and "nodenext".
#include "script/internal/tsc/loader.hpp"

#include <algorithm>
#include <cstdlib>

#include "script/internal/tsc/utilities.hpp"

namespace script {
namespace internal {
namespace tsc {

// ---------------------------------------------------------------- versions ---

namespace {

struct Version
{
    int major = 0, minor = 0, patch = 0;
};
constexpr Version kVersion{7, 1, 2};

int compare(const Version& a, const Version& b)
{
    if (a.major != b.major)
        return a.major < b.major ? -1 : 1;
    if (a.minor != b.minor)
        return a.minor < b.minor ? -1 : 1;
    return a.patch == b.patch ? 0 : a.patch < b.patch ? -1 : 1;
}

/// "1.2", "1.x": which parts are given. A prerelease or build tag after a full version is skipped.
struct PartialVersion
{
    Version version;
    bool anyMajor = false, anyMinor = false, anyPatch = false;
};

bool parsePartialVersion(std::string_view text, PartialVersion& out)
{
    int* const parts[] = {&out.version.major, &out.version.minor, &out.version.patch};
    bool* const any[] = {&out.anyMajor, &out.anyMinor, &out.anyPatch};
    std::size_t at = 0;
    for (int i = 0; i < 3; ++i) {
        if (i > 0) {
            if (at == text.size()) {
                *any[i] = true;
                continue;
            }
            if (text[at++] != '.')
                return false;
        }
        if (at == text.size())
            return false;
        if (text[at] == 'x' || text[at] == 'X' || text[at] == '*') {
            *any[i] = true;
            ++at;
            continue;
        }
        const std::size_t start = at;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9' && at - start < 9)
            *parts[i] = *parts[i] * 10 + (text[at++] - '0');
        if (at == start || (text[start] == '0' && at - start > 1))
            return false;
    }
    if (at < text.size() && text[at] != '-' && text[at] != '+')
        return false;
    for (; at < text.size(); ++at) {
        const char c = text[at];
        if (!((c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z') || c == '-' || c == '.' || c == '+'))
            return false;
    }
    if (out.anyMajor)
        out.anyMinor = true;
    if (out.anyMinor)
        out.anyPatch = true;
    return true;
}

/// One comparator, "^1.2" or ">=4".
bool testComparator(std::string_view op, std::string_view text, bool& matches)
{
    PartialVersion p;
    if (!parsePartialVersion(text, p))
        return false;
    const Version& v = p.version;
    const Version nextMajor{v.major + 1, 0, 0}, nextMinor{v.major, v.minor + 1, 0}, nextPatch{v.major, v.minor, v.patch + 1};
    const auto below = [](const Version& limit) { return compare(kVersion, limit) < 0; };
    const bool atLeast = compare(kVersion, v) >= 0;
    if (p.anyMajor) {
        matches = op != "<" && op != ">";
        return true;
    }
    if (op == "~") {
        matches = atLeast && below(p.anyMinor ? nextMajor : nextMinor);
    } else if (op == "^") {
        matches = atLeast && below(v.major > 0 || p.anyMinor ? nextMajor : v.minor > 0 || p.anyPatch ? nextMinor : nextPatch);
    } else if (op == "<") {
        matches = !atLeast;
    } else if (op == ">=") {
        matches = atLeast;
    } else if (op == "<=" || op == ">") {
        const Version limit = p.anyMinor ? nextMajor : p.anyPatch ? nextMinor : nextPatch;
        matches = op == "<=" ? below(limit) : !below(limit);
    } else {
        matches = atLeast && below(p.anyMinor ? nextMajor : p.anyPatch ? nextMinor : nextPatch);
    }
    return true;
}

}  // namespace

bool versionRangeContainsTypeScript(std::string_view range, bool* valid)
{
    bool any = false, good = true;
    for (std::size_t at = 0; at <= range.size();) {
        const std::size_t end = std::min(range.find("||", at), range.size());
        std::string_view part = range.substr(at, end - at);
        at = end + 2;
        std::vector<std::string_view> words;
        for (std::size_t i = 0; i < part.size();) {
            if (part[i] == ' ' || part[i] == '\t') {
                ++i;
                continue;
            }
            std::size_t e = i;
            while (e < part.size() && part[e] != ' ' && part[e] != '\t')
                ++e;
            words.push_back(part.substr(i, e - i));
            i = e;
        }
        bool all = true;
        if (words.size() == 3 && words[1] == "-") {
            bool low = false, high = false;
            good = good && testComparator(">=", words[0], low) && testComparator("<=", words[2], high);
            all = low && high;
        } else {
            for (std::size_t i = 0; i < words.size() && good; ++i) {
                std::string_view w = words[i];
                const std::size_t digits = w.find_first_not_of("~^<>=");
                const std::string_view op = w.substr(0, digits);
                w = digits == std::string_view::npos && i + 1 < words.size() ? words[++i]  // ">= 4"
                    : digits == std::string_view::npos                       ? std::string_view()
                                                                             : w.substr(digits);
                bool matches = false;
                good = (op.empty() || op == "~" || op == "^" || op == "<" || op == ">" || op == "=" || op == "<=" || op == ">=") &&
                       testComparator(op, w, matches);
                all = all && matches;
            }
        }
        any = any || all;
    }
    if (valid)
        *valid = good;
    return good && any;
}

// ------------------------------------------------------------ package names ---

void parsePackageName(std::string_view moduleName, std::string& packageName, std::string& rest)
{
    std::size_t end = moduleName.find('/');
    if (!moduleName.empty() && moduleName[0] == '@' && end != std::string_view::npos)
        end = moduleName.find('/', end + 1);
    packageName = std::string(moduleName.substr(0, end));
    rest = end == std::string_view::npos ? std::string() : std::string(moduleName.substr(end + 1));
}

std::string mangleScopedPackageName(std::string_view packageName)
{
    if (!packageName.empty() && packageName[0] == '@') {
        const std::size_t slash = packageName.find('/');
        if (slash != std::string_view::npos)
            return std::string(packageName.substr(1, slash - 1)) + "__" + std::string(packageName.substr(slash + 1));
    }
    return std::string(packageName);
}

std::string packageIdToString(const ResolvedModule& resolved)
{
    if (resolved.packageName.empty())
        return {};
    std::string s = resolved.packageName;
    if (!resolved.packageSubModule.empty())
        s += "/" + resolved.packageSubModule;
    return s + "@" + resolved.packageVersion + resolved.packagePeerDependencies;
}

/// ".../node_modules/a/b/c.ts" is in ".../node_modules/a"; empty when the path is in no package.
static std::string parseNodeModuleFromPath(const std::string& path)
{
    constexpr std::string_view kPart = "/node_modules/";
    const std::size_t at = path.rfind(kPart);
    if (at == std::string::npos)
        return {};
    const std::size_t name = at + kPart.size();
    std::size_t end = path.find('/', name);
    if (end != std::string::npos && path[name] == '@')
        end = path.find('/', end + 1);
    return end == std::string::npos ? std::string() : path.substr(0, end);
}

// ----------------------------------------------------------------- a search ---

namespace {

namespace Extensions {
enum : unsigned { TypeScript = 1, JavaScript = 2, Declaration = 4, Json = 8, ImplementationFiles = TypeScript | JavaScript };
}
namespace Features {
enum : unsigned { None = 0, Imports = 2, SelfName = 4, Exports = 8, ImportsPatternRoot = 16 };
}

std::string extensionNames(unsigned extensions)
{
    std::string s;
    const auto add = [&](unsigned bit, const char* name) {
        if (extensions & bit)
            s += (s.empty() ? "" : ", ") + std::string(name);
    };
    add(Extensions::TypeScript, "TypeScript");
    add(Extensions::JavaScript, "JavaScript");
    add(Extensions::Declaration, "Declaration");
    add(Extensions::Json, "JSON");
    return s;
}

bool extensionIsOk(unsigned extensions, std::string_view e)
{
    if (extensions & Extensions::JavaScript && (e == ".js" || e == ".jsx" || e == ".mjs" || e == ".cjs"))
        return true;
    if (extensions & Extensions::TypeScript && (e == ".ts" || e == ".tsx" || e == ".mts" || e == ".cts"))
        return true;
    if (extensions & Extensions::Declaration && (e == ".d.ts" || e == ".d.mts" || e == ".d.cts"))
        return true;
    return extensions & Extensions::Json && e == ".json";
}

/// JavaScript's idea of false: what "exports" must not be to count.
bool isFalsy(const Json& v)
{
    switch (v.type) {
    case Json::Type::Absent:
    case Json::Type::Null: return true;
    case Json::Type::Bool: return !v.boolean;
    case Json::Type::Number: return v.number == 0;
    case Json::Type::String: return v.string.empty();
    default: return false;
    }
}

/// "exports" with "./x" as its names, not with conditions.
bool isSubpaths(const Json& exports)
{
    return exports.isObject() && !exports.members.empty() && startsWith(exports.members[0].first, ".");
}

/// Longer patterns first.
bool patternKeyBefore(const std::string& a, const std::string& b)
{
    const std::size_t starA = a.find('*'), starB = b.find('*');
    const std::size_t baseA = starA == std::string::npos ? a.size() : starA + 1, baseB = starB == std::string::npos ? b.size() : starB + 1;
    if (baseA != baseB)
        return baseA > baseB;
    if (starA == std::string::npos || starB == std::string::npos)
        return starA != std::string::npos && starB == std::string::npos;
    return a.size() > b.size();
}

std::string replaceStar(std::string_view text, std::string_view with, bool all)
{
    std::string out;
    std::size_t at = 0;
    for (;;) {
        const std::size_t star = text.find('*', at);
        if (star == std::string_view::npos)
            break;
        out += text.substr(at, star - at);
        out += with;
        at = star + 1;
        if (!all)
            break;
    }
    return out += text.substr(at);
}

using Paths = std::vector<std::pair<std::string, std::vector<std::string>>>;

/// The exact name, or the pattern with the longest text before its "*".
const Paths::value_type* matchPatternOrExact(const Paths& paths, std::string_view name, std::string& star)
{
    const Paths::value_type* best = nullptr;
    std::size_t longest = 0;
    for (const auto& p : paths) {
        const std::size_t at = p.first.find('*');
        if (at == std::string::npos) {
            if (p.first == name) {
                star.clear();
                return &p;
            }
            continue;
        }
        const std::string_view prefix = std::string_view(p.first).substr(0, at), suffix = std::string_view(p.first).substr(at + 1);
        if (name.size() >= prefix.size() + suffix.size() && startsWith(name, prefix) && endsWith(name, suffix) && (!best || at > longest)) {
            best = &p;
            longest = at;
            star = std::string(name.substr(at, name.size() - prefix.size() - suffix.size()));
        }
    }
    return best;
}

struct Found
{
    std::string path, originalPath, extension;
    std::string packageName, packageSubModule, packageVersion, packagePeerDependencies;
    bool usingTsExtension = false, usingExtraExtension = false;
    bool stop = false;  ///< nothing found, and nothing else may be tried: a target of null

    explicit operator bool() const noexcept { return !path.empty(); }
};

class Search
{
public:
    Search(Resolver& resolver, const CompilerOptions& options, std::string name, std::string directory, std::vector<std::string>* trace)
        : resolver_(resolver), fs_(resolver.fs()), o_(options), name_(std::move(name)), directory_(std::move(directory)), trace_(trace)
    {
    }

    unsigned extensions = 0;
    unsigned features = 0;
    bool esmMode = false;
    bool isConfigLookup = false;
    std::vector<std::string> conditions;
    const std::vector<std::string>* extraExtensions = nullptr;

    void setMode(ModuleFormat mode, ModuleResolutionKind kind)
    {
        const bool node = kind >= ModuleResolutionKind::Node16 && kind <= ModuleResolutionKind::NodeNext;
        features = Features::Imports | Features::SelfName | Features::Exports;
        if (kind != ModuleResolutionKind::Node16)
            features |= Features::ImportsPatternRoot;
        if (o_.resolvePackageJsonExports == Tri::False)
            features &= ~unsigned(Features::Exports);
        if (o_.resolvePackageJsonImports == Tri::False)
            features &= ~unsigned(Features::Imports);
        esmMode = node && mode == ModuleFormat::ESM;
        const bool import = mode == ModuleFormat::ESM || (mode == ModuleFormat::None && !node);
        conditions = {import ? "import" : "require", "types"};
        if (node)
            conditions.push_back("node");
        conditions.insert(conditions.end(), o_.customConditions.begin(), o_.customConditions.end());
    }

    void write(const Message& message, const std::vector<std::string>& args = {})
    {
        if (trace_)
            trace_->push_back(formatMessage(message, args));
    }

    ResolvedModule resolveNodeLike()
    {
        if (trace_) {
            std::string list;
            for (const std::string& c : conditions)
                list += (list.empty() ? "'" : ", '") + c + "'";
            write(Diagnostics::Resolving_in_0_mode_with_conditions_1, {esmMode ? "ESM" : "CJS", list});
        }
        ResolvedModule result = resolveNodeLikeWorker();
        // Types that are there and that "exports" hides: the message about the missing types says so.
        const unsigned types = Extensions::TypeScript | Extensions::Declaration;
        if (resolvedPackageDirectory_ && !isConfigLookup && features & Features::Exports && extensions & types &&
            !isExternalModuleNameRelative(name_) && !result.resolvedFileName.empty() && result.isExternalLibraryImport &&
            !extensionIsOk(types, result.extension) && std::find(conditions.begin(), conditions.end(), "import") != conditions.end()) {
            write(Diagnostics::Resolution_of_non_relative_name_failed_trying_with_modern_Node_resolution_features_disabled_to_see_if_npm_library_needs_configuration_update);
            features &= ~unsigned(Features::Exports);
            extensions &= types;
            const ResolvedModule other = resolveNodeLikeWorker();
            if (!other.resolvedFileName.empty() && other.isExternalLibraryImport)
                result.alternateResult = other.resolvedFileName;
        }
        return result;
    }

    ResolvedModule resolveTypeReferenceDirective(const std::vector<std::string>& typeRoots, bool fromConfig, bool inferred, bool& primary)
    {
        primary = true;
        if (!typeRoots.empty()) {
            if (trace_) {
                std::string list;
                for (const std::string& r : typeRoots)
                    list += (list.empty() ? "" : ", ") + r;
                write(Diagnostics::Resolving_with_primary_search_path_0, {list});
            }
            for (const std::string& root : typeRoots) {
                const std::string candidate = candidateFromTypeRoot(root);
                const bool exists = directoryExists(root);
                if (fromConfig)
                    if (Found f = loadModuleFromFile(Extensions::Declaration, candidate, !exists)) {
                        setPackageOfPath(f);
                        return finishLinked(f);
                    }
                if (Found f = loadNodeModuleFromDirectory(Extensions::Declaration, candidate, !exists, true))
                    return finishLinked(f);
            }
        }
        primary = false;
        Found f;
        if (!fromConfig || !inferred) {
            write(Diagnostics::Looking_up_in_node_modules_folder_initial_location_0, {directory_});
            if (!isExternalModuleNameRelative(name_))
                f = loadModuleFromNearestNodeModulesDirectory();
            else
                f = nodeLoadModuleByRelativePath(Extensions::Declaration, candidateForCJS(), false, true);
        } else {
            write(Diagnostics::Resolving_type_reference_directive_for_program_that_specifies_custom_typeRoots_skipping_lookup_in_node_modules_folder);
        }
        return finishLinked(f);
    }

private:
    // ---- results ----

    static ResolvedModule finish(const Found& f, bool isExternalLibraryImport)
    {
        ResolvedModule r;
        if (!f)
            return r;
        r.resolvedFileName = f.path;
        r.originalPath = f.originalPath;
        r.extension = f.extension;
        r.packageName = f.packageName;
        r.packageSubModule = f.packageSubModule;
        r.packageVersion = f.packageVersion;
        r.packagePeerDependencies = f.packagePeerDependencies;
        r.isExternalLibraryImport = isExternalLibraryImport;
        r.resolvedUsingTsExtension = f.usingTsExtension;
        r.resolvedUsingExtraExtensions = f.usingExtraExtension;
        return r;
    }
    static bool pathContainsNodeModules(const std::string& path) { return path.find("/node_modules/") != std::string::npos; }

    void followLinks(Found& f)
    {
        if (isTrue(o_.preserveSymlinks) || !f.originalPath.empty())
            return;
        const std::string real = fs_.realPath(f.path);
        write(Diagnostics::Resolving_real_path_for_0_result_1, {f.path, real});
        if (fs_.key(real) == fs_.key(f.path))
            return;
        f.originalPath = f.path;
        f.path = real;
    }
    ResolvedModule finishLinked(Found f)
    {
        if (!f)
            return {};
        const bool external = pathContainsNodeModules(f.path);
        followLinks(f);
        return finish(f, external);
    }
    ResolvedModule createResolvedModuleHandlingSymlink(Found f)
    {
        const bool external = pathContainsNodeModules(f.path);
        if (external && !isExternalModuleNameRelative(name_))
            followLinks(f);
        return finish(f, external);
    }

    // ---- packages ----

    const PackageJson* packageJson(const std::string& directory, bool onlyRecordFailures)
    {
        if (onlyRecordFailures || !fs_.directoryExists(directory))
            return nullptr;
        const PackageJson& p = resolver_.getPackageJson(directory);
        write(p.exists ? Diagnostics::Found_package_json_at_0 : Diagnostics::File_0_does_not_exist, {combinePaths(directory, "package.json")});
        return p.exists ? &p : nullptr;
    }
    void setPackageId(Found& f, const PackageJson* package)
    {
        f.packageName.clear();
        if (!package)
            return;
        const Json &name = package->contents["name"], &version = package->contents["version"];
        if (!name.isString() || !version.isString())
            return;
        f.packageName = name.string;
        f.packageVersion = version.string;
        const std::string prefix = package->directory + "/";
        f.packageSubModule = startsWith(f.path, prefix) ? f.path.substr(prefix.size()) : std::string();
        f.packagePeerDependencies.clear();
        const Json& peers = package->contents["peerDependencies"];
        if (!peers.present())
            write(Diagnostics::package_json_does_not_have_a_0_field, {"peerDependencies"});
        if (!peers.isObject())
            return;
        write(Diagnostics::package_json_has_a_peerDependencies_field);
        const std::string directory = fs_.realPath(package->directory);
        const std::size_t modules = directory.rfind("node_modules");
        const std::string base = modules == std::string::npos ? std::string() : directory.substr(0, modules + 13);
        if (base.empty())
            return;
        std::vector<std::string> names;
        for (const auto& peer : peers.members)
            names.push_back(peer.first);
        std::sort(names.begin(), names.end());
        for (const std::string& peer : names) {
            const PackageJson& p = resolver_.getPackageJson(base + peer);
            if (!p.exists)
                continue;
            const std::string v = p.contents["version"].string;
            f.packagePeerDependencies += "+" + peer + "@" + v;
            write(Diagnostics::Found_peerDependency_0_with_1_version, {peer, v});
        }
    }
    void setPackageOfPath(Found& f)
    {
        const std::string directory = parseNodeModuleFromPath(f.path);
        if (!directory.empty())
            setPackageId(f, packageJson(directory, false));
    }
    std::string pathField(const PackageJson& package, const char* field)
    {
        const Json& value = package.contents[field];
        if (!value.present()) {
            write(Diagnostics::package_json_does_not_have_a_0_field, {field});
            return {};
        }
        if (!value.isString()) {
            static constexpr const char* kTypes[] = {"undefined", "null", "boolean", "number", "string", "array", "object"};
            write(Diagnostics::Expected_type_of_0_field_in_package_json_to_be_1_got_2, {field, "string", kTypes[std::size_t(value.type)]});
            return {};
        }
        if (value.string.empty()) {
            write(Diagnostics::package_json_had_a_falsy_0_field, {field});
            return {};
        }
        std::string path = normalizePath(combinePaths(package.directory, value.string));
        write(Diagnostics::package_json_has_0_field_1_that_references_2, {field, value.string, path});
        return path;
    }
    std::string packageFile(unsigned wanted, const PackageJson& package)
    {
        if (isConfigLookup)
            return pathField(package, "tsconfig");
        std::string path;
        if (wanted & Extensions::Declaration) {
            path = pathField(package, "typings");
            if (path.empty())
                path = pathField(package, "types");
        }
        if (path.empty() && wanted & (Extensions::ImplementationFiles | Extensions::Declaration))
            path = pathField(package, "main");
        return path;
    }

    // ---- files ----

    bool directoryExists(const std::string& path)
    {
        if (fs_.directoryExists(path))
            return true;
        write(Diagnostics::Directory_0_does_not_exist_skipping_all_lookups_in_it, {path});
        return false;
    }
    bool tryFileLookup(const std::string& path, bool onlyRecordFailures)
    {
        if (!onlyRecordFailures && fs_.fileExists(path)) {
            write(Diagnostics::File_0_exists_use_it_as_a_name_resolution_result, {path});
            return true;
        }
        if (!onlyRecordFailures)
            write(Diagnostics::File_0_does_not_exist, {path});
        return false;
    }
    /// The length of the longest extension of a content mapper that the path ends with.
    std::size_t extraExtensionLength(const std::string& path) const
    {
        std::size_t length = 0;
        if (extraExtensions)
            for (const std::string& extension : *extraExtensions)
                if (endsWith(path, extension))
                    length = std::max(length, extension.size());
        return length;
    }
    std::string tryFile(const std::string& path, bool onlyRecordFailures)
    {
        if (o_.moduleSuffixes.empty())
            return tryFileLookup(path, onlyRecordFailures) ? path : std::string();
        std::string extension(tryGetExtensionFromPath(path));
        if (extension.empty())
            extension = path.substr(path.size() - extraExtensionLength(path));
        const std::string base = path.substr(0, path.size() - extension.size());
        for (const std::string& suffix : o_.moduleSuffixes) {
            const std::string name = base + suffix + extension;
            if (tryFileLookup(name, onlyRecordFailures))
                return name;
        }
        return {};
    }

    Found tryAddingExtensions(const std::string& base, unsigned wanted, const std::string& original, bool onlyRecordFailures)
    {
        const auto attempt = [&](const std::string& extension, bool usingTs) {
            Found f;
            f.path = tryFile(base + extension, onlyRecordFailures);
            f.extension = extension;
            f.usingTsExtension = usingTs;
            return f;
        };
        const bool ts = wanted & Extensions::TypeScript, js = wanted & Extensions::JavaScript, dts = wanted & Extensions::Declaration;
        Found f;
        if (original == ".mjs" || original == ".mts" || original == ".d.mts") {
            const bool same = original != ".mjs";
            if ((ts && (f = attempt(".mts", same))) || (dts && (f = attempt(".d.mts", same))) || (js && (f = attempt(".mjs", false))))
                return f;
        } else if (original == ".cjs" || original == ".cts" || original == ".d.cts") {
            const bool same = original != ".cjs";
            if ((ts && (f = attempt(".cts", same))) || (dts && (f = attempt(".d.cts", same))) || (js && (f = attempt(".cjs", false))))
                return f;
        } else if (original == ".json") {
            if ((dts && (f = attempt(".d.json.ts", false))) || (wanted & Extensions::Json && (f = attempt(".json", false))))
                return f;
        } else if (original == ".tsx" || original == ".jsx") {
            // "a.jsx" is more likely the output of "a.tsx" than of "a.ts".
            const bool same = original == ".tsx";
            if ((ts && ((f = attempt(".tsx", same)) || (f = attempt(".ts", same)))) || (dts && (f = attempt(".d.ts", same))) ||
                (js && ((f = attempt(".jsx", false)) || (f = attempt(".js", false)))))
                return f;
        } else if (original == ".ts" || original == ".d.ts" || original == ".js" || original.empty()) {
            const bool same = original == ".ts" || original == ".d.ts";
            if ((ts && ((f = attempt(".ts", same)) || (f = attempt(".tsx", same)))) || (dts && (f = attempt(".d.ts", same))) ||
                (js && ((f = attempt(".js", false)) || (f = attempt(".jsx", false)))) || (isConfigLookup && (f = attempt(".json", false))))
                return f;
        } else {
            // A file that a content mapper turns into TypeScript, then "a.d.css.ts" for "a.css".
            if (ts && extraExtensions && std::find(extraExtensions->begin(), extraExtensions->end(), original) != extraExtensions->end() &&
                (f = attempt(original, false))) {
                f.usingExtraExtension = true;
                return f;
            }
            if (dts && !isDeclarationFileName(base + original) && (f = attempt(".d" + original + ".ts", false)))
                return f;
        }
        return {};
    }
    Found loadModuleFromFileNoImplicitExtensions(unsigned wanted, const std::string& candidate, bool onlyRecordFailures)
    {
        const std::string_view name = getBaseFileName(candidate);
        const std::size_t dot = name.rfind('.');
        if (dot == std::string_view::npos)
            return {};
        std::string base(removeFileExtension(candidate));
        if (const std::size_t extra = extraExtensionLength(candidate))
            base = candidate.substr(0, candidate.size() - extra);
        else if (base.size() == candidate.size())
            base = candidate.substr(0, candidate.rfind('.'));
        const std::string extension = candidate.substr(base.size());
        write(Diagnostics::File_name_0_has_a_1_extension_stripping_it, {candidate, extension});
        return tryAddingExtensions(base, wanted, extension, onlyRecordFailures);
    }
    Found loadModuleFromFile(unsigned wanted, const std::string& candidate, bool onlyRecordFailures)
    {
        // "./a.js" is "./a.ts"; without that, "./a.js" can be "./a.js.ts".
        Found f = loadModuleFromFileNoImplicitExtensions(wanted, candidate, onlyRecordFailures);
        if (f || esmMode)
            return f;
        return tryAddingExtensions(candidate, wanted, "", onlyRecordFailures);
    }
    static bool hasImplementationTSFileExtension(const std::string& path)
    {
        return !isDeclarationFileName(path) && (fileExtensionIs(path, ".ts") || fileExtensionIs(path, ".tsx") ||
                                                fileExtensionIs(path, ".mts") || fileExtensionIs(path, ".cts"));
    }
    Found loadFileNameFromPackageJsonField(unsigned wanted, const std::string& candidate, bool onlyRecordFailures)
    {
        if ((wanted & Extensions::TypeScript && hasImplementationTSFileExtension(candidate)) ||
            (wanted & Extensions::Declaration && isDeclarationFileName(candidate))) {
            Found f;
            f.path = tryFile(candidate, onlyRecordFailures);
            const std::string_view extension = tryGetExtensionFromPath(f.path);
            f.extension = std::string(extension);
            return f;
        }
        if (isConfigLookup && wanted == Extensions::Json && fileExtensionIs(candidate, ".json")) {
            Found f;
            f.path = tryFile(candidate, onlyRecordFailures);
            f.extension = ".json";
            return f;
        }
        return loadModuleFromFileNoImplicitExtensions(wanted, candidate, onlyRecordFailures);
    }

    Found nodeLoadModuleByRelativePath(unsigned wanted, const std::string& candidate, bool onlyRecordFailures, bool considerNestedPackageJson)
    {
        write(Diagnostics::Loading_module_as_file_Slash_folder_candidate_module_location_0_target_file_types_Colon_1,
              {candidate, extensionNames(wanted)});
        const std::string trimmed = removeTrailingSlash(candidate);
        if (trimmed == candidate) {
            if (!onlyRecordFailures && !directoryExists(getDirectoryPath(candidate)))
                onlyRecordFailures = true;
            if (Found f = loadModuleFromFile(wanted, candidate, onlyRecordFailures)) {
                if (considerNestedPackageJson)
                    setPackageOfPath(f);
                return f;
            }
        }
        if (!onlyRecordFailures && !directoryExists(trimmed))
            onlyRecordFailures = true;
        // Only require() looks into directories.
        return esmMode ? Found() : loadNodeModuleFromDirectory(wanted, trimmed, onlyRecordFailures, considerNestedPackageJson);
    }

    // ---- directories ----

    Found loadNodeModuleFromDirectory(unsigned wanted, const std::string& candidate, bool onlyRecordFailures, bool considerNestedPackageJson)
    {
        const PackageJson* package = considerNestedPackageJson ? packageJson(candidate, onlyRecordFailures) : nullptr;
        return loadNodeModuleFromDirectoryWorker(wanted, candidate, onlyRecordFailures, package);
    }
    const PackageJson* withVersionPaths(const PackageJson* package)
    {
        if (package && !package->contents["typesVersions"].present())
            write(Diagnostics::package_json_does_not_have_a_0_field, {"typesVersions"});
        if (!package || !package->hasVersionPaths)
            return nullptr;
        write(Diagnostics::package_json_has_a_typesVersions_field_with_version_specific_path_mappings);
        return package;
    }
    Found loadNodeModuleFromDirectoryWorker(unsigned wanted, const std::string& candidate, bool onlyRecordFailures, const PackageJson* package)
    {
        std::string file;
        bool noFile = false;
        const PackageJson* versioned = nullptr;
        if (package) {
            versioned = withVersionPaths(package);
            if (fs_.key(candidate) == fs_.key(package->directory)) {
                file = packageFile(wanted, *package);
                noFile = !file.empty() && !fs_.directoryExists(getDirectoryPath(file));
            }
        }
        const auto loader = [&](unsigned forFile, const std::string& path, bool only) {
            if (Found f = loadFileNameFromPackageJsonField(forFile, path, only))
                return f;
            // "types" may name a ".ts" file.
            if (forFile == Extensions::Declaration)
                forFile = Extensions::TypeScript | Extensions::Declaration;
            // "main" of a CommonJS package may leave out the extension.
            const bool saved = esmMode;
            if (!package || package->contents["type"].string != "module")
                esmMode = false;
            Found f = nodeLoadModuleByRelativePath(forFile, path, only, false);
            esmMode = saved;
            return f;
        };
        const std::string index = combinePaths(candidate, isConfigLookup ? "tsconfig" : "index");
        if (versioned && (file.empty() || containsPath(candidate, file, fs_.caseSensitive()))) {
            const std::string name = getRelativePathFromDirectory(candidate, file.empty() ? index : file, fs_.caseSensitive());
            write(Diagnostics::package_json_has_a_typesVersions_entry_0_that_matches_compiler_version_1_looking_for_a_pattern_to_match_module_name_2,
                  {versioned->versionRange, kTypeScriptVersion, name});
            bool matched = false;
            Found f = tryLoadModuleUsingPaths(wanted, name, candidate, versioned->versionPaths, loader, noFile, matched);
            if (matched) {
                f.packageName.clear();
                return f;
            }
        }
        if (!file.empty())
            if (Found f = loader(wanted, file, noFile)) {
                f.usingTsExtension = false;  // that is in "types", not in the module name
                return f;
            }
        if (esmMode)
            return {};
        return loadModuleFromFile(wanted, index, onlyRecordFailures || !fs_.directoryExists(candidate));
    }

    // ---- "paths" and "rootDirs" ----

    template <class Loader>
    Found tryLoadModuleUsingPaths(unsigned wanted, const std::string& name, const std::string& base, const Paths& paths, const Loader& loader,
                                  bool onlyRecordFailures, bool& matched)
    {
        std::string star;
        const Paths::value_type* pattern = matchPatternOrExact(paths, name, star);
        if (!pattern)
            return {};
        matched = true;
        write(Diagnostics::Module_name_0_matched_pattern_1, {name, pattern->first});
        for (const std::string& substitution : pattern->second) {
            const std::string path = replaceStar(substitution, star, false);
            const std::string candidate = normalizePath(combinePaths(base, path));
            write(Diagnostics::Trying_substitution_0_candidate_module_location_Colon_1, {substitution, path});
            const std::string_view extension = tryGetExtensionFromPath(substitution);
            if (!extension.empty()) {
                Found f;
                f.path = tryFile(candidate, onlyRecordFailures);
                f.extension = std::string(extension);
                if (f)
                    return f;
            }
            if (Found f = loader(wanted, candidate, onlyRecordFailures || !fs_.directoryExists(getDirectoryPath(candidate)))) {
                f.usingTsExtension = f.usingTsExtension && endsWith(substitution, "*");  // else the module name does not have the extension
                return f;
            }
        }
        return {};
    }
    Found tryLoadModuleUsingOptionalResolutionSettings()
    {
        const auto loader = [this](unsigned wanted, const std::string& candidate, bool only) {
            return nodeLoadModuleByRelativePath(wanted, candidate, only, true);
        };
        if (!isConfigLookup && !o_.paths.empty() && !pathIsRelative(name_)) {
            write(Diagnostics::paths_option_is_specified_looking_for_a_pattern_to_match_module_name_0, {name_});
            const std::string base = !o_.pathsBasePath.empty() ? o_.pathsBasePath : fs_.currentDirectory();
            bool matched = false;
            if (Found f = tryLoadModuleUsingPaths(extensions, name_, base, o_.paths, loader, false, matched))
                return f;
        }
        if (isConfigLookup || o_.rootDirs.empty() || !isExternalModuleNameRelative(name_))
            return {};
        // The directories of "rootDirs" are one directory: "./a" may be in any of them.
        write(Diagnostics::rootDirs_option_is_set_using_it_to_resolve_relative_module_name_0, {name_});
        const std::string candidate = normalizePath(combinePaths(directory_, name_));
        std::string prefix;
        const std::string* matchedRoot = nullptr;
        for (const std::string& root : o_.rootDirs) {
            std::string normalized = normalizePath(root);
            if (normalized.empty() || normalized.back() != '/')
                normalized += '/';
            const bool longest = startsWith(candidate, normalized) && normalized.size() > prefix.size();
            write(Diagnostics::Checking_if_0_is_the_longest_matching_prefix_for_1_2, {normalized, candidate, longest ? "true" : "false"});
            if (longest) {
                prefix = normalized;
                matchedRoot = &root;
            }
        }
        if (!matchedRoot)
            return {};
        write(Diagnostics::Longest_matching_prefix_for_0_is_1, {candidate, prefix});
        const std::string suffix = candidate.substr(prefix.size());
        write(Diagnostics::Loading_0_from_the_root_dir_1_candidate_location_2, {suffix, prefix, candidate});
        if (Found f = loader(extensions, candidate, !fs_.directoryExists(removeTrailingSlash(directory_))))
            return f;
        write(Diagnostics::Trying_other_entries_in_rootDirs);
        for (const std::string& root : o_.rootDirs) {
            if (&root == matchedRoot)
                continue;
            const std::string other = combinePaths(normalizePath(root), suffix);
            write(Diagnostics::Loading_0_from_the_root_dir_1_candidate_location_2, {suffix, root, other});
            if (Found f = loader(extensions, other, !fs_.directoryExists(getDirectoryPath(other))))
                return f;
        }
        write(Diagnostics::Module_resolution_using_rootDirs_has_failed);
        return {};
    }

    // ---- "exports" and "imports" ----

    const PackageJson* packageScope(const std::string& directory)
    {
        // The program looked for the scope of the file before it resolves the imports there.
        const std::string from = removeTrailingSlash(directory);
        const PackageJson* p = resolver_.getPackageScopeForPath(from);
        if (trace_)
            for (std::string at = from;; at = getDirectoryPath(at)) {
                const bool found = p && at == p->directory;
                write(found ? Diagnostics::File_0_exists_according_to_earlier_cached_lookups
                            : Diagnostics::File_0_does_not_exist_according_to_earlier_cached_lookups, {combinePaths(at, "package.json")});
                if (found || at == getDirectoryPath(at))
                    break;
            }
        return p;
    }
    Found loadModuleFromSelfNameReference()
    {
        const PackageJson* scope = packageScope(directory_);
        if (!scope || isFalsy(scope->contents["exports"]) || !scope->contents["name"].isString())
            return {};
        const std::vector<std::string> parts = getPathComponents(name_), nameParts = getPathComponents(scope->contents["name"].string);
        if (parts.size() < nameParts.size() || !std::equal(nameParts.begin(), nameParts.end(), parts.begin()))
            return {};
        std::string subpath = ".";
        for (std::size_t i = nameParts.size(); i < parts.size(); ++i)
            subpath += "/" + parts[i];
        const unsigned types = Extensions::TypeScript | Extensions::Declaration;
        if (getAllowJSCompilerOption(o_) && !pathContainsNodeModules(directory_ + "/"))
            return loadModuleFromExports(*scope, extensions, subpath);
        if (Found f = loadModuleFromExports(*scope, extensions & types, subpath))
            return f;
        return loadModuleFromExports(*scope, extensions & ~types, subpath);
    }
    Found loadModuleFromImports()
    {
        if (name_ == "#" || (startsWith(name_, "#/") && !(features & Features::ImportsPatternRoot))) {
            write(Diagnostics::Invalid_import_specifier_0_has_no_possible_resolutions, {name_});
            return {};
        }
        const PackageJson* scope = packageScope(directory_);
        if (!scope) {
            write(Diagnostics::Directory_0_has_no_containing_package_json_scope_Imports_will_not_resolve, {directory_});
            return {};
        }
        const Json& imports = scope->contents["imports"];
        if (!imports.isObject()) {
            write(Diagnostics::package_json_scope_0_has_no_imports_defined, {scope->directory});
            return {};
        }
        if (Found f = loadModuleFromImportsOrExports(extensions, name_, imports, *scope, true))
            return f;
        write(Diagnostics::Import_specifier_0_does_not_exist_in_package_json_scope_at_path_1, {name_, scope->directory});
        return {};
    }
    Found loadModuleFromExports(const PackageJson& scope, unsigned wanted, const std::string& subpath)
    {
        const Json& exports = scope.contents["exports"];
        if (isFalsy(exports) || wanted == 0)
            return {};
        if (subpath == ".") {
            const Json* main = nullptr;
            if (exports.isString() || exports.isArray() || (exports.isObject() && !isSubpaths(exports)))
                main = &exports;
            else if (exports.isObject() && exports["."].present())
                main = &exports["."];
            if (main)
                return loadModuleFromTarget(wanted, subpath, scope, false, *main, "", false, ".");
        } else if (isSubpaths(exports)) {
            if (Found f = loadModuleFromImportsOrExports(wanted, subpath, exports, scope, false))
                return f;
        }
        write(Diagnostics::Export_specifier_0_does_not_exist_in_package_json_scope_at_path_1, {subpath, scope.directory});
        return {};
    }
    Found loadModuleFromImportsOrExports(unsigned wanted, const std::string& name, const Json& table, const PackageJson& scope, bool isImports)
    {
        if (name.back() != '/' && name.find('*') == std::string::npos && table[name].present())
            return loadModuleFromTarget(wanted, name, scope, isImports, table[name], "", false, name);
        std::vector<std::string> keys;
        for (const auto& m : table.members)
            if (std::count(m.first.begin(), m.first.end(), '*') == 1 || endsWith(m.first, "/"))
                keys.push_back(m.first);
        std::stable_sort(keys.begin(), keys.end(), patternKeyBefore);
        for (const std::string& key : keys) {
            const std::size_t star = key.find('*');
            if (star != std::string::npos) {
                const std::string_view suffix = std::string_view(key).substr(star + 1);
                if (name.size() >= key.size() - 1 && startsWith(name, std::string_view(key).substr(0, star)) && endsWith(name, suffix))
                    return loadModuleFromTarget(wanted, name, scope, isImports, table[key],
                                                name.substr(star, name.size() - (key.size() - 1)), true, key);
            } else if (startsWith(name, key)) {
                return loadModuleFromTarget(wanted, name, scope, isImports, table[key], name.substr(key.size()), false, key);
            }
        }
        return {};
    }
    bool conditionMatches(const std::string& condition) const
    {
        const auto has = [this](std::string_view c) { return std::find(conditions.begin(), conditions.end(), c) != conditions.end(); };
        if (condition == "default" || has(condition))
            return true;
        return has("types") && startsWith(condition, "types@") && versionRangeContainsTypeScript(std::string_view(condition).substr(6));
    }
    static bool hasForbiddenPart(const std::vector<std::string>& parts, std::size_t from)
    {
        for (std::size_t i = from; i < parts.size(); ++i)
            if (parts[i] == ".." || parts[i] == "." || parts[i] == "node_modules")
                return true;
        return false;
    }
    Found loadModuleFromTarget(unsigned wanted, const std::string& name, const PackageJson& scope, bool isImports, const Json& target,
                               const std::string& subpath, bool isPattern, const std::string& key)
    {
        const auto invalid = [&] {
            write(Diagnostics::package_json_scope_0_has_invalid_type_for_target_of_specifier_1, {scope.directory, name});
            return Found();
        };
        switch (target.type) {
        case Json::Type::String: {
            const std::string& text = target.string;
            if (!isPattern && !subpath.empty() && !endsWith(text, "/"))
                return invalid();
            if (!startsWith(text, "./")) {
                if (!isImports || startsWith(text, "../") || isRootedDiskPath(text))
                    return invalid();
                // "#x": "a-package"
                const std::string other = isPattern ? replaceStar(text, subpath, true) : text + subpath;
                write(Diagnostics::Using_0_subpath_1_with_target_2, {"imports", key, other});
                write(Diagnostics::Resolving_module_0_from_1, {other, scope.directory + "/"});
                const std::string savedName = name_, savedDirectory = directory_;
                name_ = other;
                directory_ = scope.directory + "/";
                const ResolvedModule r = resolveNodeLikeWorker();
                name_ = savedName;
                directory_ = savedDirectory;
                Found f;
                f.path = r.resolvedFileName;
                f.originalPath = r.originalPath;
                f.extension = r.extension;
                f.packageName = r.packageName;
                f.packageSubModule = r.packageSubModule;
                f.packageVersion = r.packageVersion;
                f.packagePeerDependencies = r.packagePeerDependencies;
                f.usingTsExtension = r.resolvedUsingTsExtension;
                f.usingExtraExtension = r.resolvedUsingExtraExtensions;
                return f;
            }
            if (hasForbiddenPart(getPathComponents(text), 2) || (!subpath.empty() && hasForbiddenPart(getPathComponents(subpath), 1)))
                return invalid();
            write(Diagnostics::Using_0_subpath_1_with_target_2, {isImports ? "imports" : "exports", key, isPattern ? replaceStar(text, subpath, true) : text + subpath});
            const std::string resolved = combinePaths(scope.directory, text);
            const std::string path = normalizePath(isPattern ? replaceStar(resolved, subpath, true) : resolved + subpath);
            bool stop = false;
            Found input = tryLoadInputFileForPath(path, subpath, scope, isImports, stop);
            if (input || stop)
                return input;
            Found f = loadFileNameFromPackageJsonField(wanted, path, false);
            f.usingTsExtension = f && (hasImplementationTSFileExtension(path) || isDeclarationFileName(path)) && (isPattern ? endsWith(text, "*") : !subpath.empty());
            if (f)
                setPackageId(f, &scope);
            return f;
        }
        case Json::Type::Object:
            write(Diagnostics::Entering_conditional_exports);
            for (const auto& m : target.members) {
                if (!conditionMatches(m.first)) {
                    write(Diagnostics::Saw_non_matching_condition_0, {m.first});
                    continue;
                }
                write(Diagnostics::Matched_0_condition_1, {isImports ? "imports" : "exports", m.first});
                Found f = loadModuleFromTarget(wanted, name, scope, isImports, m.second, subpath, isPattern, key);
                if (f || f.stop) {
                    write(Diagnostics::Resolved_under_condition_0, {m.first});
                    write(Diagnostics::Exiting_conditional_exports);
                    return f;
                }
                write(Diagnostics::Failed_to_resolve_under_condition_0, {m.first});
            }
            write(Diagnostics::Exiting_conditional_exports);
            return {};
        case Json::Type::Array:
            for (const Json& item : target.items) {
                Found f = loadModuleFromTarget(wanted, name, scope, isImports, item, subpath, isPattern, key);
                if (f || f.stop)
                    return f;
            }
            return target.items.empty() ? invalid() : Found();
        case Json::Type::Null: {
            write(Diagnostics::package_json_scope_0_explicitly_maps_specifier_1_to_null, {scope.directory, name});
            Found none;
            none.stop = true;
            return none;
        }
        default: return invalid();
        }
    }
    /// "exports" of the project itself names its output ("./dist/a.js"): the source of that file.
    Found tryLoadInputFileForPath(const std::string& path, const std::string& subpath, const PackageJson& scope, bool isImports, bool& stop)
    {
        if (isConfigLookup || (o_.declarationDir.empty() && o_.outDir.empty()) || pathContainsNodeModules(path) ||
            (!o_.configFilePath.empty() && !containsPath(scope.directory, o_.configFilePath, fs_.caseSensitive())))
            return {};
        std::string root = o_.rootDir;
        if (root.empty() && !o_.configFilePath.empty())
            root = getDirectoryPath(o_.configFilePath);
        if (root.empty()) {
            const std::vector<std::string> args = {subpath.empty() ? "." : subpath, combinePaths(scope.directory, "package.json")};
            resolver_.addDiagnostic(createCompilerDiagnostic(
                isImports ? Diagnostics::The_project_root_is_ambiguous_but_is_required_to_resolve_import_map_entry_0_in_file_1_Supply_the_rootDir_compiler_option_to_disambiguate
                          : Diagnostics::The_project_root_is_ambiguous_but_is_required_to_resolve_export_map_entry_0_in_file_1_Supply_the_rootDir_compiler_option_to_disambiguate,
                args));
            stop = true;
            return {};
        }
        for (const std::string* output : {&o_.declarationDir, &o_.outDir}) {
            if (output->empty() || !containsPath(*output, path, fs_.caseSensitive()) || path.size() <= output->size() + 1)
                continue;
            const std::string input = combinePaths(root, path.substr(output->size() + (output->back() == '/' ? 0 : 1)));
            const std::string_view extension = tryGetExtensionFromPath(input);
            std::vector<const char*> sources;
            if (extension == ".d.mts" || extension == ".mjs")
                sources = {".mts", ".mjs"};
            else if (extension == ".d.cts" || extension == ".cjs")
                sources = {".cts", ".cjs"};
            else if (extension == ".d.ts" || extension == ".js" || extension == ".json")
                sources = {".tsx", ".ts", ".jsx", ".js"};
            for (const char* source : sources) {
                if (!extensionIsOk(extensions, source))
                    continue;
                const std::string file = input.substr(0, input.size() - extension.size()) + source;
                if (fs_.fileExists(file))
                    if (Found f = loadFileNameFromPackageJsonField(extensions, file, false))
                        return f;
            }
        }
        return {};
    }

    // ---- node_modules ----

    Found loadModuleFromNearestNodeModulesDirectory()
    {
        const unsigned types = Extensions::TypeScript | Extensions::Declaration;
        const auto lookup = [this](unsigned wanted) {
            for (std::string directory = removeTrailingSlash(directory_);;) {
                if (getBaseFileName(directory) != "node_modules") {
                    const std::string modules = combinePaths(directory, "node_modules");
                    if (directoryExists(modules)) {
                        if (Found f = loadModuleFromSpecificNodeModulesDirectory(wanted, name_, modules))
                            return f;
                        const std::string atTypes = modules + "/@types";
                        if (wanted & Extensions::Declaration && directoryExists(atTypes))
                            if (Found f = loadModuleFromSpecificNodeModulesDirectory(Extensions::Declaration, mangleScopedPackageName(name_), atTypes))
                                return f;
                    }
                }
                std::string parent = getDirectoryPath(directory);
                if (parent == directory)
                    return Found();
                directory = std::move(parent);
            }
        };
        if (const unsigned first = extensions & types) {
            write(Diagnostics::Searching_all_ancestor_node_modules_directories_for_preferred_extensions_Colon_0, {extensionNames(first)});
            if (Found f = lookup(first))
                return f;
        }
        if (const unsigned second = extensions & ~types) {
            write(Diagnostics::Searching_all_ancestor_node_modules_directories_for_fallback_extensions_Colon_0, {extensionNames(second)});
            return lookup(second);
        }
        return {};
    }
    Found loadModuleFromSpecificNodeModulesDirectory(unsigned wanted, const std::string& moduleName, const std::string& modules)
    {
        const std::string candidate = removeTrailingSlash(normalizePath(combinePaths(modules, moduleName)));
        std::string packageName, rest;
        parsePackageName(moduleName, packageName, rest);
        const std::string packageDirectory = combinePaths(modules, packageName);

        const PackageJson* package = packageJson(candidate, false);
        // "node_modules/a/b/package.json" is for resolvers without "exports"; it counts when the package itself has none.
        if (!rest.empty() && package) {
            const PackageJson* root = features & Features::Exports ? packageJson(packageDirectory, false) : nullptr;
            if (!root || !root->contents["exports"].present()) {
                if (Found f = loadModuleFromFile(wanted, candidate, false))
                    return f;
                if (Found f = loadNodeModuleFromDirectoryWorker(wanted, candidate, false, package)) {
                    setPackageId(f, package);
                    return f;
                }
            }
        }
        const auto loader = [&](unsigned forFile, const std::string& path, bool only) {
            Found f;
            if (!rest.empty() || !esmMode)
                f = loadModuleFromFile(forFile, path, only);
            if (!f)
                f = loadNodeModuleFromDirectoryWorker(forFile, path, only, package);
            // import "a" of a package with neither "main" nor "exports" is its "index.js".
            if (!f && rest.empty() && package && esmMode &&
                (!package->contents["exports"].present() || package->contents["exports"].type == Json::Type::Null))
                f = loadModuleFromFile(forFile, combinePaths(path, "index.js"), only);
            if (f)
                setPackageId(f, package);
            return f;
        };
        if (!rest.empty())
            package = packageJson(packageDirectory, false);
        if (package)
            resolvedPackageDirectory_ = true;
        if (features & Features::Exports && package && !isFalsy(package->contents["exports"]))
            return loadModuleFromExports(*package, wanted, rest.empty() ? "." : "./" + rest);
        if (!rest.empty())
            if (const PackageJson* versioned = withVersionPaths(package)) {
                write(Diagnostics::package_json_has_a_typesVersions_entry_0_that_matches_compiler_version_1_looking_for_a_pattern_to_match_module_name_2,
                      {versioned->versionRange, kTypeScriptVersion, rest});
                bool matched = false;
                Found f = tryLoadModuleUsingPaths(wanted, rest, packageDirectory, versioned->versionPaths, loader,
                                                  !fs_.directoryExists(packageDirectory), matched);
                if (matched)
                    return f;
            }
        return loader(wanted, candidate, false);
    }

    // ---- "typeRoots" ----

    std::string candidateFromTypeRoot(const std::string& root) const
    {
        const bool atTypes = endsWith(root, "/node_modules/@types") || endsWith(root, "/node_modules/@types/");
        return combinePaths(root, atTypes ? mangleScopedPackageName(name_) : name_);
    }
    Found resolveFromTypeRoot()
    {
        for (const std::string& root : o_.typeRoots) {
            const std::string candidate = candidateFromTypeRoot(root);
            const bool exists = directoryExists(root);
            if (Found f = loadModuleFromFile(Extensions::Declaration, candidate, !exists)) {
                setPackageOfPath(f);
                return f;
            }
            if (Found f = loadNodeModuleFromDirectory(Extensions::Declaration, candidate, !exists, true))
                return f;
        }
        return {};
    }

    // ---- all together ----

    /// "./a/.." must not be looked for as a file.
    std::string candidateForCJS() const
    {
        const std::string combined = combinePaths(directory_, name_);
        const std::string_view last = std::string_view(combined).substr(combined.rfind('/') + 1);
        std::string path = normalizePath(combined);
        if ((last == "." || last == "..") && (path.empty() || path.back() != '/'))
            path += '/';
        return path;
    }
    ResolvedModule resolveNodeLikeWorker()
    {
        if (Found f = tryLoadModuleUsingOptionalResolutionSettings())
            return createResolvedModuleHandlingSymlink(f);
        if (isExternalModuleNameRelative(name_)) {
            const Found f = nodeLoadModuleByRelativePath(extensions, candidateForCJS(), false, true);
            return finish(f, pathContainsNodeModules(f.path));
        }
        if (features & Features::Imports && startsWith(name_, "#"))
            if (Found f = loadModuleFromImports())
                return createResolvedModuleHandlingSymlink(f);
        if (features & Features::SelfName)
            if (Found f = loadModuleFromSelfNameReference())
                return createResolvedModuleHandlingSymlink(f);
        if (name_.find(':') != std::string::npos) {  // "node:fs"
            write(Diagnostics::Skipping_module_0_that_looks_like_an_absolute_URI_target_file_types_Colon_1, {name_, extensionNames(extensions)});
            return {};
        }
        write(Diagnostics::Loading_module_0_from_node_modules_folder_target_file_types_Colon_1, {name_, extensionNames(extensions)});
        if (Found f = loadModuleFromNearestNodeModulesDirectory())
            return createResolvedModuleHandlingSymlink(f);
        if (extensions & Extensions::Declaration && !isConfigLookup)
            return createResolvedModuleHandlingSymlink(resolveFromTypeRoot());
        return {};
    }

    Resolver& resolver_;
    FileSystem& fs_;
    const CompilerOptions& o_;
    std::string name_, directory_;
    std::vector<std::string>* trace_;
    bool resolvedPackageDirectory_ = false;
};

std::string cacheKey(char kind, const std::string& name, const std::string& directory, ModuleFormat mode, const CompilerOptions& options)
{
    std::string key(1, kind);
    key += char('0' + int(mode));
    key += std::to_string(reinterpret_cast<std::uintptr_t>(&options));
    key += '\0';
    key += name;
    key += '\0';
    return key += directory;
}

}  // namespace

// ------------------------------------------------------------- the resolver ---

ResolvedModule Resolver::resolveModuleName(const std::string& name, const std::string& containingFile, ModuleFormat mode,
                                           const CompilerOptions& options, const std::vector<std::string>* mapperExtensions,
                                           std::vector<std::string>* trace)
{
    const std::string directory = getDirectoryPath(containingFile);
    std::string key = cacheKey('m', name, directory, mode, options);
    if (mapperExtensions)
        key += std::to_string(mapperExtensions->size());
    Shard& shard = shards_[std::hash<std::string>()(key) % kShards];
    if (!trace) {
        std::lock_guard<std::mutex> lock(shard.mutex);
        const auto it = shard.modules.find(key);
        if (it != shard.modules.end())
            return it->second;
    }
    const ModuleResolutionKind kind = getEmitModuleResolutionKind(options);
    Search search(*this, options, name, directory, trace);
    search.write(Diagnostics::Resolving_module_0_from_1, {name, containingFile});
    // (The removed ones count as not given, see getEmitModuleResolutionKind.)
    const bool isGiven = options.moduleResolution != ModuleResolutionKind::Unset && options.moduleResolution != ModuleResolutionKind::Classic &&
                         options.moduleResolution != ModuleResolutionKind::Node10;
    search.write(isGiven ? Diagnostics::Explicitly_specified_module_resolution_kind_Colon_0 : Diagnostics::Module_resolution_kind_is_not_specified_using_0,
                 {moduleResolutionKindName(kind)});
    search.setMode(mode, kind);
    search.extensions = Extensions::TypeScript | Extensions::JavaScript | Extensions::Declaration;
    if (getResolveJsonModule(options))
        search.extensions |= Extensions::Json;
    search.extraExtensions = mapperExtensions;
    ResolvedModule result = search.resolveNodeLike();
    if (result.resolvedFileName.empty())
        search.write(Diagnostics::Module_name_0_was_not_resolved, {name});
    else if (result.packageName.empty())
        search.write(Diagnostics::Module_name_0_was_successfully_resolved_to_1, {name, result.resolvedFileName});
    else
        search.write(Diagnostics::Module_name_0_was_successfully_resolved_to_1_with_Package_ID_2,
                     {name, result.resolvedFileName, packageIdToString(result)});
    std::lock_guard<std::mutex> lock(shard.mutex);
    return shard.modules.emplace(key, std::move(result)).first->second;
}

static std::vector<std::string> getEffectiveTypeRoots(const CompilerOptions& options, const std::string& currentDirectory)
{
    if (options.hasTypeRoots)
        return options.typeRoots;
    std::vector<std::string> roots;
    std::string directory = options.configFilePath.empty() ? currentDirectory : getDirectoryPath(options.configFilePath);
    for (;;) {
        roots.push_back(combinePaths(directory, "node_modules/@types"));
        std::string parent = getDirectoryPath(directory);
        if (parent == directory)
            return roots;
        directory = std::move(parent);
    }
}

ResolvedModule Resolver::resolveTypeReferenceDirective(const std::string& name, const std::string& containingFile, ModuleFormat mode,
                                                       const CompilerOptions& options, bool* primary, std::vector<std::string>* trace)
{
    const std::vector<std::string> roots = getEffectiveTypeRoots(options, fs_.currentDirectory());
    Search search(*this, options, name, getDirectoryPath(containingFile), trace);
    if (trace) {
        std::string list;
        for (const std::string& r : roots)
            list += (list.empty() ? "" : ",") + r;
        search.write(Diagnostics::Resolving_type_reference_directive_0_containing_file_1_root_directory_2, {name, containingFile, list});
    }
    search.setMode(mode, getEmitModuleResolutionKind(options));
    search.extensions = Extensions::Declaration;
    bool first = false;
    ResolvedModule result = search.resolveTypeReferenceDirective(roots, options.hasTypeRoots, endsWith(containingFile, "__inferred type names__.ts"), first);
    if (primary)
        *primary = first;
    if (result.resolvedFileName.empty())
        search.write(Diagnostics::Type_reference_directive_0_was_not_resolved, {name});
    else if (result.packageName.empty())
        search.write(Diagnostics::Type_reference_directive_0_was_successfully_resolved_to_1_primary_Colon_2,
                     {name, result.resolvedFileName, first ? "true" : "false"});
    else
        search.write(Diagnostics::Type_reference_directive_0_was_successfully_resolved_to_1_with_Package_ID_2_primary_Colon_3,
                     {name, result.resolvedFileName, packageIdToString(result), first ? "true" : "false"});
    return result;
}

std::string Resolver::resolveConfig(const std::string& name, const std::string& containingFile)
{
    CompilerOptions options;
    options.moduleResolution = ModuleResolutionKind::NodeNext;
    Search search(*this, options, name, getDirectoryPath(containingFile), nullptr);
    search.setMode(ModuleFormat::None, ModuleResolutionKind::NodeNext);
    search.extensions = Extensions::Json;
    search.isConfigLookup = true;
    return search.resolveNodeLike().resolvedFileName;
}

const PackageJson& Resolver::getPackageJson(const std::string& directory)
{
    const std::string key = fs_.key(directory);
    Shard& shard = shards_[std::hash<std::string>()(key) % kShards];
    {
        std::lock_guard<std::mutex> lock(shard.mutex);
        const auto it = shard.packages.find(key);
        if (it != shard.packages.end())
            return *it->second;
    }
    auto package = std::make_unique<PackageJson>();
    package->directory = directory;
    std::string text;
    const std::string path = combinePaths(directory, "package.json");
    if (fs_.fileExists(path) && fs_.readFile(path, text)) {
        package->exists = true;
        if (!parseJson(text, package->contents) || !package->contents.isObject())
            package->contents = Json::object();
        const Json& versions = package->contents["typesVersions"];
        if (versions.isObject())
            for (const auto& m : versions.members) {
                if (!versionRangeContainsTypeScript(m.first))
                    continue;
                if (!m.second.isObject())
                    break;
                package->hasVersionPaths = true;
                package->versionRange = m.first;
                for (const auto& p : m.second.members) {
                    std::vector<std::string> targets;
                    for (const Json& t : p.second.items)
                        if (t.isString())
                            targets.push_back(t.string);
                    package->versionPaths.emplace_back(p.first, std::move(targets));
                }
                break;
            }
    }
    std::lock_guard<std::mutex> lock(shard.mutex);
    return *shard.packages.emplace(key, std::move(package)).first->second;
}

const PackageJson* Resolver::getPackageScopeForPath(std::string directory)
{
    for (;;) {
        const PackageJson& p = getPackageJson(directory);
        if (p.exists)
            return &p;
        std::string parent = getDirectoryPath(directory);
        if (parent == directory || directory.empty())
            return nullptr;
        directory = std::move(parent);
    }
}

const PackageJson* Resolver::getPackageJsonScopeIfApplicable(const std::string& fileName, const CompilerOptions& options)
{
    const ModuleResolutionKind kind = getEmitModuleResolutionKind(options);
    const bool wanted = (kind >= ModuleResolutionKind::Node16 && kind <= ModuleResolutionKind::NodeNext) ||
                        fileName.find("/node_modules/") != std::string::npos;
    const std::string_view extension = tryGetExtensionFromPath(fileName);
    if (!wanted || (extension != ".d.ts" && extension != ".ts" && extension != ".tsx" && extension != ".js" && extension != ".jsx"))
        return nullptr;
    return getPackageScopeForPath(getDirectoryPath(fileName));
}

std::vector<std::string> Resolver::getAutomaticTypeDirectiveNames(const CompilerOptions& options, bool* wildcard)
{
    const bool all = std::find(options.types.begin(), options.types.end(), "*") != options.types.end();
    if (wildcard)
        *wildcard = all;
    if (!all)
        return options.types;
    std::vector<std::string> found;
    for (const std::string& root : getEffectiveTypeRoots(options, fs_.currentDirectory()))
        for (const FileSystem::Entry& e : fs_.directory(root).entries) {
            if (!e.directory || startsWith(e.name, "."))
                continue;
            // "typings": null marks a package of @types that is only there because the library has types of its own now.
            const PackageJson& package = getPackageJson(combinePaths(root, e.name));
            if (!package.exists || package.contents["typings"].type != Json::Type::Null)
                found.push_back(e.name);
        }
    std::vector<std::string> names;
    std::unordered_set<std::string> seen;
    const auto add = [&](const std::string& name) {
        if (seen.insert(name).second)
            names.push_back(name);
    };
    for (const std::string& t : options.types) {
        if (t != "*")
            add(t);
        else
            for (const std::string& f : found)
                add(f);
    }
    return names;
}

std::string Resolver::findPackageDirectory(const std::string& packageName, std::string fromDirectory)
{
    if (isExternalModuleNameRelative(packageName)) {
        const std::string directory = getNormalizedAbsolutePath(packageName, fromDirectory);
        return getPackageJson(directory).exists ? fs_.realPath(directory) : std::string();
    }
    for (;;) {
        const std::string directory = combinePaths(combinePaths(fromDirectory, "node_modules"), packageName);
        if (getPackageJson(directory).exists)
            return fs_.realPath(directory);
        std::string parent = getDirectoryPath(fromDirectory);
        if (parent == fromDirectory)
            return {};
        fromDirectory = std::move(parent);
    }
}

std::vector<Diagnostic> Resolver::takeDiagnostics()
{
    std::lock_guard<std::mutex> lock(diagnosticsMutex_);
    return std::move(diagnostics_);
}
void Resolver::addDiagnostic(Diagnostic diagnostic)
{
    std::lock_guard<std::mutex> lock(diagnosticsMutex_);
    diagnostics_.push_back(std::move(diagnostic));
}

const Message* getResolutionDiagnostic(const CompilerOptions& options, const ResolvedModule& resolved, const SourceFile* file)
{
    const std::string& e = resolved.extension;
    const auto needJsx = [&]() -> const Message* {
        return options.jsx != JsxEmit::None ? nullptr : &Diagnostics::Module_0_was_resolved_to_1_but_jsx_is_not_set;
    };
    const auto needAllowJs = [&]() -> const Message* {
        return getAllowJSCompilerOption(options) || !getStrictOptionValue(options, &CompilerOptions::noImplicitAny)
                   ? nullptr
                   : &Diagnostics::Could_not_find_a_declaration_file_for_module_0_1_implicitly_has_an_any_type;
    };
    if (resolved.resolvedUsingExtraExtensions || e == ".ts" || e == ".d.ts" || e == ".mts" || e == ".d.mts" || e == ".cts" || e == ".d.cts")
        return nullptr;
    if (e == ".tsx")
        return needJsx();
    if (e == ".jsx") {
        const Message* m = needJsx();
        return m ? m : needAllowJs();
    }
    if (e == ".js" || e == ".mjs" || e == ".cjs")
        return needAllowJs();
    if (e == ".json")
        return getResolveJsonModule(options) ? nullptr : &Diagnostics::Module_0_was_resolved_to_1_but_resolveJsonModule_is_not_used;
    return (file && file->isDeclarationFile) || isTrue(options.allowArbitraryExtensions)
               ? nullptr
               : &Diagnostics::Module_0_was_resolved_to_1_but_allowArbitraryExtensions_is_not_set;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script

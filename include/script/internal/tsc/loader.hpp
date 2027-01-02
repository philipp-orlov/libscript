// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What is around the checker, for the files that make it up: paths, files and JSON (paths.cpp), tsconfig.json (config.cpp),
// module names (resolver.cpp), the list of files (program.cpp), content mappers (mapper.cpp), the run on several threads
// (check.cpp) and the printed errors (report.cpp). command.cpp puts them together.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "script/internal/tsc/program.hpp"

namespace script {
namespace internal {
namespace tsc {

/// The version of TypeScript whose rules these are.
inline constexpr char kTypeScriptVersion[] = "7.1.2";

// ---------------------------------------------------------------- paths.cpp ---

/// All paths have "/" between their parts. "/a/b" has the root "/", "c:/a" the root "c:/", "//server/a" the root "//server/".
std::size_t getRootLength(std::string_view path);
bool isRootedDiskPath(std::string_view path);
/// "." or "..", alone or before a "/".
bool pathIsRelative(std::string_view path);
bool isNetworkPath(std::string_view path);
std::string normalizeSlashes(std::string_view path);
/// Without "." and ".." and double "/"; a "/" at the end stays.
std::string normalizePath(std::string_view path);
std::string combinePaths(std::string_view base, std::string_view path);
std::string getNormalizedAbsolutePath(std::string_view path, std::string_view currentDirectory);
std::string getDirectoryPath(std::string_view path);
std::string_view getBaseFileName(std::string_view path);
/// The root ("" for a relative path), then the names.
std::vector<std::string> getPathComponents(std::string_view path);
std::string getPathFromPathComponents(const std::vector<std::string>& components);
std::string removeTrailingSlash(std::string path);
bool containsPath(std::string_view parent, std::string_view child, bool caseSensitive);
/// From one directory to a file or directory: "../b", "b/c"; the path itself when the roots differ.
std::string getRelativePathFromDirectory(std::string_view directory, std::string_view to, bool caseSensitive);
std::string toFileNameLowerCase(std::string_view path);
bool startsWith(std::string_view text, std::string_view prefix) noexcept;
bool endsWith(std::string_view text, std::string_view suffix) noexcept;
/// "extension" with its dot; not a path that is only the extension.
bool fileExtensionIs(std::string_view path, std::string_view extension) noexcept;
bool isDeclarationFileName(std::string_view path) noexcept;
/// ".d.ts" and so on before ".ts"; "" for no extension that TypeScript knows.
std::string_view tryGetExtensionFromPath(std::string_view path) noexcept;
std::string_view removeFileExtension(std::string_view path) noexcept;

/// The files, with what was already asked remembered. Thread safe.
class FileSystem
{
public:
    explicit FileSystem(std::string currentDirectory);

    struct Entry
    {
        std::string name;
        bool directory = false;
        bool symlink = false;
    };
    struct Directory
    {
        bool exists = false;
        std::vector<Entry> entries;                           ///< by name
        std::unordered_map<std::string, std::uint32_t> index;  ///< by key(name)
    };

    const std::string& currentDirectory() const noexcept { return currentDirectory_; }
    bool caseSensitive() const noexcept { return caseSensitive_; }
    /// A path as a key of a table: lower case where the file system ignores case.
    std::string key(std::string_view path) const;
    bool fileExists(const std::string& path);
    bool directoryExists(const std::string& path);
    const Directory& directory(const std::string& path);
    std::string realPath(const std::string& path);
    /// False when it cannot be read. UTF-16 with its mark becomes UTF-8; a mark of UTF-8 stays.
    bool readFile(const std::string& path, std::string& out);
    /// A file that is not on the disk, or whose text is another one than on the disk.
    void addFile(const std::string& path, std::string text);
    /// Files that an earlier build would have written ("d.ts" files of referenced projects): they count as existing.
    void setAlsoExists(std::function<bool(const std::string& path, bool directory)> also) { alsoExists_ = std::move(also); }
    /// Every directory that was read, and every file: what a change of could change the result.
    std::vector<std::string> readFiles();

private:
    const Entry* find(const std::string& path);
    struct Shard
    {
        std::mutex mutex;
        std::unordered_map<std::string, std::unique_ptr<Directory>> directories;
        std::unordered_map<std::string, std::string> realPaths;
    };
    static constexpr std::size_t kShards = 64;
    Shard shards_[kShards];
    std::string currentDirectory_;
    bool caseSensitive_ = true;
    std::unordered_map<std::string, std::string> memory_;  ///< by key; written before the threads start
    std::unordered_set<std::string> memoryDirectories_;
    std::function<bool(const std::string&, bool)> alsoExists_;
    std::mutex readMutex_;
    std::vector<std::string> read_;
};

/// A JSON value. Objects keep the order of their names.
struct Json
{
    enum class Type : std::uint8_t { Absent, Null, Bool, Number, String, Array, Object };
    Type type = Type::Absent;
    bool boolean = false;
    double number = 0;
    std::string string;
    std::vector<Json> items;
    std::vector<std::pair<std::string, Json>> members;

    Json() = default;
    Json(std::string s) : type(Type::String), string(std::move(s)) {}
    Json(std::string_view s) : type(Type::String), string(s) {}
    Json(const char* s) : type(Type::String), string(s) {}
    Json(double n) : type(Type::Number), number(n) {}
    Json(int n) : type(Type::Number), number(n) {}
    Json(bool b) : type(Type::Bool), boolean(b) {}
    static Json array() { return of(Type::Array); }
    static Json object() { return of(Type::Object); }
    static Json null() { return of(Type::Null); }

    bool present() const noexcept { return type != Type::Absent; }
    bool isString() const noexcept { return type == Type::String; }
    bool isNumber() const noexcept { return type == Type::Number; }
    bool isArray() const noexcept { return type == Type::Array; }
    bool isObject() const noexcept { return type == Type::Object; }
    /// The member of that name, or an absent value.
    const Json& operator[](std::string_view name) const noexcept;
    Json& set(std::string name, Json value);

private:
    static Json of(Type t) { Json j; j.type = t; return j; }
};
/// Strict JSON (a byte order mark at the start may be there).
bool parseJson(std::string_view text, Json& out);
std::string writeJson(const Json& value);

// -------------------------------------------------------------- options.cpp ---

/// One option of tsconfig.json or of the command line.
struct OptionDeclaration
{
    enum class Type : std::uint8_t { Boolean, Number, String, Enum, List, Object };
    const char* name;
    const char* shortName;                     ///< "" for none
    Type type;
    Type element = Type::String;               ///< of a List
    const char* const* enumNames = nullptr;    ///< of an Enum, or of a List of them: the names, then null
    bool isFilePath = false;
    bool commandLineOnly = false;
    bool configOnly = false;
    bool onlyCheckedHere = false;              ///< accepted, and means nothing to a check
    Tri CompilerOptions::* flag = nullptr;
    std::string CompilerOptions::* text = nullptr;
    std::vector<std::string> CompilerOptions::* list = nullptr;
    bool CompilerOptions::* given = nullptr;   ///< of a list: it was set, if only to []
};
const std::vector<OptionDeclaration>& optionDeclarations();
const OptionDeclaration* findOption(std::string_view name, bool ignoreCase, bool allowShort);
/// The names of the libraries in the order of TypeScript's table; "lib.dom.d.ts" for "dom", "" for no library.
const std::vector<std::pair<std::string, std::string>>& libraryNames();
std::string getLibFileName(std::string_view libName);
std::string getDefaultLibFileName(const CompilerOptions& o);
/// Where a library stands in the list of files.
std::size_t getDefaultLibFilePriority(std::string_view fileName);

/// The value of an option before the configuration files are merged.
struct OptionValue
{
    const OptionDeclaration* option = nullptr;
    Json value;                    ///< Null: takes back what an extended file said
    std::string basePath;          ///< of "paths": the directory of the file that has them
};
/// In the order given; a later one of the same option replaces the earlier one.
using OptionValues = std::vector<OptionValue>;
void setOptionValue(OptionValues& values, OptionValue value);
CompilerOptions toCompilerOptions(const OptionValues& values);
/// The options as JSON, in the order given, as a content mapper gets them.
Json optionsToJson(const OptionValues& values);
const char* scriptTargetName(ScriptTarget target);              ///< "ES2022"
const char* moduleKindName(ModuleKind kind);                    ///< "Node16"
const char* moduleResolutionKindName(ModuleResolutionKind kind);
const char* jsxEmitName(JsxEmit jsx);                           ///< "react-jsx"

// --------------------------------------------------------------- config.cpp ---

struct ProjectReference
{
    std::string path;          ///< absolute, as written: a directory or a file
    std::string originalPath;
    bool circular = false;
};
/// The file of a reference: "path", or the tsconfig.json in it.
std::string resolveProjectReferencePath(const ProjectReference& reference);

struct ContentMapperConfig
{
    std::string package;
    bool hasExtensions = false, hasInclude = false;
    std::vector<std::string> extensions, include;
    Json options, outputExtensions;  ///< "outputExtensions" Null: none, whatever the package says
    std::string directory;           ///< of the configuration file that has it, which may be an extended one
    Node* node = nullptr;            ///< its object in the configuration file
    SourceFile* file = nullptr;
};

/// The files a configuration file asks for.
struct FileSpecs
{
    std::vector<std::string> files, include, exclude;  ///< valid ones, with "${configDir}" replaced
    std::vector<std::string> includeAsWritten;
    bool hasFiles = false, hasInclude = false, hasExclude = false, defaultInclude = false;
};

struct ParsedConfig
{
    std::string fileName;                              ///< absolute; empty when there is no file
    std::string directory;                             ///< of the file, or the current one
    std::unique_ptr<SourceFile> file;
    std::vector<std::unique_ptr<SourceFile>> extended;
    OptionValues values;
    CompilerOptions options;
    FileSpecs specs;
    std::vector<std::string> fileNames;                ///< absolute
    std::size_t literalFileCount = 0;                  ///< the first of "fileNames" that come from "files"
    std::function<void()> findFiles;                   ///< set: "fileNames" are not known yet, this finds them
    std::vector<ProjectReference> references;
    std::vector<ContentMapperConfig> contentMappers;
    bool hasContentMappers = false;
    std::vector<std::string> extraExtensions;          ///< of the content mappers
    std::vector<Diagnostic> errors;                    ///< the syntax errors of the file first
    std::vector<Diagnostic> programErrors;             ///< wrong paths: they stop the check, as errors of verifyCompilerOptions do
    bool unreadable = false;                           ///< the file could not be read: "errors" says so, nothing else is set
};
/// "extraExtensions" are added to those of content mappers (which the caller finds in the packages, see mapper.hpp).
struct ConfigHost
{
    FileSystem* fs = nullptr;
    /// Finds the extensions of a mapper that does not name them in the configuration.
    std::function<std::vector<std::string>(const ContentMapperConfig&, const std::string& directory)> mapperExtensions;
};
/// "filesLater": loadProgram finds the files, unless the configuration has references or content mappers.
std::shared_ptr<ParsedConfig> parseConfigFile(ConfigHost& host, const std::string& fileName, const OptionValues& commandLine,
                                              bool filesLater = false);
/// The files of a configuration, as if "options" were its own (for "allowJs" and "resolveJsonModule").
std::vector<std::string> getFileNamesFromConfigSpecs(FileSystem& fs, const FileSpecs& specs, const std::string& basePath,
                                                     const CompilerOptions& options, const std::vector<std::string>& extraExtensions,
                                                     std::size_t* literalFiles = nullptr);
/// The first "include" that selects the file, or -1.
int matchedIncludeSpec(FileSystem& fs, const FileSpecs& specs, const std::string& basePath, const std::string& fileName);
bool isExcludedFile(FileSystem& fs, const FileSpecs& specs, const std::string& basePath, const std::string& fileName);
bool matchesInclude(FileSystem& fs, const std::vector<std::string>& include, const std::string& basePath, const std::string& fileName);
/// Groups of extensions; the first of a group wins when files differ only in it.
std::vector<std::vector<std::string>> getSupportedExtensions(const CompilerOptions& options, const std::vector<std::string>& extra);
/// "--name value" of the command line, given to "values"; the answer says how many of the next arguments it took.
struct CommandLineOptionResult
{
    bool known = false;
    std::size_t taken = 0;
};
CommandLineOptionResult parseCommandLineOption(std::string_view name, std::string_view argument, const std::vector<std::string>& next,
                                               std::size_t at, const std::string& currentDirectory, OptionValues& values,
                                               std::vector<Diagnostic>& errors);
Diagnostic createCompilerDiagnostic(const Message& message, const std::vector<std::string>& args = {});
DiagnosticMessageChain createMessageChain(const Message& message, const std::vector<std::string>& args = {});
/// The object of "compilerOptions" in a configuration file; null when it has none.
Node* getCompilerOptionsObject(const SourceFile* configFile, Node** property = nullptr);
/// The first property of an object with one of the two names, or null.
Node* findProperty(const Node* object, std::string_view name, std::string_view otherName = {});
Node* getConfigArrayElement(const SourceFile* configFile, std::string_view property, std::string_view value);

// ------------------------------------------------------------- resolver.cpp ---

struct PackageJson
{
    std::string directory;
    bool exists = false;       ///< the file is there (and "contents" is empty when it is no JSON)
    Json contents;
    bool hasVersionPaths = false;
    std::vector<std::pair<std::string, std::vector<std::string>>> versionPaths;
    std::string versionRange;
};

/// ">=4.7 <6 || 5.x": true when TypeScript's version is in it.
bool versionRangeContainsTypeScript(std::string_view range, bool* valid = nullptr);

/// Finds the files that module names and "types" stand for. Thread safe.
class Resolver
{
public:
    explicit Resolver(FileSystem& fs) : fs_(fs) {}
    /// "options" must live on, unchanged: results are remembered for it. "trace" gets the lines of --traceResolution.
    ResolvedModule resolveModuleName(const std::string& name, const std::string& containingFile, ModuleFormat mode,
                                     const CompilerOptions& options, const std::vector<std::string>* mapperExtensions = nullptr,
                                     std::vector<std::string>* trace = nullptr);
    ResolvedModule resolveTypeReferenceDirective(const std::string& name, const std::string& containingFile, ModuleFormat mode,
                                                 const CompilerOptions& options, bool* primary = nullptr,
                                                 std::vector<std::string>* trace = nullptr);
    /// "extends" of a configuration file; empty when not found.
    std::string resolveConfig(const std::string& name, const std::string& containingFile);
    const PackageJson& getPackageJson(const std::string& directory);
    /// The nearest package.json at or above a directory, or null.
    const PackageJson* getPackageScopeForPath(std::string directory);
    /// The scope that decides about CommonJS or ES modules, or null when no scope does.
    const PackageJson* getPackageJsonScopeIfApplicable(const std::string& fileName, const CompilerOptions& options);
    std::vector<std::string> getAutomaticTypeDirectiveNames(const CompilerOptions& options, bool* wildcard = nullptr);
    /// The directory of a package, looked for as Node.js does; empty when it is not there.
    std::string findPackageDirectory(const std::string& packageName, std::string fromDirectory);
    /// Errors about the project that came up while names were resolved (TS2209, TS2210).
    std::vector<Diagnostic> takeDiagnostics();
    void addDiagnostic(Diagnostic diagnostic);
    FileSystem& fs() noexcept { return fs_; }

private:
    struct Shard
    {
        std::mutex mutex;
        std::unordered_map<std::string, std::unique_ptr<PackageJson>> packages;
        std::unordered_map<std::string, ResolvedModule> modules;
    };
    static constexpr std::size_t kShards = 64;
    Shard shards_[kShards];
    FileSystem& fs_;
    std::mutex diagnosticsMutex_;
    std::vector<Diagnostic> diagnostics_;
};

/// Null when a resolved module can be used, else the message that says why it cannot (getResolutionDiagnostic).
const Message* getResolutionDiagnostic(const CompilerOptions& options, const ResolvedModule& resolved, const SourceFile* file);
std::string packageIdToString(const ResolvedModule& resolved);
/// "@a/b/c" is the package "@a/b" and the rest "c".
void parsePackageName(std::string_view moduleName, std::string& packageName, std::string& rest);
std::string mangleScopedPackageName(std::string_view packageName);

// --------------------------------------------------------------- mapper.cpp ---

/// What a content mapper made of a file, and where its parts came from.
struct MappedText
{
    std::string original;                       ///< the text of the file on the disk
    PoolVector<std::uint32_t> lineStarts;      ///< of "original"
    struct Segment
    {
        std::uint32_t virtualStart, virtualLength, originalStart, originalLength;
        int kind;                               ///< 0: the same text, 1 and 2: mapped as a whole
    };
    std::vector<Segment> segments;              ///< by virtualStart
    struct Directive
    {
        std::uint32_t originalStart, originalLength, virtualStart, virtualEnd;
        bool expect;
        int code;
        std::string message;
    };
    std::vector<Directive> directives;
    std::string mapperName;                     ///< the package
    std::string source;                         ///< goes before the codes of the mapper's own errors
    struct Error
    {
        std::uint32_t start, length;
        int code;
        std::string message;
    };
    std::vector<Error> errors;
    std::string text;                           ///< the TypeScript; the loader moves it into the source file
    std::string extension;                      ///< ".ts" and so on: how the text is read
    std::string fileName;                       ///< of the file on the disk
    /// A virtual range as a range of the original. False: it has no place there.
    bool toOriginal(std::uint32_t start, std::uint32_t length, std::uint32_t& originalStart, std::uint32_t& originalLength) const;
};

/// The content mappers of one project: one child process for each package.
class ContentMappers
{
public:
    /// "nodeReplacement": the program to run when a mapper asks for "node" and there is none.
    ContentMappers(Resolver& resolver, bool mayRun, std::string nodeReplacement);
    ~ContentMappers();
    ContentMappers(const ContentMappers&) = delete;
    ContentMappers& operator=(const ContentMappers&) = delete;
    /// Forgets the configurations, and keeps the programs that run for the next ones.
    void closeProjects();
    /// Checks the packages and the extensions of a configuration; its errors go to "errors".
    void open(const std::shared_ptr<ParsedConfig>& config, std::vector<Diagnostic>& errors, bool isReferenced = false);
    /// The extensions the mappers of the opened configurations handle.
    const std::vector<std::string>& extensions() const noexcept { return extensions_; }
    bool handles(const std::string& fileName) const;
    /// The extensions of "typescript.contentMapper" in the package.json of a mapper.
    static std::vector<std::string> manifestExtensions(Resolver& resolver, const std::string& package, const std::string& directory);
    /// "text" is the file as it is on the disk. Asks one file at a time, so that failures count the same in every run.
    struct Result
    {
        std::unique_ptr<MappedText> main;                       ///< null: there is no text
        std::vector<std::unique_ptr<MappedText>> supplemental;  ///< more files, "App.vue.0.ts" and so on
        std::vector<Diagnostic> fileErrors;                     ///< about the start of the file; the loader sets "file"
        std::vector<Diagnostic> programErrors;                  ///< about the mapper itself
    };
    Result transform(const std::string& fileName, const std::string& text);
    /// The file has an extension of a mapper, but is in no mapper's "include".
    bool isLeftOut(const std::string& fileName) const;
    /// An error that a mapper wrote has a Diagnostic::code below zero, which stands for this text ("vue12"), and its place is one
    /// in the file on the disk.
    std::string foreignCode(int code) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::vector<std::string> extensions_;
};

// -------------------------------------------------------------- program.cpp ---

struct FileIncludeReason
{
    enum class Kind : std::uint8_t
    {
        RootFile, SourceFromProjectReference, Import, ReferenceFile, TypeReferenceDirective, LibFile, LibReferenceDirective,
        AutomaticTypeDirectiveFile, Supplemental,
    };
    Kind kind = Kind::RootFile;
    std::uint32_t index = 0;           ///< of the root file, the import, the reference, the library
    SourceFile* file = nullptr;        ///< the file with the import or the reference
    std::string name;                  ///< of an import that is in no source ("react/jsx-runtime"), of a type directive, of a library
    std::string packageId;
};

/// Reads the configuration of a referenced project, each one once.
using ConfigReaderFunction = std::function<std::shared_ptr<ParsedConfig>(const std::string& fileName)>;

struct LoadOptions
{
    std::shared_ptr<ParsedConfig> config;                 ///< its "options" and "fileNames" say what to load
    ConfigReaderFunction readConfig;                      ///< for "references"
    /// The files to start from, instead of all of "config".
    std::vector<std::string> roots;
    bool hasRoots = false;
    std::function<std::string(std::string_view)> libFile;  ///< "lib.dom.d.ts"; empty: `bundledLibs` says
    bool bundledLibs = false;  ///< with no `libFile`: the files built in (`typecheckLibraryView`); else there is none
    unsigned threads = 1;
    bool traceResolution = false;
    std::function<void(std::string_view)> traceOutput;
    std::unordered_map<std::string, ScriptKind> loaders;   ///< ".js" as TypeScript: "--loader"
    std::shared_ptr<ContentMappers> mappers;
    std::unique_ptr<SourceFile>* preloaded = nullptr;      ///< optional pre-initialized/pre-parsed root file
    const std::atomic<bool>* cancel = nullptr;
};

struct Program::Loader
{
    struct FileInfo
    {
        std::unordered_map<std::string, ResolvedModule> modules, types;  ///< by resolutionKey
        const CompilerOptions* options = nullptr;                        ///< of its project
        std::vector<FileIncludeReason> reasons;
        bool isLib = false;
        bool fromProjectReference = false;
        std::unique_ptr<MappedText> mapped;
        bool failed = false;           ///< a content mapper made nothing of it
    };
    static std::string resolutionKey(std::string_view name, ModuleFormat mode) { return std::string(name) + char('0' + int(mode)); }
    std::shared_ptr<FileSystem> fs;
    std::shared_ptr<Resolver> resolver;
    std::shared_ptr<ParsedConfig> config;
    std::shared_ptr<ContentMappers> mappers;
    std::unordered_map<std::string, SourceFile*> byPath;             ///< every name a file has, as a key
    std::unordered_map<const SourceFile*, FileInfo> info;
    std::vector<std::pair<std::string, SourceFile*>> listed;         ///< the names of --listFiles, copies of packages too
    std::unordered_map<std::string, std::vector<FileIncludeReason>> copyReasons;
    std::vector<std::shared_ptr<ParsedConfig>> projects;             ///< the referenced ones, each once
    std::unordered_map<std::string, std::string> sourceOfOutput;     ///< the source of each ".d.ts" they would write
    std::unordered_map<std::string, bool> packages;                  ///< that an import found: true when they have types
    std::vector<Diagnostic> mapperErrors;                            ///< of the configuration of content mappers, and in files they made
    std::vector<Diagnostic> includeErrors;                           ///< of files that are missing, about no place in a file
    /// Errors about references and imports, in a file: reported next to the errors of its types.
    std::unordered_map<const SourceFile*, std::vector<Diagnostic>> fileDiagnostics;
    /// The symbolic links that the resolutions above went through; made by the first that needs them (module_specifiers.cpp).
    std::once_flag symlinksOnce;
    std::shared_ptr<const class KnownSymlinks> symlinks;
    const FileInfo* find(const SourceFile* file) const
    {
        const auto it = info.find(file);
        return it == info.end() ? nullptr : &it->second;
    }
};

/// Loads the files and checks the options. "bindProgram" is still to be called before a Checker sees them. Null when canceled.
std::unique_ptr<Program> loadProgram(const std::shared_ptr<FileSystem>& fs, const std::shared_ptr<Resolver>& resolver, const LoadOptions& load);
/// Makes the symbols of all files, and the numbers of nodes, symbols and flow nodes unique in the program.
void bindProgram(Program& program, unsigned threads);
void verifyCompilerOptions(Program& program);
/// Adds the errors of what TypeScript can read but JSON does not have to the syntax errors of a .json file.
void checkJsonGrammar(SourceFile& file);
/// An error with the reasons why "file" is in the program, at the import that brought it in when there is one.
Diagnostic createDiagnosticExplainingFile(const Program& program, const SourceFile* file, const FileIncludeReason* reason,
                                          const Message& message, const std::vector<std::string>& args);
/// "Imported via "./b" from file 'a.ts'".
DiagnosticMessageChain fileIncludeReasonToMessage(const Program& program, const FileIncludeReason& reason, bool relativeNames);
/// The lines of --explainFiles and --listFiles.
std::string explainFiles(const Program& program);
std::string listFiles(const Program& program);
/// Runs "work" for 0 to count - 1 on up to "threads" threads, with stacks large enough for the checker.
void parallelFor(std::size_t count, unsigned threads, const std::function<void(std::size_t index, unsigned thread)>& work);
bool isPlainJSFile(const SourceFile* file, Tri checkJs);
bool isCheckJSEnabledForFile(const SourceFile* file, const CompilerOptions& options);

// ---------------------------------------------------------------- check.cpp ---

/// Where the results of a project are kept between two runs: next to the file that "tsc" keeps them in.
std::string incrementalFileName(const ParsedConfig& config, bool caseSensitive);

struct CheckOptions
{
    unsigned threads = 1;
    std::string version;                                  ///< of the program that checks: other versions' results are not used
    std::string incrementalFile;                          ///< empty: not incremental
    bool force = false;
    bool incrementalFileOptional = false;                 ///< no error when it cannot be written
    /// Only the errors of these files (by key), and those about no file; empty: of all.
    std::unordered_set<std::string> onlyFiles;
    bool only = false;
    const std::atomic<bool>* cancel = nullptr;
};
struct CheckResult
{
    std::vector<Diagnostic> diagnostics;   ///< in the order they are printed
    std::size_t checkedFiles = 0;          ///< whose types were looked at, now or in an earlier incremental check
    std::size_t skippedFiles = 0;          ///< that were not, because an error stopped the check
    std::size_t recheckedFiles = 0;        ///< of "checkedFiles": in this run
    bool stopped = false;
    double bindMs = 0, checkMs = 0;
    std::vector<std::pair<std::string, double>> fileTimes;
};
CheckResult checkProgram(Program& program, const CheckOptions& options);

// --------------------------------------------------------------- report.cpp ---

enum class ReportFormat : std::uint8_t
{
    Plain,      ///< a.ts(1,2): error TS2322: ...
    Pretty,     ///< the source above the message, as a runtime prints an error
    Tsc,        ///< tsc --pretty
    Agent,      ///< <error file="a.ts" line="1">
};
struct ReportOptions
{
    ReportFormat format = ReportFormat::Plain;
    bool colors = false;
    bool all = false;                      ///< no grouping of equal errors
    std::string currentDirectory;
    bool caseSensitive = true;
};
/// The errors as text. "program" may be null when an error is about no file, or about a configuration file.
std::string formatDiagnostics(const Program* program, const std::vector<Diagnostic>& diagnostics, const ReportOptions& options);
/// The errors as commands of GitHub Actions, which shows them next to the lines.
std::string formatAnnotations(const Program* program, const std::vector<Diagnostic>& diagnostics, const ReportOptions& options);
/// What "tsc --pretty" says in the end.
std::string formatTscSummary(const Program* program, const std::vector<Diagnostic>& diagnostics, const ReportOptions& options);
/// Where an error is in the file a user sees: zero-based lines and columns.
struct DiagnosticPlace
{
    bool inFile = false;
    std::string fileName;      ///< absolute
    std::uint32_t line = 0, column = 0, endLine = 0, endColumn = 0;
    std::string_view text;     ///< of the whole file
    const PoolVector<std::uint32_t>* lineStarts = nullptr;
    std::uint32_t start = 0, length = 0;
};
DiagnosticPlace placeOfDiagnostic(const Program* program, const Diagnostic& diagnostic);
/// "TS2322", or the code of a content mapper.
std::string codeOfDiagnostic(const Program* program, const Diagnostic& diagnostic);
PoolVector<std::uint32_t> computeLineStarts(std::string_view text);

}  // namespace tsc
}  // namespace internal
}  // namespace script

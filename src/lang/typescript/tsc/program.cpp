// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The files of a program: loads them on several threads, and puts them in the order in which TypeScript has them, which does
// not depend on the threads. Then what the checker asks about files.
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <thread>

#include "script/internal/common.hpp"
#include "script/internal/tsc/loader.hpp"
#include "script/internal/tsc/utilities.hpp"
#include "script/typecheck.hpp"

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace script {
namespace internal {
namespace tsc {

// ---------------------------------------------------------------- threads ---

namespace {

constexpr std::size_t kStackSize = 64u << 20;
constexpr std::size_t kLargeLibrary = 256u << 10;  // bytes: from there on the threads share the parsing of a library file

/// The threads of `parallelFor`. They have the stack that a deep check needs, and wait for the next work.
class WorkerPool
{
public:
    struct Task
    {
        std::function<void()> run;
        std::size_t* left;  ///< the tasks of the same call that are not done
    };
    /// Never destroyed: its threads wait in it until the process ends.
    static WorkerPool& shared()
    {
        static WorkerPool* const pool = new WorkerPool;
        return *pool;
    }

    /// Runs all of `tasks` at the same time and waits for them. False: no thread can be made for any of them.
    bool run(std::vector<Task>& tasks)
    {
        std::size_t left = tasks.size();
        std::unique_lock<std::mutex> lock(mutex_);
        for (Task& task : tasks) {
            task.left = &left;
            pending_.push_back(&task);
            if (idle_ >= pending_.size()) {
                work_.notify_one();
            } else if (!start()) {
                pending_.pop_back();  // (the others take its share)
                --left;
            }
        }
        const bool any = left > 0;
        done_.wait(lock, [&] { return left == 0; });
        return any;
    }

private:
    void serve()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            if (pending_.empty()) {
                lock.unlock();
                payload_cache::flushThisThread();
                lock.lock();
                ++idle_;
                work_.wait(lock, [this] { return !pending_.empty(); });
                --idle_;
            }
            Task* const task = pending_.back();
            pending_.pop_back();
            lock.unlock();
            task->run();
            lock.lock();
            if (--*task->left == 0)
                done_.notify_all();
        }
    }
#if defined(_WIN32)
    static unsigned __stdcall enter(void* pool)
    {
        static_cast<WorkerPool*>(pool)->serve();
        return 0;
    }
    bool start()
    {
        const uintptr_t h = ::_beginthreadex(nullptr, unsigned(kStackSize), enter, this, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (h)
            ::CloseHandle(HANDLE(h));
        return h != 0;
    }
#else
    static void* enter(void* pool)
    {
        static_cast<WorkerPool*>(pool)->serve();
        return nullptr;
    }
    bool start()
    {
        pthread_attr_t attributes;
        ::pthread_attr_init(&attributes);
        ::pthread_attr_setstacksize(&attributes, kStackSize);
        ::pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        pthread_t h;
        const bool made = ::pthread_create(&h, &attributes, enter, this) == 0;
        ::pthread_attr_destroy(&attributes);
        return made;
    }
#endif

    std::mutex mutex_;
    std::condition_variable work_, done_;
    std::vector<Task*> pending_;
    std::size_t idle_ = 0;
};

}  // namespace

void parallelFor(std::size_t count, unsigned threads, const std::function<void(std::size_t, unsigned)>& work)
{
    if (count == 0)
        return;
    threads = unsigned(std::min<std::size_t>(std::max(threads, 1u), count));
    std::atomic<std::size_t> next{0};
    PoolMemory* const memory = PoolMemory::current();
    std::vector<WorkerPool::Task> tasks(threads);
    for (unsigned t = 0; t < threads; ++t)
        tasks[t].run = [&, t] {
            const PoolMemory::Use use(memory);
            for (std::size_t i = next++; i < count; i = next++)
                work(i, t);
        };
    if (!WorkerPool::shared().run(tasks))
        tasks[0].run();
}

// ------------------------------------------------------------ module formats ---

bool isPlainJSFile(const SourceFile* file, Tri checkJs)
{
    return file && (file->scriptKind == ScriptKind::JS || file->scriptKind == ScriptKind::JSX) && file->checkJsDirective == 0 &&
           checkJs == Tri::Unset;
}

bool isCheckJSEnabledForFile(const SourceFile* file, const CompilerOptions& options)
{
    return file->checkJsDirective ? file->checkJsDirective > 0 : isTrue(options.checkJs);
}

static ModuleFormat getImpliedNodeFormat(const std::string& name, const PackageJson* scope, bool applicable)
{
    if (fileExtensionIs(name, ".d.mts") || fileExtensionIs(name, ".mts") || fileExtensionIs(name, ".mjs"))
        return ModuleFormat::ESM;
    if (fileExtensionIs(name, ".d.cts") || fileExtensionIs(name, ".cts") || fileExtensionIs(name, ".cjs"))
        return ModuleFormat::CommonJS;
    if (!applicable)
        return ModuleFormat::None;
    return scope && scope->contents["type"].string == "module" ? ModuleFormat::ESM : ModuleFormat::CommonJS;
}

static ModuleFormat impliedFormatForEmit(const SourceFile* file, const CompilerOptions& options)
{
    const ModuleKind module = getEmitModuleKind(options);
    if (module >= ModuleKind::Node16 && module <= ModuleKind::NodeNext)
        return file->impliedNodeFormat;
    if (file->impliedNodeFormat == ModuleFormat::CommonJS &&
        (file->packageJsonType == "commonjs" || fileExtensionIs(file->fileName, ".cjs") || fileExtensionIs(file->fileName, ".cts")))
        return ModuleFormat::CommonJS;
    if (file->impliedNodeFormat == ModuleFormat::ESM &&
        (file->packageJsonType == "module" || fileExtensionIs(file->fileName, ".mjs") || fileExtensionIs(file->fileName, ".mts")))
        return ModuleFormat::ESM;
    return ModuleFormat::None;
}

static ModuleKind emitModuleFormat(const SourceFile* file, const CompilerOptions& options)
{
    switch (impliedFormatForEmit(file, options)) {
    case ModuleFormat::CommonJS: return ModuleKind::CommonJS;
    case ModuleFormat::ESM: return ModuleKind::ESNext;
    case ModuleFormat::None: break;
    }
    return getEmitModuleKind(options);
}

/// The mode of a specifier; "usage" null: of an import that the compiler adds itself.
static ModuleFormat emitSyntaxForUsage(const SourceFile* file, const Node* usage, const CompilerOptions& options)
{
    const ModuleKind format = emitModuleFormat(file, options);
    if (usage && usage->parent) {
        const Node* call = walkUpParenthesizedExpressions(usage->parent);
        if ((call && call->parent && call->parent->is(Kind::ImportEqualsDeclaration)) || isRequireCall(usage->parent, false))
            return ModuleFormat::CommonJS;
        if (isImportCall(call)) {
            const ModuleKind module = getEmitModuleKind(options);
            const bool kept = (module >= ModuleKind::Node16 && module <= ModuleKind::NodeNext) || module == ModuleKind::Preserve ||
                              format >= ModuleKind::ES2015;
            return kept ? ModuleFormat::ESM : ModuleFormat::CommonJS;
        }
    }
    if (format == ModuleKind::CommonJS)
        return ModuleFormat::CommonJS;
    return (format >= ModuleKind::ES2015 && format <= ModuleKind::ESNext) || format == ModuleKind::Preserve ? ModuleFormat::ESM
                                                                                                           : ModuleFormat::None;
}

/// with { "resolution-mode": "import" }
static ModuleFormat resolutionModeOverride(const Node* attributes)
{
    if (!attributes)
        return ModuleFormat::None;
    for (const Node* a : attributes->list)
        if (a->name && str(a->name->text) == "resolution-mode" && isStringLiteralLike(a->initializer)) {
            const std::string_view mode = str(a->initializer->text);
            return mode == "import" ? ModuleFormat::ESM : mode == "require" ? ModuleFormat::CommonJS : ModuleFormat::None;
        }
    return ModuleFormat::None;
}

static ModuleFormat modeForUsage(const SourceFile* file, const Node* usage, const CompilerOptions& options)
{
    if (const Node* parent = usage ? usage->parent : nullptr) {
        const bool typeOnly = (parent->is(Kind::ImportDeclaration) && parent->body && parent->body->op == Kind::TypeKeyword) ||
                              (parent->is(Kind::ExportDeclaration) && parent->op == Kind::TypeKeyword);
        if (typeOnly || (parent->parent && parent->parent->is(Kind::ImportType))) {
            const ModuleFormat mode = resolutionModeOverride(typeOnly ? parent->initializer : parent->parent->initializer);
            if (mode != ModuleFormat::None)
                return mode;
        }
    }
    return importSyntaxAffectsModuleResolution(options) ? emitSyntaxForUsage(file, usage, options) : ModuleFormat::None;
}

// ---------------------------------------------------------------- loading ---

namespace {

using Reason = FileIncludeReason::Kind;

struct Task;

/// What one file asks for.
struct Edge
{
    FileIncludeReason reason;
    ModuleFormat mode = ModuleFormat::None;
    ResolvedModule resolved;           ///< of an import or a type directive
    bool wanted = false;               ///< "target" is to be loaded, unless it is JavaScript too deep in node_modules
    bool deep = false;                 ///< in another package: one level deeper
    bool deepJS = false;
    std::string target;
    Task* task = nullptr;
    SourceFile* file = nullptr;        ///< in the end
    const Message* failure = nullptr;
    std::vector<std::string> failureArgs;
};

struct Task
{
    std::string fileName, key;
    std::string packageId;             ///< of any import that names the file, also when a root names it first
    std::unique_ptr<SourceFile> file;
    Program::Loader::FileInfo info;
    bool isLib = false, missing = false, isMapped = false, prepared = false, done = false, visited = false;
    int depth = 0;
    std::vector<Edge> edges;
    std::vector<Task*> supplemental;
    std::vector<std::string> trace;
};

/// The numbers of the nodes of a bound file in the program. They are only keys: any file can be the first.
void numberNodes(Program& program, SourceFile& f)
{
    const auto number = [](auto& list, std::atomic<std::uint32_t>& count) {
        const std::uint32_t by = count.fetch_add(std::uint32_t(list.size()), std::memory_order_relaxed);
        for (std::size_t i = 1; i < list.size(); ++i)
            list[i]->id += by;
    };
    const auto numberAll = [&](SourceFile& file) {
        number(file.nodes, program.nodeCount);
        file.nodes.swap(SourceFile::spareNodes);
        file.nodes = {};
    };
    for (const auto& part : f.parts)
        numberAll(*part);
    numberAll(f);
    number(f.flows, program.flowCount);
    f.flows = {};
}

class ProgramLoader
{
public:
    ProgramLoader(const std::shared_ptr<FileSystem>& fs, const std::shared_ptr<Resolver>& resolver, const LoadOptions& load)
        : fs_(*fs), resolver_(*resolver), load_(load), options_(load.config->options), program_(std::make_unique<Program>())
    {
        Program& p = *program_;
        p.options = options_;
        p.currentDirectory = fs_.currentDirectory();
        p.useCaseSensitiveFileNames = fs_.caseSensitive();
        p.loader = std::make_shared<Program::Loader>();
        loader_ = p.loader.get();
        loader_->fs = fs;
        loader_->resolver = resolver;
        loader_->config = load.config;
        loader_->mappers = load.mappers;
        supported_ = getSupportedExtensions(options_, {});
        for (const auto& group : supported_)
            supportedList_.insert(supportedList_.end(), group.begin(), group.end());
    }

    std::unique_ptr<Program> run()
    {
        loadReferences();
        if (load_.mappers) {
            load_.mappers->closeProjects();
            load_.mappers->open(load_.config, loader_->mapperErrors);
            ownMapperExtensions_ = load_.mappers->extensions();
            for (const auto& p : loader_->projects)
                load_.mappers->open(p, loader_->mapperErrors, true);
            mapperExtensions_ = load_.mappers->extensions();
        }
        for (const auto& l : load_.loaders)
            if (!l.first.empty() && tryGetExtensionFromPath("x" + l.first).empty())
                mapperExtensions_.push_back(l.first);
        for (const std::string& f : load_.config->fileNames)
            rootKeys_.insert(fs_.key(f));
        for (const std::string& f : load_.roots)
            rootKeys_.insert(fs_.key(f));
        work();
        if (canceled())
            return nullptr;
        collect();
        finish();
        fs_.setAlsoExists(nullptr);
        return std::move(program_);
    }

private:
    bool canceled() const { return load_.cancel && load_.cancel->load(std::memory_order_relaxed); }

    // ---- referenced projects ----

    void loadReferences()
    {
        if (!load_.readConfig || load_.config->references.empty())
            return;
        std::unordered_set<std::string> seen = {fs_.key(load_.config->fileName)};
        std::vector<const ParsedConfig*> queue = {load_.config.get()};
        for (std::size_t i = 0; i < queue.size(); ++i)
            for (const ProjectReference& r : queue[i]->references) {
                const std::string file = resolveProjectReferencePath(r);
                if (!seen.insert(fs_.key(file)).second)
                    continue;
                std::shared_ptr<ParsedConfig> config = load_.readConfig(file);
                if (!config || config->unreadable)
                    continue;
                queue.push_back(config.get());
                loader_->projects.push_back(std::move(config));
            }
        for (const auto& p : loader_->projects) {
            for (const std::string& f : p->fileNames) {
                projectOfSource_.emplace(fs_.key(f), p.get());
                if (isDeclarationFileName(f) || fileExtensionIs(f, ".json"))
                    continue;
                std::string d = outputOf(*p, f);
                const std::string_view extension = tryGetExtensionFromPath(d);
                if (extension.empty()) {
                    // What a content mapper's file was built to has the options of its project too.
                    const std::size_t dot = std::min(d.rfind('.'), d.size());
                    projectOfSource_.emplace(fs_.key(d.substr(0, dot) + ".d" + d.substr(dot) + ".ts"), p.get());
                    projectOfSource_.emplace(fs_.key(d.substr(0, dot) + ".d.ts"), p.get());
                    continue;
                }
                d = d.substr(0, d.size() - extension.size()) +
                    (extension == ".mts" || extension == ".mjs" ? ".d.mts" : extension == ".cts" || extension == ".cjs" ? ".d.cts" : ".d.ts");
                for (std::string up = getDirectoryPath(d); outputDirectories_.insert(fs_.key(up)).second && up.size() > getRootLength(up);)
                    up = getDirectoryPath(up);
                loader_->sourceOfOutput.emplace(fs_.key(d), f);
            }
        }
        if (!loader_->sourceOfOutput.empty())
            fs_.setAlsoExists([this](const std::string& path, bool directory) {
                const std::string real = fs_.key(fs_.realPath(path));
                return directory ? outputDirectories_.count(real) != 0 : loader_->sourceOfOutput.count(real) != 0;
            });
    }

    const CompilerOptions& optionsOf(const std::string& key) const
    {
        if (!projectOfSource_.empty() && !rootKeys_.count(key)) {
            const auto it = projectOfSource_.find(key);
            if (it != projectOfSource_.end())
                return it->second->options;
        }
        return options_;
    }

    /// Where a project writes the declarations of a file, still with the extension of the source.
    std::string outputOf(const ParsedConfig& project, const std::string& file) const
    {
        const CompilerOptions& o = project.options;
        const std::string& output = o.declarationDir.empty() ? o.outDir : o.declarationDir;
        const std::string root = o.rootDir.empty() ? project.directory : o.rootDir;
        return output.empty() ? file : getNormalizedAbsolutePath(getRelativePathFromDirectory(root, file, fs_.caseSensitive()), output);
    }

    /// The source of a file that a referenced project would write.
    std::string redirect(const std::string& path, std::string* unbuiltOutput = nullptr)
    {
        if (loader_->projects.empty())
            return path;
        const auto it = loader_->sourceOfOutput.find(fs_.key(path));
        const std::string& source = it == loader_->sourceOfOutput.end() ? path : it->second;
        if (!load_.mappers || !load_.mappers->handles(source))
            return source;
        // A content mapper runs only for the files of its own project: what the last build wrote has to do, "App.d.vue.ts" or
        // "App.d.ts".
        const auto project = projectOfSource_.find(fs_.key(source));
        if (project == projectOfSource_.end() || rootKeys_.count(fs_.key(source)))
            return source;
        const std::string output = outputOf(*project->second, source);
        const std::size_t dot = output.rfind('.');
        for (const std::string& built : {output.substr(0, dot) + ".d" + output.substr(dot) + ".ts", output.substr(0, dot) + ".d.ts"})
            if (fs_.fileExists(built))
                return built;
        if (unbuiltOutput)
            *unbuiltOutput = output.substr(0, dot) + ".d" + output.substr(dot) + ".ts";
        return source;
    }

    // ---- what is to be loaded ----

    /// The library files that the options name. They do not wait for the files of the project.
    void addLibraries()
    {
        if (isTrue(options_.noLib))
            return;
        if (options_.hasLib) {
            for (std::size_t i = 0; i < options_.lib.size(); ++i)
                libraries_.push_back(libEdge(Reason::LibFile, std::uint32_t(i), getLibFileName(options_.lib[i]), options_.lib[i]));
        } else {
            libraries_.push_back(libEdge(Reason::LibFile, ~0u, getDefaultLibFileName(options_), ""));
        }
        for (Edge& e : libraries_)
            connect(e, 0);
    }

    /// Everything else to start from. The other threads read the library files.
    void addRoots()
    {
        if (load_.config->findFiles) {
            load_.config->findFiles();
            load_.config->findFiles = nullptr;
        }
        const std::vector<std::string>& names = load_.hasRoots ? load_.roots : load_.config->fileNames;
        for (std::size_t i = 0; i < names.size(); ++i) {
            if (load_.mappers && load_.mappers->isLeftOut(names[i]))
                continue;
            // The same for a file that "include" found for a content mapper that cannot be used.
            if (!load_.hasRoots && i >= load_.config->literalFileCount && !load_.config->extraExtensions.empty() && !fileExtensionIs(names[i], ".json") &&
                std::none_of(supportedList_.begin(), supportedList_.end(), [&](const std::string& x) { return fileExtensionIs(fs_.key(names[i]), x); }) &&
                !(load_.mappers && load_.mappers->handles(names[i])))
                continue;
            Edge e;
            e.reason.kind = Reason::RootFile;
            e.reason.index = std::uint32_t(i);
            if (load_.hasRoots) {
                const std::vector<std::string>& all = load_.config->fileNames;
                e.reason.index = std::uint32_t(std::find(all.begin(), all.end(), names[i]) - all.begin());
                e.reason.name = names[i];
            }
            findReferencedFile(e, names[i], names[i]);
            roots_.push_back(std::move(e));
        }
        if (!roots_.empty()) {
            const std::lock_guard<std::mutex> lock(mutex_);
            for (Edge& e : roots_)
                connect(e, 0);
            changed_.notify_all();
        }
        if (!roots_.empty()) {
            roots_.insert(roots_.end(), std::make_move_iterator(libraries_.begin()), std::make_move_iterator(libraries_.end()));
            const std::string directory = load_.config->fileName.empty() ? fs_.currentDirectory() : load_.config->directory;
            const std::string from = combinePaths(directory, "__inferred type names__.ts");
            for (const std::string& name : resolver_.getAutomaticTypeDirectiveNames(options_))
                roots_.push_back(typeEdge(Reason::AutomaticTypeDirectiveFile, 0, name, from, ModuleFormat::None, options_, rootTrace_));
        }
        const std::lock_guard<std::mutex> lock(mutex_);
        for (Edge& e : roots_)
            connect(e, 0);
    }

    Edge libEdge(Reason kind, std::uint32_t index, const std::string& libFile, const std::string& name)
    {
        Edge e;
        e.reason.kind = kind;
        e.reason.index = index;
        e.reason.name = name;
        if (libFile.empty())
            return e;
        e.target = "bundled:///libs/" + libFile;
        e.wanted = true;
        if (isTrue(options_.libReplacement)) {
            // "lib.dom.iterable.d.ts" may come from "@typescript/lib-dom/iterable".
            std::string package = "@typescript/lib-";
            int part = 0;
            for (std::size_t at = 4; at < libFile.size() && libFile.compare(at, 5, "d.ts") != 0;) {
                const std::size_t dot = std::min(libFile.find('.', at), libFile.size());
                package += (part == 0 ? "" : part == 1 ? "/" : "-") + libFile.substr(at, dot - at);
                ++part;
                at = dot + 1;
            }
            const std::string directory = load_.config->fileName.empty() ? fs_.currentDirectory() : load_.config->directory;
            const ResolvedModule r = resolver_.resolveModuleName(package, combinePaths(directory, "__lib_node_modules_lookup_" + libFile + "__.ts"),
                                                                 ModuleFormat::None, options_);
            if (!r.resolvedFileName.empty())
                e.target = r.resolvedFileName;
        }
        return e;
    }

    Edge typeEdge(Reason kind, std::uint32_t index, const std::string& name, const std::string& from, ModuleFormat mode,
                  const CompilerOptions& options, std::vector<std::string>& trace)
    {
        Edge e;
        e.reason.kind = kind;
        e.reason.index = index;
        e.reason.name = name;
        e.mode = mode;
        e.resolved = resolver_.resolveTypeReferenceDirective(name, from, mode, options, nullptr, load_.traceResolution ? &trace : nullptr);
        if (e.resolved.resolvedFileName.empty()) {
            e.failure = &Diagnostics::Cannot_find_type_definition_file_for_0;
            e.failureArgs = {name};
            return e;
        }
        e.reason.packageId = packageIdToString(e.resolved);
        e.target = redirect(e.resolved.resolvedFileName);
        e.wanted = true;
        e.deep = e.resolved.isExternalLibraryImport;
        return e;
    }

    /// A file named by its path: a root file or a <reference path>. "shown" is the name for messages.
    void findReferencedFile(Edge& e, const std::string& path, const std::string& shown)
    {
        const std::string_view name = getBaseFileName(path);
        const std::string canonical = fs_.key(path);
        const auto loaderKind = [&](const std::string& extension) { return load_.loaders.count(extension) != 0; };
        const std::size_t dot = name.rfind('.');
        const auto fail = [&](const Message& message, std::vector<std::string> args) {
            e.failure = &message;
            e.failureArgs = std::move(args);
        };
        const auto list = [&] {
            std::string s;
            for (const std::string& x : supportedList_)
                s += (s.empty() ? "'" : ", '") + x + "'";
            return s;
        };
        if (dot == std::string_view::npos) {
            if (loaderKind("") && fs_.fileExists(path)) {
                e.target = path;
                e.wanted = true;
                return;
            }
            for (const std::string& x : supported_[0])
                if (fs_.fileExists(path + x)) {
                    e.target = path + x;
                    e.wanted = true;
                    return;
                }
            fail(Diagnostics::Could_not_resolve_the_path_0_with_the_extensions_Colon_1, {shown, list()});
            return;
        }
        const auto has = [&](const std::string& x) { return fileExtensionIs(canonical, x); };
        const bool good = std::any_of(supportedList_.begin(), supportedList_.end(), has) || (getResolveJsonModule(options_) && has(".json")) ||
                          std::any_of(mapperExtensions_.begin(), mapperExtensions_.end(), has) || loaderKind(std::string(name.substr(dot))) ||
                          (loaderKind("") && tryGetExtensionFromPath(path).empty());
        if (!good) {
            if (has(".js") || has(".jsx") || has(".mjs") || has(".cjs"))
                fail(Diagnostics::File_0_is_a_JavaScript_file_Did_you_mean_to_enable_the_allowJs_option, {shown});
            else
                fail(Diagnostics::File_0_has_an_unsupported_extension_The_only_supported_extensions_are_1, {shown, list()});
            return;
        }
        e.target = redirect(path);
        if (!fs_.fileExists(e.target)) {
            e.target.clear();
            fail(Diagnostics::File_0_not_found, {shown});
            return;
        }
        e.wanted = true;
    }

    /// The task of an edge, made when it is new. Called with the lock held once the threads run.
    void connect(Edge& e, int depth)
    {
        if (!e.wanted || e.task)
            return;
        const int inside = depth + (e.deep ? 1 : 0);
        if (e.deepJS && inside > options_.maxNodeModuleJsDepth)
            return;
        std::string key = fs_.key(e.target);
        const auto known = byKey_.find(key);
        if (known != byKey_.end()) {
            e.task = known->second;
            lower(*e.task, inside);
            return;
        }
        Task& t = tasks_.emplace_back();
        t.fileName = e.target;
        t.key = key;
        t.depth = inside;
        t.isLib = e.reason.kind == Reason::LibFile || e.reason.kind == Reason::LibReferenceDirective;
        t.isMapped = !t.isLib && load_.mappers && load_.mappers->handles(t.fileName);
        byKey_.emplace(std::move(key), &t);
        e.task = &t;
        if (t.isMapped)
            mapped_.push_back(&t);
        else if (t.isLib)
            queue_.push_front(&t);  // the largest files of most programs: the others are done while a thread reads them
        else
            queue_.push_back(&t);
    }
    /// A file that is now nearer to the root may load JavaScript that was too deep before.
    void lower(Task& t, int depth)
    {
        if (depth >= t.depth)
            return;
        t.depth = depth;
        if (!t.done)
            return;
        for (Edge& e : t.edges) {
            if (e.task)
                lower(*e.task, depth + (e.deep ? 1 : 0));
            else
                connect(e, depth);
        }
    }

    // ---- the threads ----

    void work()
    {
        const unsigned threads = load_.traceResolution ? 1 : std::max(1u, load_.threads);
        std::size_t running = 1;  // the first one finds the files to start from
        bool over = false;
        addLibraries();
        parallelFor(threads, threads, [&](std::size_t place, unsigned) {
            if (place == 0)
                addRoots();
            std::unique_lock<std::mutex> lock(mutex_);
            if (place == 0) {
                --running;
                changed_.notify_all();
            }
            for (;;) {
                changed_.wait(lock, [&] { return over || !queue_.empty() || !parts_.empty() || running == 0; });
                if (!parts_.empty()) {
                    runPart(lock);
                    continue;
                }
                if (over || canceled()) {
                    over = true;
                    changed_.notify_all();
                    return;
                }
                if (queue_.empty()) {
                    if (mapped_.empty()) {
                        over = true;
                        changed_.notify_all();
                        return;
                    }
                    // Content mappers get the files one by one and in order, when nothing else is left to do.
                    ++running;
                    std::vector<Task*> batch;
                    batch.swap(mapped_);
                    lock.unlock();
                    std::sort(batch.begin(), batch.end(), [](const Task* a, const Task* b) { return a->key < b->key; });
                    for (Task* t : batch)
                        transform(*t);
                    lock.lock();
                    for (Task* t : batch) {
                        for (Task* s : t->supplemental)
                            queue_.push_back(s);
                        queue_.push_back(t);
                    }
                    --running;
                    changed_.notify_all();
                    continue;
                }
                Task* const t = queue_.front();
                queue_.pop_front();
                ++running;
                lock.unlock();
                process(*t);
                lock.lock();
                t->done = true;
                for (Edge& e : t->edges)
                    connect(e, t->depth);
                if (t->file && !t->missing && t->file->parseDiagnostics.empty() && t->file->jsSyntacticDiagnostics.empty()) {
                    // Its symbols, while other files are still read. (With an error in the syntax there is no check.)
                    if (!queue_.empty())
                        changed_.notify_all();
                    lock.unlock();
                    if (!t->file->isBound)
                        bindSourceFile(*t->file, *t->info.options);
                    numberNodes(*program_, *t->file);
                    lock.lock();
                }
                --running;
                if (!queue_.empty() || running == 0)
                    changed_.notify_all();
            }
        });
    }

    /// Runs the first of the parts, with the lock open.
    void runPart(std::unique_lock<std::mutex>& lock)
    {
        Part part = parts_.front();
        parts_.pop_front();
        lock.unlock();
        (*part.work)();
        lock.lock();
        if (--*part.left == 0)
            changed_.notify_all();
    }
    /// Runs the parts of a file on this thread and those that have nothing else to do.
    void runParts(std::vector<std::function<void()>>& work)
    {
        std::size_t left = work.size();
        std::unique_lock<std::mutex> lock(mutex_);
        for (auto w = work.rbegin(); w != work.rend(); ++w)
            parts_.push_front({&*w, &left});
        changed_.notify_all();
        while (left) {
            if (!parts_.empty())
                runPart(lock);
            else
                changed_.wait(lock, [&] { return !left || !parts_.empty(); });
        }
    }

    static ScriptKind kindOf(const std::string& name)
    {
        const std::string_view e = tryGetExtensionFromPath(name);
        if (e == ".js" || e == ".mjs" || e == ".cjs")
            return ScriptKind::JS;
        return e == ".jsx" ? ScriptKind::JSX : e == ".tsx" ? ScriptKind::TSX : e == ".json" ? ScriptKind::JSON : ScriptKind::TS;
    }

    void transform(Task& t)
    {
        std::string text;
        if (!fs_.readFile(t.fileName, text)) {
            t.missing = true;
            return;
        }
        ContentMappers::Result r = load_.mappers->transform(t.fileName, text);
        t.prepared = true;
        t.file = std::make_unique<SourceFile>();
        SourceFile& f = *t.file;
        for (Diagnostic& d : r.programErrors)
            loader_->includeErrors.push_back(std::move(d));
        if (!r.main) {
            t.info.failed = true;
            f.scriptKind = ScriptKind::TS;
            for (Diagnostic& d : r.fileErrors) {
                d.file = &f;
                loader_->mapperErrors.push_back(std::move(d));
            }
            return;
        }
        use(t, std::move(r.main));
        for (std::size_t i = 0; i < r.supplemental.size(); ++i) {
            Task& s = tasks_.emplace_back();
            s.fileName = t.fileName + "." + std::to_string(i) + r.supplemental[i]->extension;
            s.key = fs_.key(s.fileName);
            s.depth = t.depth;
            s.prepared = true;
            s.file = std::make_unique<SourceFile>();
            use(s, std::move(r.supplemental[i]));
            t.supplemental.push_back(&s);
        }
    }
    void use(Task& t, std::unique_ptr<MappedText> text)
    {
        SourceFile& f = *t.file;
        f.ownedText = std::move(text->text);
        f.scriptKind = kindOf("x" + text->extension);
        for (const MappedText::Error& e : text->errors) {
            Diagnostic d;
            d.file = &f;
            d.start = e.start;
            d.length = e.length;
            d.code = e.code;
            d.messageText = e.message;
            loader_->mapperErrors.push_back(std::move(d));
        }
        t.info.mapped = std::move(text);
    }

    void process(Task& t)
    {
        if (!t.prepared) {
            if (load_.preloaded && *load_.preloaded && t.fileName == (*load_.preloaded)->fileName) {
                t.file = std::move(*load_.preloaded);
            } else {
                t.file = std::make_unique<SourceFile>();
                SourceFile& f = *t.file;
                if (startsWith(t.fileName, "bundled:///libs/")) {
                    const std::string_view lib = std::string_view(t.fileName).substr(16);
                    if (load_.libFile)
                        f.text = f.ownedText = load_.libFile(lib);
                    else if (load_.bundledLibs)
                        f.text = typecheckLibraryView(lib);
                    t.missing = f.text.empty();
                } else {
                    t.missing = !fs_.readFile(t.fileName, f.ownedText);
                    if (startsWith(f.ownedText, "\xEF\xBB\xBF"))
                        f.ownedText.erase(0, 3);
                }
                f.scriptKind = kindOf(t.fileName);
                if (!load_.loaders.empty() && t.fileName.find("/node_modules/") == std::string::npos && !isDeclarationFileName(t.fileName)) {
                    const std::string_view name = getBaseFileName(t.fileName);
                    const std::size_t dot = name.rfind('.');
                    const auto it = load_.loaders.find(dot == std::string_view::npos || dot == 0 ? std::string() : std::string(name.substr(dot)));
                    if (it != load_.loaders.end())
                        f.scriptKind = it->second;
                    else if (tryGetExtensionFromPath(t.fileName).empty() && load_.loaders.count(""))
                        f.scriptKind = load_.loaders.at("");
                }
            }
        }
        if (t.missing || !t.file)
            return;
        SourceFile& f = *t.file;
        f.fileName = t.fileName;
        f.path = t.key;
        if (f.text.empty())
            f.text = f.ownedText;
        const CompilerOptions& options = optionsOf(t.key);
        t.info.options = &options;
        t.info.isLib = f.isDefaultLib = t.isLib;
        t.info.fromProjectReference = &options != &options_;
        f.isFromNodeModules = t.fileName.find("/node_modules/") != std::string::npos;
        if (!t.isLib) {
            // The text of a content mapper is read as its extension says: "App.vue" as "App.vue.mts".
            const std::string name = t.info.mapped   ? t.fileName + t.info.mapped->extension
                                     : t.info.failed ? t.fileName + ".ts"
                                                     : t.fileName;
            const ModuleResolutionKind kind = getEmitModuleResolutionKind(options);
            const std::string_view extension = tryGetExtensionFromPath(name);
            const bool applicable = ((kind >= ModuleResolutionKind::Node16 && kind <= ModuleResolutionKind::NodeNext) || f.isFromNodeModules) &&
                                    (extension == ".d.ts" || extension == ".ts" || extension == ".tsx" || extension == ".js" || extension == ".jsx");
            const PackageJson* scope = resolver_.getPackageJsonScopeIfApplicable(name, options);
            if (scope) {
                f.packageJsonScope = combinePaths(scope->directory, "package.json");
                f.packageJsonType = scope->contents["type"].string;
            } else if (f.isFromNodeModules || endsWith(extension, ".cts") || endsWith(extension, ".cjs")) {
                // Only to explain the file: the extension says all.
                if (const PackageJson* package = resolver_.getPackageScopeForPath(getDirectoryPath(name))) {
                    f.packageJsonScope = combinePaths(package->directory, "package.json");
                    if (f.isFromNodeModules)
                        f.packageJsonType = package->contents["type"].string;
                }
            }
            f.impliedNodeFormat = getImpliedNodeFormat(name, scope, applicable);
        }
        if (!f.node) {
            if (t.isLib && f.text.size() > kLargeLibrary && startsWith(t.fileName, "bundled:///libs/"))
                parseLibraryFile(f, options, [this](std::vector<std::function<void()>>& parts) { runParts(parts); });
            else
                parseSourceFile(f, options);
        }
        if (isJsonSourceFile(&f))
            checkJsonGrammar(f);
        f.isFromNodeModules = t.fileName.find("/node_modules/") != std::string::npos;

        const std::string directory = getDirectoryPath(t.fileName);
        if (!isTrue(options_.noResolve)) {
            for (std::size_t i = 0; i < f.referencedFiles.size(); ++i) {
                const FileReference& r = f.referencedFiles[i];
                Edge e;
                e.reason.kind = Reason::ReferenceFile;
                e.reason.index = std::uint32_t(i);
                e.reason.file = &f;
                e.reason.name = r.fileName;
                const std::string name = normalizeSlashes(r.fileName);
                if (isNetworkPath(name) && !isNetworkPath(fs_.currentDirectory())) {
                    e.failure = &Diagnostics::Network_path_0_is_not_supported;
                    e.failureArgs = {r.fileName};
                } else {
                    findReferencedFile(e, getNormalizedAbsolutePath(name, directory), r.fileName);
                    if (!e.failure && fs_.key(e.target) == t.key) {
                        e.failure = &Diagnostics::A_file_cannot_have_a_reference_to_itself;
                        e.wanted = false;
                    }
                }
                t.edges.push_back(std::move(e));
            }
            const ModuleFormat mode = importSyntaxAffectsModuleResolution(options) ? impliedFormatForEmit(&f, options) : ModuleFormat::None;
            for (std::size_t i = 0; i < f.typeReferenceDirectives.size(); ++i) {
                const FileReference& r = f.typeReferenceDirectives[i];
                Edge e = typeEdge(Reason::TypeReferenceDirective, std::uint32_t(i), r.fileName, t.fileName,
                                  r.resolutionMode != ModuleFormat::None ? r.resolutionMode : mode, options, t.trace);
                e.reason.file = &f;
                t.edges.push_back(std::move(e));
            }
        }
        if (!isTrue(options_.noLib))
            for (std::size_t i = 0; i < f.libReferenceDirectives.size(); ++i) {
                const std::string name = toFileNameLowerCase(f.libReferenceDirectives[i].fileName);
                Edge e = libEdge(Reason::LibReferenceDirective, std::uint32_t(i), getLibFileName(name), name);
                e.reason.file = &f;
                if (!e.wanted) {
                    std::string_view plain = name;
                    if (startsWith(plain, "lib."))
                        plain.remove_prefix(4);
                    if (endsWith(plain, ".d.ts"))
                        plain.remove_suffix(5);
                    const auto& all = libraryNames();
                    const int guess = getSpellingSuggestion(plain, all.size(), [&](std::size_t k) { return std::string_view(all[k].first); });
                    e.failure = guess >= 0 ? &Diagnostics::Cannot_find_lib_definition_for_0_Did_you_mean_1 : &Diagnostics::Cannot_find_lib_definition_for_0;
                    e.failureArgs = {name};
                    if (guess >= 0)
                        e.failureArgs.push_back(all[std::size_t(guess)].first);
                }
                t.edges.push_back(std::move(e));
            }
        resolveImports(t, options);
    }

    void resolveImports(Task& t, const CompilerOptions& options)
    {
        SourceFile& f = *t.file;
        const auto add = [&](const std::string& name, std::uint32_t index, const Node* usage, bool load) {
            Edge e;
            e.reason.kind = Reason::Import;
            e.reason.index = index;
            e.reason.file = &f;
            e.reason.name = name;
            e.mode = modeForUsage(&f, usage, options);
            // What the file itself declares with "declare module" is not looked for.
            if (std::any_of(f.ambientModuleNames.begin(), f.ambientModuleNames.end(), [&](Atom own) { return str(own) == name; })) {
                if (load_.traceResolution)
                    t.trace.push_back(formatMessage(Diagnostics::Module_0_was_resolved_as_locally_declared_ambient_module_in_file_1,
                                                    {name, f.fileName}));
                t.edges.push_back(std::move(e));
                return;
            }
            e.resolved = resolver_.resolveModuleName(name, t.fileName, e.mode, options, mapperExtensions_.empty() ? nullptr : &mapperExtensions_,
                                                     load_.traceResolution ? &t.trace : nullptr);
            ResolvedModule& r = e.resolved;
            // An extension that only a referenced project has stands for the files of that project.
            if (r.resolvedUsingExtraExtensions && load_.mappers && load_.mappers->isLeftOut(r.resolvedFileName) &&
                std::find(ownMapperExtensions_.begin(), ownMapperExtensions_.end(), r.extension) == ownMapperExtensions_.end())
                r = resolver_.resolveModuleName(name, t.fileName, e.mode, options, &ownMapperExtensions_);
            if (!r.resolvedFileName.empty()) {
                e.target = redirect(r.resolvedFileName, &r.unbuiltOutput);
                r.resolutionDiagnostic = getResolutionDiagnostic(options, r, &f);
                e.reason.packageId = packageIdToString(r);
                bool isJS = r.extension == ".js" || r.extension == ".jsx" || r.extension == ".mjs" || r.extension == ".cjs";
                const auto loader = load_.loaders.find(r.extension);
                if (loader != load_.loaders.end() && loader->second != ScriptKind::JS && loader->second != ScriptKind::JSX &&
                    e.target.find("/node_modules/") == std::string::npos) {
                    isJS = false;  // "--loader .js:ts"
                    r.resolutionDiagnostic = nullptr;
                }
                e.deep = r.isExternalLibraryImport;
                e.deepJS = e.deep && isJS && (r.originalPath.empty() || r.resolvedFileName.find("/node_modules/") != std::string::npos);
                e.wanted = load && r.unbuiltOutput.empty() && !r.resolutionDiagnostic && !isTrue(options.noResolve) &&
                           !(isJS && !getAllowJSCompilerOption(options));
                if (e.wanted && r.resolvedUsingExtraExtensions && load_.mappers && load_.mappers->isLeftOut(e.target)) {
                    e.wanted = false;
                    e.failure = &Diagnostics::File_0_has_a_registered_content_mapper_extension_but_does_not_match_any_content_mapper_s_include;
                    e.failureArgs = {e.target};
                }
            }
            t.edges.push_back(std::move(e));
        };
        const bool isJS = isSourceFileJS(&f) && !isJsonSourceFile(&f);
        if (!isJsonSourceFile(&f) && (isJS || (!f.isDeclarationFile && (getIsolatedModules(options) || isExternalModule(&f))))) {
            if (isTrue(options.importHelpers) && !f.isDeclarationFile)
                add("tslib", ~0u, nullptr, true);
            std::string base;
            if (getJSXImplicitImportBase(options, &f, base))
                add(getJSXRuntimeImport(base, options), ~0u, nullptr, true);
        }
        for (std::size_t i = 0; i < f.imports.size(); ++i)
            add(std::string(str(f.imports[i]->text)), std::uint32_t(i), f.imports[i], true);
        for (const Node* name : f.moduleAugmentations)
            if (name->is(Kind::StringLiteral))
                add(std::string(str(name->text)), ~0u, name, false);
    }

    // ---- the order of the files ----

    struct Pending
    {
        const Message* message;
        std::vector<std::string> args;
        FileIncludeReason reason;
        const SourceFile* file;
    };

    void collect()
    {
        struct Frame
        {
            Task* task;
            std::size_t next;
        };
        std::vector<Frame> stack;
        if (options_.deduplicatePackages != Tri::False)
            for (const Task& t : tasks_)
                for (const Edge& e : t.edges)
                    if (e.task && !e.reason.packageId.empty())
                        e.task->packageId = e.reason.packageId;
        const auto visit = [&](Edge& e) {
            if (e.failure)
                pending_.push_back({e.failure, e.failureArgs, e.reason, nullptr});
            Task* const t = e.task;
            if (!t)
                return;
            if (t->missing || !t->file) {
                pending_.push_back({&Diagnostics::File_0_not_found, {e.target}, e.reason, nullptr});
                return;
            }
            const auto copy = copies_.find(t->key);
            if (copy != copies_.end()) {
                e.file = copy->second;
                loader_->copyReasons[t->key].push_back(e.reason);
                return;
            }
            if (!t->visited && !t->packageId.empty()) {
                // The same version of a package in two places is one package: its classes would not fit each other else.
                const Task* const original = packageTasks_.emplace(t->packageId, t).first->second;
                if (original != t) {
                    e.file = original->file.get();
                    copies_.emplace(t->key, e.file);
                    order_.emplace_back(t->fileName, e.file);
                    loader_->byPath.emplace(t->key, e.file);
                    loader_->copyReasons[t->key].push_back(e.reason);
                    return;
                }
            }
            e.file = t->file.get();
            t->info.reasons.push_back(e.reason);
            if (t->visited) {
                if (options_.forceConsistentCasingInFileNames != Tri::False && t->file->fileName != e.target)
                    pending_.push_back({nullptr, {t->file->fileName, e.target}, e.reason, t->file.get()});
                return;
            }
            t->visited = true;
            traced_.push_back(t);
            t->file->fileName = e.target;
            stack.push_back({t, 0});
        };
        const auto drain = [&] {
            while (!stack.empty()) {
                Frame& frame = stack.back();
                Task& t = *frame.task;
                if (frame.next < t.edges.size()) {
                    visit(t.edges[frame.next++]);
                    continue;
                }
                const std::size_t more = frame.next++ - t.edges.size();
                if (more < t.supplemental.size()) {
                    Task* s = t.supplemental[more];
                    FileIncludeReason reason;
                    reason.kind = Reason::Supplemental;
                    reason.name = t.fileName;
                    s->visited = true;
                    traced_.push_back(s);
                    s->info.reasons.push_back(reason);
                    stack.push_back({s, 0});
                    continue;
                }
                stack.pop_back();
                if (t.isLib)
                    libs_.push_back(&t);
                else
                    order_.emplace_back(t.file->fileName, t.file.get());
                finished_.push_back(&t);
            }
        };
        for (Edge& e : roots_) {
            visit(e);
            drain();
        }
    }

    void finish()
    {
        Program& p = *program_;
        std::stable_sort(libs_.begin(), libs_.end(), [](const Task* a, const Task* b) {
            return getDefaultLibFilePriority(a->fileName) < getDefaultLibFilePriority(b->fileName);
        });
        std::unordered_map<const SourceFile*, Task*> owner;
        for (Task* t : finished_) {
            owner.emplace(t->file.get(), t);
            loader_->byPath.emplace(t->key, t->file.get());
        }
        for (const auto& s : loader_->sourceOfOutput) {
            const auto it = loader_->byPath.find(fs_.key(s.second));
            if (it != loader_->byPath.end())
                loader_->byPath.emplace(s.first, it->second);
        }
        std::unordered_set<std::string> packages;
        const auto print = [&](const std::vector<std::string>& lines) {
            for (const std::string& line : lines) {
                // What the resolver has read before counts by the order of this text.
                const std::size_t from = line.find('\'', startsWith(line, "Found 'package.json' at ") ? 23 : 0), to = line.rfind('\'');
                std::string path;
                if (from < to && endsWith(std::string_view(line).substr(0, to), "/package.json"))
                    path = line.substr(from + 1, to - from - 1);
                const bool known = !path.empty() && !packages.insert(path).second;
                if (known && startsWith(line, "Found 'package.json' at "))
                    load_.traceOutput(formatMessage(Diagnostics::File_0_exists_according_to_earlier_cached_lookups, {path}) + "\n");
                else if (known && line == formatMessage(Diagnostics::File_0_does_not_exist, {path}))
                    load_.traceOutput(formatMessage(Diagnostics::File_0_does_not_exist_according_to_earlier_cached_lookups, {path}) + "\n");
                else
                    load_.traceOutput(line + "\n");
            }
        };
        const auto take = [&](Task& t) {
            for (Edge& e : t.edges) {
                if (!e.file && e.reason.kind == Reason::Import && !e.target.empty()) {
                    // Not followed from here, but in the program for another reason.
                    const auto it = loader_->byPath.find(fs_.key(e.target));
                    if (it != loader_->byPath.end())
                        e.file = it->second;
                }
                e.resolved.file = e.file;
                const std::string key = Program::Loader::resolutionKey(e.reason.name, e.mode);
                if (e.reason.kind == Reason::Import)
                    t.info.modules.emplace(key, e.resolved);
                else if (e.reason.kind == Reason::TypeReferenceDirective)
                    t.info.types.emplace(key, e.resolved);
                if (e.reason.kind == Reason::Import && !e.resolved.packageName.empty()) {
                    bool& typed = loader_->packages[e.resolved.packageName];
                    typed = typed || e.resolved.extension == ".d.ts";
                }
            }
            t.file->index = std::uint32_t(p.files.size());
            loader_->info.emplace(t.file.get(), std::move(t.info));
            p.files.push_back(std::move(t.file));
        };
        for (Task* t : libs_) {
            loader_->listed.emplace_back(t->fileName, t->file.get());
            take(*t);
        }
        for (const auto& o : order_) {
            loader_->listed.push_back(o);
            const auto it = owner.find(o.second);
            if (it != owner.end() && it->second->file)
                take(*it->second);
        }
        if (load_.traceResolution) {
            // Each file asks for its package first, and the files of the project before all others.
            const auto look = [&](const std::string& file) {
                const std::string directory = getDirectoryPath(file);
                const PackageJson* const scope = resolver_.getPackageScopeForPath(directory);
                for (std::string up = directory;; up = getDirectoryPath(up)) {
                    packages.insert(combinePaths(up, "package.json"));
                    if (up.size() <= getRootLength(up) || (scope && scope->directory == up))
                        break;
                }
            };
            for (const Edge& e : roots_)
                if (e.file && e.reason.kind == Reason::RootFile)
                    look(e.file->fileName);
            for (const Task* t : traced_) {
                look(t->fileName);
                print(t->trace);
            }
            print(rootTrace_);
        }
        for (Diagnostic& d : resolver_.takeDiagnostics())
            loader_->includeErrors.push_back(std::move(d));
        for (const Pending& w : pending_) {
            Diagnostic d;
            if (w.message) {
                d = createDiagnosticExplainingFile(p, w.file, &w.reason, *w.message, w.args);
            } else {
                // The name in "reason" has other capital letters than the one before.
                const auto isReference = [](const FileIncludeReason& r) {
                    return r.kind == Reason::Import || r.kind == Reason::ReferenceFile || r.kind == Reason::TypeReferenceDirective ||
                           r.kind == Reason::LibReferenceDirective;
                };
                const auto& reasons = loader_->info.at(w.file).reasons;
                if (!isReference(w.reason) && std::any_of(reasons.begin(), reasons.end(), isReference))
                    d = createDiagnosticExplainingFile(p, w.file, &w.reason, Diagnostics::Already_included_file_name_0_differs_from_file_name_1_only_in_casing, w.args);
                else
                    d = createDiagnosticExplainingFile(p, w.file, &w.reason, Diagnostics::File_name_0_differs_from_already_included_file_name_1_only_in_casing,
                                                       {w.args[1], w.args[0]});
            }
            if (d.file)
                loader_->fileDiagnostics[d.file].push_back(std::move(d));
            else
                loader_->includeErrors.push_back(std::move(d));
        }
        verifyCompilerOptions(p);
        for (std::vector<Diagnostic>* more : {&loader_->includeErrors, &load_.config->programErrors})
            p.programDiagnostics.insert(p.programDiagnostics.end(), more->begin(), more->end());
    }

    FileSystem& fs_;
    Resolver& resolver_;
    const LoadOptions& load_;
    const CompilerOptions& options_;
    std::unique_ptr<Program> program_;
    Program::Loader* loader_;
    std::vector<std::vector<std::string>> supported_;
    std::vector<std::string> supportedList_, mapperExtensions_, ownMapperExtensions_;
    std::unordered_set<std::string> rootKeys_, outputDirectories_;
    std::unordered_map<std::string, const ParsedConfig*> projectOfSource_;
    std::deque<Task> tasks_;
    std::unordered_map<std::string, Task*> byKey_;
    std::deque<Task*> queue_;
    struct Part
    {
        std::function<void()>* work;
        std::size_t* left;  ///< of the file's parts
    };
    std::deque<Part> parts_;  ///< before the queue
    std::mutex mutex_;        ///< of the queues and the tasks, while the threads run
    std::condition_variable changed_;
    std::vector<Task*> mapped_;
    std::vector<Edge> roots_, libraries_;
    std::vector<std::string> rootTrace_;
    PoolVector<Task*> traced_;  ///< in the order of the first import of each
    std::vector<Pending> pending_;
    std::unordered_map<std::string, Task*> packageTasks_;
    std::unordered_map<std::string, SourceFile*> copies_;
    std::vector<std::pair<std::string, SourceFile*>> order_;
    std::vector<Task*> libs_, finished_;
};

}  // namespace

std::unique_ptr<Program> loadProgram(const std::shared_ptr<FileSystem>& fs, const std::shared_ptr<Resolver>& resolver, const LoadOptions& load)
{
    ProgramLoader loader(fs, resolver, load);
    return loader.run();
}

// ---------------------------------------------------------------- binding ---

void bindProgram(Program& program, unsigned threads)
{
    std::vector<SourceFile*> files;  // the others were bound when they were read
    for (const auto& f : program.files) {
        if (!f->isBound)
            files.push_back(f.get());
        else if (!f->nodes.empty())
            numberNodes(program, *f);
    }
    // The largest files first: they take the longest.
    std::stable_sort(files.begin(), files.end(), [](const SourceFile* a, const SourceFile* b) { return a->text.size() > b->text.size(); });
    parallelFor(files.size(), threads, [&](std::size_t i, unsigned) {
        SourceFile& f = *files[i];
        const Program::Loader::FileInfo* info = program.loader->find(&f);
        bindSourceFile(f, info && info->options ? *info->options : program.options);
        numberNodes(program, f);
    });
    // Symbols that differ in nothing else are in the order of their numbers: so these come in the order of the files.
    for (const auto& f : program.files) {
        for (std::size_t i = 1; i < f->symbols.size(); ++i)
            f->symbols[i]->id += program.symbolCount;
        program.symbolCount += std::uint32_t(f->symbols.size());
        f->symbols = {};
    }
}

// ------------------------------------------------------- what the checker asks ---

static const CompilerOptions& optionsOfFile(const Program& p, const SourceFile* file)
{
    const Program::Loader::FileInfo* info = p.loader ? p.loader->find(file) : nullptr;
    return info && info->options ? *info->options : p.options;
}

SourceFile* Program::getSourceFile(std::string_view fileName) const
{
    const auto it = loader->byPath.find(loader->fs->key(getNormalizedAbsolutePath(fileName, currentDirectory)));
    return it == loader->byPath.end() ? nullptr : it->second;
}

static const ResolvedModule* findResolution(const std::unordered_map<std::string, ResolvedModule>& all, std::string_view name, ModuleFormat mode)
{
    auto it = all.find(Program::Loader::resolutionKey(name, mode));
    if (it != all.end())
        return &it->second;
    // Asked for with another mode than the import has: an import that is in no source.
    for (ModuleFormat other : {ModuleFormat::None, ModuleFormat::ESM, ModuleFormat::CommonJS}) {
        it = all.find(Program::Loader::resolutionKey(name, other));
        if (it != all.end())
            return &it->second;
    }
    return nullptr;
}

const ResolvedModule* Program::getResolvedModule(const SourceFile* file, std::string_view specifier, ModuleFormat mode) const
{
    const Loader::FileInfo* info = loader->find(file);
    return info ? findResolution(info->modules, specifier, mode) : nullptr;
}

ModuleFormat Program::getModeForUsageLocation(const SourceFile* file, const Node* usage) const
{
    return modeForUsage(file, usage, optionsOfFile(*this, file));
}
ModuleFormat Program::getEmitSyntaxForUsageLocation(const SourceFile* file, const Node* usage) const
{
    return emitSyntaxForUsage(file, usage, optionsOfFile(*this, file));
}
ModuleKind Program::getEmitModuleFormatOfFile(const SourceFile* file) const
{
    return emitModuleFormat(file, optionsOfFile(*this, file));
}
ModuleFormat Program::getImpliedNodeFormatForEmit(const SourceFile* file) const
{
    return impliedFormatForEmit(file, optionsOfFile(*this, file));
}

bool Program::isSourceFileDefaultLibrary(const SourceFile* file) const
{
    const Loader::FileInfo* info = loader->find(file);
    return info && info->isLib;
}
bool Program::isSourceFileFromExternalLibrary(const SourceFile* file) const
{
    const Loader::FileInfo* info = loader->find(file);
    return info && std::any_of(info->reasons.begin(), info->reasons.end(), [&](const FileIncludeReason& r) {
        if ((r.kind != FileIncludeReason::Kind::Import && r.kind != FileIncludeReason::Kind::TypeReferenceDirective) || !r.file)
            return false;
        const Loader::FileInfo* from = loader->find(r.file);
        if (!from)
            return false;
        for (const auto* all : {&from->modules, &from->types})
            for (const auto& m : *all)
                if (m.second.file == file && m.second.isExternalLibraryImport)
                    return true;
        return false;
    });
}

bool Program::skipTypeChecking(const SourceFile* file) const
{
    if ((isTrue(options.skipLibCheck) && file->isDeclarationFile) || (isTrue(options.skipDefaultLibCheck) && isSourceFileDefaultLibrary(file)) ||
        isTrue(options.noCheck))
        return true;
    const Loader::FileInfo* info = loader->find(file);
    if (info && (info->fromProjectReference || info->failed))
        return true;
    if (file->checkJsDirective < 0)
        return true;
    if (file->scriptKind == ScriptKind::TS || file->scriptKind == ScriptKind::TSX || file->scriptKind == ScriptKind::External)
        return false;
    const bool isJS = file->scriptKind == ScriptKind::JS || file->scriptKind == ScriptKind::JSX;
    return !(isPlainJSFile(file, options.checkJs) || (isJS && isCheckJSEnabledForFile(file, options)) || file->scriptKind == ScriptKind::Deferred);
}

bool Program::fileExists(const std::string& path) const
{
    return loader->fs->fileExists(getNormalizedAbsolutePath(path, currentDirectory));
}

bool Program::packageBundlesTypes(const std::string& packageName) const
{
    const auto it = loader->packages.find(packageName);
    return it != loader->packages.end() && it->second;
}
bool Program::typesPackageExists(const std::string& packageName) const
{
    return loader->packages.count("@types/" + mangleScopedPackageName(packageName)) != 0;
}

// ---------------------------------------------------- why a file is included ---

static bool isReferencedFile(const FileIncludeReason& r)
{
    switch (r.kind) {
    case FileIncludeReason::Kind::Import:
    case FileIncludeReason::Kind::ReferenceFile:
    case FileIncludeReason::Kind::TypeReferenceDirective:
    case FileIncludeReason::Kind::LibReferenceDirective: return true;
    default: return false;
    }
}

/// The import or the reference in the source; false when the source has none ("react/jsx-runtime").
static bool referencedFileLocation(const FileIncludeReason& r, std::uint32_t& pos, std::uint32_t& end)
{
    const auto at = [&](const std::vector<FileReference>& list) {
        if (r.index >= list.size())
            return false;
        pos = list[r.index].pos;
        end = list[r.index].end;
        return true;
    };
    switch (r.kind) {
    case FileIncludeReason::Kind::Import:
        if (r.index >= r.file->imports.size())
            return false;
        pos = r.file->imports[r.index]->pos;
        end = r.file->imports[r.index]->end;
        return true;
    case FileIncludeReason::Kind::ReferenceFile: return at(r.file->referencedFiles);
    case FileIncludeReason::Kind::TypeReferenceDirective: return at(r.file->typeReferenceDirectives);
    case FileIncludeReason::Kind::LibReferenceDirective: return at(r.file->libReferenceDirectives);
    default: return false;
    }
}

DiagnosticMessageChain fileIncludeReasonToMessage(const Program& program, const FileIncludeReason& r, bool relativeNames)
{
    const Program::Loader& loader = *program.loader;
    const auto shown = [&](const std::string& name) {
        return relativeNames ? getRelativePathFromDirectory(program.currentDirectory, name, program.useCaseSensitiveFileNames) : name;
    };
    if (isReferencedFile(r)) {
        std::uint32_t pos = 0, end = 0;
        const bool inSource = referencedFileLocation(r, pos, end);
        const std::string text = inSource ? std::string(r.file->text.substr(pos, end - pos)) : "\"" + r.name + "\"";
        const std::string file = shown(r.file->fileName);
        const bool id = !r.packageId.empty();
        switch (r.kind) {
        case FileIncludeReason::Kind::Import:
            if (inSource)
                return createMessageChain(id ? Diagnostics::Imported_via_0_from_file_1_with_packageId_2 : Diagnostics::Imported_via_0_from_file_1,
                                          {text, file, r.packageId});
            if (r.name == "tslib")
                return createMessageChain(id ? Diagnostics::Imported_via_0_from_file_1_with_packageId_2_to_import_importHelpers_as_specified_in_compilerOptions
                                             : Diagnostics::Imported_via_0_from_file_1_to_import_importHelpers_as_specified_in_compilerOptions,
                                          {text, file, r.packageId});
            return createMessageChain(id ? Diagnostics::Imported_via_0_from_file_1_with_packageId_2_to_import_jsx_and_jsxs_factory_functions
                                         : Diagnostics::Imported_via_0_from_file_1_to_import_jsx_and_jsxs_factory_functions,
                                      {text, file, r.packageId});
        case FileIncludeReason::Kind::ReferenceFile: return createMessageChain(Diagnostics::Referenced_via_0_from_file_1, {text, file});
        case FileIncludeReason::Kind::TypeReferenceDirective:
            return createMessageChain(id ? Diagnostics::Type_library_referenced_via_0_from_file_1_with_packageId_2 : Diagnostics::Type_library_referenced_via_0_from_file_1,
                                      {text, file, r.packageId});
        default: return createMessageChain(Diagnostics::Library_referenced_via_0_from_file_1, {text, file});
        }
    }
    switch (r.kind) {
    case FileIncludeReason::Kind::RootFile: {
        const ParsedConfig& c = *loader.config;
        if (c.fileName.empty() || r.index >= c.fileNames.size())
            return createMessageChain(Diagnostics::Root_file_specified_for_compilation);
        if (r.index < c.literalFileCount)
            return createMessageChain(Diagnostics::Part_of_files_list_in_tsconfig_json);
        const int spec = matchedIncludeSpec(*loader.fs, c.specs, c.directory, c.fileNames[r.index]);
        if (spec < 0)
            return createMessageChain(Diagnostics::Root_file_specified_for_compilation);
        if (c.specs.defaultInclude)
            return createMessageChain(Diagnostics::Matched_by_default_include_pattern_Asterisk_Asterisk_Slash_Asterisk);
        return createMessageChain(Diagnostics::Matched_by_include_pattern_0_in_1, {c.specs.includeAsWritten[std::size_t(spec)], shown(c.fileName)});
    }
    case FileIncludeReason::Kind::AutomaticTypeDirectiveFile: {
        const auto& types = program.options.types;
        const bool implicit = std::find(types.begin(), types.end(), "*") != types.end();
        if (r.packageId.empty())
            return createMessageChain(implicit ? Diagnostics::Entry_point_for_implicit_type_library_0 : Diagnostics::Entry_point_of_type_library_0_specified_in_compilerOptions, {r.name});
        return createMessageChain(implicit ? Diagnostics::Entry_point_for_implicit_type_library_0_with_packageId_1
                                           : Diagnostics::Entry_point_of_type_library_0_specified_in_compilerOptions_with_packageId_1,
                                  {r.name, r.packageId});
    }
    case FileIncludeReason::Kind::LibFile:
        if (r.index != ~0u)
            return createMessageChain(Diagnostics::Library_0_specified_in_compilerOptions, {getLibFileName(r.name)});
        return createMessageChain(Diagnostics::Default_library_for_target_0, {scriptTargetName(getEmitScriptTarget(program.options))});
    default: return createMessageChain(Diagnostics::Supplemental_virtual_file_produced_by_the_content_mapper_for_file_0, {shown(r.name)});
    }
}

/// The place that a reason has, for the lines below an error: in the source, or in tsconfig.json.
static bool relatedInformationOfReason(const Program& program, const FileIncludeReason& r, Diagnostic& out)
{
    std::uint32_t pos = 0, end = 0;
    if (isReferencedFile(r)) {
        if (!referencedFileLocation(r, pos, end))
            return false;
        const Message& message = r.kind == FileIncludeReason::Kind::Import                   ? Diagnostics::File_is_included_via_import_here
                                 : r.kind == FileIncludeReason::Kind::ReferenceFile          ? Diagnostics::File_is_included_via_reference_here
                                 : r.kind == FileIncludeReason::Kind::TypeReferenceDirective ? Diagnostics::File_is_included_via_type_library_reference_here
                                                                                             : Diagnostics::File_is_included_via_library_reference_here;
        out = createFileDiagnostic(r.file, pos, end - pos, message);
        return true;
    }
    const ParsedConfig& c = *program.loader->config;
    SourceFile* const file = c.file.get();
    if (!file)
        return false;
    const auto at = [&](const Node* node, const Message& message) {
        if (node)
            out = createFileDiagnostic(file, node->pos, node->end - node->pos, message);
        return node != nullptr;
    };
    const auto inOption = [&](const char* option, std::string_view value) -> const Node* {
        const Node* property = findProperty(getCompilerOptionsObject(file), option);
        const Node* list = property ? property->initializer : static_cast<Node*>(nullptr);
        if (list && list->is(Kind::ArrayLiteralExpression))
            for (const Node* e : list->list)
                if (isStringLiteralLike(e) && toFileNameLowerCase(str(e->text)) == toFileNameLowerCase(value))
                    return e;
        return nullptr;
    };
    switch (r.kind) {
    case FileIncludeReason::Kind::RootFile:
        if (r.index >= c.fileNames.size())
            return false;
        if (r.index < c.literalFileCount) {
            for (const std::string& f : c.specs.files)
                if (program.loader->fs->key(getNormalizedAbsolutePath(f, c.directory)) == program.loader->fs->key(c.fileNames[r.index]))
                    return at(getConfigArrayElement(file, "files", f), Diagnostics::File_is_matched_by_files_list_specified_here);
            return false;
        } else {
            const int spec = matchedIncludeSpec(*program.loader->fs, c.specs, c.directory, c.fileNames[r.index]);
            return spec >= 0 && at(getConfigArrayElement(file, "include", c.specs.includeAsWritten[std::size_t(spec)]),
                                   Diagnostics::File_is_matched_by_include_pattern_specified_here);
        }
    case FileIncludeReason::Kind::AutomaticTypeDirectiveFile:
        return std::find(program.options.types.begin(), program.options.types.end(), "*") == program.options.types.end() &&
               at(inOption("types", r.name), Diagnostics::File_is_entry_point_of_type_library_specified_here);
    case FileIncludeReason::Kind::LibFile: {
        if (r.index != ~0u)
            return at(inOption("lib", r.name), Diagnostics::File_is_library_specified_here);
        const Node* target = findProperty(getCompilerOptionsObject(file), "target");
        return target && at(target->initializer, Diagnostics::File_is_default_library_for_target_specified_here);
    }
    default: return false;
    }
}

/// "File is CommonJS module because ...": only for modules.
static std::vector<DiagnosticMessageChain> explainImpliedFormat(const Program& program, const SourceFile* file, bool relativeNames)
{
    std::vector<DiagnosticMessageChain> out;
    if (!isExternalOrCommonJsModule(file))
        return out;
    const std::string scope = relativeNames && !file->packageJsonScope.empty()
                                  ? getRelativePathFromDirectory(program.currentDirectory, file->packageJsonScope, program.useCaseSensitiveFileNames)
                                  : file->packageJsonScope;
    switch (program.getImpliedNodeFormatForEmit(file)) {
    case ModuleFormat::ESM:
        if (!scope.empty() && file->packageJsonType == "module")
            out.push_back(createMessageChain(Diagnostics::File_is_ECMAScript_module_because_0_has_field_type_with_value_module, {scope}));
        break;
    case ModuleFormat::CommonJS:
        if (!scope.empty())
            out.push_back(createMessageChain(file->packageJsonType.empty() ? Diagnostics::File_is_CommonJS_module_because_0_does_not_have_field_type
                                                                           : Diagnostics::File_is_CommonJS_module_because_0_has_field_type_whose_value_is_not_module,
                                             {scope}));
        else
            out.push_back(createMessageChain(Diagnostics::File_is_CommonJS_module_because_package_json_was_not_found));
        break;
    case ModuleFormat::None: break;
    }
    return out;
}

Diagnostic createDiagnosticExplainingFile(const Program& program, const SourceFile* file, const FileIncludeReason* reason, const Message& message,
                                          const std::vector<std::string>& args)
{
    const auto same = [](const FileIncludeReason& a, const FileIncludeReason& b) {
        return a.kind == b.kind && a.index == b.index && a.file == b.file && a.name == b.name;
    };
    std::vector<const FileIncludeReason*> reasons;
    const auto add = [&](const FileIncludeReason& r) {
        for (const FileIncludeReason* known : reasons)
            if (same(*known, r))
                return;
        reasons.push_back(&r);
    };
    if (file)
        if (const Program::Loader::FileInfo* info = program.loader->find(file))
            for (const FileIncludeReason& r : info->reasons)
                add(r);
    if (reason)
        add(*reason);
    // The import or reference that the error is about, else the first one that brings the file in.
    const FileIncludeReason* location = reason && isReferencedFile(*reason) ? reason : nullptr;
    for (const FileIncludeReason* r : reasons)
        if (!location && isReferencedFile(*r))
            location = r;

    Diagnostic d;
    std::uint32_t pos = 0, end = 0;
    if (location && referencedFileLocation(*location, pos, end))
        d = createFileDiagnostic(location->file, pos, end - pos, message, args);
    else
        d = createCompilerDiagnostic(message, args);
    if (!reasons.empty() && !(location && reasons.size() == 1)) {
        DiagnosticMessageChain list = createMessageChain(Diagnostics::The_file_is_in_the_program_because_Colon);
        for (const FileIncludeReason* r : reasons)
            list.next.push_back(fileIncludeReasonToMessage(program, *r, false));
        d.next.push_back(std::move(list));
    }
    if (file)
        for (DiagnosticMessageChain& c : explainImpliedFormat(program, file, false))
            d.next.push_back(std::move(c));
    for (const FileIncludeReason* r : reasons) {
        Diagnostic related;
        if ((!location || !same(*r, *location)) && relatedInformationOfReason(program, *r, related))
            d.relatedInformation.push_back(std::move(related));
    }
    return d;
}

std::string explainFiles(const Program& program)
{
    std::string out;
    const auto relative = [&](const std::string& name) {
        return getRelativePathFromDirectory(program.currentDirectory, name, program.useCaseSensitiveFileNames);
    };
    for (const auto& l : program.loader->listed) {
        out += relative(l.first) + "\n";
        const bool isCopy = l.first != l.second->fileName;
        const auto copy = program.loader->copyReasons.find(program.loader->fs->key(l.first));
        const auto& reasons = isCopy && copy != program.loader->copyReasons.end() ? copy->second : program.loader->info.at(l.second).reasons;
        for (const FileIncludeReason& r : reasons)
            out += "   " + fileIncludeReasonToMessage(program, r, true).messageText + "\n";
        if (isCopy) {
            out += "   " + formatMessage(Diagnostics::File_redirects_to_file_0, {relative(l.second->fileName)}) + "\n";
            continue;
        }
        for (const DiagnosticMessageChain& c : explainImpliedFormat(program, l.second, true))
            out += "   " + c.messageText + "\n";
    }
    return out;
}

std::string listFiles(const Program& program)
{
    std::string out;
    for (const auto& l : program.loader->listed)
        out += l.first + "\n";
    return out;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script

// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// "bun check" and "--check" of other commands: reads the arguments, finds the projects, has each of them checked, and prints
// the errors and what there is to say about the check itself.
#include "script/typecheck.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#elif defined(__linux__)
#include <sched.h>
#endif
#include "script/internal/tsc/loader.hpp"
#include "script/internal/tsc/utilities.hpp"
#include "sys/fs.hpp"

namespace script {

using namespace internal::tsc;

namespace {

using Clock = std::chrono::steady_clock;

std::string counted(std::size_t n, const char* what)
{
    std::string digits = std::to_string(n);
    for (std::size_t at = digits.size(); at > 3;)
        digits.insert(at -= 3, ",");
    return digits + " " + what + (n == 1 ? "" : "s");
}

std::string duration(double ms)
{
    char text[32];
    if (ms < 1000)
        std::snprintf(text, sizeof text, "%.2fms", ms);
    else
        std::snprintf(text, sizeof text, "%.2fs", ms / 1000);
    return text;
}
double msSince(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

unsigned usableThreads() noexcept
{
#if defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    if (::sched_getaffinity(0, sizeof set, &set) == 0) {
        const int n = CPU_COUNT(&set);
        if (n > 0)
            return unsigned(n);
    }
#elif defined(_WIN32)
    DWORD_PTR proc = 0, sys = 0;
    if (::GetProcessAffinityMask(::GetCurrentProcess(), &proc, &sys) && proc) {
        unsigned n = 0;
        for (; proc; proc &= proc - 1)
            ++n;
        if (n > 0)
            return n;
    }
#endif
    return std::max(1u, std::thread::hardware_concurrency());
}

/// The compiler options of a directory without a tsconfig.json: those that "bun init" writes.
const char* const kDefaultOptions[][2] = {
    {"lib", "ESNext"}, {"target", "ESNext"}, {"module", "Preserve"}, {"moduleDetection", "force"}, {"jsx", "react-jsx"}, {"allowJs", "true"},
    {"moduleResolution", "bundler"}, {"allowImportingTsExtensions", "true"}, {"verbatimModuleSyntax", "true"}, {"noEmit", "true"},
    {"strict", "true"}, {"skipLibCheck", "true"},
};

const char kHelp[] =
    "Usage: @ check [flags] [...files or directories]\n"
    "\n"
    "  Type check a TypeScript project, with the rules of TypeScript 7.1.\n"
    "\n"
    "Flags:\n"
    "  -p, --project <path>     Path to a tsconfig.json or its directory\n"
    "  -b, --build              Check the projects in \"references\" too, like tsc -b\n"
    "      --pretty             Show source code around each error. Default in a terminal\n"
    "      --no-pretty          One line per error, like tsc --pretty false. Default when piped\n"
    "      --all                Show every error. Without it, identical errors are grouped above 50\n"
    "      --threads <n>        Number of threads. Default: one per CPU core\n"
    "      --runExternalCode    Run the programs that \"contentMappers\" in tsconfig.json lists\n"
    "  -i, --incremental        Save the results, and next time check only what a change affects\n"
    "  -f, --force              Check every file, whatever an incremental check has saved\n"
    "      --no-follow-imports  Report only the errors of the files you name\n"
    "      --timing             Print how long loading and checking took, and the slowest files\n"
    "      --cwd <path>         Set the working directory\n"
    "      --no-script          Run the type checker even if the project has a \"check\" script\n"
    "      --strict, --target   Any compiler option, as for tsc. Overrides tsconfig.json\n"
    "  -h, --help               Print this menu\n"
    "\n"
    "Examples:\n"
    "  @ check                       Check the project of the current directory\n"
    "  @ check -p packages/server    Check another project\n"
    "  @ check src/index.ts          Check a file and what it imports\n"
    "  @ check --target es2022       Try a compiler option\n";

/// The local scripts of a page: "src" of its <script> elements.
std::vector<std::string> scriptsOfPage(const std::string& page, const std::string& html)
{
    std::vector<std::string> out;
    const std::string lower = toFileNameLowerCase(html);
    for (std::size_t at = 0; at < lower.size();) {
        const std::size_t tag = lower.find('<', at);
        if (tag == std::string::npos)
            break;
        if (lower.compare(tag, 4, "<!--") == 0) {
            const std::size_t end = lower.find("-->", tag + 4);
            at = end == std::string::npos ? lower.size() : end + 3;
            continue;
        }
        at = tag + 1;
        if (lower.compare(tag, 7, "<script") != 0 || tag + 7 >= lower.size() || (!std::isspace(static_cast<unsigned char>(lower[tag + 7])) && lower[tag + 7] != '/'))
            continue;
        std::size_t i = tag + 7;
        const auto skipBlanks = [&] {
            while (i < html.size() && (std::isspace(static_cast<unsigned char>(html[i])) || html[i] == '/'))
                ++i;
        };
        std::string source;
        for (skipBlanks(); i < html.size() && html[i] != '>'; skipBlanks()) {
            const std::size_t from = i;
            while (i < html.size() && html[i] != '=' && html[i] != '>' && html[i] != '/' && !std::isspace(static_cast<unsigned char>(html[i])))
                ++i;
            const std::string name = lower.substr(from, i - from);
            skipBlanks();
            std::string value;
            if (i < html.size() && html[i] == '=') {
                ++i;
                while (i < html.size() && std::isspace(static_cast<unsigned char>(html[i])))
                    ++i;
                if (i < html.size() && (html[i] == '"' || html[i] == '\'')) {
                    const std::size_t end = std::min(html.find(html[i], i + 1), html.size());
                    value = html.substr(i + 1, end - i - 1);
                    i = end < html.size() ? end + 1 : end;
                } else {
                    const std::size_t start = i;
                    while (i < html.size() && html[i] != '>' && !std::isspace(static_cast<unsigned char>(html[i])))
                        ++i;
                    value = html.substr(start, i - start);
                }
            } else if (i == from) {
                ++i;  // (a character that belongs nowhere)
            }
            if (name == "src")
                source = value;
        }
        // The element's text is no HTML.
        const std::size_t end = lower.find("</script", i);
        at = end == std::string::npos ? lower.size() : end + 1;
        source = source.substr(0, source.find_first_of("?#"));
        if (source.empty() || source.compare(0, 2, "//") == 0 || source.find(':') != std::string::npos)
            continue;
        out.push_back(getNormalizedAbsolutePath(source[0] == '/' ? "." + source : source, getDirectoryPath(page)));
    }
    return out;
}

ScriptKind kindOfLoader(const std::string& loader)
{
    return loader == "ts" ? ScriptKind::TS : loader == "tsx" ? ScriptKind::TSX : loader == "jsx" ? ScriptKind::JSX : loader == "js" ? ScriptKind::JS
           : loader == "json" ? ScriptKind::JSON
                              : ScriptKind::Unknown;
}

/// One check of one project, or of some files with the options of one.
struct Run
{
    std::shared_ptr<ParsedConfig> config;
    std::vector<std::string> roots;  ///< empty: the files of "config"
    std::unordered_set<std::string> only;
};

class Command
{
public:
    explicit Command(const TypeCheckHost& host) : host_(host)
    {
        directory_ = host.currentDirectory;
        if (directory_.empty())
            sys::fs::realPath(".", directory_);
        directory_ = normalizePath(normalizeSlashes(directory_));
        threads_ = host.threads ? host.threads : usableThreads();
    }

    int command(const std::vector<std::string>& args)
    {
        if (!readArguments(args))
            return 1;
        if (help_) {
            std::string text = kHelp;
            for (std::size_t at = 0; (at = text.find('@', at)) != std::string::npos;)
                text.replace(at, 1, host_.commandName);
            print(text);
            return 0;
        }
        start();
        return checkArguments() ? finish(true) : 1;
    }

    TypeCheckResult check(const TypeCheckRequest& request)
    {
        TypeCheckResult result;
        mayRunMappers_ = request.runExternalCode;
        cancel_ = request.cancel;
        conditions_ = request.conditions;
        quiet_ = !request.print;
        results_ = &result;
        partOfOther_ = true;
        start();
        for (const TypeCheckSource& s : request.sources)
            fs_->addFile(absolute(s.fileName), s.text);
        bool good = true;
        if (request.wholeProject) {
            project_ = request.tsconfig;
            good = checkArguments();
        } else {
            loaders_[""] = ScriptKind::TSX;
            for (const auto& l : request.loaders)
                if (const ScriptKind kind = kindOfLoader(l.second); kind != ScriptKind::Unknown)
                    loaders_[l.first] = kind;
            checkEntries(request);
        }
        result.canceled = canceled_;
        if (good && !canceled_)
            finish(false);
        result.ok = good && !canceled_ && errors_ == 0;
        result.checkedFiles = checked_;
        for (const std::string& f : fs_->readFiles())
            result.files.push_back(f);
        return result;
    }

private:
    // ---- text ----

    void print(const std::string& text) const
    {
        if (quiet_ || text.empty())
            return;
        if (host_.out)
            host_.out(text);
        else
            std::fwrite(text.data(), 1, text.size(), stdout);
    }
    void tell(const std::string& text) const
    {
        if (quiet_ || text.empty())
            return;
        if (host_.err) {
            host_.err(text);
        } else {
            std::fflush(stdout);
            std::fwrite(text.data(), 1, text.size(), stderr);
        }
    }
    void note(const std::string& text) const { tell("note: " + text + "\n"); }
    /// Something is wrong with the command itself. False.
    bool fail(const std::string& text)
    {
        tell("error: " + text + "\n");
        if (results_) {
            TypeCheckError e;
            e.message = text;
            results_->errors.push_back(std::move(e));
        }
        return false;
    }
    std::string environment(const char* name) const
    {
        if (host_.environment)
            return host_.environment(name);
        const char* const value = std::getenv(name);
        return value ? value : "";
    }
    std::string shown(const std::string& path) const { return getRelativePathFromDirectory(directory_, path, fs_->caseSensitive()); }
    std::string absolute(const std::string& path) const { return getNormalizedAbsolutePath(normalizeSlashes(path), directory_); }

    ReportOptions reportOptions() const
    {
        ReportOptions o;
        const bool agent = environment("AGENT") == "1" || environment("CLAUDECODE") == "1" || environment("REPL_ID") == "1";
        const ReportFormat pretty = host_.tscPretty ? ReportFormat::Tsc : ReportFormat::Pretty;
        o.format = pretty_ != Tri::Unset ? (isTrue(pretty_) ? pretty : ReportFormat::Plain)
                   : agent               ? ReportFormat::Agent
                   : host_.terminal      ? pretty
                                         : ReportFormat::Plain;
        o.colors = host_.colors && o.format != ReportFormat::Agent && o.format != ReportFormat::Plain;
        o.all = all_;
        o.currentDirectory = directory_;
        o.caseSensitive = !fs_ || fs_->caseSensitive();
        return o;
    }
    void report(const Program* program, const std::vector<Diagnostic>& diagnostics)
    {
        if (diagnostics.empty())
            return;
        const ReportOptions options = reportOptions();
        print(formatDiagnostics(program, diagnostics, options));
        if (environment("GITHUB_ACTIONS") == "true")
            print(formatAnnotations(program, diagnostics, options));
        if (options.format == ReportFormat::Tsc)
            print(formatTscSummary(program, diagnostics, options));
        for (const Diagnostic& d : diagnostics) {
            ++errors_;
            const DiagnosticPlace p = placeOfDiagnostic(program, d);
            if (p.inFile)
                ++filesWithErrors_.emplace(p.fileName, ErrorsOfFile{p.line + 1, 0}).first->second.count;
            if (results_)
                results_->errors.push_back(toError(program, d));
        }
    }
    static TypeCheckError toError(const Program* program, const Diagnostic& d)
    {
        TypeCheckError e;
        const DiagnosticPlace p = placeOfDiagnostic(program, d);
        if (p.inFile) {
            e.file = p.fileName;
            e.line = p.line + 1;
            e.column = p.column + 1;
            e.endLine = p.endLine + 1;
            e.endColumn = p.endColumn + 1;
            if (p.lineStarts && p.line < p.lineStarts->size()) {
                const std::size_t from = (*p.lineStarts)[p.line];
                e.lineText = std::string(p.text.substr(from, p.text.find_first_of("\r\n", from) - from));
            }
        }
        e.code = codeOfDiagnostic(program, d);
        e.message = flattenDiagnosticMessageText(d);
        for (const Diagnostic& r : d.relatedInformation)
            e.related.push_back(toError(program, r));
        return e;
    }

    // ---- arguments ----

    /// The words of "@file": between blanks, or in quotes. "depth": in how many such files a word stands.
    void readResponseFile(const std::string& name, std::vector<std::pair<std::string, int>>& out, std::vector<Diagnostic>& errors, int depth)
    {
        const std::string path = absolute(name);
        std::string text;
        if (depth > 16 || sys::fs::readFile(path.c_str(), text) != 0) {
            errors.push_back(createCompilerDiagnostic(Diagnostics::Cannot_read_file_0, {path}));
            return;
        }
        for (std::size_t i = 0;;) {
            while (i < text.size() && static_cast<unsigned char>(text[i]) <= ' ')
                ++i;
            if (i >= text.size())
                return;
            std::string word;
            if (text[i] == '"') {
                const std::size_t end = text.find('"', i + 1);
                if (end == std::string::npos) {
                    errors.push_back(createCompilerDiagnostic(Diagnostics::Unterminated_quoted_string_in_response_file_0, {path}));
                    return;
                }
                word = text.substr(i + 1, end - i - 1);
                i = end + 1;
            } else {
                const std::size_t from = i;
                while (i < text.size() && static_cast<unsigned char>(text[i]) > ' ')
                    ++i;
                word = text.substr(from, i - from);
            }
            out.emplace_back(std::move(word), depth + 1);
        }
    }

    bool readArguments(const std::vector<std::string>& given)
    {
        // "--cwd" counts for every path, wherever it stands.
        for (std::size_t i = 0; i < given.size(); ++i) {
            std::string to;
            if (given[i] == "--cwd" && i + 1 < given.size())
                to = given[i + 1];
            else if (startsWith(given[i], "--cwd="))
                to = given[i].substr(6);
            else
                continue;
            directory_ = removeTrailingSlash(absolute(to));
            sys::fs::Stat stat;
            if (sys::fs::stat(directory_.c_str(), stat) != 0)
                return fail("The directory '" + directory_ + "' of --cwd does not exist.");
        }
        std::vector<Diagnostic> errors;
        std::vector<std::string> words = given;
        std::vector<int> depths(words.size(), 0);
        for (std::size_t i = 0; i < words.size(); ++i) {
            const std::string word = words[i];
            if (word.empty())
                continue;
            // (The value of an option may begin with "@" too: "--types @scope/name".)
            if (word.size() > 1 && word[0] == '@') {
                std::vector<std::pair<std::string, int>> read;
                readResponseFile(word.substr(1), read, errors, depths[i]);
                for (std::size_t k = 0; k < read.size(); ++k) {
                    words.insert(words.begin() + std::ptrdiff_t(i + 1 + k), std::move(read[k].first));
                    depths.insert(depths.begin() + std::ptrdiff_t(i + 1 + k), read[k].second);
                }
                continue;
            }
            if (word[0] != '-' || word == "-") {
                paths_.push_back(word);
                continue;
            }
            if (word == "--") {
                paths_.insert(paths_.end(), words.begin() + std::ptrdiff_t(i) + 1, words.end());
                break;
            }
            const std::size_t dashes = word[1] == '-' ? 2 : 1;
            const std::size_t equals = word.find('=');
            const std::string name = word.substr(dashes, equals == std::string::npos ? std::string::npos : equals - dashes);
            const std::string flag = toFileNameLowerCase(name);
            const bool inlineValue = equals != std::string::npos;
            const auto value = [&](std::string& to) {
                if (inlineValue)
                    to = word.substr(equals + 1);
                else if (i + 1 < words.size())
                    to = words[++i];
                else
                    return fail("'" + word + "' needs a value.");
                return true;
            };
            /// "--all", "--all=false", "--all false".
            const auto onOff = [&] {
                const std::string v = inlineValue ? word.substr(equals + 1) : i + 1 < words.size() ? words[i + 1] : "";
                if (!inlineValue && (v == "true" || v == "false"))
                    ++i;
                return v != "false";
            };
            if (flag == "p" || flag == "project") {
                if (!value(project_))
                    return false;
            } else if (flag == "threads") {
                std::string n;
                if (!value(n))
                    return false;
                if (n.empty() || n.size() > 4 || n.find_first_not_of("0123456789") != std::string::npos || std::stoi(n) == 0)
                    return fail("'--threads' needs a number above 0, not '" + n + "'.");
                threads_ = unsigned(std::stoi(n));
            } else if (flag == "cwd") {
                std::string ignored;
                if (!value(ignored))
                    return false;
            } else if (flag == "b" || flag == "build") {
                build_ = onOff();
            } else if (flag == "pretty") {
                pretty_ = tri(onOff());
            } else if (flag == "no-pretty") {
                pretty_ = Tri::False;
            } else if (flag == "q" || flag == "quiet") {
                quiet_ = onOff();
            } else if (flag == "all") {
                all_ = onOff();
            } else if (flag == "f" || flag == "force") {
                force_ = onOff();
            } else if (flag == "no-follow-imports") {
                noFollow_ = true;
            } else if (flag == "timing") {
                timing_ = true;
            } else if (flag == "no-script") {
                // (The caller has looked at it.)
            } else if (flag == "h" || flag == "help" || flag == "?") {
                help_ = true;
            } else if (flag == "w" || flag == "watch") {
                return fail("There is no '" + host_.commandName + " check --watch'. To check again on every change: " + host_.commandName +
                            " --watch --check <file>");
            } else if (flag == "runexternalcode") {
                if (depths[i])
                    return fail("'--runExternalCode' counts only on the command line, not in a response file.");
                mayRunMappers_ = onOff();
            } else {
                const std::vector<std::string> inlined = {inlineValue ? word.substr(equals + 1) : std::string()};
                const CommandLineOptionResult r = inlineValue ? parseCommandLineOption(name, word.substr(0, equals), inlined, 0, directory_, values_, errors)
                                                              : parseCommandLineOption(name, word, words, i + 1, directory_, values_, errors);
                if (!inlineValue)
                    i += r.taken;
            }
        }
        if (help_ || errors.empty())
            return true;
        report(nullptr, errors);
        return false;
    }

    // ---- configurations ----

    void start()
    {
        begin_ = Clock::now();
        fs_ = std::make_shared<FileSystem>(directory_);
        resolver_ = std::make_shared<Resolver>(*fs_);
        mappers_ = std::make_shared<ContentMappers>(*resolver_, mayRunMappers_, host_.runtimeProgram);
        configHost_.fs = fs_.get();
        configHost_.mapperExtensions = [this](const ContentMapperConfig& c, const std::string& directory) {
            return ContentMappers::manifestExtensions(*resolver_, c.package, directory);
        };
    }

    void adjust(ParsedConfig& c, bool build) const
    {
        if (!build)
            c.options.noEmit = Tri::True;  // (values_ does not have it: it is no option that somebody gave)
        c.options.customConditions.insert(c.options.customConditions.end(), conditions_.begin(), conditions_.end());
    }
    /// A project whose errors are reported: it gets the options of the command line. "javaScript": for an entry point in JavaScript.
    std::shared_ptr<ParsedConfig> own(const std::string& file, bool javaScript = false, bool filesLater = false)
    {
        std::shared_ptr<ParsedConfig>& c = own_[fs_->key(file) + (javaScript ? "\n" : "")];
        if (!c) {
            c = parseConfigFile(configHost_, file, values_, filesLater);
            adjust(*c, build_);
            if (javaScript)
                allowJavaScript(*c);
        }
        return c;
    }
    std::shared_ptr<ParsedConfig> referenced(const std::string& file)
    {
        if (build_)
            return own(file);
        std::shared_ptr<ParsedConfig>& c = referenced_[fs_->key(file)];
        if (!c)
            c = parseConfigFile(configHost_, file, {});
        return c;
    }
    /// What an entry point in JavaScript imports is read, and its own errors only count with "checkJs".
    static void allowJavaScript(ParsedConfig& c)
    {
        c.options.allowJs = Tri::True;
        if (c.options.checkJs == Tri::Unset)
            c.options.checkJs = Tri::False;
    }
    /// The options of a file that has no tsconfig.json.
    std::shared_ptr<ParsedConfig> defaults(bool javaScript = false)
    {
        std::shared_ptr<ParsedConfig>& c = own_[javaScript ? "\n" : ""];
        if (c)
            return c;
        c = std::make_shared<ParsedConfig>();
        c->directory = directory_;
        std::vector<Diagnostic> none;
        for (const auto& o : kDefaultOptions)
            parseCommandLineOption(o[0], o[0], {o[1]}, 0, directory_, c->values, none);
        if (!resolver_->findPackageDirectory("@types/bun", directory_).empty())
            parseCommandLineOption("types", "types", {"bun"}, 0, directory_, c->values, none);
        for (const OptionValue& v : values_)
            setOptionValue(c->values, v);
        c->options = toCompilerOptions(c->values);
        adjust(*c, false);
        if (javaScript)
            allowJavaScript(*c);
        c->specs.include = c->specs.includeAsWritten = {"**/*"};
        c->specs.defaultInclude = true;
        return c;
    }

    /// The nearest tsconfig.json at or above a directory, or "".
    std::string nearestConfig(const std::string& directory)
    {
        for (std::string at = directory;;) {
            const std::string file = combinePaths(at, "tsconfig.json");
            if (fs_->fileExists(file))
                return file;
            const std::string up = getDirectoryPath(at);
            if (up == at || up.empty())
                return {};
            at = up;
        }
    }
    bool includes(const std::shared_ptr<ParsedConfig>& c, const std::string& file)
    {
        auto& keys = files_[c.get()];
        if (keys.empty())
            for (const std::string& f : c->fileNames)
                keys.insert(fs_->key(f));
        return keys.count(fs_->key(file)) != 0;
    }
    /// A project and all that it references.
    std::vector<std::shared_ptr<ParsedConfig>> withReferences(const std::string& file)
    {
        std::vector<std::shared_ptr<ParsedConfig>> all = {own(file)};
        std::unordered_set<std::string> seen = {fs_->key(file)};
        for (std::size_t i = 0; i < all.size(); ++i) {
            const std::vector<ProjectReference> references = all[i]->references;
            for (const ProjectReference& r : references) {
                const std::string to = resolveProjectReferencePath(r);
                if (seen.insert(fs_->key(to)).second && fs_->fileExists(to))
                    all.push_back(own(to));
            }
        }
        return all;
    }
    /// The project an editor uses for a file.
    std::shared_ptr<ParsedConfig> configOf(const std::string& file)
    {
        const bool javaScript = partOfOther_ && isJavaScript(file);
        const std::string nearest = nearestConfig(getDirectoryPath(file));
        if (nearest.empty())
            return defaults(javaScript);
        std::shared_ptr<ParsedConfig> found = own(nearest);
        for (const auto& c : withReferences(nearest))
            if (includes(c, file)) {
                found = c;
                break;
            }
        return javaScript ? own(found->fileName, true) : found;
    }
    bool isJavaScript(const std::string& file) const
    {
        const std::string_view e = tryGetExtensionFromPath(file);
        const auto loader = loaders_.find(std::string(e));
        if (loader != loaders_.end())
            return loader->second == ScriptKind::JS || loader->second == ScriptKind::JSX;
        return e == ".js" || e == ".jsx" || e == ".mjs" || e == ".cjs";
    }

    // ---- what to check ----

    bool checkArguments()
    {
        std::string config;
        if (!project_.empty()) {
            const std::string path = removeTrailingSlash(absolute(project_));
            config = fs_->directoryExists(path) ? combinePaths(path, "tsconfig.json") : path;
            if (!fs_->fileExists(config)) {
                report(nullptr, {config == path ? createCompilerDiagnostic(Diagnostics::The_specified_path_does_not_exist_Colon_0, {path})
                                                : createCompilerDiagnostic(Diagnostics::Cannot_find_a_tsconfig_json_file_at_the_specified_directory_Colon_0, {path})});
                return false;
            }
        }
        if (build_) {
            std::vector<std::string> projects;
            for (const std::string& p : paths_) {
                const std::string path = removeTrailingSlash(absolute(p));
                projects.push_back(fs_->directoryExists(path) ? combinePaths(path, "tsconfig.json") : path);
            }
            if (projects.empty())
                projects.push_back(config.empty() ? nearestConfig(directory_) : config);
            return !projects[0].empty() ? checkBuild(projects) : noConfig();
        }
        if (paths_.empty()) {
            if (config.empty())
                config = nearestConfig(directory_);
            if (config.empty())
                return noConfig();
            const std::shared_ptr<ParsedConfig> c = own(config, false, true);
            if (c->fileNames.empty() && !c->references.empty()) {
                note(shown(config) + " has no files of its own. Checked the projects it references, like tsc -b.");
                build_ = true;
                own_.clear();
                return checkBuild({config});
            }
            check({c, {}, {}});
            return true;
        }
        named_ = true;
        std::vector<Run> runs;
        if (!config.empty())
            project_ = config;
        for (const std::string& p : paths_) {
            const std::string path = removeTrailingSlash(absolute(p));
            if (fs_->directoryExists(path))
                addDirectory(runs, path);
            else
                addFile(runs, config.empty() ? configOf(path) : own(config), path);
        }
        for (Run& r : runs) {
            if (noFollow_) {
                for (const std::string& f : r.roots)
                    r.only.insert(fs_->key(f));
                if (r.config->fileName.empty() && r.config->fileNames.empty())
                    r.config->fileNames = getFileNamesFromConfigSpecs(*fs_, r.config->specs, directory_, r.config->options, {});
                onlyNames_ = std::move(r.roots);
                r.roots.clear();
            } else {
                addDeclarations(r);
            }
            check(r);
            if (missingNamed_)
                return false;
        }
        return true;
    }

    /// The declaration files of the project belong to every check of it: nothing imports "env.d.ts".
    void addDeclarations(Run& r) const
    {
        // Files were named, so that "include" does not have to find any.
        std::vector<Diagnostic>& errors = r.config->errors;
        errors.erase(std::remove_if(errors.begin(), errors.end(), [](const Diagnostic& d) {
            return d.code == Diagnostics::No_inputs_were_found_in_config_file_0_Specified_include_paths_were_1_and_exclude_paths_were_2.code;
        }), errors.end());
        std::unordered_set<std::string> have;
        for (const std::string& f : r.roots)
            have.insert(fs_->key(f));
        for (const std::string& f : r.config->fileNames)
            if (isDeclarationFileName(f) && have.insert(fs_->key(f)).second)
                r.roots.push_back(f);
    }

    static void addFile(std::vector<Run>& runs, const std::shared_ptr<ParsedConfig>& config, const std::string& file)
    {
        auto run = std::find_if(runs.begin(), runs.end(), [&](const Run& r) { return r.config == config; });
        if (run == runs.end())
            run = runs.insert(runs.end(), Run{config, {}, {}});
        if (std::find(run->roots.begin(), run->roots.end(), file) == run->roots.end())
            run->roots.push_back(file);
    }

    void addDirectory(std::vector<Run>& runs, const std::string& path)
    {
        const std::string nearest = project_.empty() ? nearestConfig(path) : project_;
        std::shared_ptr<ParsedConfig> config;
        bool found = false;
        if (!nearest.empty()) {
            config = own(nearest);
            std::unordered_set<std::string> seen;
            for (const auto& c : withReferences(nearest))
                for (const std::string& f : c->fileNames)
                    if (containsPath(path, f, fs_->caseSensitive()) && seen.insert(fs_->key(f)).second) {
                        addFile(runs, c, f);
                        found = true;
                    }
        }
        if (found)
            return;
        FileSpecs all;
        all.include = all.includeAsWritten = {"**/*"};
        all.defaultInclude = true;
        const CompilerOptions& options = config ? config->options : defaults()->options;
        for (const std::string& f : getFileNamesFromConfigSpecs(*fs_, all, path, options, {})) {
            if (config && isExcludedFile(*fs_, config->specs, config->directory, f))
                continue;
            addFile(runs, project_.empty() ? configOf(f) : config, f);
        }
    }

    /// There is no tsconfig.json here: those below are named, and without any the files here get the default options.
    bool noConfig()
    {
        std::vector<std::string> below, queue = {directory_};
        for (std::size_t i = 0; i < queue.size() && queue.size() < 100000; ++i) {
            const std::string at = queue[i];
            if (i && fs_->fileExists(combinePaths(at, "tsconfig.json")))
                below.push_back(combinePaths(at, "tsconfig.json"));
            for (const FileSystem::Entry& e : fs_->directory(at).entries)
                if (e.directory && !e.symlink && e.name[0] != '.' && e.name != "node_modules")
                    queue.push_back(combinePaths(at, e.name));
        }
        if (!below.empty()) {
            std::sort(below.begin(), below.end());
            std::string text = "No tsconfig.json in '" + directory_ + "' or above it. Below it:\n";
            for (std::size_t i = 0; i < below.size() && i < 10; ++i)
                text += "  " + shown(below[i]) + "\n";
            if (below.size() > 10)
                text += "  ... and " + std::to_string(below.size() - 10) + " more\n";
            text += "To check one: " + host_.commandName + " check -p " + shown(below[0]) + "\n";
            text += "To check everything below this directory: " + host_.commandName + " check .";
            return fail(text);
        }
        const std::shared_ptr<ParsedConfig> c = defaults();
        c->fileNames = getFileNamesFromConfigSpecs(*fs_, c->specs, directory_, c->options, {});
        check({c, {}, {}});
        return true;
    }

    /// The projects in the order in which "tsc -b" builds them: a project after those it references.
    bool checkBuild(const std::vector<std::string>& projects)
    {
        std::vector<std::shared_ptr<ParsedConfig>> order;
        std::unordered_set<std::string> done;
        std::vector<std::string> above;
        std::vector<Diagnostic> errors;
        bool cycle = false;
        const std::function<void(const std::string&, bool)> visit = [&](const std::string& file, bool circular) {
            const std::string key = fs_->key(file);
            if (done.count(key))
                return;
            if (std::any_of(above.begin(), above.end(), [&](const std::string& a) { return fs_->key(a) == key; })) {
                if (circular)
                    return;
                std::string list;
                for (const std::string& a : above)
                    list += (list.empty() ? "" : "\n") + a;
                errors.push_back(createCompilerDiagnostic(Diagnostics::Project_references_may_not_form_a_circular_graph_Cycle_detected_Colon_0, {list}));
                cycle = true;
                return;
            }
            if (!fs_->fileExists(file)) {
                done.insert(key);
                errors.push_back(createCompilerDiagnostic(Diagnostics::File_0_not_found, {file}));
                return;
            }
            above.push_back(file);
            const std::shared_ptr<ParsedConfig> c = own(file);
            for (const ProjectReference& r : c->references)
                visit(resolveProjectReferencePath(r), circular || r.circular);
            above.pop_back();
            done.insert(key);
            order.push_back(c);
        };
        for (const std::string& p : projects)
            visit(p, false);
        report(nullptr, errors);
        if (cycle)
            return false;
        for (const auto& c : order) {
            // (A project with nothing but references is no project to check.)
            if (!c->fileNames.empty() || c->references.empty() || !c->errors.empty())
                check({c, {}, {}});
        }
        return true;
    }

    void checkEntries(const TypeCheckRequest& request)
    {
        named_ = true;
        std::string tsconfig;
        if (!request.tsconfig.empty()) {
            tsconfig = absolute(request.tsconfig);
            if (fs_->directoryExists(tsconfig))
                tsconfig = combinePaths(tsconfig, "tsconfig.json");
        }
        std::unordered_set<std::string> seen;
        std::vector<std::string> entries;
        const auto addEntry = [&](const std::string& file) {
            if (!seen.insert(fs_->key(file)).second)
                return;
            if (!fileExtensionIs(file, ".html") && !fileExtensionIs(file, ".htm")) {
                entries.push_back(file);
                return;
            }
            std::string html;
            if (fs_->readFile(file, html))
                for (const std::string& s : scriptsOfPage(file, html))
                    if (seen.insert(fs_->key(s)).second)
                        entries.push_back(s);
        };
        for (const std::string& e : request.entries)
            addEntry(absolute(e));
        while (!entries.empty() && !canceled_) {
            std::vector<Run> runs;
            for (const std::string& e : entries)
                addFile(runs, tsconfig.empty() ? configOf(e) : own(tsconfig, isJavaScript(e)), e);
            entries.clear();
            pages_.clear();
            for (Run& r : runs) {
                addDeclarations(r);
                check(r);
            }
            for (const std::string& p : pages_)
                addEntry(p);
        }
    }

    // ---- one check ----

    bool isIncremental(const Run& r) const
    {
        const CompilerOptions& o = r.config->options;
        if (named_ || partOfOther_ || mayRunMappers_ || r.config->fileName.empty() || o.incremental == Tri::False)
            return false;
        return isTrue(o.incremental) || isTrue(o.composite) || build_;
    }

    void check(const Run& r)
    {
        if (canceled_)
            return;
        const Clock::time_point begin = Clock::now();
        LoadOptions load;
        load.config = r.config;
        load.roots = r.roots;
        load.hasRoots = !r.roots.empty();
        load.readConfig = [this](const std::string& file) { return referenced(file); };
        load.libFile = host_.libFile;
        load.bundledLibs = !host_.libFile;
        load.threads = threads_;
        load.traceResolution = isTrue(r.config->options.traceResolution);
        load.traceOutput = [this](std::string_view text) { print(std::string(text)); };
        load.loaders = loaders_;
        load.mappers = mappers_;
        load.cancel = cancel_;
        program_.reset();
        program_ = loadProgram(fs_, resolver_, load);
        const Program* const program = program_.get();
        if (!program) {
            canceled_ = true;
            return;
        }
        loadMs_ += msSince(begin);
        ++projects_;
        for (const auto& f : program->files)
            loaded_ += !f->isDefaultLib;
        if (isTrue(r.config->options.listFilesOnly)) {
            report(program, r.config->errors);
            print(isTrue(r.config->options.explainFiles) ? explainFiles(*program) : listFiles(*program));
            return;
        }
        for (const std::string& name : onlyNames_)
            if (!program->getSourceFile(name)) {
                missingNamed_ = true;
                fail(fs_->fileExists(name) ? "'" + shown(name) + "' is not in the project " + shown(r.config->fileName) + ": no file of it imports it."
                                           : "There is no file '" + shown(name) + "'.");
                return;
            }

        CheckOptions options;
        options.threads = threads_;
        options.version = host_.version;
        options.cancel = cancel_;
        options.force = force_;
        options.only = !r.only.empty();
        options.onlyFiles = r.only;
        const bool hasMappers = r.config->hasContentMappers || std::any_of(program->loader->projects.begin(), program->loader->projects.end(),
                                                                           [](const auto& p) { return p->hasContentMappers; });
        if (isIncremental(r) && !hasMappers) {
            options.incrementalFile = incrementalFileName(*r.config, fs_->caseSensitive());
            options.incrementalFileOptional = !isTrue(r.config->options.incremental) && !isTrue(r.config->options.composite);
        }
        const CheckResult result = checkProgram(*program_, options);
        if (cancel_ && cancel_->load()) {
            canceled_ = true;
            return;
        }
        report(program, result.diagnostics);
        if (isTrue(r.config->options.explainFiles))
            print(explainFiles(*program));
        else if (isTrue(r.config->options.listFiles))
            print(listFiles(*program));

        checked_ += result.checkedFiles;
        skipped_ += result.skippedFiles;
        rechecked_ += result.recheckedFiles;
        stopped_ = stopped_ || result.stopped;
        noCheck_ = noCheck_ || isTrue(r.config->options.noCheck);
        bindMs_ += result.bindMs;
        checkMs_ += result.checkMs;
        times_.insert(times_.end(), result.fileTimes.begin(), result.fileTimes.end());
        findMissingPackages(*program, result.diagnostics);
        findPages(*program);
    }

    /// Imports that fail because nobody ran "install".
    void findMissingPackages(const Program& program, const std::vector<Diagnostic>& diagnostics)
    {
        const bool any = std::any_of(diagnostics.begin(), diagnostics.end(), [](const Diagnostic& d) {
            return d.code == Diagnostics::Cannot_find_module_0_or_its_corresponding_type_declarations.code ||
                   d.code == Diagnostics::Cannot_find_type_definition_file_for_0.code ||
                   d.code == Diagnostics::Cannot_find_module_or_type_declarations_for_side_effect_import_of_0.code ||
                   d.code == Diagnostics::This_JSX_tag_requires_the_module_path_0_to_exist_but_none_could_be_found_Make_sure_you_have_types_for_the_appropriate_package_installed.code;
        });
        if (!any)
            return;
        const auto look = [&](const std::string& package, const std::string& directory) {
            const PackageJson* const json = resolver_->getPackageScopeForPath(directory);
            if (!json || !resolver_->findPackageDirectory(package, directory).empty())
                return;
            for (const char* list : {"dependencies", "devDependencies", "optionalDependencies", "peerDependencies"})
                if (json->contents[list][package].present())
                    missing_[combinePaths(json->directory, "package.json")].insert(package);
        };
        for (const auto& f : program.files) {
            if (f->isDefaultLib || f->isFromNodeModules)
                continue;
            for (const auto& m : program.loader->info.at(f.get()).modules) {
                if (!m.second.resolvedFileName.empty())
                    continue;
                std::string package, rest;
                parsePackageName(std::string_view(m.first).substr(0, m.first.size() - 1), package, rest);
                if (!package.empty() && package[0] != '.' && package[0] != '/' && package[0] != '#')
                    look(package, getDirectoryPath(f->fileName));
            }
        }
        for (const std::string& t : program.options.types) {
            const std::string& directory = program.loader->config->directory;
            std::string package, rest;
            parsePackageName(t, package, rest);
            look(package, directory);
            look("@types/" + mangleScopedPackageName(package), directory);
        }
    }

    /// The HTML files that the program imports: Bun runs their scripts too.
    void findPages(const Program& program)
    {
        if (!partOfOther_)
            return;
        for (const auto& f : program.files) {
            if (f->isDefaultLib || f->isFromNodeModules || f->isDeclarationFile)
                continue;
            for (const Node* i : f->imports) {
                const std::string name(str(i->text));
                if (pathIsRelative(name) && (endsWith(name, ".html") || endsWith(name, ".htm")))
                    pages_.push_back(getNormalizedAbsolutePath(name, getDirectoryPath(f->fileName)));
            }
        }
    }

    // ---- the end ----

    /// The notes and the last line. The answer is the exit code.
    int finish(bool sayGood)
    {
        if (loaded_ == 0 && errors_ == 0 && !partOfOther_) {
            fail("There is nothing to check in '" + directory_ + "'.");
            return 1;
        }
        if (timing_)
            printTiming();
        if (reportOptions().format == ReportFormat::Tsc && !results_)
            return errors_ ? 1 : 0;  // "tsc" has said all in its own summary
        for (const auto& m : missing_) {
            const std::string directory = getDirectoryPath(m.first);
            const std::string where = directory == directory_ ? "" : " --cwd " + shown(directory);
            note((m.second.size() == 1 ? "'" + *m.second.begin() + "' is in " + shown(m.first) + " but is not installed."
                                       : counted(m.second.size(), "package") + " in " + shown(m.first) + " are not installed, '" + *m.second.begin() + "' for example.") +
                 " To install: " + host_.commandName + " install" + where);
        }
        if (stopped_ && skipped_)
            note("Stopped before type checking " + counted(skipped_, "file") + ". Fix the errors above to see the rest.");
        if (noCheck_)
            note("Types were not checked, because 'noCheck' is on.");
        std::string tail = projects_ > 1 && build_ ? " across " + counted(projects_, "project") : "";
        const bool colors = reportOptions().colors;
        const auto paint = [&](const char* color, const std::string& text) { return colors ? std::string("\x1b[") + color + "m" + text + "\x1b[0m" : text; };
        tail = paint("2", tail + " [") + paint("1;2", duration(msSince(begin_))) + paint("2", "]") + "\n";
        if (errors_ == 0) {
            if (sayGood && (projects_ > 0 || !isTrue(pretty_)))
                tell(paint("32", "\xE2\x9C\x93") + " No type errors" + paint("2", " in " + counted(checked_, "file")) + tail);
            return 0;
        }
        std::string text = paint("1;31", "Found " + counted(errors_, "error")) +
                           (filesWithErrors_.empty() ? "" : " in " + counted(filesWithErrors_.size(), "file")) +
                           paint("2", ", checked " + counted(checked_, "file")) + tail;
        if (filesWithErrors_.size() > 1) {
            // In a terminal the end is what one sees: the file with the most errors is the last one there.
            std::vector<std::pair<std::string, ErrorsOfFile>> files(filesWithErrors_.begin(), filesWithErrors_.end());
            std::size_t width = 0;
            for (const auto& f : files)
                width = std::max(width, std::to_string(f.second.count).size());
            if (host_.terminal)
                std::stable_sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.second.count < b.second.count; });
            text += "\n";
            for (const auto& f : files) {
                const std::string count = std::to_string(f.second.count);
                text += "  " + std::string(width - count.size(), ' ') + count + "  " + paint("36", shown(f.first)) +
                        paint("2", ":" + std::to_string(f.second.line)) + "\n";
            }
        }
        tell(text);
        return 1;
    }

    void printTiming()
    {
        std::string text = "Loaded " + counted(loaded_, "file") + " in " + duration(loadMs_) + "\nMade symbols in " + duration(bindMs_) + "\nChecked " +
                           std::to_string(rechecked_) + " of " + counted(checked_, "file") + " in " + duration(checkMs_) + "\n";
        std::stable_sort(times_.begin(), times_.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        if (!times_.empty())
            text += "Slowest files:\n";
        for (std::size_t i = 0; i < times_.size() && i < 10; ++i) {
            const std::string ms = duration(times_[i].second);
            text += std::string(ms.size() < 12 ? 12 - ms.size() : 0, ' ') + ms + "  " + shown(times_[i].first) + "\n";
        }
        tell(text);
    }

    const TypeCheckHost& host_;
    std::string directory_, project_;
    std::vector<std::string> paths_, conditions_, onlyNames_, pages_;
    OptionValues values_;
    Tri pretty_ = Tri::Unset;
    bool build_ = false, all_ = false, force_ = false, noFollow_ = false, timing_ = false, help_ = false, mayRunMappers_ = false;
    bool quiet_ = false, partOfOther_ = false, named_ = false, canceled_ = false, missingNamed_ = false;
    unsigned threads_ = 1;
    const std::atomic<bool>* cancel_ = nullptr;
    std::unordered_map<std::string, ScriptKind> loaders_;
    TypeCheckResult* results_ = nullptr;

    std::shared_ptr<FileSystem> fs_;
    std::shared_ptr<Resolver> resolver_;
    std::shared_ptr<ContentMappers> mappers_;
    std::unique_ptr<Program> program_;  ///< the last one
    ConfigHost configHost_;
    std::unordered_map<std::string, std::shared_ptr<ParsedConfig>> own_, referenced_;
    std::unordered_map<const ParsedConfig*, std::unordered_set<std::string>> files_;

    Clock::time_point begin_;
    std::size_t errors_ = 0, checked_ = 0, skipped_ = 0, rechecked_ = 0, loaded_ = 0, projects_ = 0;
    struct ErrorsOfFile
    {
        std::uint32_t line;  ///< of the first one
        std::size_t count;
    };
    std::map<std::string, ErrorsOfFile> filesWithErrors_;
    std::map<std::string, std::set<std::string>> missing_;
    std::vector<std::pair<std::string, double>> times_;
    double loadMs_ = 0, bindMs_ = 0, checkMs_ = 0;
    bool stopped_ = false, noCheck_ = false;
};

}  // namespace

int typeCheckCommand(const std::vector<std::string>& args, const TypeCheckHost& host)
{
    bool leaves = host.processEnds;
#if defined(SCRIPT_TSC_NO_POOL)
    leaves = false;  // the sanitizer looks for what is left
#endif
    if (!leaves) {
        internal::tsc::PoolMemory memory;
        return Command(host).command(args);
    }
    // The end of the process frees all of it at once.
    new internal::tsc::PoolMemory;
    return (new Command(host))->command(args);
}

TypeCheckResult typeCheck(const TypeCheckRequest& request, const TypeCheckHost& host)
{
    internal::tsc::PoolMemory memory;
    return Command(host).check(request);
}

}  // namespace script

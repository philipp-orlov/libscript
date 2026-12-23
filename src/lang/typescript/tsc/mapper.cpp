// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Content mappers: programs of the project that turn a file such as "App.vue" into TypeScript. This runs them (JSON-RPC over
// the standard input and output, as TypeScript 7.1 speaks it) and trusts nothing they answer.
#include "script/internal/tsc/loader.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <thread>

#if defined(_WIN32)
#include <io.h>
#include <windows.h>
#else
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#endif

#include "script/internal/tsc/utilities.hpp"
#include "sys/child.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace {

using Clock = std::chrono::steady_clock;
constexpr int kInitializeSeconds = 30;
constexpr int kMostFailures = 5;

// ------------------------------------------------------------ the process ---

#if defined(_WIN32)
/// One overlapped read or write that is waited for. The number of bytes, 0 at the end, or -1.
long pipeIo(int fd, char* data, std::size_t size, bool writing, Clock::time_point deadline)
{
    const HANDLE h = HANDLE(::_get_osfhandle(fd));
    OVERLAPPED o{};
    o.hEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DWORD done = 0;
    const DWORD part = DWORD(std::min<std::size_t>(size, 1u << 20));
    BOOL ok = writing ? ::WriteFile(h, data, part, &done, &o) : ::ReadFile(h, data, part, &done, &o);
    if (!ok && ::GetLastError() == ERROR_IO_PENDING) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (::WaitForSingleObject(o.hEvent, DWORD(std::max<long long>(left, 0))) != WAIT_OBJECT_0)
            ::CancelIoEx(h, &o);
        ok = ::GetOverlappedResult(h, &o, &done, TRUE);
    }
    ::CloseHandle(o.hEvent);
    return ok ? long(done) : writing ? -1 : 0;
}
void closePipe(int& fd)
{
    if (fd >= 0)
        ::_close(fd);
    fd = -1;
}
#else
/// A mapper that has ended must not end this program with a SIGPIPE.
long writeQuietly(int fd, const char* data, std::size_t size)
{
    sigset_t pipe, old, pending;
    sigemptyset(&pipe);
    sigaddset(&pipe, SIGPIPE);
    ::sigpending(&pending);
    const bool before = sigismember(&pending, SIGPIPE) == 1;
    ::pthread_sigmask(SIG_BLOCK, &pipe, &old);
    const ssize_t n = ::write(fd, data, size);
    const int error = errno;
    if (n < 0 && error == EPIPE && !before) {
        ::sigpending(&pending);
        int got = 0;
        if (sigismember(&pending, SIGPIPE) == 1)
            ::sigwait(&pipe, &got);
    }
    ::pthread_sigmask(SIG_SETMASK, &old, nullptr);
    errno = error;
    return long(n);
}
long pipeIo(int fd, char* data, std::size_t size, bool writing, Clock::time_point deadline)
{
    for (;;) {
        const ssize_t n = writing ? writeQuietly(fd, data, size) : ::read(fd, data, size);
        if (n >= 0)
            return long(n);
        if (errno == EINTR)
            continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            return -1;
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        pollfd p{fd, short(writing ? POLLOUT : POLLIN), 0};
        if (left <= 0 || ::poll(&p, 1, int(std::min<long long>(left, 1 << 30))) == 0)
            return -1;
    }
}
void closePipe(int& fd)
{
    if (fd >= 0)
        ::close(fd);
    fd = -1;
}
#endif

struct Mapper
{
    std::string directory, name, version;
    std::vector<std::string> exec;
    bool dynamicConfig = false;
    int failures = 0;
    bool off = false;          ///< failed too often, or could not be started
    int pid = -1;
    int in = -1, out = -1;     ///< its standard input and output
    std::string buffer;
    int nextId = 1;
    bool utf8 = true;
    std::string source;
    unsigned run = 0;          ///< counts the starts: a project must be opened again after each

    std::string label() const { return version.empty() ? name : name + "@" + version; }

    enum class Answer { Good, Closed, TimedOut, Error, Garbage };

    Answer request(const char* method, Json params, Json& result, std::string& error, Clock::time_point deadline)
    {
        const std::string id = "api" + std::to_string(nextId++);
        Json message = Json::object();
        message.set("jsonrpc", "2.0");
        message.set("id", id);
        message.set("method", method);
        message.set("params", std::move(params));
        const std::string body = writeJson(message);
        std::string frame = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
        for (std::size_t at = 0; at < frame.size();) {
            const long n = pipeIo(in, &frame[at], frame.size() - at, true, deadline);
            if (n < 0)
                return Clock::now() >= deadline ? Answer::TimedOut : Answer::Closed;
            at += std::size_t(n);
        }
        for (;;) {
            std::string text;
            const Answer read = readMessage(text, deadline);
            if (read != Answer::Good)
                return read;
            Json answer;
            if (!parseJson(text, answer) || !answer.isObject())
                return Answer::Garbage;
            if (answer["id"].string != id)
                continue;  // a notification, or a request that this side does not know
            if (answer["error"].isObject()) {
                error = answer["error"]["message"].string;
                return Answer::Error;
            }
            result = answer["result"];
            return Answer::Good;
        }
    }

    void stop(bool gently)
    {
        closePipe(in);
        closePipe(out);
        if (pid < 0)
            return;
        sys::ChildStatus status;
        for (int i = 0; i < (gently ? 200 : 0); ++i) {
            if (sys::waitChild(pid, false, status) != 0 || status.exited || status.signal)
                pid = -1;
            if (pid < 0)
                return;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
#if defined(_WIN32)
        sys::killChild(pid, 9);
#else
        ::kill(pid, SIGKILL);
#endif
        sys::waitChild(pid, true, status);
        pid = -1;
    }

private:
    Answer readMessage(std::string& text, Clock::time_point deadline)
    {
        for (;;) {
            const std::size_t end = buffer.find("\r\n\r\n");
            if (end != std::string::npos) {
                const std::string head = toFileNameLowerCase(std::string_view(buffer).substr(0, end));
                const std::size_t field = head.find("content-length:");
                if (field == std::string::npos)
                    return Answer::Garbage;
                const unsigned long long size = std::strtoull(head.c_str() + field + 15, nullptr, 10);
                if (size > (1ull << 30))
                    return Answer::Garbage;
                if (buffer.size() >= end + 4 + size) {
                    text = buffer.substr(end + 4, size);
                    buffer.erase(0, end + 4 + size);
                    return Answer::Good;
                }
            }
            char part[65536];
            const long n = pipeIo(out, part, sizeof part, false, deadline);
            if (n <= 0)
                return Clock::now() >= deadline ? Answer::TimedOut : Answer::Closed;
            buffer.append(part, std::size_t(n));
        }
    }
};

/// One object of "contentMappers".
struct Registration
{
    std::shared_ptr<ParsedConfig> config;
    const ContentMapperConfig* entry = nullptr;
    Mapper* mapper = nullptr;
    std::vector<std::string> extensions;
    std::unordered_set<std::string> onlyFiles;  ///< of a referenced project: the keys of its files. It handles no others.
    Json outputExtensions;
    bool outputInherited = false;
    std::string handle;
    unsigned openedInRun = 0;
    bool refused = false;  ///< its options are wrong: what it makes of a file does not matter any more
};

// ---------------------------------------------------------------- offsets ---

/// Offsets of a mapper, in bytes or in UTF-16 units, as offsets in bytes.
class Offsets
{
public:
    Offsets(const std::string& text, bool utf8) : size_(text.size())
    {
        if (utf8 || std::none_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; }))
            return;
        bytes_.reserve(text.size() + 1);
        for (std::size_t i = 0; i < text.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(text[i]);
            if ((c & 0xC0) == 0x80)
                continue;
            bytes_.push_back(std::uint32_t(i));
            if (c >= 0xF0)
                bytes_.push_back(std::uint32_t(i));
        }
        bytes_.push_back(std::uint32_t(text.size()));
    }
    std::size_t size() const { return bytes_.empty() ? size_ : bytes_.size() - 1; }
    std::uint32_t operator()(std::size_t offset) const { return bytes_.empty() ? std::uint32_t(offset) : bytes_[offset]; }

private:
    std::size_t size_;
    PoolVector<std::uint32_t> bytes_;
};

bool isOffset(const Json& v)
{
    return v.isNumber() && v.number >= 0 && v.number <= 2147483647.0 && v.number == std::floor(v.number);
}
bool isInt(const Json& v)
{
    return v.isNumber() && std::fabs(v.number) <= 2147483648.0 && v.number == std::floor(v.number);
}

Diagnostic withChain(const Message& message, const std::vector<std::string>& args, DiagnosticMessageChain why)
{
    Diagnostic d = createCompilerDiagnostic(message, args);
    d.next.push_back(std::move(why));
    return d;
}

bool isBuiltInExtension(std::string_view extension)
{
    static constexpr std::string_view kAll[] = {".ts", ".tsx", ".js", ".jsx", ".mts", ".cts", ".mjs", ".cjs", ".json"};
    const std::string e = toFileNameLowerCase(extension);
    return std::any_of(std::begin(kAll), std::end(kAll), [&](std::string_view b) { return endsWith(e, b); });
}

bool isStringArray(const Json& v)
{
    return v.isArray() && std::all_of(v.items.begin(), v.items.end(), [](const Json& i) { return i.isString(); });
}

}  // namespace

// ------------------------------------------------------------- the segments ---

bool MappedText::toOriginal(std::uint32_t start, std::uint32_t length, std::uint32_t& originalStart, std::uint32_t& originalLength) const
{
    const std::uint32_t end = start + length;
    const Segment* before = nullptr;  // the last segment that starts at or before the range's start
    const Segment* last = nullptr;    // the last one that the range touches
    bool touches = false;
    for (const Segment& s : segments) {
        const std::uint32_t segmentEnd = s.virtualStart + s.virtualLength;
        if (s.virtualStart <= start)
            before = &s;
        if (s.virtualStart < end || (length == 0 && s.virtualStart == start)) {
            if (segmentEnd > start || (length == 0 && segmentEnd == start)) {
                touches = true;
                last = &s;
            }
        }
    }
    if (!touches)
        return false;
    // A place between two segments counts as the end of the one before it.
    std::uint32_t from = 0, to = last->originalStart + last->originalLength;
    if (before) {
        const std::uint32_t into = start - before->virtualStart;
        if (into >= before->virtualLength && before->virtualLength > 0)
            from = before->originalStart + before->originalLength;
        else
            from = before->originalStart + (before->kind == 0 ? into : 0);
    }
    if (last->kind == 0 && end < last->virtualStart + last->virtualLength)
        to = last->originalStart + (end - last->virtualStart);
    originalStart = std::min(from, to);
    originalLength = std::max(from, to) - originalStart;
    return true;
}

// ----------------------------------------------------------------- mappers ---

struct ContentMappers::Impl
{
    Resolver& resolver;
    bool mayRun;
    std::string nodeReplacement;
    std::vector<std::unique_ptr<Mapper>> mappers;
    std::vector<std::unique_ptr<Registration>> registrations;
    std::vector<std::string> foreignCodes;
    bool toldFlag = false;
    std::size_t handles = 0;

    int foreign(const Mapper& m, double code)
    {
        foreignCodes.push_back(m.source + std::to_string((long long)(code)));
        return -int(foreignCodes.size());
    }

    /// Starts the program and says hello. False with "why" set when it does not work.
    bool start(Mapper& m, DiagnosticMessageChain& why)
    {
        std::vector<std::string> argv = m.exec;
        for (std::string& a : argv)
            if (pathIsRelative(a))
                a = getNormalizedAbsolutePath(a, m.directory);
        const char* path = std::getenv("PATH");
        if (argv[0] == "node" && !nodeReplacement.empty() && sys::findProgram("node", path ? path : "").empty())
            argv[0] = nodeReplacement;
        sys::SpawnOptions options;
        options.argv = argv;
        options.cwd = m.directory;
        options.stdio[0] = options.stdio[1] = sys::SpawnOptions::Stdio::Pipe;
        sys::SpawnResult child;
        if (const int error = sys::spawnChild(options, child)) {
            const std::string reason = error == ENOENT ? "exec: \"" + argv[0] + "\": executable file not found in $PATH" : std::strerror(error);
            why = createMessageChain(Diagnostics::The_content_mapper_command_0_could_not_be_started_Colon_1, {m.exec[0], reason});
            return false;
        }
        closePipe(child.pidFd);
        m.pid = child.pid;
        m.in = child.stdinFd;
        m.out = child.stdoutFd;
        m.buffer.clear();
        ++m.run;
        Json params = Json::object();
        Json encodings = Json::array();
        encodings.items = {Json("utf-8"), Json("utf-16")};
        params.set("positionEncodings", std::move(encodings));
        Json result;
        std::string error;
        switch (m.request("initialize", std::move(params), result, error, Clock::now() + std::chrono::seconds(kInitializeSeconds))) {
        case Mapper::Answer::Good: break;
        case Mapper::Answer::TimedOut:
            why = createMessageChain(Diagnostics::The_content_mapper_did_not_respond_to_the_initialize_request_within_0_seconds,
                                     {std::to_string(kInitializeSeconds)});
            return false;
        case Mapper::Answer::Closed: {
            sys::ChildStatus status;
            closePipe(m.in);
            sys::waitChild(m.pid, true, status);
            m.pid = -1;
            why = createMessageChain(Diagnostics::The_content_mapper_process_exited_before_responding_to_the_initialize_request_exit_code_0,
                                     {std::to_string(status.exitCode)});
            return false;
        }
        case Mapper::Answer::Error:
            why = createMessageChain(Diagnostics::The_content_mapper_s_initialize_request_failed_Colon_0, {error});
            return false;
        case Mapper::Answer::Garbage:
            why = createMessageChain(Diagnostics::The_content_mapper_returned_an_initialize_response_that_could_not_be_decoded_Colon_0, {"not a JSON-RPC message"});
            return false;
        }
        if (!result.isObject()) {
            why = createMessageChain(Diagnostics::The_content_mapper_returned_an_initialize_response_that_could_not_be_decoded_Colon_0, {"not an object"});
            return false;
        }
        const std::string encoding = result["positionEncoding"].string;
        if (encoding != "utf-8" && encoding != "utf-16") {
            why = createMessageChain(Diagnostics::The_content_mapper_selected_unsupported_position_encoding_0, {encoding});
            return false;
        }
        m.utf8 = encoding == "utf-8";
        m.source = result["diagnosticSource"].string;
        if (m.source.find_first_not_of(" \t\r\n") == std::string::npos) {
            why = createMessageChain(Diagnostics::The_content_mapper_diagnostic_source_must_not_be_empty);
            return false;
        }
        const std::string lower = toFileNameLowerCase(m.source);
        if (lower == "typescript" || lower == "tsc" || lower == "d.ts" || lower == "d.mts" || lower == "d.cts" ||
            (lower.find('.') == std::string::npos && isBuiltInExtension("." + lower))) {
            why = createMessageChain(Diagnostics::The_content_mapper_diagnostic_source_0_is_reserved_by_TypeScript, {m.source});
            return false;
        }
        return true;
    }

    /// Tells the mapper about a project. False with "why" set when it does not work.
    bool openProject(Registration& r, std::vector<Diagnostic>& programErrors, DiagnosticMessageChain& why)
    {
        Mapper& m = *r.mapper;
        if (r.openedInRun == m.run)
            return true;
        Json params = Json::object();
        params.set("configFileName", r.config->fileName);
        params.set("projectHandle", r.handle);
        if (r.entry->options.present())
            params.set("options", r.entry->options);
        Json options = optionsToJson(r.config->values);
        options.set("configFilePath", r.config->fileName);
        params.set("compilerOptions", std::move(options));
        Json result;
        std::string error;
        if (m.request("openProject", std::move(params), result, error, Clock::now() + std::chrono::minutes(10)) != Mapper::Answer::Good) {
            why = createMessageChain(Diagnostics::The_content_mapper_process_failed_while_handling_the_project_request);
            m.stop(false);
            return false;
        }
        const bool isObject = result.isObject() || result.type == Json::Type::Null;
        const Json &identity = result["configIdentity"], &watched = result["watchedFiles"], &wrong = result["optionDiagnostics"];
        if (!isObject || (identity.present() && !identity.isString()) || (watched.present() && watched.type != Json::Type::Null && !isStringArray(watched)) ||
            (wrong.present() && wrong.type != Json::Type::Null && !wrong.isArray())) {
            why = createMessageChain(Diagnostics::The_content_mapper_returned_a_project_response_that_could_not_be_decoded);
            return false;
        }
        if (m.dynamicConfig && identity.string.empty()) {
            why = createMessageChain(Diagnostics::The_content_mapper_did_not_return_configIdentity_which_is_required_when_the_content_mapper_has_dynamicConfig_Colon_true_in_its_package_json);
            return false;
        }
        if (!m.dynamicConfig && !identity.string.empty()) {
            why = createMessageChain(Diagnostics::The_content_mapper_returned_configIdentity_which_is_only_allowed_when_it_declares_dynamicConfig_Colon_true_in_its_package_json);
            return false;
        }
        if (!m.dynamicConfig && !watched.items.empty()) {
            why = createMessageChain(Diagnostics::The_content_mapper_returned_watchedFiles_which_is_only_allowed_when_it_declares_dynamicConfig_Colon_true_in_its_package_json);
            return false;
        }
        for (const Json& w : watched.items)
            if (!isRootedDiskPath(normalizeSlashes(w.string))) {
                why = createMessageChain(Diagnostics::The_content_mapper_returned_a_non_absolute_path_in_watchedFiles);
                return false;
            }
        for (const Json& d : wrong.items) {
            if (!d["path"].isArray() || !d["messageText"].isString() || !isInt(d["code"])) {
                why = createMessageChain(Diagnostics::The_content_mapper_returned_a_project_response_that_could_not_be_decoded);
                return false;
            }
        }
        r.openedInRun = m.run;
        for (const Json& d : wrong.items) {
            Diagnostic e;
            e.file = r.entry->file;
            const Node* property = findProperty(r.entry->node, "options");
            const Node* options2 = property ? property->initializer : r.entry->node;
            const Node* at = options2;
            for (const Json& step : d["path"].items) {
                const Node* next = nullptr;
                if (step.isString() && at->is(Kind::ObjectLiteralExpression)) {
                    const Node* p = findProperty(at, step.string);
                    next = p ? p->initializer : static_cast<Node*>(nullptr);
                } else if (isOffset(step) && at->is(Kind::ArrayLiteralExpression) && step.number < double(at->list.size())) {
                    next = at->list[std::size_t(step.number)];
                }
                at = next ? next : options2;
                if (!next)
                    break;
            }
            e.start = at->pos;
            e.length = at->end - at->pos;
            e.code = foreign(m, d["code"].number);
            e.messageText = d["messageText"].string;
            programErrors.push_back(std::move(e));
            r.refused = true;
        }
        return true;
    }

    /// The text of one output with its segments and directives; "why" or "direct" when it is wrong.
    std::unique_ptr<MappedText> readOutput(const Mapper& m, const Json& output, const std::string& original, const Offsets& originalOffsets,
                                           DiagnosticMessageChain& why, Diagnostic& direct)
    {
        const auto invalid = [&] {
            why = createMessageChain(Diagnostics::The_content_mapper_returned_an_invalid_transform_response);
            return std::unique_ptr<MappedText>();
        };
        const auto wrong = [&](const Message& message, std::vector<std::string> args) {
            args.insert(args.begin(), m.name);
            direct = createCompilerDiagnostic(message, args);
            return std::unique_ptr<MappedText>();
        };
        if (!output.isObject() && output.type != Json::Type::Null)
            return invalid();
        static constexpr std::string_view kExtensions[] = {".js", ".jsx", ".mjs", ".cjs", ".ts", ".tsx", ".mts", ".cts", ".json"};
        const std::string& extension = output["extension"].string;
        if (std::find(std::begin(kExtensions), std::end(kExtensions), extension) == std::end(kExtensions)) {
            why = createMessageChain(Diagnostics::The_content_mapper_returned_an_output_with_unsupported_virtual_extension_0, {extension});
            return nullptr;
        }
        const Json &mappings = output["mappings"], &directives = output["diagnosticDirectives"];
        if (!output["text"].isString() || (mappings.present() && mappings.type != Json::Type::Null && !mappings.isArray()))
            return invalid();
        auto t = std::make_unique<MappedText>();
        t->text = output["text"].string;
        t->extension = extension;
        t->mapperName = m.label();
        t->source = m.source;
        t->original = original;
        t->lineStarts = computeLineStarts(original);
        const Offsets virtualOffsets(t->text, m.utf8);
        double end = 0;
        for (const Json& s : mappings.items) {
            if (!s.isArray() || s.items.size() < 5 || s.items.size() > 6 || !std::all_of(s.items.begin(), s.items.end(), isInt))
                return invalid();
            const double vs = s.items[0].number, vl = s.items[1].number, os = s.items[2].number, ol = s.items[3].number, kind = s.items[4].number;
            if (vs < 0 || vl < 0 || os < 0 || ol < 0 || vs + vl > double(virtualOffsets.size()))
                return invalid();
            if (vs < end)
                return wrong(Diagnostics::The_content_mapper_0_produced_overlapping_or_out_of_order_position_mappings_near_virtual_offset_1,
                             {numberToString(end - (&s - 1)->items[1].number)});
            end = vs + vl;
            if (os + ol > double(originalOffsets.size())) {
                if (!m.utf8)
                    return invalid();
                return wrong(Diagnostics::The_content_mapper_0_produced_a_position_mapping_that_points_outside_the_original_content_original_offset_1,
                             {numberToString(os)});
            }
            if (kind < 0 || kind > 2)
                return wrong(Diagnostics::The_content_mapper_0_produced_a_position_mapping_with_an_invalid_kind_near_virtual_offset_1,
                             {numberToString(vs)});
            if (s.items.size() == 6 && (s.items[5].number < 0 || s.items[5].number > 1048575))
                return wrong(Diagnostics::The_content_mapper_0_produced_invalid_mapping_features_near_original_offset_1, {numberToString(os)});
            MappedText::Segment segment;
            segment.virtualStart = virtualOffsets(std::size_t(vs));
            segment.virtualLength = virtualOffsets(std::size_t(vs + vl)) - segment.virtualStart;
            segment.originalStart = originalOffsets(std::size_t(os));
            segment.originalLength = originalOffsets(std::size_t(os + ol)) - segment.originalStart;
            segment.kind = int(kind);
            if (segment.kind == 0 && (segment.virtualLength != segment.originalLength ||
                                      t->text.compare(segment.virtualStart, segment.virtualLength, original, segment.originalStart, segment.originalLength) != 0))
                return wrong(Diagnostics::The_content_mapper_0_produced_a_verbatim_mapping_that_does_not_match_the_original_content_virtual_offset_1_original_offset_2,
                             {numberToString(vs), numberToString(os)});
            t->segments.push_back(segment);
        }
        if (!directives.present() || directives.type == Json::Type::Null)
            return t;
        const Json &unused = directives["unusedExpectDirectiveDiagnostics"], &list = directives["directives"];
        for (const Json& u : unused.items)
            if (!isInt(u["code"]) || !u["messageText"].isString())
                return invalid();
        for (std::size_t i = 0; i < list.items.size(); ++i) {
            const Json& d = list.items[i];
            if (!d.isArray() || d.items.size() < 5 || d.items.size() > 6 || !std::all_of(d.items.begin(), d.items.end(), isInt))
                return invalid();
            const double os = d.items[0].number, ol = d.items[1].number, vs = d.items[2].number, ve = d.items[3].number, policy = d.items[4].number;
            const bool goodOriginal = os >= 0 && ol >= 0 && os + ol <= double(originalOffsets.size());
            if (policy != 0 && policy != 1) {
                why = createMessageChain(Diagnostics::The_content_mapper_returned_a_diagnostic_directive_with_invalid_policy_0, {numberToString(policy)});
                return nullptr;
            }
            if (vs < 0 || ve < vs || ve > double(virtualOffsets.size()) || (policy == 1 && !goodOriginal)) {
                why = createMessageChain(Diagnostics::Diagnostic_directive_0_returned_by_the_content_mapper_has_an_invalid_range, {std::to_string(i)});
                return nullptr;
            }
            MappedText::Directive directive{};
            directive.expect = policy == 1;
            if (goodOriginal) {
                directive.originalStart = originalOffsets(std::size_t(os));
                directive.originalLength = originalOffsets(std::size_t(os + ol)) - directive.originalStart;
            }
            directive.virtualStart = virtualOffsets(std::size_t(vs));
            directive.virtualEnd = virtualOffsets(std::size_t(ve));
            if (directive.expect) {
                if (d.items.size() == 5 && unused.items.size() != 1) {
                    why = createMessageChain(Diagnostics::Diagnostic_directive_0_returned_by_the_content_mapper_must_specify_unusedExpectDirectiveIndex_when_there_is_not_exactly_one_unusedExpectDirectiveDiagnostics_entry,
                                             {std::to_string(i)});
                    return nullptr;
                }
                const double index = d.items.size() == 6 ? d.items[5].number : 0;
                if (index < 0 || index >= double(unused.items.size())) {
                    why = createMessageChain(Diagnostics::Diagnostic_directive_0_returned_by_the_content_mapper_has_an_invalid_unusedExpectDirectiveIndex,
                                             {std::to_string(i)});
                    return nullptr;
                }
                const Json& u = unused.items[std::size_t(index)];
                directive.code = foreign(m, u["code"].number);
                directive.message = u["messageText"].string;
            }
            t->directives.push_back(directive);
        }
        std::sort(t->directives.begin(), t->directives.end(),
                  [](const MappedText::Directive& a, const MappedText::Directive& b) { return a.virtualStart < b.virtualStart; });
        for (std::size_t i = 1; i < t->directives.size(); ++i)
            if (t->directives[i].virtualStart < t->directives[i - 1].virtualEnd) {
                why = createMessageChain(Diagnostics::The_content_mapper_returned_diagnostic_directives_with_overlapping_virtual_ranges);
                return nullptr;
            }
        return t;
    }

    Registration* find(const std::string& fileName) const
    {
        for (const auto& r : registrations)
            if (hasExtension(*r, fileName) && (r->onlyFiles.empty() || r->onlyFiles.count(resolver.fs().key(fileName))) &&
                (!r->entry->hasInclude || matchesInclude(resolver.fs(), r->entry->include, r->entry->directory, fileName)))
                return r.get();
        return nullptr;
    }
    static bool hasExtension(const Registration& r, const std::string& fileName)
    {
        return std::any_of(r.extensions.begin(), r.extensions.end(), [&](const std::string& e) { return fileExtensionIs(fileName, e); });
    }
};

ContentMappers::ContentMappers(Resolver& resolver, bool mayRun, std::string nodeReplacement)
    : impl_(new Impl{resolver, mayRun, std::move(nodeReplacement), {}, {}, {}, false})
{
}

ContentMappers::~ContentMappers()
{
    closeProjects();
    for (const auto& m : impl_->mappers)
        m->stop(true);
}

void ContentMappers::closeProjects()
{
    for (const auto& r : impl_->registrations) {
        Mapper& m = *r->mapper;
        if (m.pid < 0 || r->openedInRun != m.run)
            continue;
        Json params = Json::object(), result;
        params.set("projectHandle", r->handle);
        std::string error;
        m.request("closeProject", std::move(params), result, error, Clock::now() + std::chrono::seconds(2));
    }
    impl_->registrations.clear();
    impl_->toldFlag = false;
    extensions_.clear();
}

std::string ContentMappers::foreignCode(int code) const
{
    const std::size_t place = std::size_t(-(code + 1));
    return place < impl_->foreignCodes.size() ? impl_->foreignCodes[place] : std::string();
}

std::vector<std::string> ContentMappers::manifestExtensions(Resolver& resolver, const std::string& package, const std::string& directory)
{
    std::vector<std::string> out;
    const std::string found = resolver.findPackageDirectory(package, directory);
    if (!found.empty())
        for (const Json& e : resolver.getPackageJson(found).contents["typescript"]["contentMapper"]["extensions"].items)
            if (e.isString())
                out.push_back(e.string);
    return out;
}

void ContentMappers::open(const std::shared_ptr<ParsedConfig>& config, std::vector<Diagnostic>& errors, bool isReferenced)
{
    const std::size_t firstOfProject = impl_->registrations.size();
    for (const ContentMapperConfig& entry : config->contentMappers) {
        const auto report = [&](const Node* node, const Message& message, const std::vector<std::string>& args) {
            errors.push_back(createFileDiagnostic(entry.file, node->pos, node->end - node->pos, message, args));
        };
        const Node* packageNode = findProperty(entry.node, "package")->initializer;
        const std::string directory = impl_->resolver.findPackageDirectory(entry.package, entry.directory);
        if (directory.empty()) {
            report(packageNode, Diagnostics::The_content_mapper_package_0_could_not_be_resolved, {entry.package});
            continue;
        }
        std::string text;
        Json manifest;
        if (!impl_->resolver.fs().readFile(combinePaths(directory, "package.json"), text) || !parseJson(text, manifest) || !manifest.isObject()) {
            report(packageNode, Diagnostics::The_package_json_of_the_content_mapper_package_0_could_not_be_parsed, {entry.package});
            continue;
        }
        if (!manifest["name"].isString() || manifest["name"].string.empty()) {
            report(packageNode, Diagnostics::The_package_json_of_the_content_mapper_package_0_does_not_specify_a_name, {entry.package});
            continue;
        }
        const std::string& name = manifest["name"].string;
        const Json& declared = manifest["typescript"]["contentMapper"];
        if (!declared.isObject()) {
            report(packageNode, Diagnostics::The_package_json_of_the_content_mapper_package_0_does_not_declare_a_typescript_contentMapper_object, {entry.package});
            continue;
        }
        const Json& exec = declared["exec"];
        if (!isStringArray(exec) || exec.items.empty() || exec.items[0].string.empty()) {
            report(packageNode, Diagnostics::The_typescript_contentMapper_exec_of_the_content_mapper_package_0_must_be_a_non_empty_array_of_strings, {entry.package});
            continue;
        }
        const Json& output = declared["outputExtensions"];
        const bool goodOutput = !output.present() || output.type == Json::Type::Null ||
                                (output.isObject() && std::all_of(output.members.begin(), output.members.end(), [](const auto& m) { return m.second.isString(); }));
        if (!goodOutput) {
            report(packageNode, Diagnostics::The_typescript_contentMapper_outputExtensions_of_the_content_mapper_package_0_must_be_an_object_with_string_values, {entry.package});
            continue;
        }
        bool usable = true;
        for (const auto& m : output.members)
            if (!startsWith(m.first, ".") || !startsWith(m.second.string, ".")) {
                report(packageNode, Diagnostics::The_typescript_contentMapper_outputExtensions_of_the_content_mapper_package_0_contains_an_invalid_mapping_from_1_to_2_Extensions_must_be_non_empty_and_begin_with_a,
                       {entry.package, m.first, m.second.string});
                usable = false;
            }
        if (!usable)
            continue;
        const Json& manifestList = declared["extensions"];
        if (!entry.hasExtensions && manifestList.present() && !isStringArray(manifestList)) {
            report(packageNode, Diagnostics::Compiler_option_0_requires_a_value_of_type_1, {"typescript.contentMapper.extensions", "string[]"});
            continue;
        }
        if (!entry.hasExtensions && !manifestList.present()) {
            report(packageNode, Diagnostics::Content_mapper_0_must_specify_extensions_in_tsconfig_or_its_package_manifest, {entry.package});
            continue;
        }

        auto r = std::make_unique<Registration>();
        r->config = config;
        r->entry = &entry;
        if (isReferenced) {
            r->onlyFiles.insert(std::string());
            for (const std::string& f : config->fileNames)
                r->onlyFiles.insert(impl_->resolver.fs().key(f));
        }
        std::vector<std::string> list = entry.extensions;
        if (!entry.hasExtensions)
            for (const Json& e : manifestList.items)
                list.push_back(e.string);
        const Node* extensionsProperty = entry.hasExtensions ? findProperty(entry.node, "extensions") : nullptr;
        for (std::size_t i = 0; i < list.size(); ++i) {
            const std::string& e = list[i];
            const Node* node = extensionsProperty ? extensionsProperty->initializer->list[i] : packageNode;
            if (!startsWith(e, ".")) {
                report(node, Diagnostics::Content_mapper_file_extension_0_must_begin_with_a, {e});
                continue;
            }
            if (e.find('/') != std::string::npos || e.find('\\') != std::string::npos) {
                report(node, Diagnostics::Content_mapper_extension_0_must_not_contain_path_separators, {e});
                continue;
            }
            if (isBuiltInExtension(e)) {
                report(node, Diagnostics::Content_mapper_file_extension_0_cannot_be_registered_because_it_ends_in_a_built_in_extension, {e});
                continue;
            }
            const std::string lower = toFileNameLowerCase(e);
            const auto same = [&](const std::string& other) { return toFileNameLowerCase(other) == lower; };
            bool taken = std::any_of(r->extensions.begin(), r->extensions.end(), same);
            for (std::size_t j = firstOfProject; j < impl_->registrations.size() && !entry.hasInclude; ++j) {
                const Registration& other = *impl_->registrations[j];
                taken = taken || (!other.entry->hasInclude && std::any_of(other.extensions.begin(), other.extensions.end(), same));
            }
            if (taken) {
                report(node, Diagnostics::Content_mapper_file_extension_0_is_registered_by_more_than_one_content_mapper, {e});
                continue;
            }
            r->extensions.push_back(e);
        }

        r->outputInherited = !entry.outputExtensions.present() && output.isObject();
        r->outputExtensions = r->outputInherited ? output : entry.outputExtensions;
        if (const Node* property = findProperty(entry.node, "outputExtensions"))
            if (entry.outputExtensions.isObject())
                for (const Node* p : property->initializer->list) {
                    const std::string from(str(p->name->text)), to(str(p->initializer->text));
                    const bool registered = std::find(r->extensions.begin(), r->extensions.end(), from) != r->extensions.end();
                    if (!registered)
                        report(property->initializer, Diagnostics::Content_mapper_output_extension_mapping_source_0_is_not_registered_by_this_content_mapper, {from});
                    else if (!startsWith(to, "."))
                        report(property->initializer, Diagnostics::Content_mapper_output_extension_0_must_be_non_empty_and_begin_with_a, {to});
                    if (!registered || !startsWith(to, "."))
                        break;
                }
        for (const std::string& e : r->extensions) {
            const Json& mine = r->outputExtensions[e];
            if (mine.isString() && startsWith(mine.string, ".") && mine.string != e && !isTrue(config->options.rewriteRelativeImportExtensions))
                report(entry.node, Diagnostics::Content_mapper_output_extension_mapping_from_0_to_1_requires_rewriteRelativeImportExtensions_to_be_enabled, {e, mine.string});
            for (std::size_t j = firstOfProject; j < impl_->registrations.size(); ++j) {
                const Registration& other = *impl_->registrations[j];
                if (std::find(other.extensions.begin(), other.extensions.end(), e) == other.extensions.end())
                    continue;
                const Json& theirs = other.outputExtensions[e];
                if (mine.string == theirs.string)
                    continue;
                Diagnostic d = createFileDiagnostic(
                    entry.file, entry.node->pos, entry.node->end - entry.node->pos,
                    theirs.isString()
                        ? Diagnostics::Content_mapper_0_is_also_registered_for_the_extension_1_but_has_a_conflicting_outputExtensions_mapping_Each_registration_for_this_extension_must_produce_the_same_output_file_name
                        : Diagnostics::Content_mapper_0_is_also_registered_for_the_extension_1_but_has_no_outputExtensions_mapping_Each_registration_for_this_extension_must_produce_the_same_output_file_name,
                    {other.mapper->name, e});
                const Node* there = other.entry->node;
                d.relatedInformation.push_back(createFileDiagnostic(
                    other.entry->file, there->pos, there->end - there->pos,
                    other.outputInherited
                        ? Diagnostics::The_conflicting_mapper_registration_is_declared_here_Its_outputExtensions_setting_is_inherited_from_the_mapper_s_package_json
                        : Diagnostics::The_conflicting_mapper_registration_is_declared_here));
                errors.push_back(std::move(d));
            }
        }

        for (const auto& m : impl_->mappers)
            if (m->directory == directory)
                r->mapper = m.get();
        if (!r->mapper) {
            auto m = std::make_unique<Mapper>();
            m->directory = directory;
            m->name = name;
            m->version = manifest["version"].string;
            for (const Json& a : exec.items)
                m->exec.push_back(a.string);
            m->dynamicConfig = declared["dynamicConfig"].boolean;
            r->mapper = m.get();
            impl_->mappers.push_back(std::move(m));
        }
        r->handle = r->mapper->label() + ":" + std::to_string(impl_->handles++);
        for (const std::string& e : r->extensions)
            if (std::find(extensions_.begin(), extensions_.end(), e) == extensions_.end())
                extensions_.push_back(e);
        impl_->registrations.push_back(std::move(r));
    }
}

bool ContentMappers::handles(const std::string& fileName) const
{
    return impl_->find(fileName) != nullptr;
}
bool ContentMappers::isLeftOut(const std::string& fileName) const
{
    return std::any_of(extensions_.begin(), extensions_.end(), [&](const std::string& e) { return fileExtensionIs(fileName, e); }) &&
           !impl_->find(fileName);
}

ContentMappers::Result ContentMappers::transform(const std::string& fileName, const std::string& text)
{
    Result result;
    Registration* const r = impl_->find(fileName);
    if (!r)
        return result;
    if (!impl_->mayRun) {
        const Node* list = r->entry->node->parent;
        const Node* property = list ? list->parent : nullptr;
        const Node* at = property && property->name ? property->name : r->entry->node;
        const Message& message = Diagnostics::Content_mappers_require_the_runExternalCode_command_line_flag_to_be_enabled;
        if (!impl_->toldFlag)
            result.programErrors.push_back(r->entry->file == r->config->file.get() ? createFileDiagnostic(r->entry->file, at->pos, at->end - at->pos, message)
                                                                                   : createCompilerDiagnostic(message));
        impl_->toldFlag = true;
        return result;
    }
    Mapper& m = *r->mapper;
    if (m.off || r->refused)
        return result;
    DiagnosticMessageChain why;
    if (m.pid < 0 && !impl_->start(m, why)) {
        m.stop(false);
        m.off = true;
        result.programErrors.push_back(withChain(Diagnostics::The_content_mapper_0_could_not_be_initialized, {m.name}, std::move(why)));
        return result;
    }

    const std::string original = startsWith(text, "\xEF\xBB\xBF") ? text.substr(3) : text;
    Diagnostic direct;
    const bool opened = impl_->openProject(*r, result.programErrors, why);
    if (opened && r->refused)
        return result;
    Json answer;
    bool answered = opened;
    if (opened) {
        Json params = Json::object();
        params.set("fileName", fileName);
        params.set("content", original);
        params.set("projectHandle", r->handle);
        std::string error;
        if (m.request("transform", std::move(params), answer, error, Clock::now() + std::chrono::minutes(10)) != Mapper::Answer::Good) {
            why = createMessageChain(Diagnostics::The_content_mapper_process_failed_while_handling_the_transform_request);
            m.stop(false);  // the next file gets a new process
            answered = false;
        }
    }
    if (answered) {
        const Offsets offsets(original, m.utf8);
        result.main = impl_->readOutput(m, answer, original, offsets, why, direct);
        for (std::size_t i = 0; result.main && i < answer["supplemental"].items.size(); ++i) {
            auto more = impl_->readOutput(m, answer["supplemental"].items[i], original, offsets, why, direct);
            if (!more) {
                if (!direct.code && startsWith(why.messageText, "Diagnostic directive"))
                    why.next.push_back(createMessageChain(Diagnostics::The_invalid_diagnostic_directive_is_in_supplemental_output_0_returned_by_the_content_mapper, {std::to_string(i)}));
                result.main = nullptr;
                break;
            }
            more->fileName = fileName;
            result.supplemental.push_back(std::move(more));
        }
        const Json& errors = answer["diagnostics"];
        if (result.main && errors.present() && errors.type != Json::Type::Null && !errors.isArray()) {
            why = createMessageChain(Diagnostics::The_content_mapper_returned_an_invalid_transform_response);
            result.main = nullptr;
        }
        for (const Json& d : errors.items) {
            if (!result.main)
                break;
            // A number that is not there counts as 0.
            if (!d["messageText"].isString() || (d["start"].present() && !isOffset(d["start"])) || (d["length"].present() && !isOffset(d["length"])) ||
                (d["code"].present() && !isInt(d["code"])) || d["start"].number + d["length"].number > double(offsets.size())) {
                why = createMessageChain(Diagnostics::The_content_mapper_returned_an_invalid_transform_response);
                result.main = nullptr;
                break;
            }
            MappedText::Error e;
            e.start = offsets(std::size_t(d["start"].number));
            e.length = offsets(std::size_t(d["start"].number + d["length"].number)) - e.start;
            e.code = impl_->foreign(m, d["code"].number);
            e.message = d["messageText"].string;
            result.main->errors.push_back(std::move(e));
        }
    }
    if (result.main) {
        result.main->fileName = fileName;
        return result;
    }
    result.supplemental.clear();
    result.fileErrors.push_back(direct.code ? direct : withChain(Diagnostics::The_content_mapper_0_failed_to_transform_this_file, {m.name}, std::move(why)));
    if (++m.failures == kMostFailures) {
        m.off = true;
        m.stop(true);
        result.programErrors.push_back(createCompilerDiagnostic(Diagnostics::The_content_mapper_0_failed_1_times_and_will_not_be_used,
                                                                {m.name, std::to_string(kMostFailures)}));
    }
    return result;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script

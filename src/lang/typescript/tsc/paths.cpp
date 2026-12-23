// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Paths, the files on the disk, and JSON: what the parts around the checker stand on.
#include "script/internal/tsc/loader.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "script/internal/tsc/utilities.hpp"
#include "sys/fs.hpp"

namespace script {
namespace internal {
namespace tsc {

// ------------------------------------------------------------------ paths ---

bool startsWith(std::string_view text, std::string_view prefix) noexcept
{
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}
bool endsWith(std::string_view text, std::string_view suffix) noexcept
{
    return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

static bool isLetter(char c) noexcept
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

std::size_t getRootLength(std::string_view path)
{
    if (path.empty())
        return 0;
    if (path[0] == '/') {
        if (path.size() == 1 || path[1] != '/')
            return 1;
        const std::size_t p = path.find('/', 2);
        return p == std::string_view::npos ? path.size() : p + 1;
    }
    if (isLetter(path[0]) && path.size() > 1 && path[1] == ':') {
        if (path.size() == 2)
            return 2;
        if (path[2] == '/')
            return 3;
    }
    const std::size_t scheme = path.find("://");
    if (scheme != std::string_view::npos && scheme > 1) {  // "bundled:///libs/lib.dom.d.ts"
        const std::size_t authority = path.find('/', scheme + 3);
        return authority == std::string_view::npos ? path.size() : authority + 1;
    }
    return 0;
}

bool isRootedDiskPath(std::string_view path)
{
    // A URL has a root and is no place on a disk.
    const std::size_t root = getRootLength(path);
    return root > 0 && path.substr(0, root).find("://") == std::string_view::npos;
}

bool pathIsRelative(std::string_view path)
{
    if (path.empty() || path[0] != '.')
        return false;
    const std::size_t dots = path.size() > 1 && path[1] == '.' ? 2 : 1;
    return path.size() == dots || path[dots] == '/' || path[dots] == '\\';
}

bool isNetworkPath(std::string_view path)
{
    return path.size() > 2 && (path[0] == '/' || path[0] == '\\') && (path[1] == '/' || path[1] == '\\');
}

std::string normalizeSlashes(std::string_view path)
{
    std::string s(path);
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

std::vector<std::string> getPathComponents(std::string_view path)
{
    const std::size_t root = getRootLength(path);
    std::vector<std::string> out;
    out.emplace_back(path.substr(0, root));
    std::size_t at = root;
    while (at < path.size()) {
        std::size_t end = path.find('/', at);
        if (end == std::string_view::npos)
            end = path.size();
        out.emplace_back(path.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

std::string getPathFromPathComponents(const std::vector<std::string>& components)
{
    if (components.empty())
        return {};
    std::string out = components[0];
    if (!out.empty() && out.back() != '/')
        out += '/';
    for (std::size_t i = 1; i < components.size(); ++i) {
        if (i > 1)
            out += '/';
        out += components[i];
    }
    return out;
}

std::string normalizePath(std::string_view given)
{
    const std::string path = normalizeSlashes(given);
    // Almost every path is normal already.
    if (path.find("//", getRootLength(path)) == std::string::npos && path.find("/.") == std::string::npos && !startsWith(path, "./") &&
        path != ".")
        return path;
    const std::size_t root = getRootLength(path);
    std::vector<std::string_view> parts;
    std::size_t at = root;
    while (at <= path.size() && at < path.size()) {
        std::size_t end = path.find('/', at);
        if (end == std::string::npos)
            end = path.size();
        const std::string_view part = std::string_view(path).substr(at, end - at);
        at = end + 1;
        if (part.empty() || part == ".")
            continue;
        if (part == ".." && !parts.empty() && parts.back() != "..") {
            parts.pop_back();
            continue;
        }
        if (part == ".." && root > 0)
            continue;
        parts.push_back(part);
    }
    std::string out = path.substr(0, root);
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i)
            out += '/';
        out += parts[i];
    }
    if (!parts.empty() && path.back() == '/')
        out += '/';
    return out;
}

std::string combinePaths(std::string_view base, std::string_view path)
{
    if (path.empty())
        return std::string(base);
    const std::string p = normalizeSlashes(path);
    if (base.empty() || getRootLength(p) != 0)
        return p;
    std::string out(base);
    if (out.back() != '/')
        out += '/';
    return out + p;
}

std::string getNormalizedAbsolutePath(std::string_view path, std::string_view currentDirectory)
{
    std::string full = normalizePath(combinePaths(currentDirectory, path));
    if (full.size() > getRootLength(full) && full.back() == '/')
        full.pop_back();
    return full;
}

std::string removeTrailingSlash(std::string path)
{
    if (path.size() > getRootLength(path) && path.back() == '/')
        path.pop_back();
    return path;
}

std::string getDirectoryPath(std::string_view path)
{
    const std::size_t root = getRootLength(path);
    if (path.size() > root && path.back() == '/')
        path.remove_suffix(1);
    const std::size_t slash = path.rfind('/');
    if (slash == std::string_view::npos)
        return std::string(path.substr(0, root));
    return std::string(path.substr(0, std::max(root, slash)));
}

std::string_view getBaseFileName(std::string_view path)
{
    if (path.size() > getRootLength(path) && path.back() == '/')
        path.remove_suffix(1);
    return path.substr(std::max(getRootLength(path), path.rfind('/') + 1));
}

std::string toFileNameLowerCase(std::string_view path)
{
    std::string out;
    out.reserve(path.size());
    bool ascii = true;
    for (char c : path) {
        ascii = ascii && static_cast<unsigned char>(c) < 0x80;
        out += c >= 'A' && c <= 'Z' ? char(c + 32) : c;
    }
    if (ascii)
        return out;
    // The letters of Latin-1, Greek and Cyrillic, which differ by a fixed step; the rest stays as it is.
    std::string wide;
    for (std::size_t i = 0; i < out.size();) {
        const unsigned char c = static_cast<unsigned char>(out[i]);
        if ((c & 0xE0) != 0xC0 || i + 1 >= out.size()) {
            wide += out[i++];
            continue;
        }
        unsigned u = ((c & 0x1Fu) << 6) | (static_cast<unsigned char>(out[i + 1]) & 0x3Fu);
        if ((u >= 0xC0 && u <= 0xDE && u != 0xD7) || (u >= 0x391 && u <= 0x3A9) || (u >= 0x410 && u <= 0x42F))
            u += 32;
        else if (u >= 0x400 && u <= 0x40F)
            u += 80;
        wide += char(0xC0 | (u >> 6));
        wide += char(0x80 | (u & 0x3F));
        i += 2;
    }
    return wide;
}

bool containsPath(std::string_view parent, std::string_view child, bool caseSensitive)
{
    std::string a = caseSensitive ? std::string(parent) : toFileNameLowerCase(parent);
    const std::string b = caseSensitive ? std::string(child) : toFileNameLowerCase(child);
    if (a.empty() || b.empty())
        return false;
    if (a.back() != '/')
        a += '/';
    return startsWith(b, a) || b.size() + 1 == a.size() ? startsWith(b + "/", a) : false;
}

std::string getRelativePathFromDirectory(std::string_view directory, std::string_view to, bool caseSensitive)
{
    const std::vector<std::string> from = getPathComponents(removeTrailingSlash(std::string(directory)));
    const std::vector<std::string> target = getPathComponents(to);
    const auto equal = [&](const std::string& a, const std::string& b) {
        return caseSensitive ? a == b : toFileNameLowerCase(a) == toFileNameLowerCase(b);
    };
    std::size_t same = 0;
    while (same < from.size() && same < target.size() && equal(from[same], target[same]))
        ++same;
    if (same == 0)
        return std::string(to);
    std::string out;
    for (std::size_t i = same; i < from.size(); ++i)
        out += "../";
    for (std::size_t i = same; i < target.size(); ++i) {
        out += target[i];
        if (i + 1 < target.size())
            out += '/';
    }
    if (same == target.size() && !out.empty())
        out.pop_back();
    return out;
}

bool fileExtensionIs(std::string_view path, std::string_view extension) noexcept
{
    return path.size() > extension.size() && endsWith(path, extension);
}

bool isDeclarationFileName(std::string_view path) noexcept
{
    if (fileExtensionIs(path, ".d.ts") || fileExtensionIs(path, ".d.mts") || fileExtensionIs(path, ".d.cts"))
        return true;
    // "a.d.css.ts": a declaration of a file of another kind
    return fileExtensionIs(path, ".ts") && path.substr(path.rfind('/') + 1).find(".d.") != std::string_view::npos;
}

std::string_view tryGetExtensionFromPath(std::string_view path) noexcept
{
    static constexpr std::string_view kAll[] = {".d.ts", ".d.mts", ".d.cts", ".mjs", ".mts", ".cjs",
                                                ".cts",  ".ts",    ".js",    ".tsx", ".jsx", ".json"};
    for (std::string_view e : kAll)
        if (fileExtensionIs(path, e))
            return e;
    return {};
}

std::string_view removeFileExtension(std::string_view path) noexcept
{
    return path.substr(0, path.size() - tryGetExtensionFromPath(path).size());
}

// ------------------------------------------------------------------ files ---

FileSystem::FileSystem(std::string currentDirectory) : currentDirectory_(removeTrailingSlash(normalizePath(currentDirectory)))
{
#if defined(_WIN32)
    caseSensitive_ = false;
#else
    // The same directory under a name with the other case of its letters: the file system ignores case.
    std::string swapped = currentDirectory_;
    bool letters = false;
    for (char& c : swapped)
        if (isLetter(c)) {
            c = char(c ^ 32);
            letters = true;
        }
    sys::fs::Stat a, b;
    if (letters && sys::fs::stat(currentDirectory_.c_str(), a) == 0 && sys::fs::stat(swapped.c_str(), b) == 0)
        caseSensitive_ = a.ino != b.ino || a.dev != b.dev;
#endif
}

std::string FileSystem::key(std::string_view path) const
{
    return caseSensitive_ ? std::string(path) : toFileNameLowerCase(path);
}

const FileSystem::Directory& FileSystem::directory(const std::string& path)
{
    const std::string k = key(path);
    Shard& shard = shards_[std::hash<std::string>()(k) % kShards];
    {
        std::lock_guard<std::mutex> lock(shard.mutex);
        const auto it = shard.directories.find(k);
        if (it != shard.directories.end())
            return *it->second;
    }
    auto made = std::make_unique<Directory>();
    std::vector<sys::fs::DirEntry> entries;
    if (sys::fs::readDirectory(path.empty() ? "." : path.c_str(), entries) == 0) {
        made->exists = true;
        made->entries.reserve(entries.size());
        for (sys::fs::DirEntry& e : entries) {
            Entry entry;
            entry.directory = e.type == sys::fs::EntryType::Directory;
            entry.symlink = e.type == sys::fs::EntryType::Symlink;
            if (entry.symlink) {
                sys::fs::Stat s;
                if (sys::fs::stat((path + "/" + e.name).c_str(), s) != 0)
                    continue;  // a link to nothing: as if it were not there
                entry.directory = s.isDirectory();
            }
            entry.name = std::move(e.name);
            made->entries.push_back(std::move(entry));
        }
    }
    if (!memory_.empty()) {
        const std::string prefix = k.empty() || k.back() == '/' ? k : k + "/";
        for (const std::string& d : memoryDirectories_)
            if (d == k)
                made->exists = true;
        const auto add = [&](const std::string& full, bool isDirectory) {
            if (!startsWith(full, prefix) || full.find('/', prefix.size()) != std::string::npos || full.size() == prefix.size())
                return;
            const std::string name = full.substr(prefix.size());
            for (const Entry& e : made->entries)
                if (key(e.name) == name)
                    return;
            made->entries.push_back({name, isDirectory, false});
        };
        for (const auto& f : memory_)
            add(f.first, false);
        for (const std::string& d : memoryDirectories_)
            add(d, true);
    }
    std::sort(made->entries.begin(), made->entries.end(), [](const Entry& a, const Entry& b) { return a.name < b.name; });
    for (std::size_t i = 0; i < made->entries.size(); ++i)
        made->index.emplace(key(made->entries[i].name), std::uint32_t(i));
    std::lock_guard<std::mutex> lock(shard.mutex);
    return *shard.directories.emplace(k, std::move(made)).first->second;
}

const FileSystem::Entry* FileSystem::find(const std::string& path)
{
    const std::size_t root = getRootLength(path);
    const std::size_t slash = path.rfind('/');
    if (path.size() <= root)
        return nullptr;
    const std::string parent = slash == std::string::npos ? std::string() : path.substr(0, std::max(root, slash));
    const std::string name = path.substr(std::max(root, slash == std::string::npos ? 0 : slash + 1));
    const Directory& d = directory(parent);
    if (!d.exists || name.empty())
        return nullptr;
    const auto it = d.index.find(key(name));
    return it == d.index.end() ? nullptr : &d.entries[it->second];
}

static bool isAscii(std::string_view s) noexcept
{
    for (char c : s)
        if (static_cast<unsigned char>(c) >= 0x80)
            return false;
    return true;
}

bool FileSystem::fileExists(const std::string& path)
{
    if (const Entry* e = find(path))
        return !e->directory;
    if (alsoExists_ && alsoExists_(path, false))
        return true;
    // macOS keeps names decomposed or as they were given, and finds them either way.
    if (isAscii(path))
        return false;
    sys::fs::Stat s;
    return sys::fs::stat(path.c_str(), s) == 0 && s.isFile();
}

bool FileSystem::directoryExists(const std::string& path)
{
    if (path.size() <= getRootLength(path))
        return directory(path).exists;
    const std::string p = removeTrailingSlash(path);
    if (const Entry* e = find(p))
        return e->directory;
    if (alsoExists_ && alsoExists_(p, true))
        return true;
    if (isAscii(path))
        return false;
    sys::fs::Stat s;
    return sys::fs::stat(p.c_str(), s) == 0 && s.isDirectory();
}

std::string FileSystem::realPath(const std::string& path)
{
    if (path.size() <= getRootLength(path))
        return path;
    Shard& shard = shards_[std::hash<std::string>()(path) % kShards];
    {
        std::lock_guard<std::mutex> lock(shard.mutex);
        const auto it = shard.realPaths.find(path);
        if (it != shard.realPaths.end())
            return it->second;
    }
    std::string real;
    const Entry* e = find(path);
    if (e && !e->symlink) {
        // Only the directories above can be links; they are asked for many files.
        real = combinePaths(realPath(getDirectoryPath(path)), e->name);
    } else if (sys::fs::realPath(path.c_str(), real) != 0) {
        // A file that a build would write: the links above it count.
        real = combinePaths(realPath(getDirectoryPath(path)), getBaseFileName(path));
    } else {
        real = normalizeSlashes(real);
    }
    std::lock_guard<std::mutex> lock(shard.mutex);
    return shard.realPaths.emplace(path, std::move(real)).first->second;
}

static std::string fromUtf16(const std::string& bytes, bool bigEndian)
{
    std::string out;
    const auto unit = [&](std::size_t i) {
        const unsigned a = static_cast<unsigned char>(bytes[i]), b = static_cast<unsigned char>(bytes[i + 1]);
        return bigEndian ? (a << 8) | b : (b << 8) | a;
    };
    for (std::size_t i = 2; i + 1 < bytes.size(); i += 2) {
        unsigned c = unit(i);
        if (c >= 0xD800 && c < 0xDC00 && i + 3 < bytes.size()) {
            const unsigned low = unit(i + 2);
            if (low >= 0xDC00 && low < 0xE000) {
                c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
                i += 2;
            }
        }
        if (c < 0x80) {
            out += char(c);
        } else if (c < 0x800) {
            out += char(0xC0 | (c >> 6));
            out += char(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += char(0xE0 | (c >> 12));
            out += char(0x80 | ((c >> 6) & 0x3F));
            out += char(0x80 | (c & 0x3F));
        } else {
            out += char(0xF0 | (c >> 18));
            out += char(0x80 | ((c >> 12) & 0x3F));
            out += char(0x80 | ((c >> 6) & 0x3F));
            out += char(0x80 | (c & 0x3F));
        }
    }
    return out;
}

bool FileSystem::readFile(const std::string& path, std::string& out)
{
    out.clear();
    if (!memory_.empty()) {
        const auto it = memory_.find(key(path));
        if (it != memory_.end()) {
            out = it->second;
            return true;
        }
    }
    if (sys::fs::readFile(path.c_str(), out) != 0)
        return false;
    {
        std::lock_guard<std::mutex> lock(readMutex_);
        read_.push_back(path);
    }
    if (out.size() >= 2 && ((out[0] == '\xFF' && out[1] == '\xFE') || (out[0] == '\xFE' && out[1] == '\xFF')))
        out = fromUtf16(out, out[0] == '\xFE');
    return true;
}

void FileSystem::addFile(const std::string& path, std::string text)
{
    memory_[key(path)] = std::move(text);
    for (std::string d = getDirectoryPath(path);; d = getDirectoryPath(d)) {
        if (!memoryDirectories_.insert(key(d)).second || d.size() <= getRootLength(d))
            break;
    }
}

std::vector<std::string> FileSystem::readFiles()
{
    std::lock_guard<std::mutex> lock(readMutex_);
    return read_;
}

// ------------------------------------------------------------------- JSON ---

const Json& Json::operator[](std::string_view name) const noexcept
{
    static const Json kAbsent;
    for (const auto& m : members)
        if (m.first == name)
            return m.second;
    return kAbsent;
}

Json& Json::set(std::string name, Json value)
{
    type = Type::Object;
    for (auto& m : members)
        if (m.first == name)
            return m.second = std::move(value);
    members.emplace_back(std::move(name), std::move(value));
    return members.back().second;
}

namespace {

class JsonReader
{
public:
    explicit JsonReader(std::string_view text) : text_(text) {}
    bool run(Json& out)
    {
        if (!value(out, 0))
            return false;
        blanks();
        return at_ == text_.size();
    }

private:
    void blanks()
    {
        while (at_ < text_.size() && (text_[at_] == ' ' || text_[at_] == '\t' || text_[at_] == '\n' || text_[at_] == '\r'))
            ++at_;
    }
    bool take(char c)
    {
        blanks();
        if (at_ >= text_.size() || text_[at_] != c)
            return false;
        ++at_;
        return true;
    }
    bool word(std::string_view w)
    {
        if (text_.compare(at_, w.size(), w) != 0)
            return false;
        at_ += w.size();
        return true;
    }
    int hex4()
    {
        if (at_ + 4 > text_.size())
            return -1;
        int v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = text_[at_++];
            const int d = c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1;
            if (d < 0)
                return -1;
            v = v * 16 + d;
        }
        return v;
    }
    bool stringValue(std::string& out)
    {
        ++at_;
        while (at_ < text_.size()) {
            const char c = text_[at_++];
            if (c == '"')
                return true;
            if (static_cast<unsigned char>(c) < 0x20)
                return false;
            if (c != '\\') {
                out += c;
                continue;
            }
            if (at_ >= text_.size())
                return false;
            switch (text_[at_++]) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                int u = hex4();
                if (u < 0)
                    return false;
                unsigned code = unsigned(u);
                if (code >= 0xD800 && code < 0xDC00 && text_.compare(at_, 2, "\\u") == 0) {
                    const std::size_t back = at_;
                    at_ += 2;
                    const int low = hex4();
                    if (low >= 0xDC00 && low < 0xE000)
                        code = 0x10000 + ((code - 0xD800) << 10) + unsigned(low - 0xDC00);
                    else
                        at_ = back;
                }
                if (code < 0x80) {
                    out += char(code);
                } else if (code < 0x800) {
                    out += char(0xC0 | (code >> 6));
                    out += char(0x80 | (code & 0x3F));
                } else if (code < 0x10000) {
                    out += char(0xE0 | (code >> 12));
                    out += char(0x80 | ((code >> 6) & 0x3F));
                    out += char(0x80 | (code & 0x3F));
                } else {
                    out += char(0xF0 | (code >> 18));
                    out += char(0x80 | ((code >> 12) & 0x3F));
                    out += char(0x80 | ((code >> 6) & 0x3F));
                    out += char(0x80 | (code & 0x3F));
                }
                break;
            }
            default: return false;
            }
        }
        return false;
    }
    bool numberValue(double& out)
    {
        const std::size_t start = at_;
        const auto digits = [&] {
            const std::size_t from = at_;
            while (at_ < text_.size() && text_[at_] >= '0' && text_[at_] <= '9')
                ++at_;
            return at_ - from;
        };
        if (text_[at_] == '-')
            ++at_;
        const std::size_t first = at_;
        const std::size_t whole = digits();
        if (whole == 0 || (whole > 1 && text_[first] == '0'))
            return false;
        if (at_ < text_.size() && text_[at_] == '.') {
            ++at_;
            if (digits() == 0)
                return false;
        }
        if (at_ < text_.size() && (text_[at_] | 32) == 'e') {
            ++at_;
            if (at_ < text_.size() && (text_[at_] == '+' || text_[at_] == '-'))
                ++at_;
            if (digits() == 0)
                return false;
        }
        out = stringToNumber(text_.substr(start, at_ - start));
        return true;
    }
    bool value(Json& out, int depth)
    {
        blanks();
        if (at_ >= text_.size() || depth > 500)
            return false;
        switch (text_[at_]) {
        case '{':
            ++at_;
            out.type = Json::Type::Object;
            if (take('}'))
                return true;
            for (;;) {
                blanks();
                std::string name;
                Json member;
                if (at_ >= text_.size() || text_[at_] != '"' || !stringValue(name) || !take(':') || !value(member, depth + 1))
                    return false;
                out.set(std::move(name), std::move(member));
                if (take('}'))
                    return true;
                if (!take(','))
                    return false;
            }
        case '[':
            ++at_;
            out.type = Json::Type::Array;
            if (take(']'))
                return true;
            for (;;) {
                Json item;
                if (!value(item, depth + 1))
                    return false;
                out.items.push_back(std::move(item));
                if (take(']'))
                    return true;
                if (!take(','))
                    return false;
            }
        case '"':
            out.type = Json::Type::String;
            return stringValue(out.string);
        case 't':
            out.type = Json::Type::Bool;
            out.boolean = true;
            return word("true");
        case 'f':
            out.type = Json::Type::Bool;
            return word("false");
        case 'n':
            out.type = Json::Type::Null;
            return word("null");
        default:
            if (text_[at_] != '-' && (text_[at_] < '0' || text_[at_] > '9'))
                return false;
            out.type = Json::Type::Number;
            return numberValue(out.number);
        }
    }

    std::string_view text_;
    std::size_t at_ = 0;
};

void writeJsonString(std::string& out, std::string_view s)
{
    static const char kHex[] = "0123456789abcdef";
    out += '"';
    for (char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                out += "\\u00";
                out += kHex[(c >> 4) & 15];
                out += kHex[c & 15];
            } else {
                out += c;
            }
        }
    }
    out += '"';
}

void writeJsonTo(std::string& out, const Json& v)
{
    bool first = true;
    switch (v.type) {
    case Json::Type::Absent:
    case Json::Type::Null: out += "null"; break;
    case Json::Type::Bool: out += v.boolean ? "true" : "false"; break;
    case Json::Type::Number: out += std::isfinite(v.number) ? numberToString(v.number) : "null"; break;
    case Json::Type::String: writeJsonString(out, v.string); break;
    case Json::Type::Array:
        out += '[';
        for (const Json& item : v.items) {
            if (!first)
                out += ',';
            first = false;
            writeJsonTo(out, item);
        }
        out += ']';
        break;
    case Json::Type::Object:
        out += '{';
        for (const auto& m : v.members) {
            if (!m.second.present())
                continue;
            if (!first)
                out += ',';
            first = false;
            writeJsonString(out, m.first);
            out += ':';
            writeJsonTo(out, m.second);
        }
        out += '}';
        break;
    }
}

}  // namespace

bool parseJson(std::string_view text, Json& out)
{
    if (startsWith(text, "\xEF\xBB\xBF"))
        text.remove_prefix(3);
    Json value;
    if (!JsonReader(text).run(value))
        return false;
    out = std::move(value);
    return true;
}

std::string writeJson(const Json& value)
{
    std::string out;
    writeJsonTo(out, value);
    return out;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script

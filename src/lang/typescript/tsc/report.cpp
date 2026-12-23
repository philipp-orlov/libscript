// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Errors as text: one line for each, the way of "tsc --pretty", the way a runtime prints them, blocks for programs that read
// them, and commands of GitHub Actions.
#include <algorithm>

#include "script/internal/tsc/loader.hpp"
#include "script/internal/tsc/utilities.hpp"

namespace script {
namespace internal {
namespace tsc {

PoolVector<std::uint32_t> computeLineStarts(std::string_view text)
{
    PoolVector<std::uint32_t> starts = {0};
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n')
            ++i;
        else if (c == '\xE2' && i + 2 < text.size() && text[i + 1] == '\x80' && (text[i + 2] == '\xA8' || text[i + 2] == '\xA9'))
            i += 2;
        else if (c != '\n' && c != '\r')
            continue;
        starts.push_back(std::uint32_t(i + 1));
    }
    return starts;
}

namespace {

/// The length in UTF-16 units, which is how TypeScript counts columns.
std::uint32_t utf16Length(std::string_view text)
{
    std::uint32_t n = 0;
    for (const char c : text) {
        const unsigned char b = static_cast<unsigned char>(c);
        n += (b & 0xC0) == 0x80 ? 0 : b >= 0xF0 ? 2 : 1;
    }
    return n;
}

struct Position
{
    std::uint32_t line = 0, column = 0;
};
Position positionOf(std::string_view text, const PoolVector<std::uint32_t>& lineStarts, std::uint32_t at)
{
    Position p;
    if (lineStarts.empty())
        return p;
    at = std::min(at, std::uint32_t(text.size()));
    p.line = std::uint32_t(std::upper_bound(lineStarts.begin(), lineStarts.end(), at) - lineStarts.begin()) - 1;
    p.column = utf16Length(text.substr(lineStarts[p.line], at - lineStarts[p.line]));
    return p;
}

/// A line without its end, with a blank for each tab: the marks below it stand under the right letters.
std::string lineOf(const DiagnosticPlace& p, std::uint32_t line)
{
    const PoolVector<std::uint32_t>& starts = *p.lineStarts;
    if (line >= starts.size())
        return {};
    const std::size_t end = line + 1 < starts.size() ? starts[line + 1] : p.text.size();
    std::string s(p.text.substr(starts[line], end - starts[line]));
    while (!s.empty() && (std::isspace(static_cast<unsigned char>(s.back())) || endsWith(s, "\xE2\x80\xA8") || endsWith(s, "\xE2\x80\xA9")))
        s.resize(s.size() - (static_cast<unsigned char>(s.back()) >= 0x80 ? 3 : 1));
    std::replace(s.begin(), s.end(), '\t', ' ');
    return s;
}

std::string right(std::string s, std::size_t width) { return s.size() < width ? std::string(width - s.size(), ' ') + s : s; }

const char* categoryName(Category c)
{
    return c == Category::Error ? "error" : c == Category::Warning ? "warning" : c == Category::Suggestion ? "suggestion" : "message";
}

void replaceAll(std::string& s, std::string_view from, std::string_view to)
{
    for (std::size_t at = 0; (at = s.find(from, at)) != std::string::npos; at += to.size())
        s.replace(at, from.size(), to);
}

class Printer
{
public:
    Printer(const Program* program, const ReportOptions& options) : program_(program), options_(options) {}

    std::string plain(const std::vector<Diagnostic>& all)
    {
        for (const Diagnostic& d : all) {
            const DiagnosticPlace p = placeOfDiagnostic(program_, d);
            if (p.inFile)
                add(shown(p.fileName), "(", std::to_string(p.line + 1), ",", std::to_string(p.column + 1), "): ");
            add(categoryName(d.category), " ", codeOfDiagnostic(program_, d), ": ", flattenDiagnosticMessageText(d), "\n");
        }
        return std::move(out_);
    }

    // ---- tsc --pretty ----

    std::string tsc(const std::vector<Diagnostic>& all)
    {
        for (std::size_t i = 0; i < all.size(); ++i) {
            const Diagnostic& d = all[i];
            const DiagnosticPlace p = placeOfDiagnostic(program_, d);
            const char* const color = d.category == Category::Error ? "91" : d.category == Category::Warning ? "93" : "94";
            if (i)
                add("\n");
            if (p.inFile) {
                tscLocation(p);
                add(" - ");
            }
            add(paint(color, categoryName(d.category)), paint("90", " " + codeOfDiagnostic(program_, d) + ": "), flattenDiagnosticMessageText(d));
            if (p.inFile) {
                add("\n");
                tscSource(p, color, "");
                add("\n");
            }
            for (const Diagnostic& r : d.relatedInformation) {
                const DiagnosticPlace rp = placeOfDiagnostic(program_, r);
                if (rp.inFile) {
                    add("\n  ");
                    tscLocation(rp);
                    add(" - ", flattenDiagnosticMessageText(r));
                    tscSource(rp, "96", "    ");
                }
                add("\n");
            }
        }
        return std::move(out_);
    }

    std::string tscSummary(const std::vector<Diagnostic>& all)
    {
        struct FileErrors
        {
            std::string name;
            std::uint32_t line;
            std::size_t count;
        };
        std::vector<FileErrors> files;
        std::size_t total = 0;
        bool withoutFile = false;
        for (const Diagnostic& d : all) {
            if (d.category != Category::Error)
                continue;
            ++total;
            const DiagnosticPlace p = placeOfDiagnostic(program_, d);
            if (!p.inFile) {
                withoutFile = true;
                continue;
            }
            const auto known = std::find_if(files.begin(), files.end(), [&](const FileErrors& f) { return f.name == p.fileName; });
            if (known == files.end())
                files.push_back({p.fileName, p.line + 1, 1});
            else
                ++known->count;
        }
        if (total == 0)
            return {};
        const auto place = [&](const FileErrors& f) { return shown(f.name) + paint("90", ":" + std::to_string(f.line)); };
        const std::string count = std::to_string(total);
        add("\n\n");
        if (total == 1)
            add(withoutFile ? "Found 1 error." : "Found 1 error in " + place(files[0]));
        else if (files.empty())
            add("Found " + count + " errors.");
        else if (files.size() == 1)
            add("Found " + count + " errors in the same file, starting at: " + place(files[0]));
        else
            add("Found " + count + " errors in " + std::to_string(files.size()) + " files.");
        add("\n\n");
        if (files.size() > 1) {
            std::size_t most = 0;
            for (const FileErrors& f : files)
                most = std::max(most, f.count);
            const std::size_t width = std::max<std::size_t>(6, std::to_string(most).size());
            add(std::string(width - 6, ' '), "Errors  Files\n");
            for (const FileErrors& f : files)
                add(right(std::to_string(f.count), width), "  ", place(f), "\n");
            add("\n");
        }
        return std::move(out_);
    }

    // ---- as a runtime prints an error ----

    std::string pretty(const std::vector<Diagnostic>& all)
    {
        for (const auto& g : grouped(all)) {
            prettyError(*g[0], g.size() > 1 ? &g : nullptr);
            add("\n");
        }
        return std::move(out_);
    }
    /// Of more than 50 errors, those that say the same are one group. The largest group comes first.
    std::vector<std::vector<const Diagnostic*>> grouped(const std::vector<Diagnostic>& all) const
    {
        std::vector<std::vector<const Diagnostic*>> groups;
        if (all.size() <= 50 || options_.all) {
            for (const Diagnostic& d : all)
                groups.push_back({&d});
            return groups;
        }
        std::unordered_map<std::string, std::size_t> byText;
        for (const Diagnostic& d : all) {
            const auto known = byText.emplace(codeOfDiagnostic(program_, d) + flattenDiagnosticMessageText(d), groups.size());
            if (known.second)
                groups.emplace_back();
            groups[known.first->second].push_back(&d);
        }
        std::stable_sort(groups.begin(), groups.end(), [](const auto& a, const auto& b) { return a.size() > b.size(); });
        return groups;
    }

    // ---- for programs ----

    std::string agent(const std::vector<Diagnostic>& all)
    {
        for (const auto& same : grouped(all)) {
            const Diagnostic& d = *same[0];
            const DiagnosticPlace p = placeOfDiagnostic(program_, d);
            add("<error");
            attributes(p);
            add(" code=\"", codeOfDiagnostic(program_, d), "\"", same.size() > 1 ? " times=\"" + std::to_string(same.size()) + "\"" : "", ">\n",
                flattenDiagnosticMessageText(d), "\n");
            if (p.inFile && p.lineStarts && !p.text.empty()) {
                add("<source>\n");
                std::uint32_t last = std::min(p.line + 2, std::uint32_t(p.lineStarts->size()) - 1);
                while (last > p.line && lineOf(p, last).empty())
                    --last;
                const std::size_t gutter = std::to_string(last + 1).size();
                for (std::uint32_t line = firstLine(p, 3); line <= last; ++line) {
                    const std::string text = lineOf(p, line);
                    sourceLine(line, text, gutter);
                    if (line == p.line) {
                        const std::uint32_t end = p.endLine == p.line ? p.endColumn : utf16Length(text);
                        add(std::string(gutter + 3 + p.column, ' '), std::string(std::max(end, p.column + 1) - p.column, '^'), "\n");
                    }
                }
                add("</source>\n");
            }
            for (const Diagnostic& r : d.relatedInformation) {
                add("<related");
                attributes(placeOfDiagnostic(program_, r));
                add(">", flattenDiagnosticMessageText(r), "</related>\n");
            }
            if (same.size() > 1 && p.inFile) {
                add("<also>");
                for (std::size_t i = 1; i < same.size() && i <= 10; ++i) {
                    const DiagnosticPlace at = placeOfDiagnostic(program_, *same[i]);
                    add(i > 1 ? " " : "", shown(at.fileName), ":", std::to_string(at.line + 1), ":", std::to_string(at.column + 1));
                }
                add(same.size() > 11 ? " and " + std::to_string(same.size() - 11) + " more" : "", "</also>\n");
            }
            add("</error>\n");
        }
        return std::move(out_);
    }

    std::string annotations(const std::vector<Diagnostic>& all)
    {
        const auto escape = [](std::string s, bool property) {
            replaceAll(s, "%", "%25");
            replaceAll(s, "\r", "%0D");
            replaceAll(s, "\n", "%0A");
            if (property) {
                replaceAll(s, ":", "%3A");
                replaceAll(s, ",", "%2C");
            }
            return s;
        };
        for (const Diagnostic& d : all) {
            const DiagnosticPlace p = placeOfDiagnostic(program_, d);
            add("::error ");
            if (p.inFile)
                add("file=", escape(shown(p.fileName), true), ",line=", std::to_string(p.line + 1), ",col=", std::to_string(p.column + 1), ",endLine=",
                    std::to_string(p.endLine + 1), ",endColumn=", std::to_string(p.endColumn + 1), ",");
            add("title=", codeOfDiagnostic(program_, d), "::", escape(flattenDiagnosticMessageText(d), false), "\n");
        }
        return std::move(out_);
    }

private:
    template <class... T>
    void add(const T&... parts)
    {
        (out_.append(parts), ...);
    }
    std::string paint(const char* color, const std::string& text) const
    {
        return options_.colors ? std::string("\x1b[") + color + "m" + text + "\x1b[0m" : text;
    }
    std::string shown(const std::string& fileName) const
    {
        return getRelativePathFromDirectory(options_.currentDirectory, fileName, options_.caseSensitive);
    }

    void tscLocation(const DiagnosticPlace& p)
    {
        add(paint("96", shown(p.fileName)), ":", paint("93", std::to_string(p.line + 1)), ":", paint("93", std::to_string(p.column + 1)));
    }
    void tscSource(const DiagnosticPlace& p, const char* color, const char* indent)
    {
        const std::uint32_t first = p.line, last = p.endLine;
        const std::uint32_t lastColumn = p.length ? p.endColumn : p.endColumn + 1;
        const bool cut = last - first >= 4;
        std::size_t gutter = std::to_string(last + 1).size();
        if (cut)
            gutter = std::max<std::size_t>(gutter, 3);
        for (std::uint32_t i = first; i <= last; ++i) {
            add("\n");
            if (cut && first + 1 < i && i < last - 1) {
                add(indent, paint("7", right("...", gutter)), " \n");
                i = last - 1;
            }
            const std::string text = p.lineStarts ? lineOf(p, i) : std::string();
            const std::uint32_t length = utf16Length(text);
            add(indent, paint("7", right(std::to_string(i + 1), gutter)), " ", text, "\n");
            const std::uint32_t from = i == first ? p.column : 0;
            const std::uint32_t to = i == last ? lastColumn : length;
            add(indent, paint("7", std::string(gutter, ' ')), " ",
                paint(color, std::string(from, ' ') + std::string(to > from ? to - from : 0, '~')));
        }
    }

    /// So many lines before the error, without the empty ones at the start.
    static std::uint32_t firstLine(const DiagnosticPlace& p, std::uint32_t before)
    {
        std::uint32_t line = p.line - std::min(p.line, before);
        while (line < p.line && lineOf(p, line).empty())
            ++line;
        return line;
    }
    void sourceLine(std::uint32_t line, const std::string& text, std::size_t gutter, bool ofError = false)
    {
        add(paint(ofError ? "1" : "2", right(std::to_string(line + 1), gutter) + " | "), text, "\n");
    }
    void prettySource(const DiagnosticPlace& p, std::uint32_t before, const char* color)
    {
        if (!p.inFile || !p.lineStarts || p.text.empty())
            return;
        const std::size_t gutter = std::to_string(p.line + 1).size();
        for (std::uint32_t line = firstLine(p, before); line <= p.line; ++line)
            sourceLine(line, lineOf(p, line), gutter, line == p.line);
        add(std::string(gutter + 3 + p.column, ' '), paint(color, "^"), "\n");
    }
    std::string prettyPlace(const DiagnosticPlace& p) const
    {
        return paint("2", "at ") + paint("36", shown(p.fileName)) + paint("2", ":") + paint("33", std::to_string(p.line + 1)) + paint("2", ":") +
               paint("33", std::to_string(p.column + 1)) + "\n";
    }
    void prettyError(const Diagnostic& d, const std::vector<const Diagnostic*>* same)
    {
        const DiagnosticPlace p = placeOfDiagnostic(program_, d);
        prettySource(p, 2, "31");
        add(paint("31", categoryName(d.category)), paint("2", ":"), " ", paint("1", codeOfDiagnostic(program_, d) + ": " + flattenDiagnosticMessageText(d)), "\n");
        if (p.inFile)
            add("    ", prettyPlace(p));
        if (same) {
            struct InFile
            {
                std::string name;
                std::uint32_t line;
                std::size_t count;
            };
            std::vector<InFile> files;
            for (const Diagnostic* one : *same) {
                const DiagnosticPlace at = placeOfDiagnostic(program_, *one);
                if (!at.inFile)
                    continue;
                if (files.empty() || files.back().name != at.fileName)
                    files.push_back({at.fileName, at.line + 1, 1});
                else
                    ++files.back().count;
            }
            std::stable_sort(files.begin(), files.end(), [](const InFile& a, const InFile& b) { return a.count > b.count; });
            add("    ", paint("1;33", std::to_string(same->size()) + " times"),
                paint("2", " in " + std::to_string(files.size()) + (files.size() == 1 ? " file" : " files")), "\n");
            const std::size_t width = files.empty() ? 0 : std::to_string(files[0].count).size();
            for (const InFile& f : files)
                add("      ", right(std::to_string(f.count), width), "  ", paint("36", shown(f.name)), paint("2", ":" + std::to_string(f.line)), "\n");
        }
        for (const Diagnostic& r : d.relatedInformation) {
            const DiagnosticPlace rp = placeOfDiagnostic(program_, r);
            add("\n");
            prettySource(rp, 0, "34");
            add(paint("34", "note"), paint("2", ":"), " ", flattenDiagnosticMessageText(r), "\n");
            if (rp.inFile)
                add("   ", prettyPlace(rp));
        }
    }

    void attributes(const DiagnosticPlace& p)
    {
        if (!p.inFile)
            return;
        std::string name = shown(p.fileName);
        replaceAll(name, "&", "&amp;");
        replaceAll(name, "\"", "&quot;");
        add(" file=\"", name, "\" line=\"", std::to_string(p.line + 1), "\" column=\"", std::to_string(p.column + 1), "\"");
    }

    const Program* program_;
    const ReportOptions& options_;
    std::string out_;
};

}  // namespace

DiagnosticPlace placeOfDiagnostic(const Program* program, const Diagnostic& d)
{
    DiagnosticPlace p;
    if (!d.file)
        return p;
    p.inFile = true;
    p.fileName = d.file->fileName;
    p.text = d.file->text;
    p.lineStarts = &d.file->lineStarts;
    p.start = d.start;
    p.length = d.length;
    const Program::Loader::FileInfo* info = program && program->loader ? program->loader->find(d.file) : nullptr;
    if (info && info->mapped) {
        const MappedText& m = *info->mapped;
        p.fileName = m.fileName;
        // (The errors that a mapper writes are about its own file from the start.)
        if (d.code < 0 || m.toOriginal(d.start, d.length, p.start, p.length)) {
            p.text = m.original;
            p.lineStarts = &m.lineStarts;
        } else {
            p.start = d.start;
            p.length = d.length;
        }
    }
    const Position from = positionOf(p.text, *p.lineStarts, p.start);
    const Position to = positionOf(p.text, *p.lineStarts, p.start + p.length);
    p.line = from.line;
    p.column = from.column;
    p.endLine = to.line;
    p.endColumn = to.column;
    return p;
}

std::string codeOfDiagnostic(const Program* program, const Diagnostic& d)
{
    if (d.code < 0 && program && program->loader && program->loader->mappers)
        return program->loader->mappers->foreignCode(d.code);
    return "TS" + std::to_string(d.code);
}

std::string formatDiagnostics(const Program* program, const std::vector<Diagnostic>& diagnostics, const ReportOptions& options)
{
    Printer printer(program, options);
    switch (options.format) {
    case ReportFormat::Plain: break;
    case ReportFormat::Pretty: return printer.pretty(diagnostics);
    case ReportFormat::Tsc: return printer.tsc(diagnostics);
    case ReportFormat::Agent: return printer.agent(diagnostics);
    }
    return printer.plain(diagnostics);
}

std::string formatAnnotations(const Program* program, const std::vector<Diagnostic>& diagnostics, const ReportOptions& options)
{
    return Printer(program, options).annotations(diagnostics);
}

std::string formatTscSummary(const Program* program, const std::vector<Diagnostic>& diagnostics, const ReportOptions& options)
{
    return Printer(program, options).tscSummary(diagnostics);
}

}  // namespace tsc
}  // namespace internal
}  // namespace script

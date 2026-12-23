// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// How a file would import another one: the names that a declaration file writes in import("...").
#pragma once

#include <map>

#include "script/internal/tsc/loader.hpp"

namespace script {
namespace internal {
namespace tsc {

/// Directories that symbolic links lead to: the links, by the real directory as a key (TypeScript's KnownSymlinks).
class KnownSymlinks
{
public:
    explicit KnownSymlinks(FileSystem& fs) : fs_(fs) {}
    void addFromResolution(const ResolvedModule& resolved);
    /// Null when no link leads there.
    const std::vector<std::string>* linksTo(const std::string& directory) const;

private:
    FileSystem& fs_;
    std::unordered_map<std::string, std::vector<std::string>> links_;
};

/// The specifiers with which one file can name other modules.
class ModuleSpecifiers
{
public:
    ModuleSpecifiers(const Program& program, const SourceFile& from);
    /// For the symbol of a module: "foo", "../b", "foo/lib/x.js". "mode": of the import, instead of the one the file has.
    const std::string& ofModule(const Symbol* module, ModuleFormat mode = ModuleFormat::None);

private:
    enum class Ending : std::uint8_t { Minimal, Index, Js, Ts };
    struct ModulePath
    {
        std::string path;
        bool isRedirect = false;
        bool isInNodeModules = false;
    };
    std::string compute(const Symbol* module, ModuleFormat mode);
    void prepare();
    std::vector<ModulePath> getAllModulePaths(const SourceFile& target) const;
    std::string existingSpecifier(const std::vector<ModulePath>& paths, const SourceFile& target, ModuleFormat mode) const;
    std::vector<Ending> allowedEndings(ModuleFormat mode) const;
    Ending preferredEnding(ModuleFormat mode) const;
    std::string jsExtension(std::string_view fileName) const;
    std::string processEnding(const std::string& fileName, const std::vector<Ending>& endings, const std::string* directory = nullptr) const;
    std::string nameAsNodeModule(const ModulePath& path, ModuleFormat mode) const;
    std::string nameFromExports(const std::string& target, const std::string& directory, const std::string& name, const Json& exports,
                                const std::vector<std::string>& conditions, char kind) const;
    std::string nameFromPaths(const std::string& relative, const std::vector<std::pair<std::string, std::vector<std::string>>>& paths,
                              const std::vector<Ending>& endings, const std::string& base) const;
    std::string localSpecifier(const ModulePath& path, ModuleFormat mode, bool pathsOnly) const;

    const Program& program_;
    const SourceFile& from_;
    const CompilerOptions& options_;
    Resolver& resolver_;
    FileSystem& fs_;
    const std::string directory_;
    const ModuleFormat defaultMode_;
    const bool nodeNext_;
    std::unique_ptr<KnownSymlinks> ownSymlinks_;  ///< to the dependencies of the package; made when the first name is asked for
    std::map<std::pair<const Symbol*, ModuleFormat>, std::string> names_;
};

}  // namespace tsc
}  // namespace internal
}  // namespace script

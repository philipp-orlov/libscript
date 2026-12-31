// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Type checks TypeScript as "tsc" of TypeScript 7.1 does: a whole command line, and a call for a program that wants to know
// whether its entry points are free of type errors before it runs them.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace script {

/// The text of a library file of TypeScript, "lib.dom.d.ts"; empty when there is none of that name.
std::string typecheckLibrary(std::string_view name);
/// The same where the program has it, with no copy.
std::string_view typecheckLibraryView(std::string_view name) noexcept;

/// What a check needs to know about the program it is part of.
struct TypeCheckHost
{
    std::string commandName = "bun";  ///< for notes that name a command
    std::string version;              ///< saved results of an incremental check are used by the same version only
    std::string currentDirectory;     ///< empty: that of the process
    std::function<void(std::string_view)> out, err;  ///< empty: standard output and standard error
    bool terminal = false;            ///< "out" is a terminal: errors are shown with their source
    bool colors = false;
    bool tscPretty = false;           ///< "--pretty" looks as in tsc
    std::function<std::string(const char* name)> environment;     ///< empty: that of the process
    std::string runtimeProgram;       ///< runs the content mappers whose command is "node" when there is no Node.js
    unsigned threads = 0;             ///< 0: one for each core
    bool processEnds = false;         ///< after "typeCheckCommand": it does not free its memory
    std::function<std::string(std::string_view name)> libFile;    ///< empty: typecheckLibrary
};

/// "bun check": "args" are those after "check". The answer is the exit code.
int typeCheckCommand(const std::vector<std::string>& args, const TypeCheckHost& host);

struct TypeCheckSource
{
    std::string fileName;  ///< absolute, or relative to the current directory: "[eval]" too
    std::string text;
};

/// "--check" of another command.
struct TypeCheckRequest
{
    std::vector<std::string> entries;          ///< files to start from; of an HTML file, its local scripts
    std::vector<TypeCheckSource> sources;      ///< files whose text is not the one on the disk
    bool wholeProject = false;                 ///< what "bun check" checks; "entries" are not looked at
    std::string tsconfig;                      ///< for all entries, instead of the nearest one of each
    std::vector<std::string> conditions;       ///< more conditions of "exports" in package.json
    std::vector<std::pair<std::string, std::string>> loaders;  ///< {".js", "ts"}: how files outside of node_modules are read
    bool runExternalCode = false;              ///< content mappers may run
    bool print = true;                         ///< the errors, and how many there are
    const std::atomic<bool>* cancel = nullptr; ///< another thread sets it to stop the check
};

struct TypeCheckError
{
    std::string file;                          ///< absolute; empty: about no file
    std::uint32_t line = 0, column = 0, endLine = 0, endColumn = 0;  ///< from 1; columns count UTF-16 units
    std::string lineText;
    std::string code;                          ///< "TS2322"
    std::string message;
    std::vector<TypeCheckError> related;
};

struct TypeCheckResult
{
    bool ok = false;                           ///< no errors, and not canceled
    bool canceled = false;
    std::vector<TypeCheckError> errors;
    std::vector<std::string> files;            ///< everything that was read, tsconfig.json too: a change of one may change the result
    std::size_t checkedFiles = 0;
};

TypeCheckResult typeCheck(const TypeCheckRequest& request, const TypeCheckHost& host);

}  // namespace script

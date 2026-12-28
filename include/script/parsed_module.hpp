// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// A JavaScript module read ahead of its use, by any thread: a host that knows which files a program is about to load has them
// parsed while the program's thread is at others.
#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace script {

class ParsedModule;
struct ModuleInfo;
namespace internal {
struct ContextImpl;
struct CompiledUnit;
namespace vm {
std::shared_ptr<CompiledUnit> compileParsedModule(ContextImpl& ctx, ParsedModule& module, ModuleInfo& info);
}
}  // namespace internal

/// What `Context::compileModule` does of a source before it needs the context. Made on one thread, it can be used on another.
class ParsedModule
{
public:
    /// As `Context::compileModule(source, name, info, scriptParams, Language::JavaScript)` with a new `ModuleInfo`.
    ParsedModule(std::string source, std::string name, const std::vector<std::string>& scriptParams);
    ~ParsedModule();
    ParsedModule(ParsedModule&&) noexcept;
    ParsedModule& operator=(ParsedModule&&) noexcept;

    /// False: the source has an error. `Context::compileModule` of the source tells it.
    explicit operator bool() const noexcept;
    std::string_view source() const noexcept;
    /// What it is sure to ask for when it runs: the specifiers of its imports, or the texts that its code outside functions
    /// calls `require` with.
    std::vector<std::string> needs() const;

private:
    friend std::shared_ptr<internal::CompiledUnit> internal::vm::compileParsedModule(internal::ContextImpl&, ParsedModule&, ModuleInfo&);
    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace script

// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Every snippet in this directory is Lua: a Context whose default language
// says so.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "script/script.hpp"

namespace lua {

using script::CallInfo;
using script::Error;
using script::ErrorCode;
using script::Exception;
using script::Type;
using script::Value;
template <class T>
using Class = script::Class<T>;

struct Context : script::Context
{
    Context() : Context(Options{}) {}
    explicit Context(Options options) : script::Context(withLanguage(options)) {}

    static Options withLanguage(Options options)
    {
        options.language = script::Language::Lua;
        return options;
    }
};

/// A Value belongs to its Context, so the contexts the tests make are kept alive until the process ends.
inline Value run(const char* source)
{
    static std::vector<std::unique_ptr<Context>> contexts;
    contexts.push_back(std::make_unique<Context>());
    return contexts.back()->eval(source, "<test>");
}

/// What the source prints.
inline std::string output(const char* source, script::Context::Options options = {})
{
    Context ctx(options);
    std::string out;
    ctx.setPrintHandler([&out](std::string_view text, bool) { out += text; });
    ctx.eval(source, "<test>");
    return out;
}

inline std::string text(const char* source)
{
    return run(source).toString();
}

inline double num(const char* source)
{
    return run(source).toDouble();
}

}  // namespace lua

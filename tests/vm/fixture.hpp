// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// A context with the vm core's runtime, and the little helpers the object-model tests share.
#pragma once

#include <string>

#include "script/internal/context.hpp"
#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/object.hpp"
#include "script/script.hpp"
#include "tests/test_util.hpp"

namespace vmtest {

using namespace script::internal;
using namespace script::internal::vm;

struct Fixture
{
    script::Context ctx;
    VM& vm;

    /// What the built-ins hold, which the tests do not count.
    std::uint64_t baseCells;

    Fixture() : ctx(options()), vm(ctx.impl()->vm()) { baseCells = allCells(); }
    static script::Context::Options options()
    {
        script::Context::Options o;
        o.language = script::Language::JavaScript;
        return o;
    }

    /// An interned name; the fixture's context keeps it alive.
    Key key(const std::string& name) { return vm.internKey(std::string_view(name)); }
    /// The cells of the vm core alive now, after a collection: what a test keeps past this it holds (`hold`, a `Value`).
    std::uint64_t cells() { return allCells() - baseCells; }
    std::uint64_t heapBytes() const { return ctx.impl()->usedBytes(); }

private:
    std::uint64_t allCells()
    {
        ctx.collectGarbage();
        return ctx.impl()->traced->countCells(TraceHeap::Space::Cells);
    }
};

inline JSValue num(std::int32_t i)
{
    return JSValue::int32(i);
}

}  // namespace vmtest

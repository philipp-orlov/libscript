// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Parts cut out of a string: what `slice`, `trim`, `split` and a match of a regular expression answer.
#pragma once

#include "script/internal/context.hpp"
#include "script/internal/heap.hpp"
#include "script/internal/vm/object.hpp"
#include "script/internal/vm/operators.hpp"

namespace script {
namespace internal {
namespace vm {
namespace bi {

/// `count` units from `from` of the string `whole`, whose text is `s`. Owned. All of it is `whole` itself, a short part
/// is an atom: a program that cuts names out of a text keeps many of them (the text of each is then held once), compares
/// them and reads properties by them (each is then known by its address). A long part that is a good share of the text
/// points into it (`makeSubstring`), so a small part never keeps a large text alive.
inline JSValue partOf(VM& vm, JSValue whole, StringView s, std::size_t from, std::size_t count)
{
    const Char* const units = s.data() + from;
    if (count <= 1) {
        const std::size_t which = count == 0 ? 256 : units[0];
        if (which <= 256 && (count == 0 || which < 256)) [[likely]]
            if (const JSValue v = vm.smallStrings[which]; !v.isUndefined()) [[likely]] {
                retain(v);
                return v;
            }
        return makeString(vm, StringView(units, count));
    }
    if (count == s.size()) {
        retain(whole);
        return whole;
    }
    return makeSubstring(vm, whole, from, count);
}

}  // namespace bi
}  // namespace vm
}  // namespace internal
}  // namespace script

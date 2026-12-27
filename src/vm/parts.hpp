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

/// `makeString`, for a text that is cut out of another or written by a built-in function: most of it is read once and dropped. A short text is
/// made an atom only when it was asked for a little while ago too; until then it is a string of its own, which costs a third
/// of a look into the table of atoms.
inline JSValue textOnce(VM& vm, StringView text)
{
    const std::size_t count = text.size();
    if (count <= 1 || count > ContextImpl::kInternedLength)
        return makeString(vm, text);
    const std::uint64_t hash = ContextImpl::recentAtomHash(text);
    std::uint32_t& once = vm.ctx.cutOnce_[hash >> 56];
    if (once == std::uint32_t(hash >> 24)) {
        StringCell* const atom = vm.ctx.recentAtom(text, hash >> 56);
        return JSValue::cell(atom ? atom : vm.ctx.intern(text));
    }
    once = std::uint32_t(hash >> 24);
    StringCell* const cell = vm.ctx.newTraced<StringCell>(TraceHeap::Space::Leaves, sizeof(StringCell) + count * sizeof(Char), StringView());
    cell->length = std::uint32_t(count);
    Char* const to = cell->mutableChars();
    if (count >= 4) {  // (four at a time, the last four overlapping)
        for (std::size_t k = 0; k + 4 < count; k += 4)
            std::memcpy(to + k, text.data() + k, 8);
        std::memcpy(to + count - 4, text.data() + count - 4, 8);
    } else {
        for (std::size_t k = 0; k < count; ++k)
            to[k] = text[k];
    }
    return JSValue::cell(cell);
}

/// `count` units from `from` of the string `whole`, whose text is `s`. Owned. All of it is `whole` itself, a short part
/// is an atom when it comes again (`textOnce`): a program that cuts names out of a text keeps many of them (the text of each
/// is then held once), compares them and reads properties by them (each is then known by its address). A long part that is a
/// good share of the text points into it (`makeSubstring`), so a small part never keeps a large text alive.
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
    if (count <= ContextImpl::kInternedLength)
        return textOnce(vm, StringView(units, count));
    return makeSubstring(vm, whole, from, count);
}

}  // namespace bi
}  // namespace vm
}  // namespace internal
}  // namespace script

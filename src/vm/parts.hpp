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

inline std::int64_t fromEnd(std::int64_t v, std::int64_t n) noexcept
{
    if (v < 0)
        v = v + n < 0 ? 0 : v + n;
    return v > n ? n : v;
}

/// What `slice` (0), `substring` (1) or `substr` (2) of a string cuts out for int32 places (`y` may be undefined). False for anything else.
template <int How>
[[gnu::always_inline]] inline bool sliceRange(JSValue self, JSValue x, JSValue y, std::int64_t* start, std::int64_t* end) noexcept
{
    if (!isString(self) || !x.isInt32() || (!y.isInt32() && !y.isUndefined())) [[unlikely]]
        return false;
    const std::int64_t n = asString(self)->length;
    std::int64_t from = x.asInt32(), to = y.isInt32() ? y.asInt32() : n;
    if (How == 1) {
        from = from < 0 ? 0 : from > n ? n : from;
        to = to < 0 ? 0 : to > n ? n : to;
        if (to < from)
            std::swap(from, to);
    } else {
        from = fromEnd(from, n);
        to = How == 0 ? fromEnd(to, n) : to < 0 ? from : to < n - from ? from + to : n;
        if (to < from)
            to = from;
    }
    *start = from;
    *end = to;
    return true;
}

/// That part as a string; 0 where `sliceRange` says no.
template <int How>
[[gnu::always_inline]] inline std::uint64_t sliceOf(VM& vm, JSValue self, JSValue x, JSValue y) noexcept
{
    std::int64_t from, to;
    if (!sliceRange<How>(self, x, y, &from, &to))
        return 0;
    try {
        return partOf(vm, self, asString(self)->text(), std::size_t(from), std::size_t(to - from)).bits;
    } catch (...) {
        return 0;
    }
}

}  // namespace bi
}  // namespace vm
}  // namespace internal
}  // namespace script

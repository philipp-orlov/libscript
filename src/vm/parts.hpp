// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Parts cut out of a string: what `slice`, `trim`, `split` and a match of a regular expression answer.
#pragma once

#include <cstring>

#include "base/hash.hpp"

#include "script/internal/context.hpp"
#include "script/internal/heap.hpp"
#include "script/internal/vm/object.hpp"
#include "script/internal/vm/operators.hpp"

namespace script {
namespace internal {
namespace vm {
namespace bi {

/// A string of the `count` units (32 at most) at `units`, not looked up among the interned strings. Its one count is
/// the caller's.
[[gnu::always_inline]] inline StringCell* newShortString(VM& vm, const Char* units, std::size_t count)
{
    ContextImpl& ctx = vm.ctx;
    const std::size_t bytes = sizeof(StringCell) + count * sizeof(Char);
    // Nothing is due (each test of `ContextImpl::maybeCollect` would do nothing) and the heap's block has a slot.
    if (mem::LocalHeap::kCanPopInline && ctx.heapBytes < ctx.nextGcBytes && ctx.totalAllocated < ctx.burstCheckAt_ &&
        ctx.liveObjects + ctx.liveStrings < ctx.nextGcCells && !ctx.heldBackDue && !ctx.options.memoryLimit) [[likely]] {
        auto* const block = *ctx.heap.currentBlockOf(bytes);
        void* memory = block->free;
        if (memory)
            block->free = block->free->next;
        else if (block->bump != block->end) {
            memory = block->bump;
            block->bump += block->slotBytes;
        }
        if (memory) [[likely]] {
            ++block->live;
            auto* const cell = ::new (memory) StringCell(StringView());
            cell->length = std::uint32_t(count);
            auto* to = reinterpret_cast<Char*>(cell + 1);
            // (The slot has room to the next 16 bytes, but the text may end where its units do.)
            if (count >= 8) {
                for (std::size_t k = 0; k + 8 <= count; k += 8)
                    std::memcpy(to + k, units + k, 16);
                std::memcpy(to + count - 8, units + count - 8, 16);
            } else if (count >= 4) {
                std::memcpy(to, units, 8);
                std::memcpy(to + count - 4, units + count - 4, 8);
            } else {
                for (std::size_t k = 0; k < count; ++k)
                    to[k] = units[k];
            }
            cell->cellBytes = cell->gcBytes = std::uint32_t(bytes);
            cell->rt = &ctx;
            ctx.heapBytes += bytes;
            ctx.totalAllocated += bytes;
            ++ctx.liveStrings;
            return cell;
        }
    }
    return ctx.newString(StringView(units, count));
}

/// Whether the `count` units (2 or more) at `a` and `b` are the same.
[[gnu::always_inline]] inline bool sameShort(const Char* a, const Char* b, std::size_t count) noexcept
{
    std::uint64_t x, y;
    if (count >= 4) {
        for (std::size_t k = 0; k + 4 <= count; k += 4) {
            std::memcpy(&x, a + k, 8);
            std::memcpy(&y, b + k, 8);
            if (x != y)
                return false;
        }
        std::memcpy(&x, a + count - 4, 8);
        std::memcpy(&y, b + count - 4, 8);
        return x == y;
    }
    return a[0] == b[0] && a[1] == b[1] && a[count - 1] == b[count - 1];
}

/// A string of the `count` units at `units`, 2 to 32 of them. Owned. Not looked up among the interned strings: the look
/// costs more than the copy. A text that was made twice running (a method, a flag, a small number) is kept
/// (`VM::recentParts`) and the same cell given from then on.
inline JSValue shortPart(VM& vm, const Char* units, std::size_t count)
{
    // Its hash: of its length and its first and last four units (all of them, of two or three).
    std::uint64_t head = 0, tail = 0;
    if (count >= 4) {
        std::memcpy(&head, units, 8);
        std::memcpy(&tail, units + count - 4, 8);
    } else {
        head = units[0] | std::uint64_t(units[1]) << 16;
        tail = units[count - 1];
    }
    const std::uint64_t hash = ((head * base::kGoldenRatio64) ^ (tail + count)) * 0xC2B2AE3D27D4EB4Full;
    const std::size_t at = std::size_t(hash >> 54);
    const std::uint32_t tag = std::uint32_t(hash >> 16) | 1;
    if (vm.recentTags[at] != tag) {
        vm.recentTags[at] = tag;  // the first time, or another part's place: only noted
        return JSValue::cell(newShortString(vm, units, count));
    }
    // (What is kept is in its own cell or flat: `newShortString` made it.)
    const JSValue kept = vm.recentParts[at];
    if (!kept.isUndefined() && asString(kept)->length == count &&
        sameShort(reinterpret_cast<const Char*>(asString(kept) + 1), units, count)) [[likely]] {
        retain(kept);
        return kept;
    }
    const JSValue made = JSValue::cell(newShortString(vm, units, count));  // (its one count is the caller's)
    const JSValue old = vm.recentParts[at];
    vm.recentParts[at] = made;
    retain(made);
    release(old);
    return made;
}

/// `count` units from `from` of the string `whole`, whose text is `s`. Owned. All of it is `whole` itself, a short part
/// is a `shortPart`. A long part that is a good share of the text points into it (`makeSubstring`), so a small part
/// never keeps a large text alive.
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
    if (count <= ContextImpl::kInternedLength && !vm.tearingDown) [[likely]]
        return shortPart(vm, units, count);
    return makeSubstring(vm, whole, from, count);
}

}  // namespace bi
}  // namespace vm
}  // namespace internal
}  // namespace script

// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Strings joined in the graph tier's code: routines that all its code shares, and the
// runtime's functions for what they leave.

#include "baseline_internal.hpp"

#if SCRIPT_VM_GRAPH_TIER

namespace script {
namespace internal {
namespace vm {

/// What `TextStubs::order` says of two strings, one of which is not in one piece of units.
SCRIPT_JIT_ABI std::uint64_t graphTextOrder(std::uint64_t x, std::uint64_t y) noexcept
{
    return std::uint64_t(2 + compareStrings(JSValue::raw(x), JSValue::raw(y)));
}

/// The same by `localeCompare`; 0 when a collator has to say.
SCRIPT_JIT_ABI std::uint64_t graphLocaleOrder(std::uint64_t x, std::uint64_t y) noexcept
{
    int order;
    return localeOrder(JSValue::raw(x), JSValue::raw(y), &order) ? std::uint64_t(2 + order) : 0;
}

/// `x + y` of two that are no objects; 0 when it throws (the baseline code does it again).
SCRIPT_JIT_ABI std::uint64_t graphJoin(VM* vm, std::uint64_t x, std::uint64_t y) noexcept
{
    try {
        const JSValue r = add(*vm, JSValue::raw(x), JSValue::raw(y));
        if (!r.isException())
            return r.bits;
        vm->clearException();
    } catch (...) {
    }
    return 0;
}
SCRIPT_JIT_ABI std::uint64_t graphJoinUnit(VM* vm, std::uint64_t x, std::uint64_t unit) noexcept
{
    const Char c = Char(unit);
    try {
        return graphJoin(vm, x, makeString(*vm, StringView(&c, 1)).bits);
    } catch (...) {
        return 0;
    }
}
SCRIPT_JIT_ABI std::uint64_t graphStrCat3(VM* vm, std::uint64_t a, std::uint64_t b, std::uint64_t c) noexcept
{
    const JSValue vals[3] = {JSValue::raw(a), JSValue::raw(b), JSValue::raw(c)};
    try {
        const JSValue r = concatAll(*vm, vals, 3);
        if (!r.isException())
            return r.bits;
        vm->clearException();
    } catch (...) {
    }
    return 0;
}
SCRIPT_JIT_ABI std::uint64_t graphStrCat4(VM* vm, std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d) noexcept
{
    const JSValue vals[4] = {JSValue::raw(a), JSValue::raw(b), JSValue::raw(c), JSValue::raw(d)};
    try {
        const JSValue r = concatAll(*vm, vals, 4);
        if (!r.isException())
            return r.bits;
        vm->clearException();
    } catch (...) {
    }
    return 0;
}
SCRIPT_JIT_ABI std::uint64_t graphAppend(VM* vm, std::uint64_t x, std::uint64_t y) noexcept
{
    JSValue slot = JSValue::raw(x);
    try {
        if (JSValue::raw(y).isInt32())
            nameSmall(*vm, JSValue::raw(y));
        if (appendInPlace(*vm, slot, JSValue::raw(y), true))
            return slot.bits;
    } catch (...) {
        return 0;
    }
    return graphJoin(vm, x, y);
}

/// The same of a character by its code.
SCRIPT_JIT_ABI std::uint64_t graphAppendUnit(VM* vm, std::uint64_t x, std::uint64_t unit) noexcept
{
    const Char c = Char(unit);
    try {
        const JSValue y = makeString(*vm, StringView(&c, 1));
        const std::uint64_t r = graphAppend(vm, x, y.bits);
        release(y);
        return r;
    } catch (...) {
        return 0;
    }
}

/// A large string that grew in its register, and is held by more now (`Op::Unshare`).
SCRIPT_JIT_ABI void graphTrim(VM* vm, std::uint64_t s) noexcept { vm->ctx.trimString(asString(JSValue::raw(s))); }

#if defined(__x86_64__)
/// (There are too few registers: whoever asks goes the way of the runtime's functions.)
const TextStubs& textStubs(VM&)
{
    static const TextStubs none;
    return none;
}
#else
const TextStubs& textStubs(VM& vm)
{
    static const TextStubs result = [&vm] {
        TextStubs st;
        A64 a;
        using At = A64::At;
        constexpr int kX = 14, kY = 15, kT = 16, kOut = 17, kVm = 21;
        static_assert(offsetof(StringCell, cellBytes) == 0 && offsetof(StringCell, interned) == offsetof(StringCell, bits) + 1);
        constexpr std::int32_t kLengthAt = std::int32_t(offsetof(StringCell, length)), kHashAt = std::int32_t(offsetof(StringCell, hash_));
        constexpr int EQ = 0, NE = 1, HS = 2, LO = 3, HI = 8, LS = 9;
        const auto rrr = [&a](std::uint32_t op, int d, int n, int m) { a.raw(op | unsigned(m) << 16 | unsigned(n) << 5 | unsigned(d)); };
        const auto any = [&a](int r, std::uint32_t bits) {  // tst (`bits`: ones side by side)
            std::uint32_t f = 0;
            A64::rawLogical(bits, false, &f);
            a.raw(0x72000000u | f | unsigned(r) << 5 | 31u);
        };
        const auto cmpWI = [&a](int r, unsigned v) { a.raw(0x7100001Fu | v << 10 | unsigned(r) << 5); };
        const auto cmpX = [&](int n, int m) { rrr(0xEB000000u, 31, n, m); };
        const auto wordX2 = [&](int d, int n, int m) { a.raw(0x8B204400u | unsigned(m) << 16 | unsigned(n) << 5 | unsigned(d)); };  // add d, n, m, uxtw #1
        const auto bytesOf = [&a](int d, int s) {  // (`StringCell::Bytes`)
            a.rawMem(At::LdrW, d, s, std::int32_t(offsetof(StringCell, cellBytes)));
            std::uint32_t f = 0;
            A64::rawLogical(~StringCell::Bytes::kNoShape, false, &f);
            a.raw(0x12000000u | f | unsigned(d) << 5 | unsigned(d));
        };
        const auto notFlat = [&](int r, Label& slow) {  // (of the bits in `r`)
            any(r, StringCell::kRope);
            a.rawCond(NE, slow);
            any(r, StringCell::kLatin1);
            a.rawCond(NE, slow);
        };
        // Where the units of the string in `s` are, whose bits are in `bits`.
        const auto units = [&](int d, int s, int bits) {
            Label done;
            a.rawAdd(d, s, sizeof(StringCell));
            static_assert(StringCell::kFlattened == 4 && StringCell::kSlice == 8);
            any(bits, StringCell::kFlattened | StringCell::kSlice);
            a.rawCond(EQ, done);
            a.rawMem(At::LdrX, d, s, sizeof(StringCell));
            a.bind(done);
        };
        // `n` units from `from` on to `to`: all three move on, and `t` is used.
        const auto copy = [&](int to, int from, int n, int t) {
            Label eight, four, last, one, done;
            const auto step = [&](std::uint32_t load, std::uint32_t store) {
                a.raw(load | unsigned(from) << 5 | unsigned(t));
                a.raw(store | unsigned(to) << 5 | unsigned(t));
            };
            a.bind(eight);
            a.raw(0x71002000u | unsigned(n) << 5 | unsigned(n));  // subs n, n, #8
            a.rawCond(LO, four);
            a.raw(0x3CC10400u | unsigned(from) << 5 | 31u);  // ldr q31, [from], #16
            a.raw(0x3C810400u | unsigned(to) << 5 | 31u);    // str q31, [to], #16
            a.rawBranch(eight);
            a.bind(four);
            any(n, 4);
            a.rawCond(EQ, last);
            step(0xF8408400u, 0xF8008400u);
            a.bind(last);
            any(n, 2);
            a.rawCond(EQ, one);
            step(0xB8404400u, 0xB8004400u);
            a.bind(one);
            any(n, 1);
            a.rawCond(EQ, done);
            step(0x78402400u, 0x78002400u);
            a.bind(done);
        };
        TraceHeap& heap = *vm.ctx.traced;
        const auto at = [&heap](TraceHeap::Space s, std::size_t bytes) {
            return std::int64_t(reinterpret_cast<char*>(heap.room(s, bytes)) - reinterpret_cast<char*>(&heap));
        };
        constexpr auto Leaves = TraceHeap::Space::Leaves, Links = TraceHeap::Space::Links;
        const std::int64_t stride = at(Leaves, 32) - at(Leaves, 16);
        // The room whose address is in `t` gives a slot, to x17; `past` makes of it where the next one is, in `u`.
        const auto take = [&](int t, int u, Label& slow, auto&& past) {
            a.rawMem(At::LdrX, kOut, t, std::int32_t(offsetof(TraceHeap::Room, bump)));
            a.rawMem(At::LdrX, u, t, std::int32_t(offsetof(TraceHeap::Room, end)));
            cmpX(kOut, u);
            a.rawCond(EQ, slow);
            past();
            a.rawMem(At::StrX, u, t, std::int32_t(offsetof(TraceHeap::Room, bump)));
        };
        // The cell's words: `bytes` and `length` are registers, `t` is free.
        const auto head = [&](std::uint8_t bits, int bytes, int length, int t) {
            // (As `ContextImpl::newTraced` leaves a cell: neither interned nor counted.)
            constexpr std::uint32_t kFlags = std::uint32_t(StringCell::kTag | StringCell::kInTraced | StringCell::kLogged) << 24;
            std::uint32_t top = 0;
            A64::rawLogical(StringCell::Bytes::kNoShape, false, &top);
            a.raw(0x32000000u | top | unsigned(bytes) << 5 | unsigned(t));  // orr: `StringCell::Bytes`
            a.rawMem(At::StrW, t, kOut, std::int32_t(offsetof(StringCell, cellBytes)));
            a.rawImm(t, kFlags | bits);
            a.rawMem(At::StrW, t, kOut, std::int32_t(offsetof(StringCell, bits)));
            a.rawMem(At::StrW, 31, kOut, std::int32_t(offsetof(StringCell, rc)));
            a.rawMem(At::StrW, length, kOut, std::int32_t(offsetof(StringCell, length)));
            a.rawMem(At::StrX, 31, kOut, std::int32_t(offsetof(StringCell, hash_)));
        };
        constexpr std::int32_t kBits = std::int32_t(offsetof(StringCell, bits)), kNamed = std::int32_t(offsetof(StringCell, interned));
        // The entry of the pair kX, kY in `VM::joinsSeen`, in kT: on at `make` unless both are names, and once the pair is noted as a new one.
        const auto pairSeen = [&](Label& make) {
            Label other, same;
            a.rawMem(At::LdrB, kT, kX, kNamed);
            a.rawMem(At::LdrB, kOut, kY, kNamed);
            rrr(0x0A000000u, kT, kT, kOut);
            a.rawZero(false, false, kT, make);
            static_assert(VM::kJoinsSeen == 1024 && sizeof(VM::JoinSeen) == 24);
            a.raw(0xD344FC00u | unsigned(kX) << 5 | unsigned(kT));  // lsr kT, kX, #4
            a.rawImm(kOut, 31);
            rrr(0x9B007C00u, kT, kT, kOut);
            a.raw(0x8B401000u | unsigned(kY) << 16 | unsigned(kT) << 5 | unsigned(kT));  // add kT, kT, kY, lsr #4
            a.raw(0x927F2000u | unsigned(kT) << 5 | unsigned(kT));                       // and kT, kT, #1022
            a.raw(0x8B000400u | unsigned(kT) << 16 | unsigned(kT) << 5 | unsigned(kT));  // add kT, kT, kT, lsl #1
            a.rawImm(kOut, offsetof(VM, joinsSeen));
            rrr(0x8B000000u, kOut, kOut, kVm);
            a.raw(0x8B000C00u | unsigned(kT) << 16 | unsigned(kOut) << 5 | unsigned(kT));  // add kT, kOut, kT, lsl #3
            const auto here = [&](Label& no) {
                a.rawMem(At::LdrX, kOut, kT, 0);
                cmpX(kOut, kX);
                a.rawCond(NE, no);
                a.rawMem(At::LdrX, kOut, kT, 8);
                cmpX(kOut, kY);
                a.rawCond(EQ, same);
                a.bind(no);
            };
            Label older;
            here(other);
            a.rawAdd(kT, kT, 24);
            here(older);
            // Noted, and joined as any two: the older of the two goes.
            a.rawAdd(kT, kT, -24);
            for (std::int32_t k = 0; k < 3; ++k) {
                a.rawMem(At::LdrX, kOut, kT, 8 * k);
                a.rawMem(At::StrX, kOut, kT, 24 + 8 * k);
            }
            a.rawMem(At::StrX, kX, kT, 0);
            a.rawMem(At::StrX, kY, kT, 8);
            a.rawMem(At::StrX, 31, kT, 16);
            a.rawBranch(make);
            a.bind(same);
        };
        // The room of the size class for a string of `length` units, `kOwnUnits` at most, gives a cell, to x17. The bytes of the class are in x3 then.
        const auto roomFor = [&](int length, Label& slow) {
            a.rawImm(kT, sizeof(StringCell) - 1);
            wordX2(kT, kT, length);
            a.raw(0xD344FC00u | unsigned(kT) << 5 | unsigned(kT));  // the class of its size
            a.rawAdd(3, kT, 1);
            a.raw(0xD37CEC00u | 3u << 5 | 3u);  // lsl x3, x3, #4
            a.rawImm(2, std::uint64_t(stride));
            rrr(0x9B007C00u, 2, kT, 2);
            a.rawMem(At::LdrX, kT, kVm, std::int32_t(offsetof(VM, siteHeap)));
            rrr(0x8B000000u, kT, kT, 2);
            a.rawImm(2, std::uint64_t(at(Leaves, 16)));
            rrr(0x8B000000u, kT, kT, 2);
            take(kT, 2, slow, [&] { rrr(0x8B000000u, 2, kOut, 3); });
        };
        constexpr unsigned kMostRoom = unsigned(kOwnUnits);  // (`roomFor` knows the classes up to there)
        constexpr std::size_t kPairBytes = sizeof(StringCell) + StringCell::kRopeBytes;
        // The room for a string of `total` units that will grow, in units: to `t`. Uses x3.
        const auto doubled = [&](int t, int total) {
            a.raw(0xD37FF800u | unsigned(total) << 5 | unsigned(t));  // lsl t, total, #1
            a.rawAdd(t, t, 8);
            a.rawImm(3, kMostRoom);
            cmpX(t, 3);
            rrr(0x9A803000u, t, t, 3);  // csel t, t, x3, lo
        };
        // Over to `slow` where a string of `length` units is too long. Uses x2.
        const auto tooLong = [&](int length, Label& slow) {
            a.rawImm(2, ContextImpl::kMaxStringLength);
            cmpX(length, 2);
            a.rawCond(HI, slow);
        };
        // An empty string, a register's own, for the `count` units that make a string `total` long: to x17. Uses x16, x3 and `t`.
        const auto newChunk = [&](int t, int total, int count, Label& slow) {
            tooLong(total, slow);
            a.raw(0xD342FC00u | unsigned(total) << 5 | unsigned(t));  // lsr t, total, #2
            a.rawImm(3, kMostRoom);
            cmpX(t, 3);
            rrr(0x9A803000u, t, t, 3);  // csel t, t, x3, lo
            cmpX(t, count);
            rrr(0x9A802000u, t, t, count);  // csel t, t, count, hs
            cmpWI(t, kMostRoom);
            a.rawCond(HI, slow);
            roomFor(t, slow);
            head(StringCell::kSole, 3, 31, t);
        };
        // A rope of `x` and `y`, `length` units long, with `own` in its bits: to x17. Uses x16, x2 and x3.
        const auto link = [&](int x, int y, int length, std::uint8_t own, Label& slow) {
            a.rawMem(At::LdrX, kT, kVm, std::int32_t(offsetof(VM, siteHeap)));
            a.rawImm(kOut, std::uint64_t(at(Links, kPairBytes)));
            rrr(0x8B000000u, kT, kT, kOut);
            take(kT, 2, slow, [&] { a.rawAdd(2, kOut, std::int64_t(TraceHeap::usableSize(kPairBytes))); });
            a.rawImm(3, kPairBytes);
            head(StringCell::kRope | own, 3, length, 2);
            a.rawMem(At::StrX, x, kOut, sizeof(StringCell));
            a.rawMem(At::StrX, y, kOut, sizeof(StringCell) + 8);
        };
        std::int32_t starts[2];
        for (const bool append : {false, true}) {
            a.align(16);
            starts[append] = a.here();
            Label slow, first, second, plain, make, shared, rope, long1, links, chunk, big, grow, linkIt, room, other, full, after;
            a.rawMem(At::LdrW, 0, kX, kLengthAt);
            a.rawMem(At::LdrW, 1, kY, kLengthAt);
            a.rawZero(false, false, 0, second);
            a.rawZero(false, false, 1, first);
            a.rawMem(At::LdrB, 2, kX, kBits);
            a.rawMem(At::LdrB, 3, kY, kBits);
            rrr(0x8B000000u, 8, 0, 1);  // the length
            any(3, StringCell::kRope);
            a.rawCond(NE, long1);
            notFlat(3, slow);
            if (append) {
                // The register's own string, with room: the units go past its end.
                any(2, StringCell::kSole);
                a.rawCond(EQ, plain);
                cmpX(kX, kY);
                a.rawCond(EQ, slow);
                a.rawMem(At::LdrW, kT, kX, std::int32_t(detail::kCellCountOffset));
                a.rawMem(At::LdrB, kOut, kX, kNamed);
                rrr(0x2A000000u, kT, kT, kOut);
                a.rawZero(true, false, kT, slow);
                any(2, StringCell::kRope);
                a.rawCond(NE, rope);
                cmpWI(1, 256);  // (the library's copy is the faster one from about there on)
                a.rawCond(HS, slow);
                bytesOf(kT, kX);
                a.rawImm(kOut, sizeof(StringCell));
                wordX2(kOut, kOut, 8);
                cmpX(kT, kOut);
                a.rawCond(LO, plain);
                units(kT, kY, 3);
                a.rawAdd(2, kX, sizeof(StringCell));
                wordX2(2, 2, 0);
                copy(2, kT, 1, kOut);
                a.rawMem(At::StrW, 8, kX, kLengthAt);
                a.rawMem(At::StrX, 31, kX, kHashAt);
                a.rawBranch(first);
                a.bind(plain);
                cmpWI(1, kLinkedLength);
                a.rawCond(HS, links);
                any(2, StringCell::kRope);
                a.rawCond(NE, linkIt);
            } else {
                any(2, StringCell::kRope);
                a.rawCond(NE, big);
            }
            notFlat(2, slow);
            cmpWI(8, append ? 32 : ContextImpl::kRopeLength);  // (what is appended to is made with room from there on)
            a.rawCond(HS, shared);
            cmpWI(8, ContextImpl::kInternedLength);
            a.rawCond(HI, make);
            pairSeen(make);
            a.rawMem(At::LdrX, kOut, kT, 16);  // (none while the pair was met once)
            a.ret();

            a.bind(make);
            if (append)
                a.rawAdd(2, 8, 0);
            a.bind(room);
            roomFor(append ? 2 : 8, slow);
            if (append) {
                // The register's own from here on: the next pieces go where its size leaves room.
                head(StringCell::kSole, 3, 8, 2);
            } else {
                a.rawImm(kT, sizeof(StringCell));
                wordX2(kT, kT, 8);
                head(0, kT, 8, 2);
            }
            a.rawAdd(3, kOut, sizeof(StringCell));
            a.rawMem(At::LdrB, 2, kX, kBits);
            units(kT, kX, 2);
            copy(3, kT, 0, 2);
            a.rawMem(At::LdrB, 2, kY, kBits);
            units(kT, kY, 2);
            copy(3, kT, 1, 2);
            a.ret();

            // Past the end of a slice that ends where its buffer is written to (`StringCell::kAppendable`).
            a.bind(shared);
            any(2, StringCell::kSlice);
            a.rawCond(EQ, big);
            cmpWI(1, 64);
            a.rawCond(HI, slow);
            a.rawMem(At::LdrX, 3, kX, sizeof(StringCell) + 8);
            a.rawMem(At::LdrB, kT, 3, kBits);
            any(kT, StringCell::kAppendable);
            a.rawCond(EQ, slow);
            a.rawMem(At::LdrW, kT, 3, kLengthAt);
            cmpX(kT, 0);
            a.rawCond(NE, slow);
            a.rawAdd(kT, 3, sizeof(StringCell));
            a.rawMem(At::LdrX, kOut, kX, sizeof(StringCell));
            cmpX(kT, kOut);
            a.rawCond(NE, slow);
            a.rawImm(kT, sizeof(StringCell));
            wordX2(kT, kT, 8);
            bytesOf(kOut, 3);
            cmpX(kOut, kT);
            a.rawCond(LO, slow);
            constexpr std::size_t kSliceBytes = sizeof(StringCell) + StringCell::kRopeBytes;
            a.rawMem(At::LdrX, kT, kVm, std::int32_t(offsetof(VM, siteHeap)));
            a.rawImm(kOut, std::uint64_t(at(Links, kSliceBytes)));
            rrr(0x8B000000u, kT, kT, kOut);
            take(kT, 2, slow, [&] { a.rawAdd(2, kOut, std::int64_t(TraceHeap::usableSize(kSliceBytes))); });
            a.rawAdd(kT, 3, sizeof(StringCell));
            a.rawMem(At::StrX, kT, kOut, sizeof(StringCell));
            a.rawMem(At::StrX, 3, kOut, sizeof(StringCell) + 8);
            wordX2(kT, kT, 0);
            a.rawMem(At::LdrB, 2, kY, kBits);
            units(0, kY, 2);
            copy(kT, 0, 1, 2);
            a.rawMem(At::StrW, 8, 3, kLengthAt);
            a.rawImm(0, kSliceBytes);
            head(StringCell::kSlice, 0, 8, 2);
            a.ret();

            if (append) {
                // The last piece of a rope of its own grows, or one of its own takes the place of a short one (`endFor`).
                a.bind(rope);
                cmpWI(1, kLinkedLength);
                a.rawCond(HS, linkIt);
                a.rawMem(At::LdrX, 2, kX, sizeof(StringCell) + 8);
                a.rawMem(At::LdrW, 0, 2, kLengthAt);
                rrr(0x0B000000u, kOut, 0, 1);
                a.rawMem(At::LdrB, kT, 2, kBits);
                any(kT, StringCell::kSole);
                a.rawCond(EQ, other);
                a.rawImm(kT, sizeof(StringCell));
                wordX2(kT, kT, kOut);
                bytesOf(3, 2);
                cmpX(3, kT);
                a.rawCond(LO, full);
                a.rawMem(At::StrW, kOut, 2, kLengthAt);
                a.rawMem(At::StrX, 31, 2, kHashAt);
                a.bind(after);
                a.rawMem(At::StrW, 8, kX, kLengthAt);
                a.rawMem(At::StrX, 31, kX, kHashAt);
                a.rawMem(At::LdrB, 3, kY, kBits);
                units(kT, kY, 3);
                a.rawAdd(2, 2, sizeof(StringCell));
                wordX2(2, 2, 0);
                copy(2, kT, 1, kOut);
                a.rawBranch(first);
                a.bind(other);
                any(kT, StringCell::kFlattened | StringCell::kSlice);
                a.rawCond(NE, linkIt);
                any(kT, StringCell::kLatin1);
                a.rawCond(NE, linkIt);
                any(kT, StringCell::kRope);
                a.rawCond(NE, linkIt);
                cmpWI(0, kLinkedLength);
                a.rawCond(HS, linkIt);
                a.bind(full);
                cmpWI(0, kLinkedLength);
                a.rawCond(HS, chunk);
                a.rawMem(At::LdrB, kT, kX, std::int32_t(offsetof(StringCell, gcFlags)));
                any(kT, StringCell::kLogged);
                a.rawCond(EQ, slow);
                cmpWI(kOut, kMostRoom);
                a.rawCond(HI, slow);
                a.rawAdd(8, kOut, 0);
                doubled(2, 8);
                roomFor(2, slow);
                head(StringCell::kSole, 3, 8, 2);
                a.rawMem(At::LdrX, 2, kX, sizeof(StringCell) + 8);
                a.rawAdd(kT, 2, sizeof(StringCell));
                a.rawAdd(3, kOut, sizeof(StringCell));
                a.raw(0x2A0003E0u | 0u << 16 | 8u);
                copy(3, kT, 8, 2);
                a.rawAdd(2, kOut, 0);
                a.rawMem(At::StrX, 2, kX, sizeof(StringCell) + 8);
                a.rawMem(At::LdrW, 8, kX, kLengthAt);
                rrr(0x8B000000u, 8, 8, 1);
                a.rawBranch(after);
                // One that is too long to be copied each time it grows, or a string of another's.
                a.bind(big);
                any(2, StringCell::kFlattened);
                a.rawCond(NE, slow);
                any(2, StringCell::kSole);
                a.rawCond(NE, grow);
                cmpWI(0, kLinkedLength);
                a.rawCond(HS, linkIt);
                a.bind(grow);
                doubled(2, 8);
                cmpWI(8, kMostRoom);
                a.rawCond(LS, room);
                a.rawBranch(slow);
                a.bind(chunk);
                newChunk(2, 8, 1, slow);
                a.rawAdd(0, kOut, 0);
                a.rawMem(At::StrW, 1, 0, kLengthAt);
                a.rawMem(At::LdrB, 2, kY, kBits);
                units(kT, kY, 2);
                a.rawAdd(3, 0, sizeof(StringCell));
                copy(3, kT, 1, 2);
                link(kX, 0, 8, StringCell::kSole, slow);
                a.ret();
                // A long text is a piece as it is.
                a.bind(long1);
                cmpWI(1, kLinkedLength);
                a.rawCond(LO, slow);
                a.bind(links);
                any(2, StringCell::kFlattened | StringCell::kSlice);
                a.rawCond(NE, slow);
                any(2, StringCell::kLatin1);
                a.rawCond(NE, slow);
                a.bind(linkIt);
                cmpX(kX, kY);
                a.rawCond(EQ, slow);
                tooLong(8, slow);
                link(kX, kY, 8, StringCell::kSole, slow);
                a.ret();
            } else {
                // As `concatStrings` has it: a short one goes to the end of a buffer once there is enough text.
                a.bind(long1);
                any(2, StringCell::kSlice);
                a.rawCond(NE, slow);
                a.bind(big);
                cmpWI(1, 64);
                a.rawCond(HI, linkIt);
                cmpWI(8, ContextImpl::kRopeLength);
                a.rawCond(LO, slow);
                cmpWI(8, kSharedLength);
                a.rawCond(HS, slow);
                a.bind(linkIt);
                tooLong(8, slow);
                link(kX, kY, 8, 0, slow);
                a.ret();
            }
            a.bind(slow);
            a.rawImm(kOut, 0);
            a.ret();
            a.bind(first);
            a.raw(0xAA0003E0u | unsigned(kX) << 16 | unsigned(kOut));
            a.ret();
            a.bind(second);
            a.raw(0xAA0003E0u | unsigned(kY) << 16 | unsigned(kOut));
            a.ret();
        }
        std::int32_t flats[kMostRope + 2];
        for (std::uint32_t n = 2; n <= kMostRope; ++n) {
            a.align(16);
            flats[n] = a.here();
            Label slow, make, some;
            a.rawImm(0, 0);
            for (std::uint32_t k = 0; k < n; ++k) {
                a.rawMem(At::LdrX, k ? kY : kX, 1, std::int32_t(8 * k));
                a.rawMem(At::LdrB, 3, k ? kY : kX, kBits);
                rrr(0x2A000000u, 0, 0, 3);
            }
            notFlat(0, slow);
            // (Pieces that are all names make a name, pair by pair as `concatStrings` keeps them.)
            a.rawZero(true, false, 2, some);
            cmpWI(5, ContextImpl::kInternedLength);
            a.rawCond(HI, make);
            a.rawMem(At::LdrX, kX, 1, 0);
            for (std::uint32_t k = 1; k < n; ++k) {
                a.rawMem(At::LdrX, kY, 1, std::int32_t(8 * k));
                pairSeen(make);
                a.rawMem(At::LdrX, kX, kT, 16);
                a.rawZero(false, true, kX, slow);
            }
            a.rawAdd(8, kX, 0);
            a.ret();
            // The same without the empty ones.
            a.bind(some);
            a.rawImm(kX, 0);
            for (std::uint32_t k = 0; k < n; ++k) {
                Label first, next;
                a.rawMem(At::LdrX, kY, 1, std::int32_t(8 * k));
                a.rawMem(At::LdrW, kT, kY, kLengthAt);
                a.rawZero(false, false, kT, next);
                a.rawZero(false, true, kX, first);
                cmpWI(5, ContextImpl::kInternedLength);
                a.rawCond(HI, make);
                pairSeen(make);
                a.rawMem(At::LdrX, kX, kT, 16);
                a.rawZero(false, true, kX, slow);
                a.rawBranch(next);
                a.bind(first);
                a.rawAdd(kX, kY, 0);
                a.bind(next);
            }
            a.rawAdd(8, kX, 0);  // (0 when all are empty)
            a.ret();
            a.bind(make);
            roomFor(5, slow);
            a.rawImm(kT, sizeof(StringCell));
            wordX2(kT, kT, 5);
            head(0, kT, 5, 2);
            a.rawAdd(3, kOut, sizeof(StringCell));
            for (std::uint32_t k = 0; k < n; ++k) {
                a.rawMem(At::LdrX, kX, 1, std::int32_t(8 * k));
                a.rawMem(At::LdrB, 2, kX, kBits);
                units(kT, kX, 2);
                a.rawMem(At::LdrW, 0, kX, kLengthAt);
                copy(3, kT, 0, 2);
            }
            a.rawAdd(8, kOut, 0);
            a.ret();
            a.bind(slow);
            a.rawImm(8, 0);
            a.ret();
        }
        a.align(16);
        const std::int32_t appendAll = a.here();
        {
            constexpr int kS = 8, kEnd = 0, kPiece = 1, kCount = 2, kLength = 4, kSum = 5, kLeft = 9, kTotal = 10, kTag = 23, kNotCell = 24;
            Label slow, look, summed, foreign, flat, grow, piece, chunk, full, fill, next, done;
            // The pieces' units; a number becomes its name.
            a.raw(0x2A0003E0u | unsigned(kCount) << 16 | unsigned(kLeft));
            a.rawAdd(3, kPiece, 0);
            a.rawImm(kSum, 0);
            a.bind(look);
            a.rawZero(false, false, kCount, summed);
            {
                Label text, noNumber;
                a.rawAdd(kCount, kCount, -1);
                a.rawMem(At::LdrX, kX, 3, 0);
                rrr(0xCB000000u, kT, kX, kTag);
                a.rawImm(kOut, VM::kSmallIndexKeys);
                cmpX(kT, kOut);
                a.rawCond(HS, noNumber);
                a.raw(0x8B000C00u | unsigned(kT) << 16 | unsigned(kVm) << 5 | unsigned(kT));  // add x16, x21, x16, lsl #3
                a.rawMem(At::LdrX, kX, kT, std::int32_t(offsetof(VM, smallIndexKeys)));
                a.rawZero(false, true, kX, slow);
                a.rawMem(At::StrX, kX, 3, 0);
                a.rawBranch(text);
                a.bind(noNumber);
                rrr(0xEA000000u, 31, kX, kNotCell);
                a.rawCond(NE, slow);
                a.rawMem(At::LdrB, kT, kX, std::int32_t(offsetof(StringCell, gcFlags)));
                any(kT, StringCell::kTag);
                a.rawCond(EQ, slow);
                a.bind(text);
            }
            a.rawMem(At::LdrB, kOut, kX, kBits);
            notFlat(kOut, slow);
            a.rawMem(At::LdrW, kY, kX, kLengthAt);
            rrr(0x8B000000u, kSum, kSum, kY);
            a.rawAdd(3, 3, 8);
            a.rawBranch(look);
            a.bind(summed);
            cmpWI(kSum, StringCell::kFlatText);
            a.rawCond(HS, slow);
            // Where they go, as `roomAtEnd` has it.
            const auto fits = [&](Label& no) {
                a.rawMem(At::LdrW, kX, kEnd, kLengthAt);
                a.rawImm(3, sizeof(StringCell));
                rrr(0x8B000000u, kY, kX, kSum);
                wordX2(3, 3, kY);
                bytesOf(2, kEnd);
                cmpX(2, 3);
                a.rawCond(LO, no);
                a.rawBranch(fill);
            };
            a.rawMem(At::LdrW, kLength, kS, kLengthAt);
            rrr(0x8B000000u, kTotal, kLength, kSum);
            a.rawMem(At::LdrB, kT, kS, kBits);
            any(kT, StringCell::kFlattened | StringCell::kSlice);
            a.rawCond(NE, slow);
            any(kT, StringCell::kLatin1);
            a.rawCond(NE, slow);
            any(kT, StringCell::kSole);
            a.rawCond(EQ, foreign);
            a.rawMem(At::LdrW, kX, kS, std::int32_t(detail::kCellCountOffset));
            a.rawMem(At::LdrB, kOut, kS, kNamed);
            rrr(0x2A000000u, kX, kX, kOut);
            a.rawZero(true, false, kX, foreign);
            any(kT, StringCell::kRope);
            a.rawCond(EQ, flat);
            a.rawMem(At::LdrX, kEnd, kS, sizeof(StringCell) + 8);
            a.rawMem(At::LdrB, kOut, kEnd, kBits);
            any(kOut, StringCell::kFlattened | StringCell::kSlice);
            a.rawCond(NE, piece);
            any(kOut, StringCell::kLatin1);
            a.rawCond(NE, piece);
            any(kOut, StringCell::kRope);
            a.rawCond(NE, piece);
            any(kOut, StringCell::kSole);
            a.rawCond(EQ, slow);  // (a short one: `endFor` puts one of its own in its place)
            fits(full);
            a.bind(full);
            cmpWI(kX, kLinkedLength);
            a.rawCond(LO, slow);
            a.rawBranch(chunk);
            a.bind(flat);
            a.rawAdd(kEnd, kS, 0);
            fits(grow);
            a.bind(foreign);
            any(kT, StringCell::kRope);
            a.rawCond(NE, piece);
            cmpWI(kLength, kLinkedLength);
            a.rawCond(HS, piece);
            a.bind(grow);
            // A string of its own with room.
            cmpWI(kTotal, kMostRoom);
            a.rawCond(HI, slow);
            doubled(2, kTotal);
            roomFor(2, slow);
            head(StringCell::kSole, 3, kLength, 2);
            a.rawAdd(3, kOut, sizeof(StringCell));
            a.rawAdd(kT, kS, sizeof(StringCell));
            a.raw(0x2A0003E0u | unsigned(kLength) << 16 | 2u);
            copy(3, kT, 2, kX);
            a.rawAdd(kS, kOut, 0);
            a.rawAdd(kEnd, kOut, 0);
            a.rawBranch(fill);
            // A new last piece.
            Label linked;
            a.bind(piece);
            cmpWI(kSum, kMostRoom);
            a.rawCond(HI, slow);
            roomFor(kSum, slow);
            head(StringCell::kSole, 3, 31, 2);
            a.rawBranch(linked);
            a.bind(chunk);
            newChunk(2, kTotal, kSum, slow);
            a.bind(linked);
            a.rawAdd(kEnd, kOut, 0);
            link(kS, kEnd, kLength, StringCell::kSole, slow);
            a.rawAdd(kS, kOut, 0);
            a.bind(fill);
            a.rawMem(At::LdrW, 3, kEnd, kLengthAt);
            a.rawAdd(2, kEnd, sizeof(StringCell));
            wordX2(2, 2, 3);
            rrr(0x0B000000u, 3, 3, kSum);
            a.rawMem(At::StrW, 3, kEnd, kLengthAt);
            a.rawMem(At::StrX, 31, kEnd, kHashAt);
            a.rawMem(At::StrW, kTotal, kS, kLengthAt);
            a.rawMem(At::StrX, 31, kS, kHashAt);
            a.bind(next);
            a.rawZero(false, false, kLeft, done);
            a.rawAdd(kLeft, kLeft, -1);
            a.raw(0xF8408400u | unsigned(kPiece) << 5 | unsigned(kX));  // ldr x14, [x1], #8
            a.rawMem(At::LdrB, kOut, kX, kBits);
            a.rawMem(At::LdrW, kY, kX, kLengthAt);
            units(kT, kX, kOut);
            copy(2, kT, kY, kOut);
            a.rawBranch(next);
            a.bind(done);
            a.ret();
            a.bind(slow);
            a.rawImm(kS, 0);
            a.ret();
        }
        std::int32_t orders[2];
        for (const bool locale : {false, true}) {
            a.align(16);
            orders[locale] = a.here();
            Label slow, four, last, one, apart, lengths, given;
            a.rawMem(At::LdrW, 0, kX, kLengthAt);
            a.rawMem(At::LdrW, 1, kY, kLengthAt);
            a.rawMem(At::LdrB, 2, kX, kBits);
            a.rawMem(At::LdrB, 3, kY, kBits);
            notFlat(2, slow);
            notFlat(3, slow);
            units(8, kX, 2);
            units(kT, kY, 3);
            cmpX(0, 1);
            const auto select = [&](std::uint32_t op, int d, int n, int m, int cc) { rrr(op | unsigned(cc) << 12, d, n, m); };
            select(0x1A800000u, 2, 0, 1, LO);  // csel: how many units both have
            a.bind(four);
            a.raw(0x71001000u | 2u << 5 | 2u);  // subs w2, w2, #4
            a.rawCond(LO, last);
            a.raw(0xF8408400u | 8u << 5 | 3u);  // ldr x3, [x8], #8
            a.raw(0xF8408400u | unsigned(kT) << 5 | unsigned(kOut));
            cmpX(3, kOut);
            a.rawCond(EQ, four);
            // The first unit that differs is the lowest one.
            rrr(0xCA000000u, 0, 3, kOut);
            a.raw(0xDAC00000u);  // rbit x0, x0
            a.raw(0xDAC01000u);  // clz x0, x0
            a.raw(0x927C0400u);  // and x0, x0, #48
            rrr(0x9AC02400u, 3, 3, 0);
            rrr(0x9AC02400u, kOut, kOut, 0);
            a.raw(0x53003C00u | 3u << 5 | 3u);  // uxth
            a.raw(0x53003C00u | unsigned(kOut) << 5 | unsigned(kOut));
            a.rawBranch(apart);
            a.bind(last);
            a.raw(0x11001000u | 2u << 5 | 2u);  // add w2, w2, #4
            a.bind(one);
            a.rawZero(false, false, 2, lengths);
            a.raw(0x78402400u | 8u << 5 | 3u);  // ldrh w3, [x8], #2
            a.raw(0x78402400u | unsigned(kT) << 5 | unsigned(kOut));
            a.raw(0x51000400u | 2u << 5 | 2u);  // sub w2, w2, #1
            cmpX(3, kOut);
            a.rawCond(EQ, one);
            a.bind(apart);
            if (locale) {
                a.raw(0x321B0000u | 3u << 5 | 0u);  // orr w0, w3, #32
                a.raw(0x321B0000u | unsigned(kOut) << 5 | 1u);
                for (const bool second : {false, true}) {
                    Label letter;
                    a.rawAdd(2, second, -u'a');
                    cmpWI(2, 26);
                    a.rawCond(LO, letter);
                    a.rawAdd(2, second ? kOut : 3, -u'0');
                    cmpWI(2, 10);
                    a.rawCond(HS, slow);
                    a.bind(letter);
                }
                cmpX(0, 1);
                a.rawCond(EQ, slow);
            } else {
                cmpX(3, kOut);
            }
            a.rawBranch(given);
            a.bind(lengths);
            cmpX(0, 1);
            if (locale) {
                a.rawCond(EQ, given);
                select(0x9A800000u, 3, 8, kT, HI);  // (the longer one's next unit)
                a.rawMem(At::LdrH, 3, 3, 0);
                a.rawAdd(3, 3, -0x20);
                cmpWI(3, 0x5F);
                a.rawCond(HS, slow);
                cmpX(0, 1);
            }
            a.bind(given);
            a.rawImm(kOut, 2);
            a.rawImm(2, 1);
            select(0x1A800400u, kOut, kOut, kOut, LS);  // csinc
            select(0x1A800000u, kOut, 2, kOut, LO);
            a.ret();
            a.bind(slow);
            a.rawImm(kOut, 0);
            a.ret();
        }
        const CodeSpan span = allocateCode(a.buf.size());
        if (!span)
            return st;
        commitCode(span, a.buf.data(), a.buf.size());
        st.order = span.rx + orders[0];
        st.locale = span.rx + orders[1];
        st.join = span.rx + starts[0];
        st.append = span.rx + starts[1];
        st.appendAll = span.rx + appendAll;
        for (std::uint32_t n = 2; n <= kMostRope; ++n)
            st.flat[n] = span.rx + flats[n];
        perfMapStub(span.rx, a.buf.size(), "text");
        return st;
    }();
    return result;
}
#endif

void* flatStub(VM& vm, std::uint32_t n) { return textStubs(vm).flat[n]; }
void* appendAllStub(VM& vm) { return textStubs(vm).appendAll; }

}  // namespace vm
}  // namespace internal
}  // namespace script

#endif

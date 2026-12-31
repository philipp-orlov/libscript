// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The instructions of arm64 that the graph tier's emitter names itself (graph_emit.cpp, text_stubs.cpp), as x86-64 ones:
// both architectures share that emitter. One that has no translation here, a register that stands for none, or a use of flags
// that an instruction between has changed, makes the code fail (`X64::failed`), and the function stays in its baseline code.
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
#include "asm_x64.hpp"

#include "a64_imm.hpp"

namespace script {
namespace internal {
namespace vm {
namespace jit {

namespace {

constexpr int kZr = 31;

/// What a logical immediate's fields stand for.
std::uint64_t logicalValue(std::uint32_t v, bool wide) noexcept
{
    const unsigned n = v >> 22 & 1, immr = v >> 16 & 63, imms = v >> 10 & 63;
    unsigned len = 6;
    if (!n)
        for (len = 5; len > 0 && (~imms >> len & 1) == 0; --len) {
        }
    const unsigned size = 1u << len, ones = (imms & (size - 1)) + 1, turn = immr & (size - 1);
    const std::uint64_t mask = size == 64 ? ~std::uint64_t(0) : (std::uint64_t(1) << size) - 1;
    std::uint64_t e = ones == 64 ? ~std::uint64_t(0) : (std::uint64_t(1) << ones) - 1;
    if (turn)
        e = (e >> turn | e << (size - turn)) & mask;
    for (unsigned s = size; s < 64; s *= 2)
        e |= e << s;
    return wide ? e : e & 0xFFFFFFFFu;
}

}  // namespace

Reg X64::gp(int r) noexcept
{
    static constexpr std::int8_t map[32] = {RDI, RSI, RDX, RCX, R8, R9, -1, -1, RAX, R10, R11, -1, -1, -1, R8, R9,
                                            R10, R11, -1, RBX, RBP, R12, R13, R14, R15, -1, -1, -1, RSP, -1, -1, -1};
    if (map[r & 31] < 0) {
        rawFailed_ = true;
        return RAX;
    }
    return Reg(map[r & 31]);
}

int X64::fp(int v) noexcept
{
    if (v < 8)
        return v;
    if (v >= 16 && v < 23)
        return v - 8;
    if (v != 31)
        rawFailed_ = true;
    return 15;
}

/// A register that is none of these, for a value within one instruction (pushed and popped around it).
Reg X64::other(int a, int b, int c) noexcept
{
    for (Reg r : {RAX, RCX, RDX, RSI})
        if (int(r) != a && int(r) != b && int(r) != c)
            return r;
    return RDI;
}

void X64::flagsNow(RawFlags f) noexcept
{
    rawFlags_ = f;
    rawAt_ = buf.size();
}
/// The flags are as they were, though `emit` wrote instructions.
template <class F>
void X64::keepFlags(F&& emit)
{
    const bool known = rawAt_ == buf.size();
    emit();
    if (known)
        rawAt_ = buf.size();
}
void X64::bindHere(Label& l)
{
    keepFlags([&] { bind(l); });
}

void X64::rawImm(int rd, std::uint64_t v)
{
    const Reg d = gp(rd);
    keepFlags([&] {
        if (v)
            movImm(d, v);
        else {
            rex(false, 0, 0, d);  // (not `xor`: the flags)
            b(std::uint8_t(0xB8 | (d & 7)));
            d32(0);
        }
    });
}

void X64::copy(bool wide, Reg d, Reg s)
{
    if (d != s || !wide)
        opReg(wide, 0x8B, d, s);
}

/// `d = n + v`, no flags.
void X64::addTo(bool wide, Reg d, Reg n, std::int64_t v)
{
    if (v != std::int32_t(v)) {
        if (d == n || !wide) {
            rawFailed_ = true;
            return;
        }
        movImm(d, std::uint64_t(v));
        opMem(true, 0x8D, d, mem(d, n, 1));
        return;
    }
    if (v == 0)
        copy(wide, d, n);
    else
        opMem(wide, 0x8D, d, mem(n, std::int32_t(v)));
}
void X64::rawAdd(int rd, int rn, std::int64_t v)
{
    keepFlags([&] { addTo(true, gp(rd), gp(rn), v); });
}

void X64::rawDrop(std::int32_t bytes)
{
    keepFlags([&] { addTo(true, RSP, RSP, bytes); });
}

bool X64::rawLogical(std::uint64_t v, bool wide, std::uint32_t* field) noexcept { return logicalImm(v, wide, field); }

/// The jump on arm64's condition, by what set the flags.
void X64::rawCond(int c, Label& l)
{
    const std::size_t at = buf.size();
    if (rawAt_ != at || rawFlags_ == RawFlags::None) {
        rawFailed_ = true;
        return;
    }
    if (rawFlags_ == RawFlags::Fcmp) {
        // `ucomisd` sets the carry, the parity and the zero flag for no number.
        Label skip;
        switch (c) {
        case 0: jcc(CP, skip); jcc(CE, l); break;
        case 1: jcc(CP, l); jcc(CNE, l); break;
        case 2: case 5: jcc(CP, l); jcc(CAE, l); break;
        case 3: case 4: jcc(CP, skip); jcc(CB, l); break;
        case 6: jcc(CP, l); break;
        case 7: jcc(CNP, l); break;
        case 8: jcc(CP, l); jcc(CA, l); break;
        case 9: jcc(CP, skip); jcc(CBE, l); break;
        case 10: jcc(CAE, l); break;
        case 11: jcc(CB, l); break;
        case 12: jcc(CA, l); break;
        case 13: jcc(CBE, l); break;
        default: rawFailed_ = true;
        }
        bind(skip);
    } else {
        jcc(condOf(c), l);
    }
    rawAt_ = buf.size();
}

Cond X64::condOf(int c) noexcept
{
    static constexpr Cond sub[16] = {CE, CNE, CAE, CB, CS, CNS, CO, CNO, CA, CBE, CGE, CL, CG, CLE, CO, CO};
    const bool carries = c == 2 || c == 3 || c == 8 || c == 9;
    if (c > 13 || rawFlags_ == RawFlags::None || rawFlags_ == RawFlags::Fcmp || (rawFlags_ == RawFlags::Zero && c > 1) ||
        (rawFlags_ == RawFlags::Logic && (carries || c == 6 || c == 7)))
        rawFailed_ = true;
    if (rawFlags_ == RawFlags::Add && carries) {
        // (A sum's carry is arm64's; that of a difference is the other way round.)
        if (c > 3)
            rawFailed_ = true;
        return c == 2 ? CB : CAE;
    }
    return sub[c];
}

void X64::rawZero(bool nz, bool wide, int r, Label& l)
{
    const Reg x = gp(r);
    opReg(wide, 0x85, x, x);
    jcc(nz ? CNE : CE, l);
}

void X64::access(At w, int rt, const Mem& m)
{
    if (rt == kZr && w < At::StrS) {
        switch (w) {
        case At::StrB: movI8(m, 0); return;
        case At::StrH:
            opMem(false, 0xC7, 0, m, -1, 0x66);
            b(0);
            b(0);
            return;
        case At::StrW: mov32(m, 0); return;
        case At::StrX: mov(m, 0); return;
        default: rawFailed_ = true; return;
        }
    }
    switch (w) {
    case At::StrB: mov8(m, gp(rt)); break;
    case At::LdrB: movzx8(gp(rt), m); break;
    case At::LdrSB: movsx8(gp(rt), m); break;
    case At::StrH: mov16(m, gp(rt)); break;
    case At::LdrH: movzx16(gp(rt), m); break;
    case At::LdrSH: movsx16(gp(rt), m); break;
    case At::StrW: mov32(m, gp(rt)); break;
    case At::LdrW: mov32(gp(rt), m); break;
    case At::StrX: mov(m, gp(rt)); break;
    case At::LdrX: mov(gp(rt), m); break;
    case At::StrS: movssStore(m, fp(rt)); break;
    case At::LdrS: movssLoad(fp(rt), m); break;
    case At::StrD: movsdStore(m, fp(rt)); break;
    case At::LdrD: movsdLoad(fp(rt), m); break;
    }
}
void X64::rawMem(At w, int rt, int base, std::int32_t disp)
{
    keepFlags([&] { access(w, rt, mem(gp(base), disp)); });
}

/// With an index: `low`: its low half counts, the other may hold anything.
void X64::accessAt(At w, int rt, Reg base, int index, int shift, bool low)
{
    const Reg x = gp(index);
    const std::uint8_t scale = std::uint8_t(1 << shift);
    if (!low) {
        access(w, rt, mem(base, x, scale));
        return;
    }
    const bool load = w == At::LdrB || w == At::LdrSB || w == At::LdrH || w == At::LdrSH || w == At::LdrW || w == At::LdrX;
    if (load && gp(rt) != base) {
        const Reg t = gp(rt);
        opReg(false, 0x8B, t, x);
        access(w, rt, mem(base, t, scale));
        return;
    }
    // A store, or a load of a double.
    const Reg value = rt != kZr && w < At::StrS ? gp(rt) : x;
    const Reg t = other(base, x, value);
    if (base == RSP) {
        rawFailed_ = true;
        return;
    }
    push(t);
    opReg(false, 0x8B, t, x);
    access(w, rt, mem(base, t, scale));
    pop(t);
}
void X64::rawMemAt(At w, int rt, int base, int index)
{
    keepFlags([&] { accessAt(w, rt, gp(base), index, sizeOf(w), true); });
}

/// A register shifted, as an operand: `kind` 0 lsl, 1 lsr, 2 asr.
void X64::shifted(bool wide, int kind, Reg r, unsigned by)
{
    static constexpr std::uint8_t ext[] = {4, 5, 7};
    if (kind > 2) {
        rawFailed_ = true;
        return;
    }
    if (by) {
        opReg(wide, 0xC1, ext[kind], r);
        b(std::uint8_t(by));
    }
}

/// `d = n op m`; op as in `alu`. `sets`: the flags count. `d` or `n` may be `zr` (31).
void X64::three(bool wide, int op, bool sets, int rd, int rn, Reg m)
{
    const RawFlags f = op == 5 ? RawFlags::Sub : op == 0 ? RawFlags::Add : RawFlags::Logic;
    const std::uint8_t code = std::uint8_t(op * 8 + 3);
    if (rn == kZr) {
        if (rd == kZr) {
            rawFailed_ = true;
            return;
        }
        const Reg d = gp(rd);
        copy(wide, d, m);
        if (op == 5) {
            opReg(wide, 0xF7, 3, d);  // neg
            flagsNow(sets ? f : RawFlags::None);
        } else if (sets || op == 4) {
            rawFailed_ = true;
        }
        return;
    }
    const Reg n = gp(rn);
    if (rd == kZr) {
        if (!sets || (op != 5 && op != 4 && op != 0)) {
            rawFailed_ = true;
            return;
        }
        if (op == 5) {
            opReg(wide, 0x3B, n, m);
        } else if (op == 4) {
            opReg(wide, 0x85, m, n);
        } else {
            const Reg t = other(n, m);
            push(t);
            opReg(wide, 0x8B, t, n);
            opReg(wide, code, t, m);
            pop(t);
        }
        flagsNow(f);
        return;
    }
    const Reg d = gp(rd);
    if (op == 0 && !sets) {
        keepFlags([&] { opMem(wide, 0x8D, d, n == RSP ? mem(m, n, 1) : m == RSP ? mem(m, n, 1) : mem(n, m, 1)); });
        return;
    }
    if (d == m && d != n) {
        if (op != 5) {
            opReg(wide, code, d, n);
        } else if (!sets) {
            opReg(wide, 0xF7, 3, d);
            opReg(wide, 0x03, d, n);
        } else {
            const Reg t = other(d, n);
            push(t);
            opReg(wide, 0x8B, t, n);
            opReg(wide, code, t, m);
            opReg(true, 0x8B, d, t);
            pop(t);
        }
    } else {
        if (d != n)
            opReg(wide, 0x8B, d, n);
        opReg(wide, code, d, m);
    }
    flagsNow(sets ? f : RawFlags::None);
}

/// The same with a second operand that is shifted (`kind`, or 3: extended from `ext` before it goes left).
void X64::threeShifted(bool wide, int op, bool sets, int rd, int rn, int rm, int kind, unsigned by, int ext)
{
    if (rm == kZr) {
        if (rd == kZr && op == 5 && sets) {
            const Reg n = gp(rn);
            opReg(wide, 0x83, 7, n);
            b(0);
            flagsNow(RawFlags::Sub);
        } else if (rd != kZr && !sets && op != 4) {
            if (rn == kZr)
                rawImm(rd, 0);
            else
                keepFlags([&] { copy(wide, gp(rd), gp(rn)); });
        } else {
            rawFailed_ = true;
        }
        return;
    }
    const Reg m = gp(rm);
    if (kind != 3 && !by) {
        three(wide, op, sets, rd, rn, m);
        return;
    }
    const bool lea = op == 0 && !sets && wide && (kind == 0 || kind == 3) && by <= 3 && rd != kZr && rn != kZr;
    const auto operand = [&](Reg t) {
        if (kind != 3)
            copy(wide, t, m);
        else if (ext == 6)
            opReg(true, 0x63, t, m);  // movsxd
        else if (ext == 2)
            opReg(false, 0x8B, t, m);
        else if (ext == 3)
            copy(true, t, m);
        else
            rawFailed_ = true;
    };
    if (lea && (kind == 0 || (kind == 3 && ext == 3))) {
        keepFlags([&] { opMem(true, 0x8D, gp(rd), mem(gp(rn), m, std::uint8_t(1 << by))); });
        return;
    }
    // In the place of the result where that is not the first operand too, else in a register of another's.
    const bool inPlace = rd != kZr && (rn == kZr || gp(rd) != gp(rn));
    const Reg t = inPlace ? gp(rd) : other(rn == kZr ? -1 : gp(rn), m, rd == kZr ? -1 : gp(rd));
    if (!inPlace)
        push(t);
    if (lea) {
        keepFlags([&] {
            operand(t);
            opMem(true, 0x8D, gp(rd), mem(gp(rn), t, std::uint8_t(1 << by)));
        });
    } else {
        operand(t);
        shifted(wide, kind == 3 ? 0 : kind, t, by);
        three(wide, op, sets, rd, rn, t);
    }
    if (!inPlace)
        keepFlags([&] { pop(t); });
}

void X64::threeImm(bool wide, int op, bool sets, int rd, int rn, std::uint64_t v)
{
    const bool fits = wide ? std::int64_t(v) == std::int32_t(v) : true;
    const bool low = wide && op == 4 && v <= 0xFFFFFFFFu;  // (what stays is in the low half)
    const auto with = [&](Reg r, int which) {
        if (which == 4 && rd == kZr) {
            opReg(wide && !low, 0xF7, 0, r);
            d32(std::uint32_t(v));
        } else if (wide && !low) {
            aluI(which, r, std::int32_t(v));
        } else {
            aluI32(which, r, std::int32_t(std::uint32_t(v)));
        }
    };
    const RawFlags f = op == 5 ? RawFlags::Sub : low && v >> 31 ? RawFlags::Zero : RawFlags::Logic;
    if (rn == kZr) {
        if (op == 1 && rd != kZr)
            rawImm(rd, v);
        else
            rawFailed_ = true;
        return;
    }
    const Reg n = gp(rn);
    if (!fits && !low) {
        const Reg t = other(n, rd == kZr ? -1 : gp(rd));
        push(t);
        movImm(t, v);
        three(wide, op, sets, rd, rn, t);
        keepFlags([&] { pop(t); });
        return;
    }
    if (rd == kZr) {
        with(n, op == 5 ? 7 : op);
    } else {
        copy(wide && !low, gp(rd), n);
        with(gp(rd), op);
    }
    flagsNow(sets ? f : RawFlags::None);
}

void X64::bits(std::uint32_t v)
{
    const bool wide = v >> 31;
    const unsigned width = wide ? 64 : 32, r = v >> 16 & 63, s = v >> 10 & 63;
    const int kind = v >> 29 & 3;  // 0 sbfm, 2 ubfm
    const Reg n = gp(int(v >> 5 & 31)), d = gp(int(v & 31));
    if (kind == 1 || kind == 3) {
        rawFailed_ = true;
        return;
    }
    if (r == 0 && (s == 7 || s == 15 || s == 31) && s + 1 < width) {
        keepFlags([&] {
            if (s == 31)
                kind ? opReg(false, 0x8B, d, n) : opReg(true, 0x63, d, n);
            else
                opReg(wide && !kind, 0x0F, d, n, (kind ? 0xB6 : 0xBE) + (s == 15), -1, s == 7 && n >= 4);
        });
        return;
    }
    copy(wide, d, n);
    if (s != width - 1)
        shifted(wide, 0, d, width - 1 - s);
    const unsigned back = r <= s ? r + (width - 1 - s) : r - s - 1;
    shifted(wide, kind ? 1 : 2, d, back);
    flagsNow(RawFlags::None);
}

/// csel and its kin: `d = cond ? n : f(m)`, `f` by `op` 0 as it is, 1 one more, 3 negated.
void X64::pick(std::uint32_t v)
{
    const bool wide = v >> 31;
    const int m = int(v >> 16 & 31), c = int(v >> 12 & 15), n = int(v >> 5 & 31);
    const int op = int(v >> 10 & 1) | int(v >> 29 & 2);
    const Reg d = gp(int(v & 31));
    if (rawAt_ != buf.size() || op == 2) {
        rawFailed_ = true;
        return;
    }
    const bool two = rawFlags_ == RawFlags::Fcmp && c < 10 && c != 6 && c != 7;  // (takes two jumps)
    if (op == 1 && n == kZr && m == kZr && !two) {
        const Cond is = rawFlags_ == RawFlags::Fcmp ? floatCond(c ^ 1) : condOf(c ^ 1);
        keepFlags([&] {
            setcc(is, d);
            opReg(false, 0x0F, d, d, 0xB6, -1, d >= 4);
        });
        return;
    }
    if (op == 0 && !two && n != kZr && m != kZr) {
        const Reg x = gp(n), y = gp(m);
        const Cond is = rawFlags_ == RawFlags::Fcmp ? floatCond(c) : condOf(c);
        keepFlags([&] {
            if (d == x) {
                opReg(wide, 0x0F, d, y, 0x40 | (is ^ 1));
            } else {
                if (d != y)
                    opReg(wide, 0x8B, d, y);
                opReg(wide, 0x0F, d, x, 0x40 | is);
            }
        });
        return;
    }
    Label yes, end;
    rawCond(c, yes);
    const RawFlags f = rawFlags_;
    if (m == kZr)
        op == 1 ? rawImm(int(v & 31), 1) : rawImm(int(v & 31), 0);
    else if (op == 1)
        opMem(wide, 0x8D, d, mem(gp(m), 1));
    else
        copy(wide, d, gp(m));
    if (op == 3 && m != kZr)
        opReg(wide, 0xF7, 3, d);
    jmp(end);
    bind(yes);
    if (n == kZr)
        rawImm(int(v & 31), 0);
    else
        copy(wide, d, gp(n));
    bind(end);
    flagsNow(op == 3 ? RawFlags::None : f);
}

Cond X64::floatCond(int c) noexcept
{
    switch (c) {
    case 6: return CP;
    case 7: return CNP;
    case 10: return CAE;
    case 11: return CB;
    case 12: return CA;
    case 13: return CBE;
    default: rawFailed_ = true; return CE;
    }
}

/// A shift by a register: `kind` as `shifted`.
void X64::shiftBy(bool wide, int kind, Reg d, Reg n, Reg m)
{
    static constexpr std::uint8_t ext[] = {4, 5, 7};
    if (m == RCX && d != RCX) {
        copy(wide, d, n);
        opReg(wide, 0xD3, ext[kind], d);
    } else {
        const Reg t = other(RCX, d, m);
        push(t);
        opReg(true, 0x8B, t, n);
        if (m != RCX) {
            if (d != RCX)
                push(RCX);
            opReg(true, 0x8B, RCX, m);
        }
        opReg(wide, 0xD3, ext[kind], t);
        if (m != RCX && d != RCX)
            pop(RCX);
        opReg(wide, 0x8B, d, t);
        pop(t);
    }
    flagsNow(RawFlags::None);
}

/// As arm64 divides: by zero gives zero, and the least number by -1 itself. 32 bits.
void X64::divide(Reg d, Reg n, Reg m)
{
    Label zero, minus, done;
    push(RAX);
    push(RDX);
    push(m);
    opReg(false, 0x8B, RAX, n);
    cmpI32(mem(RSP), 0);
    jcc(CE, zero);
    cmpI32(mem(RSP), -1);
    jcc(CE, minus);
    cdq();
    opMem(false, 0xF7, 7, mem(RSP));
    jmp(done);
    bind(zero);
    opReg(false, 0x33, RAX, RAX);
    jmp(done);
    bind(minus);
    opReg(false, 0xF7, 3, RAX);
    bind(done);
    mov(mem(RSP), RAX);  // (64 bits, the high half zero)
    mov(RDX, mem(RSP, 8));
    mov(RAX, mem(RSP, 16));
    if (d == RSP)
        rawFailed_ = true;
    mov(d, mem(RSP));
    lea(RSP, mem(RSP, 24));
    flagsNow(RawFlags::None);
}

void X64::multiply(std::uint32_t v)
{
    const bool wide = v >> 31, minus = v >> 15 & 1;
    const unsigned form = v >> 21 & 7;
    const int ra = int(v >> 10 & 31);
    const Reg d = gp(int(v & 31)), n = gp(int(v >> 5 & 31)), m = gp(int(v >> 16 & 31));
    if (form == 1 || form == 5) {
        // smull, umull
        if (ra != kZr || minus) {
            rawFailed_ = true;
            return;
        }
        const auto widen = [&](Reg to, Reg from) { form == 1 ? opReg(true, 0x63, to, from) : opReg(false, 0x8B, to, from); };
        const Reg t = other(d, n, m);
        push(t);
        widen(t, m);
        widen(d, n);
        imul64(d, t);
        pop(t);
        flagsNow(RawFlags::None);
        return;
    }
    if (form != 0) {
        rawFailed_ = true;
        return;
    }
    const auto product = [&](Reg to) {
        if (to == m) {
            opReg(wide, 0x0F, to, n, 0xAF);
        } else {
            copy(wide, to, n);
            opReg(wide, 0x0F, to, m, 0xAF);
        }
    };
    if (ra == kZr) {
        product(d);
        if (minus)
            opReg(wide, 0xF7, 3, d);
    } else if (const Reg x = gp(ra); d != x) {
        product(d);
        if (minus)
            opReg(wide, 0xF7, 3, d);
        opReg(wide, 0x03, d, x);
    } else {
        const Reg t = other(d, n, m);
        push(t);
        product(t);
        opReg(wide, minus ? 0x2B : 0x03, d, t);
        pop(t);
    }
    flagsNow(RawFlags::None);
}

/// Two doubles: `op` of `sse`.
void X64::twoDoubles(std::uint8_t op, int d, int n, int m)
{
    if (d == m && d != n) {
        if (op == 0x58 || op == 0x59) {
            sse(op, d, n);
            return;
        }
        lea(RSP, mem(RSP, -8));
        movsdStore(mem(RSP), m);
        movaps(d, n);
        opMem(false, 0x0F, d, mem(RSP), op, 0xF2);
        lea(RSP, mem(RSP, 8));
        return;
    }
    if (d != n)
        movaps(d, n);
    sse(op, d, m);
}

/// The int32 of a double as `ToInt32` has it: that of the low bits of what it is without its fraction.
void X64::rawToInt32(int rd, int x)
{
    const Reg d = gp(rd);
    const int y = fp(x);
    Label big, end;
    cvttsd2si64(d, y);
    aluI(7, d, 1);
    jcc(CNO, end);
    // Past 63 bits: the mantissa goes left by the exponent, or all of it is past the low half.
    const Reg t = other(d, RCX);
    const Reg u = other(d, RCX, t);
    const bool keep = d != RCX;
    push(t);
    push(u);
    if (keep)
        push(RCX);
    movqFromX(t, y);
    opReg(true, 0x8B, u, t);
    Label none, plus, have;
    opReg(true, 0x8B, RCX, t);
    shiftI(5, RCX, 52);
    aluI32(4, RCX, 0x7FF);
    aluI32(5, RCX, 1075);
    aluI32(7, RCX, 31);
    jcc(CA, none);
    opReg(false, 0x8B, u, u);  // (its low half is all that stays)
    shiftCl32(4, u);
    test(t, t);
    jcc(CNS, have);
    neg32(u);
    jmp(have);
    bind(none);
    opReg(false, 0x33, u, u);
    bind(have);
    if (keep)
        pop(RCX);
    opReg(false, 0x8B, d, u);
    pop(u);
    pop(t);
    bind(end);
    opReg(false, 0x8B, d, d);
    flagsNow(RawFlags::None);
}

/// The int32 a double is: equal when it is one (and not minus zero).
void X64::rawExactInt32(int rd, int x)
{
    const Reg d = gp(rd);
    const int y = fp(x), t = y == 15 ? 14 : 15;
    const Reg g = other(d);
    cvttsd2si32(d, y);
    push(g);
    lea(RSP, mem(RSP, -16));
    movsdStore(mem(RSP), t);
    cvtsi2sd32(t, d);
    movqFromX(g, t);
    movsdLoad(t, mem(RSP));
    movsdStore(mem(RSP, 8), y);
    alu(7, g, mem(RSP, 8));
    lea(RSP, mem(RSP, 16));
    pop(g);
    flagsNow(RawFlags::Sub);
}

void X64::doubles(std::uint32_t v)
{
    const int d = int(v & 31), n = int(v >> 5 & 31), m = int(v >> 16 & 31);
    if ((v & 0xFFE0FC17u) == 0x1E602000u) {
        // fcmp
        const int x = fp(n);
        if (v & 8) {
            b(0x6A);  // push 0
            b(0);
            opMem(false, 0x0F, x, mem(RSP), 0x2E, 0x66);
            lea(RSP, mem(RSP, 8));
        } else {
            ucomisd(x, fp(m));
        }
        flagsNow(RawFlags::Fcmp);
        return;
    }
    if ((v & 0xFFE00C00u) == 0x1E600C00u) {
        // fcsel
        const int x = fp(n), y = fp(m), to = fp(d);
        if (to == y && to != x) {
            Label keep;
            rawCond(int(v >> 12 & 15) ^ 1, keep);
            keepFlags([&] { movaps(to, x); });
            bindHere(keep);
        } else {
            keepFlags([&] {
                if (to != x)
                    movaps(to, x);
            });
            Label keep;
            rawCond(int(v >> 12 & 15), keep);
            keepFlags([&] {
                if (to != y)
                    movaps(to, y);
            });
            bindHere(keep);
        }
        return;
    }
    if ((v & 0xFFE01FE0u) == 0x1E601000u) {
        // fmov of a constant
        const std::uint32_t i = v >> 13 & 0xFF;
        const std::uint64_t bits = std::uint64_t(i >> 7) << 63 | (i & 0x40 ? 0x3FC0000000000000ull : 0x4000000000000000ull) | std::uint64_t(i & 0x3F) << 48;
        keepFlags([&] {
            push(RAX);
            movImm(RAX, bits);
            movqToX(fp(d), RAX);
            pop(RAX);
        });
        return;
    }
    switch (v & 0xFFE0FC00u) {
    case 0x1E602800u: keepFlags([&] { twoDoubles(0x58, fp(d), fp(n), fp(m)); }); return;
    case 0x1E603800u: keepFlags([&] { twoDoubles(0x5C, fp(d), fp(n), fp(m)); }); return;
    case 0x1E600800u: keepFlags([&] { twoDoubles(0x59, fp(d), fp(n), fp(m)); }); return;
    case 0x1E601800u: keepFlags([&] { twoDoubles(0x5E, fp(d), fp(n), fp(m)); }); return;
    case 0x1E605800u: case 0x1E604800u: {
        // fmin, fmax: not in the place of an operand.
        const bool less = (v & 0xFFE0FC00u) == 0x1E605800u;
        const int x = fp(n), y = fp(m), to = fp(d);
        if (to != y) {
            if (to != x)
                movaps(to, x);
            if (x != y)
                less ? minsd(to, y) : maxsd(to, y);
        } else if (to != x) {
            less ? minsd(to, x) : maxsd(to, x);
        }
        flagsNow(RawFlags::None);
        return;
    }
    default: break;
    }
    const std::uint32_t one = v & 0xFFFFFC00u;
    switch (one) {
    case 0x1E604000u: keepFlags([&] { movaps(fp(d), fp(n)); }); return;
    case 0x1E60C000u: case 0x1E614000u: {
        const bool neg = one == 0x1E614000u;
        const int x = fp(n), to = fp(d);
        const auto psll = [&](int r, int ext, std::uint8_t by) {
            opReg(false, 0x0F, ext, r, 0x73, 0x66);
            b(by);
        };
        if (!neg) {
            keepFlags([&] {
                if (to != x)
                    movaps(to, x);
                psll(to, 6, 1);
                psll(to, 2, 1);
            });
        } else if (to != x) {
            keepFlags([&] {
                opReg(false, 0x0F, to, to, 0x76, 0x66);  // pcmpeqd
                psll(to, 6, 63);
                xorps(to, x);
            });
        } else {
            push(RAX);
            movqFromX(RAX, x);
            opReg(true, 0x0F, 7, RAX, 0xBA);  // btc rax, 63
            b(63);
            movqToX(to, RAX);
            pop(RAX);
            flagsNow(RawFlags::None);
        }
        return;
    }
    case 0x1E61C000u: keepFlags([&] { sqrtsd(fp(d), fp(n)); }); return;
    case 0x1E624000u: keepFlags([&] { cvtsd2ss(fp(d), fp(n)); }); return;
    case 0x1E22C000u: keepFlags([&] { cvtss2sd(fp(d), fp(n)); }); return;
    case 0x1E64C000u: keepFlags([&] { ceilsd(fp(d), fp(n)); }); return;
    case 0x1E654000u: keepFlags([&] { floorsd(fp(d), fp(n)); }); return;
    case 0x1E65C000u: keepFlags([&] { truncsd(fp(d), fp(n)); }); return;
    case 0x1E620000u: keepFlags([&] { cvtsi2sd32(fp(d), gp(n)); }); return;
    case 0x9E620000u: keepFlags([&] { cvtsi2sd64(fp(d), gp(n)); }); return;
    case 0x1E630000u: {
        const Reg x = gp(n);
        keepFlags([&] {
            push(x);
            opReg(false, 0x8B, x, x);
            cvtsi2sd64(fp(d), x);
            pop(x);
        });
        return;
    }
    // (Of what is out of range the least number, where arm64 has the nearest: whoever asks compares it with what it was.)
    case 0x1E780000u: keepFlags([&] { cvttsd2si32(gp(d), fp(n)); }); return;
    case 0x9E780000u: keepFlags([&] { cvttsd2si64(gp(d), fp(n)); }); return;
    case 0x1E260000u: keepFlags([&] { movdFromX(gp(d), fp(n)); }); return;
    case 0x1E270000u: keepFlags([&] { movdToX(fp(d), gp(n)); }); return;
    case 0x9E660000u: keepFlags([&] { movqFromX(gp(d), fp(n)); }); return;
    case 0x9E670000u:
        keepFlags([&] {
            if (n == kZr)
                xorps(fp(d), fp(d));
            else
                movqToX(fp(d), gp(n));
        });
        return;
    case 0x9E432C00u:  // ucvtf d, x, #53
        push(RAX);
        cvtsi2sd64(fp(d), gp(n));
        movImm(RAX, 0x3CA0000000000000ull);
        push(RAX);
        opMem(false, 0x0F, fp(d), mem(RSP), 0x59, 0xF2);
        pop(RAX);
        pop(RAX);
        flagsNow(RawFlags::None);
        return;
    default: rawFailed_ = true;
    }
}

/// Loads and stores in their other forms.
void X64::memory(std::uint32_t v)
{
    const int rt = int(v & 31), rn = int(v >> 5 & 31);
    if ((v & 0x3A000000u) == 0x28000000u) {
        // A pair of words: at an offset, or (`after`) the base moves on after it.
        const bool load = v >> 22 & 1, after = (v >> 23 & 3) == 1;
        const int rt2 = int(v >> 10 & 31);
        const std::int32_t off = std::int32_t(v << 10) >> 25;
        if (v >> 30 != 2 || (!after && (v >> 23 & 3) != 2)) {
            rawFailed_ = true;
            return;
        }
        const std::int32_t at = after ? 0 : 8 * off;
        const Reg base = gp(rn);
        const At w = load ? At::LdrX : At::StrX;
        keepFlags([&] {
            const bool turn = load && rt != kZr && gp(rt) == base;
            access(w, turn ? rt2 : rt, mem(base, at + (turn ? 8 : 0)));
            access(w, turn ? rt : rt2, mem(base, at + (turn ? 0 : 8)));
            if (after)
                addTo(true, base, base, 8 * off);
        });
        return;
    }
    const unsigned size = v >> 30, opc = v >> 22 & 3;
    const bool vector = v >> 26 & 1;
    if ((v & 0x3B000000u) != 0x38000000u || (vector && !(size == 0 && opc >= 2)) || (!vector && opc > 1)) {
        rawFailed_ = true;
        return;
    }
    const Reg base = gp(rn);
    static constexpr At form[4][2] = {{At::StrB, At::LdrB}, {At::StrH, At::LdrH}, {At::StrW, At::LdrW}, {At::StrX, At::LdrX}};
    if (v >> 21 & 1) {
        const unsigned option = v >> 13 & 7;
        if ((v >> 10 & 3) != 2 || vector || (option != 2 && option != 3)) {
            rawFailed_ = true;
            return;
        }
        keepFlags([&] { accessAt(form[size][opc], rt, base, int(v >> 16 & 31), v >> 12 & 1 ? int(size) : 0, option == 2); });
        return;
    }
    const std::int32_t off = std::int32_t(v << 11) >> 23;
    const unsigned mode = v >> 10 & 3;  // 0 at an offset, 1 moved on after it
    if (mode > 1) {
        rawFailed_ = true;
        return;
    }
    keepFlags([&] {
        const Mem m = mem(base, mode ? 0 : off);
        if (vector)
            opMem(false, 0x0F, fp(rt), m, opc == 3 ? 0x10 : 0x11);  // movups
        else
            access(form[size][opc], rt, m);
        if (mode)
            addTo(true, base, base, off);
    });
}

void X64::raw(std::uint32_t v)
{
    const bool wide = v >> 31;
    const int d = int(v & 31), n = int(v >> 5 & 31), m = int(v >> 16 & 31);
    static constexpr int kLogic[] = {4, 1, 6, 4};
    if (turned_ >= 0 && (v & 0xFFFFFC00u) != 0xDAC01000u) {
        rawFailed_ = true;
        return;
    }
    if ((v & 0x1F200000u) == 0x0B000000u) {
        threeShifted(wide, v >> 30 & 1 ? 5 : 0, v >> 29 & 1, d, n, m, int(v >> 22 & 3), v >> 10 & 63);
    } else if ((v & 0x1FE00000u) == 0x0B200000u) {
        const int ext = int(v >> 13 & 7);
        threeShifted(wide, v >> 30 & 1 ? 5 : 0, v >> 29 & 1, d, n, m, 3, v >> 10 & 7, ext);
    } else if ((v & 0x1F800000u) == 0x11000000u) {
        std::int64_t k = std::int64_t(v >> 10 & 0xFFF) << (v >> 22 & 1 ? 12 : 0);
        const bool sub = v >> 30 & 1;
        if (!(v >> 29 & 1)) {
            if (n == kZr || d == kZr)
                rawFailed_ = true;  // (the machine's stack pointer: the templates' is x28)
            else
                keepFlags([&] { addTo(wide, gp(d), gp(n), sub ? -k : k); });
        } else if (!sub && !k) {
            rawFailed_ = true;
        } else {
            // (A sum with a constant sets the flags that the difference with its negative does.)
            threeImm(wide, 5, true, d, n, std::uint64_t(sub ? k : -k));
        }
    } else if ((v & 0x1F000000u) == 0x0A000000u) {
        const int op = int(v >> 29 & 3);
        if (v >> 21 & 1) {
            if (op == 1 && n == kZr && !(v >> 10 & 63)) {
                keepFlags([&] {
                    copy(wide, gp(d), gp(m));
                    opReg(wide, 0xF7, 2, gp(d));  // not
                });
            } else {
                rawFailed_ = true;
            }
        } else if (op == 1 && n == kZr && !(v >> 10 & 63) && m != kZr) {
            keepFlags([&] { copy(wide, gp(d), gp(m)); });
        } else {
            threeShifted(wide, kLogic[op], op == 3, d, n, m, int(v >> 22 & 3), v >> 10 & 63);
        }
    } else if ((v & 0x1F800000u) == 0x12000000u) {
        const int op = int(v >> 29 & 3);
        threeImm(wide, kLogic[op], op == 3, d, n, logicalValue(v, wide));
    } else if ((v & 0x1F800000u) == 0x13000000u) {
        bits(v);
    } else if ((v & 0xFF800000u) == 0xF2800000u) {
        // movk
        const Reg r = gp(d);
        const std::uint8_t by = std::uint8_t(16 * (v >> 21 & 3));
        if (by) {
            opReg(true, 0xC1, 1, r);  // ror
            b(by);
        }
        b(0x66);
        rex(false, 0, 0, r);
        b(std::uint8_t(0xB8 | (r & 7)));
        b(std::uint8_t(v >> 5));
        b(std::uint8_t(v >> 13));
        if (by) {
            opReg(true, 0xC1, 0, r);  // rol
            b(by);
        }
        flagsNow(RawFlags::None);
    } else if ((v & 0x1FE00000u) == 0x1A800000u) {
        pick(v);
    } else if ((v & 0xFFE0FC1Fu) == 0xFA402000u) {
        // ccmp n, m, #0, hs: lower, where it was lower
        Label below;
        rawCond(3, below);
        if (rawFlags_ != RawFlags::Sub)
            rawFailed_ = true;
        cmp(gp(n), gp(m));
        flagsNow(RawFlags::Sub);
        bindHere(below);
    } else if ((v & 0x7FE00000u) == 0x1AC00000u) {
        const unsigned op = v >> 10 & 63;
        if (op >= 8 && op <= 10)
            shiftBy(wide, int(op - 8), gp(d), gp(n), gp(m));
        else if (op == 3 && !wide)
            divide(gp(d), gp(n), gp(m));
        else
            rawFailed_ = true;
    } else if ((v & 0x7FFF0000u) == 0x5AC00000u) {
        const unsigned op = v >> 10 & 63;
        const Reg to = gp(d), x = gp(n);
        if (op == 0 && wide) {
            turned_ = n;  // rbit, whose zeros above are counted next: those below
            turnedTo_ = d;
            return;
        }
        if (op == 4) {
            Label some;
            if (turned_ >= 0) {
                if (turnedTo_ != n)
                    rawFailed_ = true;
                const Reg y = gp(turned_);
                turned_ = -1;
                opReg(true, 0x0F, to, y, 0xBC);  // bsf
                jcc(CNE, some);
                movImm(to, 64);
                bind(some);
            } else {
                opReg(wide, 0x0F, to, x, 0xBD);  // bsr
                jcc(CNE, some);
                movImm(to, wide ? 127 : 63);
                bind(some);
                aluI32(6, to, wide ? 63 : 31);
            }
        } else if (op == 1 && !wide) {
            copy(false, to, x);
            bswap(to, 4);
            opReg(false, 0xC1, 0, to);
            b(16);
        } else if ((op == 2 && !wide) || (op == 3 && wide)) {
            copy(wide, to, x);
            bswap(to, wide ? 8 : 4);
        } else {
            rawFailed_ = true;
        }
        flagsNow(RawFlags::None);
    } else if ((v & 0x1F000000u) == 0x1B000000u) {
        multiply(v);
    } else if ((v & 0x0A000000u) == 0x08000000u) {
        memory(v);
    } else if ((v & 0xFFE0FC00u) == 0x5EE08400u) {
        keepFlags([&] {
            const int to = fp(d), x = fp(n), y = fp(m);
            if (to != x && to != y)
                movaps(to, x);
            opReg(false, 0x0F, to, to == y ? x : y, 0xD4, 0x66);  // paddq
        });
    } else if ((v & 0xFFE0FC00u) == 0x7EE08400u) {
        const int to = fp(d), x = fp(n), y = fp(m);
        const bool turned = to == y && to != x;  // (then by way of v31, if the first is there)
        if (turned && x != 15)
            rawFailed_ = true;
        keepFlags([&] {
            if (to != x && !turned)
                movaps(to, x);
            opReg(false, 0x0F, turned ? x : to, y, 0xFB, 0x66);  // psubq
            if (turned)
                movaps(to, x);
        });
    } else if ((v & 0x7F000000u) == 0x1E000000u) {
        doubles(v);
    } else if ((v & 0xFFFFFC1Fu) == 0xD61F0000u) {
        jmp(gp(n));
    } else if ((v & 0xFFE0001Fu) == 0xD4200000u) {
        int3();
    } else {
        rawFailed_ = true;
    }
}

void X64::rawCall(int r) { callReg(gp(r)); }
void X64::callRuntimeAt(int r)
{
    callReg(gp(r));
    mov(RDI, RAX);
}
void X64::rawAddress(int rd, Label& l)
{
    const Reg d = gp(rd);
    rex(true, d, 0, 0);
    b(0x8D);
    b(std::uint8_t((d & 7) << 3 | 5));
    rel32To(l);
}

}  // namespace jit
}  // namespace vm
}  // namespace internal
}  // namespace script
#endif

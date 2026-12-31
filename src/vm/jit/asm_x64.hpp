// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// A small x86-64 macro assembler for the vm core's baseline compiler: the instruction forms the templates use, labels with
// fix-ups, and nothing else. It writes into a byte vector; the caller copies the result into executable memory.
#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

namespace script {
namespace internal {
namespace vm {
namespace jit {

enum Reg : std::uint8_t
{
    RAX = 0, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15,
    // Named by the register lists the targets share; none is allocated here (`kExtraGpr` is 0).
    R16, R17, R18, R19, R20, R21, R22, R23
};

enum Cond : std::uint8_t
{
    CO = 0, CNO = 1, CB = 2, CAE = 3, CE = 4, CNE = 5, CBE = 6, CA = 7, CS = 8, CNS = 9, CP = 10, CNP = 11, CL = 12, CGE = 13,
    CLE = 14, CG = 15
};

/// An address: `base + index * scale + disp`.
struct Mem
{
    Reg base;
    std::int32_t disp = 0;
    int index = -1;  ///< a Reg, or -1 for none
    std::uint8_t scale = 1;
    bool low = false;  ///< only the low half of the index counts (`kLowIndex`)
};
inline Mem mem(Reg base, std::int32_t disp = 0) { return Mem{base, disp, -1, 1}; }
inline Mem mem(Reg base, Reg index, std::uint8_t scale, std::int32_t disp = 0) { return Mem{base, disp, index, scale}; }

struct Label
{
    std::int32_t pos = -1;           ///< where it is bound, or -1
    std::vector<std::int32_t> uses;  ///< offsets of 32-bit displacements waiting for it
    bool bound() const noexcept { return pos >= 0; }
    bool waited() const noexcept { return !uses.empty(); }
};

class X64
{
public:
    std::vector<std::uint8_t> buf;

private:
    std::size_t stored_ = ~std::size_t(0);  ///< where the last instruction, a store of a register to the stack, ends
    Reg storedReg_ = RAX;
    std::int32_t storedDisp_ = 0;
    bool storedWide_ = false;
    Reg storedBase_ = RSP;
    std::size_t storedX_ = ~std::size_t(0);  ///< where the last instruction, a store of an xmm register to the stack, ends
    int storedXReg_ = 0;
    Reg storedXBase_ = RSP;
    std::int32_t storedXDisp_ = 0;
    std::size_t zeroed_ = ~std::size_t(0);  ///< where the last instruction, a 32-bit write of `zeroedReg_`, ends
    Reg zeroedReg_ = RAX;
    void noteStore(Reg s, const Mem& m, bool wide)
    {
        if (m.index < 0) {
            stored_ = buf.size();
            storedReg_ = s;
            storedBase_ = m.base;
            storedDisp_ = m.disp;
            storedWide_ = wide;
        }
    }
    /// The register the instruction just before stored to `m` (no index), of that width; else -1.
    int justStored(const Mem& m, bool wide) const
    {
        return stored_ == buf.size() && m.index < 0 && m.base == storedBase_ && m.disp == storedDisp_ && wide == storedWide_
                   ? int(storedReg_)
                   : -1;
    }

public:

    std::int32_t here() const noexcept { return std::int32_t(buf.size()); }

    // ---- raw ----
    void b(std::uint8_t v) { buf.push_back(v); }
    void d32(std::uint32_t v)
    {
        for (int i = 0; i < 4; ++i)
            buf.push_back(std::uint8_t(v >> (8 * i)));
    }
    void d64(std::uint64_t v)
    {
        for (int i = 0; i < 8; ++i)
            buf.push_back(std::uint8_t(v >> (8 * i)));
    }
    void align(int n)
    {
        while (buf.size() % std::size_t(n))
            buf.push_back(0x90);
    }

    // ---- labels ----
    void bind(Label& l)
    {
        stored_ = ~std::size_t(0);
        zeroed_ = ~std::size_t(0);
        storedX_ = ~std::size_t(0);
        rawAt_ = ~std::size_t(0);
        l.pos = here();
        for (std::int32_t at : l.uses)
            patch32(at, l.pos - (at + 4));
        l.uses.clear();
    }
    void patch32(std::int32_t at, std::int32_t v) { std::memcpy(&buf[std::size_t(at)], &v, 4); }
    void rel32To(Label& l)
    {
        if (l.bound()) {
            d32(std::uint32_t(l.pos - (here() + 4)));
        } else {
            l.uses.push_back(here());
            d32(0);
        }
    }
    void jmp(Label& l)
    {
        b(0xE9);
        rel32To(l);
    }
    void jcc(Cond c, Label& l)
    {
        b(0x0F);
        b(std::uint8_t(0x80 | c));
        rel32To(l);
    }
    void call(Label& l)
    {
        b(0xE8);
        rel32To(l);
    }

    // ---- encoding helpers ----
    void rex(bool w, int reg, int index, int base, bool force = false)
    {
        const std::uint8_t r = std::uint8_t(0x40 | (w ? 8 : 0) | ((reg & 8) ? 4 : 0) | ((index & 8) ? 2 : 0) | ((base & 8) ? 1 : 0));
        if (r != 0x40 || force)
            b(r);
    }
    void modrmReg(int reg, int rm) { b(std::uint8_t(0xC0 | ((reg & 7) << 3) | (rm & 7))); }
    void modrmMem(int reg, const Mem& m)
    {
        const int base = m.base & 7;
        const bool needSib = m.index >= 0 || base == 4;
        int mod;
        if (m.disp == 0 && base != 5)
            mod = 0;
        else if (m.disp >= -128 && m.disp <= 127)
            mod = 1;
        else
            mod = 2;
        b(std::uint8_t((mod << 6) | ((reg & 7) << 3) | (needSib ? 4 : base)));
        if (needSib) {
            int ss = 0;
            switch (m.scale) {
            case 2: ss = 1; break;
            case 4: ss = 2; break;
            case 8: ss = 3; break;
            default: ss = 0;
            }
            const int idx = m.index >= 0 ? (m.index & 7) : 4;
            b(std::uint8_t((ss << 6) | (idx << 3) | base));
        }
        if (mod == 1)
            b(std::uint8_t(m.disp));
        else if (mod == 2)
            d32(std::uint32_t(m.disp));
    }
    /// prefix, REX, one or two opcode bytes, modrm with a memory operand.
    void opMem(bool w, std::uint8_t op1, int reg, const Mem& m, int op2 = -1, int prefix = -1)
    {
        if (prefix >= 0)
            b(std::uint8_t(prefix));
        rex(w, reg, m.index >= 0 ? m.index : 0, m.base);
        b(op1);
        if (op2 >= 0)
            b(std::uint8_t(op2));
        modrmMem(reg, m);
    }
    void opReg(bool w, std::uint8_t op1, int reg, int rm, int op2 = -1, int prefix = -1, bool forceRex = false)
    {
        if (prefix >= 0)
            b(std::uint8_t(prefix));
        rex(w, reg, 0, rm, forceRex);
        b(op1);
        if (op2 >= 0)
            b(std::uint8_t(op2));
        modrmReg(reg, rm);
    }

    // ---- moves ----
    void mov(Reg d, Reg s) { opReg(true, 0x8B, d, s); }
    void mov32(Reg d, Reg s)
    {
        // A register the instruction just before wrote as 32 bits is zero-extended already.
        if (d == s && zeroed_ == buf.size() && zeroedReg_ == d)
            return;
        opReg(false, 0x8B, d, s);
        zeroed_ = buf.size();
        zeroedReg_ = d;
    }
    // A load of the place the instruction just before stored a register to (no index) reads what the register holds: a
    // copy of it, not a load that waits for the store; none of a 64-bit one into the same register, a 32-bit one only
    // zero-extends. A label between ends this (`bind`).
    void mov(Reg d, const Mem& m)
    {
        if (const int r = justStored(m, true); r >= 0) {
            if (r != int(d))
                opReg(true, 0x8B, d, Reg(r));
            return;
        }
        opMem(true, 0x8B, d, m);
    }
    void mov(const Mem& m, Reg s)
    {
        opMem(true, 0x89, s, m);
        noteStore(s, m, true);
    }
    void mov32(Reg d, const Mem& m)
    {
        if (const int r = justStored(m, false); r >= 0) {
            mov32(d, Reg(r));
            return;
        }
        opMem(false, 0x8B, d, m);
        zeroed_ = buf.size();
        zeroedReg_ = d;
    }
    void mov32(const Mem& m, Reg s)
    {
        opMem(false, 0x89, s, m);
        noteStore(s, m, false);
    }
    void mov16(const Mem& m, Reg s) { opMem(false, 0x89, s, m, -1, 0x66); }
    void mov8(const Mem& m, Reg s)
    {
        rex(false, s, m.index >= 0 ? m.index : 0, m.base, s >= 4);
        b(0x88);
        modrmMem(s, m);
    }
    void movzx8(Reg d, const Mem& m) { opMem(false, 0x0F, d, m, 0xB6); }
    void movzx16(Reg d, const Mem& m) { opMem(false, 0x0F, d, m, 0xB7); }
    void movzx8(Reg d, Reg s)
    {
        rex(false, d, 0, s, s >= 4);
        b(0x0F);
        b(0xB6);
        modrmReg(d, s);
    }
    void movsx32(Reg d, Reg s) { opReg(true, 0x63, d, s); }
    /// Store a sign-extended 32-bit immediate as 64 bits.
    void mov(const Mem& m, std::int32_t imm)
    {
        opMem(true, 0xC7, 0, m);
        d32(std::uint32_t(imm));
    }
    void mov32(const Mem& m, std::int32_t imm)
    {
        opMem(false, 0xC7, 0, m);
        d32(std::uint32_t(imm));
    }
    void movImm(Reg d, std::uint64_t v)
    {
        if (v == 0) {
            opReg(false, 0x33, d, d);  // xor r32, r32
        } else if (v <= 0xFFFFFFFFull) {
            rex(false, 0, 0, d);
            b(std::uint8_t(0xB8 | (d & 7)));
            d32(std::uint32_t(v));
        } else if (std::int64_t(v) >= -2147483648ll && std::int64_t(v) < 0) {
            rex(true, 0, 0, d);
            b(0xC7);
            modrmReg(0, d);
            d32(std::uint32_t(v));
        } else {
            rex(true, 0, 0, d);
            b(std::uint8_t(0xB8 | (d & 7)));
            d64(v);
        }
    }
    void lea(Reg d, const Mem& m) { opMem(true, 0x8D, d, m); }

    // ---- ALU: op = 0 add, 1 or, 4 and, 5 sub, 6 xor, 7 cmp ----
    void alu(int op, Reg d, Reg s) { opReg(true, std::uint8_t(op * 8 + 3), d, s); }
    void alu32(int op, Reg d, Reg s) { opReg(false, std::uint8_t(op * 8 + 3), d, s); }
    void alu(int op, Reg d, const Mem& m) { opMem(true, std::uint8_t(op * 8 + 3), d, m); }
    void alu32(int op, Reg d, const Mem& m) { opMem(false, std::uint8_t(op * 8 + 3), d, m); }
    void alu(int op, const Mem& m, Reg s) { opMem(true, std::uint8_t(op * 8 + 1), s, m); }
    void alu32(int op, const Mem& m, Reg s) { opMem(false, std::uint8_t(op * 8 + 1), s, m); }
    void aluI(int op, Reg d, std::int32_t imm)
    {
        if (imm >= -128 && imm <= 127) {
            opReg(true, 0x83, op, d);
            b(std::uint8_t(imm));
        } else {
            opReg(true, 0x81, op, d);
            d32(std::uint32_t(imm));
        }
    }
    void aluI32(int op, Reg d, std::int32_t imm)
    {
        if (imm >= -128 && imm <= 127) {
            opReg(false, 0x83, op, d);
            b(std::uint8_t(imm));
        } else {
            opReg(false, 0x81, op, d);
            d32(std::uint32_t(imm));
        }
    }
    void aluI(int op, const Mem& m, std::int32_t imm)
    {
        if (imm >= -128 && imm <= 127) {
            opMem(true, 0x83, op, m);
            b(std::uint8_t(imm));
        } else {
            opMem(true, 0x81, op, m);
            d32(std::uint32_t(imm));
        }
    }
    void aluI32(int op, const Mem& m, std::int32_t imm)
    {
        if (imm >= -128 && imm <= 127) {
            opMem(false, 0x83, op, m);
            b(std::uint8_t(imm));
        } else {
            opMem(false, 0x81, op, m);
            d32(std::uint32_t(imm));
        }
    }
    void add(Reg d, Reg s) { alu(0, d, s); }
    void sub(Reg d, Reg s) { alu(5, d, s); }
    void and_(Reg d, Reg s) { alu(4, d, s); }
    void or_(Reg d, Reg s) { alu(1, d, s); }
    void xor_(Reg d, Reg s) { alu(6, d, s); }
    void cmp(Reg d, Reg s) { alu(7, d, s); }
    void cmp(Reg d, const Mem& m) { alu(7, d, m); }
    void cmp(const Mem& m, Reg s) { alu(7, m, s); }
    void cmpI(Reg d, std::int32_t imm) { aluI(7, d, imm); }
    void cmpI(const Mem& m, std::int32_t imm) { aluI(7, m, imm); }
    void cmpI32(const Mem& m, std::int32_t imm) { aluI32(7, m, imm); }
    void test(Reg a, Reg c) { opReg(true, 0x85, c, a); }
    void test32(Reg a, Reg c) { opReg(false, 0x85, c, a); }
    /// To `l` if the 32 bits of `r` are zero (`nz`: if they are not). No flags to rely on after it.
    void jz32(Reg r, Label& l, bool nz = false)
    {
        test32(r, r);
        jcc(nz ? CNE : CE, l);
    }
    void jz(Reg r, Label& l, bool nz = false)
    {
        test(r, r);
        jcc(nz ? CNE : CE, l);
    }
    void testI(Reg a, std::int32_t imm)
    {
        opReg(true, 0xF7, 0, a);
        d32(std::uint32_t(imm));
    }
    void testI32(const Mem& m, std::uint32_t imm)
    {
        opMem(false, 0xF7, 0, m);
        d32(imm);
    }
    void cmpI16(const Mem& m, std::uint16_t imm)
    {
        opMem(false, 0x81, 7, m, -1, 0x66);
        b(std::uint8_t(imm));
        b(std::uint8_t(imm >> 8));
    }
    void movI8(const Mem& m, std::uint8_t imm)
    {
        opMem(false, 0xC6, 0, m);
        b(imm);
    }
    void cmpI8(const Mem& m, std::uint8_t imm)
    {
        opMem(false, 0x80, 7, m);
        b(imm);
    }
    void testI8(const Mem& m, std::uint8_t imm)
    {
        opMem(false, 0xF6, 0, m);
        b(imm);
    }
    void orI8(const Mem& m, std::uint8_t imm)
    {
        opMem(false, 0x80, 1, m);
        b(imm);
    }
    void andI8(const Mem& m, std::uint8_t imm)
    {
        opMem(false, 0x80, 4, m);
        b(imm);
    }
    void imulI32(Reg d, Reg s, std::int32_t imm)
    {
        opReg(false, 0x69, d, s);
        d32(std::uint32_t(imm));
    }
    void clz32(Reg r)
    {
        // 32 less the highest bit of 2x + 1, which is never zero.
        mov32(r, r);
        add(r, r);
        aluI(1, r, 1);
        opReg(true, 0x0F, r, r, 0xBD);
        neg32(r);
        aluI32(0, r, 32);
    }
    void imul32(Reg d, Reg s) { opReg(false, 0x0F, d, s, 0xAF); }
    void imul64(Reg d, Reg s) { opReg(true, 0x0F, d, s, 0xAF); }
    void mulWrap32(Reg d, Reg s) { imul32(d, s); }  ///< the low 32 bits; flags not to be read
    void mul64(Reg d, Reg s) { imul64(d, s); }  ///< the low 64 bits; flags not to be read
    void neg32(Reg r) { opReg(false, 0xF7, 3, r); }
    void not32(Reg r) { opReg(false, 0xF7, 2, r); }
    void inc32(const Mem& m) { opMem(false, 0xFF, 0, m); }
    void dec32(const Mem& m) { opMem(false, 0xFF, 1, m); }
    // shifts: kind 4 shl, 5 shr, 7 sar
    void shiftI(int kind, Reg r, int n)
    {
        opReg(true, 0xC1, kind, r);
        b(std::uint8_t(n));
    }
    void shiftI32(int kind, Reg r, int n)
    {
        opReg(false, 0xC1, kind, r);
        b(std::uint8_t(n));
    }
    void shiftCl32(int kind, Reg r) { opReg(false, 0xD3, kind, r); }
    void shiftCl(int kind, Reg r) { opReg(true, 0xD3, kind, r); }
    void cdq() { b(0x99); }
    /// Both pushed (`a` first), and `bytes` of stack below them; and back.
    /// `sub rsp, bytes`. Windows grows a thread's stack only through the guard page below what it has: the pages of a
    /// frame larger than one page are touched in order first, as its compilers' __chkstk does.
    void reserveStack(std::int32_t bytes)
    {
#if defined(_WIN32)
        for (std::int32_t at = 4096; at < bytes; at += 4096)
            aluI(1, mem(RSP, -at), 0);  // or qword [rsp - at], 0
#endif
        aluI(5, RSP, bytes);
    }
    static constexpr std::int32_t kEnterBytes = 16;  ///< of the two
    void enter(Reg a, Reg b, std::int32_t bytes)
    {
        push(a);
        push(b);
        reserveStack(bytes);
    }
    void leave(Reg a, Reg b, std::int32_t bytes)
    {
        aluI(0, RSP, bytes);
        pop(b);
        pop(a);
    }
    void nop() {}
    /// Whether a look at the host's interrupt flag may be left out until the host sets a handler, a jump then written over
    /// the place (`VM::interruptArmed`): yes.
    static constexpr bool kPatchesPoll = true;
    /// Where a loop's place for that jump is: at its head, so that a way round the loop that moves nothing is one jump
    /// back (the nop is not a jump of its own, as arm64's place is).
    static constexpr bool kPollAtHead = true;
    /// Multi-byte nops up to a boundary of `to` bytes (a loop's head: where the way round it starts is where the front end
    /// fetches whole; the nops run once, on the way in).
    void alignCode(std::int32_t to)
    {
        static const std::uint8_t kNops[9][9] = {
            {0x90},
            {0x66, 0x90},
            {0x0F, 0x1F, 0x00},
            {0x0F, 0x1F, 0x40, 0x00},
            {0x0F, 0x1F, 0x44, 0x00, 0x00},
            {0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00},
            {0x0F, 0x1F, 0x80, 0x00, 0x00, 0x00, 0x00},
            {0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00},
            {0x66, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00},
        };
        std::int32_t left = (to - (here() & (to - 1))) & (to - 1);
        while (left > 0) {
            const std::int32_t n = left > 9 ? 9 : left;
            for (std::int32_t k = 0; k < n; ++k)
                b(kNops[n - 1][k]);
            left -= n;
        }
    }
    /// What `patchSite` needs before its five bytes to have them in one aligned word.
    void padForPatchSite()
    {
        while ((here() & 7) > 3)
            b(0x90);
    }
    /// The place such a jump may be written over: five bytes of nop, inside one aligned eight-byte word so that one store
    /// writes the jump whole (`jit::patchJump`).
    std::int32_t patchSite()
    {
        padForPatchSite();
        const std::int32_t at = here();
        b(0x0F);
        b(0x1F);
        b(0x44);
        b(0x00);
        b(0x00);
        return at;
    }
    static constexpr bool kLowIndex = false;
    /// A call of a stub that gives its answer in rdx (`KindStubs`): through rdx, the one register free at such a call.
    void callStub(const void* stub)
    {
        movImm(RDX, reinterpret_cast<std::uint64_t>(stub));
        callReg(RDX);
    }
    /// The same for `Stubs::boxMoved`, which keeps all registers: rdx too (twice, for the stack's alignment).
    void callBoxMoved(const void* stub)
    {
        push(RDX);
        push(RDX);
        callStub(stub);
        pop(RDX);
        pop(RDX);
    }
    static constexpr bool kStubs = true;
    void usePool() noexcept {}
    void finishPool() {}
    static bool hasToInt32() noexcept { return false; }
    /// Whether a double's int32 is short without `toInt32`: one conversion and a compare here (`cvttsd2si`).
    static constexpr bool kShortInt32 = true;
    void toInt32(Reg, int) {}
    void toInt32Exact(Reg, int) {}
    /// Whether the machine rounds, and takes the less or the greater of two doubles, as JavaScript does: with SSE4.1
    /// (`roundsd`), which every x86-64 processor since 2008 has.
    static bool fpMath() noexcept
    {
        static const bool has = __builtin_cpu_supports("sse4.1");
        return has;
    }
    /// The low `bytes` (2, 4 or 8) of `r` in the other order; above them, zero (2, 4).
    void bswap(Reg r, int bytes)
    {
        if (bytes == 2) {
            b(0x66);  // rol r16, 8
            rex(false, 0, 0, r);
            b(0xC1);
            modrmReg(0, r);
            b(8);
            opReg(false, 0x0F, r, r, 0xB7);  // movzx r32, r16
            return;
        }
        rex(bytes == 8, 0, 0, r);
        b(0x0F);
        b(std::uint8_t(0xC8 | (r & 7)));
    }
    void sext16(Reg r) { opReg(false, 0x0F, r, r, 0xBF); }
    void sext8(Reg r) { opReg(false, 0x0F, r, r, 0xBE, -1, r >= 4); }
    void movdToX(int x, Reg r) { opReg(false, 0x0F, x, r, 0x6E, 0x66); }
    void movdFromX(Reg r, int x) { opReg(false, 0x0F, x, r, 0x7E, 0x66); }
    /// `roundsd x, y, mode` (SSE4.1; 8 more in `mode`: an inexact result is no exception). It keeps the upper half of
    /// `x`, so `x` is zeroed first where it is not the source (see `cvtsi2sd32`).
    void roundTo(int x, int y, std::uint8_t mode)
    {
        if (x != y)
            xorps(x, x);
        b(0x66);
        rex(false, x, 0, y);
        b(0x0F);
        b(0x3A);
        b(0x0B);
        modrmReg(x, y);
        b(mode);
    }
    void floorsd(int x, int y) { roundTo(x, y, 9); }
    void ceilsd(int x, int y) { roundTo(x, y, 10); }
    void truncsd(int x, int y) { roundTo(x, y, 11); }
    /// The magnitude: all bits but the sign. `x` is not `y`.
    void abssd(int x, int y)
    {
        opReg(false, 0x0F, x, x, 0x76, 0x66);  // pcmpeqd x, x
        opReg(false, 0x0F, 2, x, 0x73, 0x66);  // psrlq x, 1
        b(1);
        opReg(false, 0x0F, x, y, 0x54, 0x66);  // andpd x, y
    }
    /// `Math.min` and `Math.max` of two doubles: a NaN for a NaN, and of the two zeros the negative one is the less. The
    /// processor's own instruction gives its second operand for either. `x` is not `y`.
    void minsd(int x, int y) { lessOrGreater(x, y, 0x5D, 0x56); }
    void maxsd(int x, int y) { lessOrGreater(x, y, 0x5F, 0x54); }
    void lessOrGreater(int x, int y, std::uint8_t pick, std::uint8_t zeros)
    {
        Label plain, nan, done;
        ucomisd(x, y);
        jcc(CNE, plain);  // ordered and not equal: the usual way
        jcc(CP, nan);
        opReg(false, 0x0F, x, y, zeros, 0x66);  // equal: orpd (a sign from either), andpd (from both)
        jmp(done);
        bind(nan);
        addsd(x, y);
        jmp(done);
        bind(plain);
        sse(pick, x, y);
        bind(done);
    }
    /// (No fused operation on every x86-64: `fmod` does it.)
    void modsd(Label&) {}
    static constexpr bool kModInline = false;
    /// `Math.round`: the ceiling, one less when that is more than a half above. `x` is not `y`; rax is used.
    void roundsd(int x, int y)
    {
        alignas(16) static const double kHalfAndOne[2] = {0.5, 1.0};
        Label done;
        ceilsd(x, y);
        movImm(RAX, reinterpret_cast<std::uint64_t>(&kHalfAndOne[0]));
        opMem(false, 0x0F, x, mem(RAX, 0), 0x5C, 0xF2);  // subsd x, [0.5]
        ucomisd(x, y);
        ceilsd(x, y);  // (no flags)
        jcc(CBE, done);  // not above, or a NaN
        opMem(false, 0x0F, x, mem(RAX, 8), 0x5C, 0xF2);  // subsd x, [1.0]
        bind(done);
    }
    void idiv32(Reg r) { opReg(false, 0xF7, 7, r); }
    void setccZx(Cond c, Reg r)
    {
        setcc(c, r);
        movzx8(r, r);
    }
    void setcc(Cond c, Reg r)
    {
        rex(false, 0, 0, r, r >= 4);
        b(0x0F);
        b(std::uint8_t(0x90 | c));
        modrmReg(0, r);
    }
    void cmov(Cond c, Reg d, Reg s) { opReg(true, 0x0F, d, s, 0x40 | c); }

    // ---- control ----
    void jmp(Reg r) { opReg(false, 0xFF, 4, r); }
    void callReg(Reg r) { opReg(false, 0xFF, 2, r); }
    void callMem(const Mem& m) { opMem(false, 0xFF, 2, m); }
    void jmpMem(const Mem& m) { opMem(false, 0xFF, 4, m); }
    void ret() { b(0xC3); }
    // A shared piece of code (`Site`), of which the code region holds one.
    std::vector<std::pair<std::int32_t, std::uint32_t>> siteCalls;  ///< the displacements of the calls and jumps, and which piece each is to
    void callSite(std::uint32_t which)
    {
        b(0xE8);
        siteCalls.emplace_back(here(), which);
        d32(0);
    }
    /// A jump to one, which leaves the function.
    void jmpSite(std::uint32_t which)
    {
        b(0xE9);
        siteCalls.emplace_back(here(), which);
        d32(0);
    }
    void siteEnter() {}
    void siteRet() { ret(); }
    void siteLeaf() { ret(); }
    void siteCallReg(Reg r, Reg keep)
    {
        push(keep);
        callReg(r);
        pop(keep);
    }
    void siteBack() { ret(); }
    /// The calls and jumps to them in code that will run from `rx`, `table` with the address of each piece.
    void linkSites(const std::uint8_t* rx, void* const* table) noexcept
    {
        for (const auto& [at, which] : siteCalls)
            patch32(at, std::int32_t(static_cast<const std::uint8_t*>(table[which]) - (rx + at + 4)));
    }
    void push(Reg r)
    {
        rex(false, 0, 0, r);
        b(std::uint8_t(0x50 | (r & 7)));
    }
    void pop(Reg r)
    {
        rex(false, 0, 0, r);
        b(std::uint8_t(0x58 | (r & 7)));
    }
    void int3() { b(0xCC); }
    static constexpr int kExtraXmm = 0;
    static constexpr int kExtraGpr = 0;
    static constexpr bool kSsaGpr23 = false;
    /// `d = a op v` in 32 bits, as arm64's three-operand forms: the flags as they were for add and sub (lea; the 32-bit
    /// move then zero-extends, as a write of a W register does), changed for the others.
    void op32I(int op, Reg d, Reg a, std::int32_t v)
    {
        if (op == 0 || (op == 5 && v != INT32_MIN)) {
            lea(d, mem(a, op == 0 ? v : -v));
            mov32(d, d);
            return;
        }
        if (d != a)
            mov32(d, a);
        aluI32(op, d, v);
    }
    /// A call into the runtime, as against one of compiled code: the same instruction here.
    void callC(Reg r) { callReg(r); }
    /// A jump to a function of the runtime that returns to whoever called the code this ends.
    void jmpC(Reg r) { jmp(r); }
    /// The way from C++ into compiled code and back (`Stubs::run`): the registers it keeps fixed saved, the call, the end.
    void hostEnter()
    {
        abiEnter();
        push(RBP);
        push(R12);
        push(R14);
        push(R15);
        push(R15);  // (for the alignment: what was there would keep objects alive)
    }
    void hostCall(Reg r) { callReg(r); }
    void hostLeave()
    {
        aluI(0, RSP, 8);
        pop(R15);
        pop(R14);
        pop(R12);
        pop(RBP);
        abiLeave();
    }
    /// What a function called from C++ does first and last beyond its pushes: nothing here.
    void store32x2(Reg base, std::int32_t disp, Reg lo, Reg hi)
    {
        mov32(mem(base, disp), lo);
        mov32(mem(base, disp + 4), hi);
    }
    void abiEnter() {}
    void abiLeave() {}
    /// Whether the code cannot be used: an instruction of arm64 has no translation (raw_x64.cpp).
    bool failed() const noexcept { return rawFailed_; }
    /// (A rel32 reaches all of any buffer this makes.)
    bool outOfReach() const noexcept { return false; }
    static bool& longBranchDefault() noexcept
    {
        static thread_local bool on = false;
        return on;
    }
    static bool& reachFailed() noexcept
    {
        static thread_local bool on = false;
        return on;
    }
    static std::vector<bool>& longSet() noexcept
    {
        static thread_local std::vector<bool> set;
        return set;
    }
    static std::vector<std::uint32_t>& newLong() noexcept
    {
        static thread_local std::vector<std::uint32_t> set;
        return set;
    }
    /// A call to an absolute address through rax.
    void callAbs(const void* fn)
    {
        movImm(RAX, reinterpret_cast<std::uint64_t>(fn));
        callReg(RAX);
    }

    // ---- SSE2 scalar double; xmm registers are 0..15 ----
    void movqToX(int x, Reg r) { opReg(true, 0x0F, x, r, 0x6E, 0x66); }
    void movqFromX(Reg r, int x) { opReg(true, 0x0F, x, r, 0x7E, 0x66); }
    void sse(std::uint8_t op, int x, int y) { opReg(false, 0x0F, x, y, op, 0xF2); }
    void addsd(int x, int y) { sse(0x58, x, y); }
    void subsd(int x, int y) { sse(0x5C, x, y); }
    void mulsd(int x, int y) { sse(0x59, x, y); }
    void divsd(int x, int y) { sse(0x5E, x, y); }
    void ucomisd(int x, int y) { opReg(false, 0x0F, x, y, 0x2E, 0x66); }
    /// The conversions keep the upper half of `x`, so they would wait on whatever last wrote it: it is zeroed first (an
    /// idiom the processor takes as having no input).
    void cvtsi2sd32(int x, Reg r)
    {
        xorps(x, x);
        opReg(false, 0x0F, x, r, 0x2A, 0xF2);
    }
    void cvttsd2si32(Reg r, int x) { opReg(false, 0x0F, r, x, 0x2C, 0xF2); }
    void cvttsd2si64(Reg r, int x) { opReg(true, 0x0F, r, x, 0x2C, 0xF2); }
    void xorps(int x, int y) { opReg(false, 0x0F, x, y, 0x57); }
    void movaps(int x, int y) { opReg(false, 0x0F, x, y, 0x28); }
    void cvtsi2sd64(int x, Reg r)
    {
        xorps(x, x);
        opReg(true, 0x0F, x, r, 0x2A, 0xF2);
    }
    void sqrtsd(int x, int y) { sse(0x51, x, y); }
    /// AVX scalar double `d = a op b` (op: 0x58 add, 0x5C sub, 0x59 mul, 0x5E div), VEX.128.F2.0F: no copy of `a` first.
    void vsd(std::uint8_t op, int d, int a, int bx)
    {
        const unsigned R = (d >> 3) & 1, B = (bx >> 3) & 1, vvvv = unsigned(~a) & 15;
        if (!B) {
            b(0xC5);
            b(std::uint8_t(((R ^ 1) << 7) | (vvvv << 3) | 3));
        } else {
            b(0xC4);
            b(std::uint8_t(((R ^ 1) << 7) | (1 << 6) | ((B ^ 1) << 5) | 1));
            b(std::uint8_t((vvvv << 3) | 3));
        }
        b(op);
        b(std::uint8_t(0xC0 | ((d & 7) << 3) | (bx & 7)));
    }
    void cvtsd2ss(int x, int y) { opReg(false, 0x0F, x, y, 0x5A, 0xF2); }
    void cvtss2sd(int x, int y) { opReg(false, 0x0F, x, y, 0x5A, 0xF3); }
    void movsdLoad(int x, const Mem& m)
    {
        if (storedX_ == buf.size() && m.base == storedXBase_ && m.index < 0 && m.disp == storedXDisp_) {
            // The slot just stored from a register: a copy of that register, not a load that waits for the store.
            if (x != storedXReg_)
                movaps(x, storedXReg_);
            return;
        }
        opMem(false, 0x0F, x, m, 0x10, 0xF2);
    }
    void movsdStore(const Mem& m, int x)
    {
        opMem(false, 0x0F, x, m, 0x11, 0xF2);
        if (m.index < 0) {
            storedX_ = buf.size();
            storedXBase_ = m.base;
            storedXReg_ = x;
            storedXDisp_ = m.disp;
        }
    }
    void movupsStore(const Mem& m, int x) { opMem(false, 0x0F, x, m, 0x11); }
    void punpcklqdq(int x, int y) { opReg(false, 0x0F, x, y, 0x6C, 0x66); }
    void movssLoad(int x, const Mem& m) { opMem(false, 0x0F, x, m, 0x10, 0xF3); }
    void movssStore(const Mem& m, int x) { opMem(false, 0x0F, x, m, 0x11, 0xF3); }
    void movsx8(Reg d, const Mem& m) { opMem(false, 0x0F, d, m, 0xBE); }
    void movsx16(Reg d, const Mem& m) { opMem(false, 0x0F, d, m, 0xBF); }

    // ---- arm64's instructions, for the graph tier's emitter (raw_x64.cpp) ----
    enum class At : std::uint8_t { StrB, LdrB, LdrSB, StrH, LdrH, LdrSH, StrW, LdrW, StrX, LdrX, StrS, LdrS, StrD, LdrD };
    void raw(std::uint32_t v);
    void rawImm(int rd, std::uint64_t v);
    void rawAdd(int rd, int rn, std::int64_t v);
    static bool rawLogical(std::uint64_t v, bool wide, std::uint32_t* field) noexcept;
    void rawMem(At w, int rt, int base, std::int32_t disp);
    void rawMemAt(At w, int rt, int base, int index);
    void rawBranch(Label& l) { jmp(l); }
    static int sizeOf(At w) noexcept
    {
        static constexpr std::uint8_t size[] = {0, 0, 0, 1, 1, 1, 2, 2, 3, 3, 2, 2, 3, 3};
        return size[int(w)];
    }
    void rawCond(int cond, Label& l);
    void rawZero(bool nz, bool wide, int r, Label& l);
    void rawToInt32(int rd, int x);
    void rawExactInt32(int rd, int x);
    /// A call of a routine of the compilers, and of a C function, whose result goes to x0 too.
    void rawCall(int r);
    void rawCallC(int r)
    {
#if defined(_WIN32)
        aluI(5, RSP, 32);  // (one of the system's convention may write there)
        callRuntimeAt(r);
        aluI(0, RSP, 32);
#else
        callRuntimeAt(r);
#endif
    }
    void callRuntimeAt(int r);
    void rawAddress(int rd, Label& l);
    void rawDrop(std::int32_t bytes);  ///< gives stack back; the flags stay
    /// Who comes to the label just bound has compared (`cmp`), and only jumped since: the flags are still those.
    void rawCompared() { flagsNow(RawFlags::Sub); }
    static constexpr int kJumpBytes = 8;
    bool longBranches = false;  ///< (arm64's)

private:
    enum class RawFlags : std::uint8_t { None, Sub, Add, Logic, Zero, Fcmp };  ///< what set the flags; Zero: only that one counts
    RawFlags rawFlags_ = RawFlags::None;
    std::size_t rawAt_ = ~std::size_t(0);  ///< where they are known: after other instructions they are not
    bool rawFailed_ = false;
    int turned_ = -1, turnedTo_ = -1;
    Reg gp(int r) noexcept;
    int fp(int v) noexcept;
    static Reg other(int a, int b = -1, int c = -1) noexcept;
    void flagsNow(RawFlags f) noexcept;
    template <class F>
    void keepFlags(F&& emit);
    void bindHere(Label& l);
    void copy(bool wide, Reg d, Reg s);
    void addTo(bool wide, Reg d, Reg n, std::int64_t v);
    Cond condOf(int c) noexcept;
    Cond floatCond(int c) noexcept;
    void access(At w, int rt, const Mem& m);
    void accessAt(At w, int rt, Reg base, int index, int shift, bool low);
    void shifted(bool wide, int kind, Reg r, unsigned by);
    void three(bool wide, int op, bool sets, int rd, int rn, Reg m);
    void threeShifted(bool wide, int op, bool sets, int rd, int rn, int rm, int kind, unsigned by, int ext = 0);
    void threeImm(bool wide, int op, bool sets, int rd, int rn, std::uint64_t v);
    void bits(std::uint32_t v);
    void pick(std::uint32_t v);
    void shiftBy(bool wide, int kind, Reg d, Reg n, Reg m);
    void divide(Reg d, Reg n, Reg m);
    void multiply(std::uint32_t v);
    void twoDoubles(std::uint8_t op, int d, int n, int m);
    void doubles(std::uint32_t v);
    void memory(std::uint32_t v);
};

using Asm = X64;
using A64 = X64;  ///< (by the name the graph tier's emitter has for it)

}  // namespace jit
}  // namespace vm
}  // namespace internal
}  // namespace script

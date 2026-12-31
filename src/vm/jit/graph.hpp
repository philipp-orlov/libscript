// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The graph tier: the optimizing compiler for code that stays hot. Four steps, each in a file of its own:
//
//   graph_front.cpp  `Front`: SSA over the bytecode from one root (the function's entry, or one loop's head)
//   graph_emit_a64.cpp   `Graph` made from it: typed low-level nodes, with what the profile says as guards; and at the end
//                    the machine code
//   graph_opt.cpp    value numbering, loads and checks that are known already, hoisting, stores to the frame
//   graph_sums.cpp   sums of int32s: without a check, and in the order their parts are ready
//   graph_address.cpp  elements near each other: one check of their indexes, and one address
//   graph_alloc.cpp  registers: a linear scan with splitting
//
// A guard leaves the code with a `State`: the bytecode instruction to go on at in the baseline code, and the value of each
// register live there. Nothing is in the frame unless a node puts it there (`StFrame`): before a call or a template, the
// registers it reads and each live cell, which a scan must find.
#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "opt_analysis.hpp"
#include "script/internal/vm/bytecode.hpp"
#include "ssa.hpp"

namespace script {
namespace internal {
namespace vm {
namespace graph {

using Id = std::uint32_t;
inline constexpr Id kNo = ~0u;

/// How a value is held: a boxed value, an int32 (a truth value too: 0 or 1), a double, an address that is no cell.
// (I64: a whole number a double holds. Raw: any value, its bits less `kDoubleOffset`, in a register of doubles: a double as it is,
// everything else some NaN, which the offset makes what it was again. No collection knows a cell by it: `floats`.)
enum class Rep : std::uint8_t { None, Tag, I32, F64, Ptr, I64, Raw };
inline bool inFloats(Rep r) noexcept { return r == Rep::F64 || r == Rep::Raw; }

/// What a value can be: a set of these.
namespace ty {
enum : std::uint16_t {
    Int = 1, Dbl = 2, Bool = 4, Undef = 8, Null = 16, Str = 32, Obj = 64, Sym = 128, Big = 256, Hole = 512, Uninit = 1024, Box = 2048,
    Prim = Int | Dbl | Bool | Undef | Null | Str | Sym | Big,
    Num = Int | Dbl, Cell = Str | Obj | Sym | Big | Box, Any = 0xFFF, None = 0,
};
}
std::uint16_t typeOf(JSValue v) noexcept;

// ---------------------------------------------------------------------------------------------------------------------
// The front: SSA names over the bytecode.

/// Memory for what one compile makes and drops as a whole: taken from the front of large pieces, given back with them.
/// Nothing in it is destroyed.
class Arena
{
public:
    Arena() = default;
    ~Arena();
    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;
    template <class T>
    T* make(std::size_t n)
    {
        static_assert(std::is_trivially_destructible<T>::value && alignof(T) <= 8, "");
        const std::size_t bytes = (n * sizeof(T) + 7) & ~std::size_t(7);
        if (bytes > std::size_t(end_ - at_))
            more(bytes);
        T* const p = reinterpret_cast<T*>(at_);
        at_ += bytes;
        return p;
    }
    template <class T>
    T* make(std::size_t n, T v)
    {
        T* const p = make<T>(n);
        std::uninitialized_fill_n(p, n, v);
        return p;
    }

    /// A buffer for a `List`, one that was given back if there is any of its size.
    void* take(std::size_t bytes)
    {
        const unsigned c = classOf(bytes);
        if (Free* const f = free_[c]) {
            free_[c] = f->next;
            return f;
        }
        return make<char>(c < kSmall ? (std::size_t(c) + 1) * 16 : std::size_t(1) << (c - kSmall + kLeastLog));
    }
    void give(void* p, std::size_t bytes) noexcept
    {
        const unsigned c = classOf(bytes);
        free_[c] = ::new (p) Free{free_[c]};
    }
    /// The one the lists of this thread are in: that of the job it is at. Null: buffers given back are left to their arena.
    static Arena*& current() noexcept
    {
        static thread_local Arena* a = nullptr;
        return a;
    }
    struct Use
    {
        Arena* const before = current();
        explicit Use(Arena* a) noexcept { current() = a; }
        ~Use() { current() = before; }
        Use(const Use&) = delete;
        Use& operator=(const Use&) = delete;
    };

private:
    struct Free { Free* next; };
    // Buffers come in sizes: by 16 bytes to a kilobyte, then each twice the last.
    static constexpr unsigned kSmall = 64, kLeastLog = 11;
    static unsigned classOf(std::size_t bytes) noexcept
    {
        if (bytes <= 1024)
            return unsigned(bytes ? (bytes - 1) / 16 : 0);
        return bytes <= 2048 ? kSmall : kSmall + 64 - unsigned(__builtin_clzll(bytes - 1)) - kLeastLog;
    }
    void more(std::size_t bytes);
    Free* free_[kSmall + 40] = {};
    static constexpr std::size_t kPiece = std::size_t(64) << 10;
    struct Piece { Piece* next; };
    struct Pool;
    static Pool& pool();
    Piece* taken_ = nullptr;                      ///< pieces of the pool
    std::vector<std::unique_ptr<char[]>> large_;  ///< buffers no piece has room for (with a sanitizer, all)
    char* at_ = nullptr;
    char* end_ = nullptr;
};

template <class T>
struct ListAlloc
{
    using value_type = T;
    using is_always_equal = std::true_type;
    ListAlloc() noexcept = default;
    template <class U>
    ListAlloc(const ListAlloc<U>&) noexcept
    {}
#if defined(__SANITIZE_ADDRESS__)
    // (Each a buffer of its own, for the sanitizer to watch.)
    T* allocate(std::size_t n) { return std::allocator<T>().allocate(n); }
    void deallocate(T* p, std::size_t n) noexcept { std::allocator<T>().deallocate(p, n); }
#else
    T* allocate(std::size_t n) { return static_cast<T*>(Arena::current()->take(n * sizeof(T))); }
    void deallocate(T* p, std::size_t n) noexcept
    {
        if (Arena* const a = Arena::current())
            a->give(p, n * sizeof(T));
    }
#endif
    friend bool operator==(const ListAlloc&, const ListAlloc&) noexcept { return true; }
    friend bool operator!=(const ListAlloc&, const ListAlloc&) noexcept { return false; }
};
/// A vector in the arena of the job in hand: made, grown and freed without a lock, and gone with the job.
template <class T>
using List = std::vector<T, ListAlloc<T>>;
template <class K, class V>
using Map = std::map<K, V, std::less<K>, ListAlloc<std::pair<const K, V>>>;
template <class K, class V, class H = std::hash<K>>
using HashMap = std::unordered_map<K, V, H, std::equal_to<K>, ListAlloc<std::pair<const K, V>>>;

/// Pieces of code to be made later: calls kept in buffers of its own, made in their order. One may add more.
class Later
{
public:
    Later() = default;
    Later(const Later&) = delete;
    Later& operator=(const Later&) = delete;
    ~Later()
    {
        for (const Call& c : calls_)
            c.end(c.f);
    }
    template <class F>
    void push_back(F f)
    {
        static_assert(alignof(F) <= 8, "");
        calls_.push_back({::new (room_.make<char>(sizeof(F))) F(std::move(f)), [](void* p) { (*static_cast<F*>(p))(); },
                          [](void* p) { static_cast<F*>(p)->~F(); }});
    }
    std::size_t size() const noexcept { return calls_.size() - next_; }
    bool empty() const noexcept { return size() == 0; }
    void run()
    {
        const Call c = calls_[next_++];
        c.run(c.f);
    }

private:
    struct Call
    {
        void* f;
        void (*run)(void*);
        void (*end)(void*);
    };
    Arena room_;
    std::vector<Call> calls_;
    std::size_t next_ = 0;
};

/// A list in an `Arena` that does not grow.
template <class T>
struct Span
{
    T* data = nullptr;
    std::uint32_t n = 0;
    T* begin() const noexcept { return data; }
    T* end() const noexcept { return data + n; }
    std::uint32_t size() const noexcept { return n; }
    bool empty() const noexcept { return n == 0; }
    T& operator[](std::size_t i) const noexcept { return data[i]; }
    void add(T v) noexcept { data[n++] = v; }  // (into room that was made)
};

struct FVal
{
    enum Kind : std::uint8_t { Entry, Def, Phi, Undef } kind = Def;
    std::uint16_t reg = 0;
    std::uint32_t at = 0;  ///< Def: the instruction; Phi: the block
    Id alias = kNo;        ///< a phi of one value only: that value
    Id* in = nullptr;      ///< Phi: per predecessor of the block
};

/// Values named one after the other.
struct IdRange
{
    Id from = 0, to = 0;
    struct At
    {
        Id v;
        Id operator*() const noexcept { return v; }
        At& operator++() noexcept { ++v; return *this; }
        bool operator!=(At o) const noexcept { return v != o.v; }
    };
    At begin() const noexcept { return {from}; }
    At end() const noexcept { return {to}; }
};

struct FBlock
{
    std::uint32_t start = 0, end = 0;  ///< instructions [start, end); none for the root and for a block an edge got
    std::uint32_t last = kNo;          ///< its last instruction
    Span<std::uint32_t> preds, succs;  ///< succs[0]: the way on, succs[1]: the jump's
    std::uint32_t idom = kNo;
    std::uint32_t loop = kNo;    ///< the head of the innermost loop it is in (itself, for a head)
    std::uint32_t depth = 0;
    bool header = false;
    bool cold = false;           ///< never run as far as the caches say: the code leaves where it starts
    Id defs = 0;                 ///< the values its instructions make: from this on, in order
    IdRange phis;
    Id* nameIn = nullptr;        ///< per register: its value (kNo: not live)
    Id* nameOut = nullptr;
    const std::uint64_t* liveIn = nullptr;  ///< registers, 64 to a word
    const std::uint64_t* liveOut = nullptr;
};

/// What the code after an instruction wants of the number it makes (`Front::wants`).
namespace want {
enum : std::uint8_t {
    Exact = 1,  ///< the number; without it: its low 32 bits only, as the bitwise operators take them
    Zero = 2,   ///< whether a zero is minus zero
    All = 3,
};
}

/// The registers an instruction reads and writes (`ssa::effects`).
struct Eff
{
    Span<const std::uint16_t> rd, wr;
};

/// What the code from every root of a block takes from its bytecode: the blocks, their loops, what is live, what is wanted.
/// It looks at the block, its caches and its profile, and at no cell.
struct Facts
{
    const CodeBlock* code = nullptr;
    const char* why = nullptr;  ///< refused: why
    std::uint32_t whyAt = kNo;
    std::uint32_t n = 0, nregs = 0, words = 0;
    struct Block { std::uint32_t start, end, last; };
    Span<Block> bbs;
    std::uint32_t* bbOf = nullptr;       ///< per instruction: its block
    struct Ways { std::uint32_t n, to[2]; };
    Ways* succs = nullptr;               ///< per block
    std::uint8_t* header = nullptr;      ///< per block
    std::uint32_t* reached = nullptr;    ///< per block: `kNo` when no way from the entry leads there
    std::uint8_t* never = nullptr;       ///< per block: has an instruction that has not run, by the notes nor by its traces
    std::uint8_t* stops = nullptr;       ///< per block that heads a loop: a generator stops in that loop
    std::uint32_t* loop = nullptr;       ///< per block: the head of the innermost loop
    std::uint32_t* outer = nullptr;      ///< per head: the head around it
    const Eff* eff = nullptr;            ///< per instruction
    std::uint8_t* wants = nullptr;       ///< per instruction that computes a number: `want`
    std::uint64_t* in = nullptr;         ///< per block, `words` each: the registers live before and after it
    std::uint64_t* out = nullptr;
    std::uint64_t* def = nullptr;        ///< the registers it writes
    std::uint64_t* scratch = nullptr;    ///< room for one such set
    std::vector<std::vector<std::uint16_t>> heldSets;
    std::vector<std::uint32_t> heldAt;   ///< as `ssa::Graph::heldAt`

    const std::vector<std::uint16_t>& held(std::uint32_t i) const { return heldSets[heldAt.empty() ? 0 : heldAt[i]]; }
};
/// `notes`: per instruction, what earlier code from this tier found out (`note`).
Facts factsOf(const CodeBlock& code, const std::vector<std::uint8_t>& notes, Arena& arena);

struct Front
{
    const CodeBlock* code = nullptr;
    std::uint32_t root = 0;      ///< the instruction the code starts at
    const char* why = nullptr;   ///< refused: why
    std::uint32_t whyAt = kNo;
    std::vector<FBlock> blocks;  ///< in the order the code is laid out: a block after its dominator
    std::vector<FVal> vals;
    const Eff* eff = nullptr;             ///< per instruction
    const std::uint8_t* wants = nullptr;  ///< per instruction that computes a number: `want`
    const Facts* facts = nullptr;

    Id real(Id v) const
    {
        while (v != kNo && vals[v].alias != kNo)
            v = vals[v].alias;
        return v;
    }
    Span<Id> in(Id v) const { return {vals[v].in, blocks[vals[v].at].preds.n}; }  ///< a phi's
    const std::vector<std::uint16_t>& held(std::uint32_t i) const { return facts->held(i); }
    /// Into `out`, `Facts::words` for each instruction of block `b`: the registers live after it.
    void liveAfter(std::uint32_t b, List<std::uint64_t>& out) const;
};

/// The code from `root` on. It names what `facts` and `arena` hold.
Front buildFront(const Facts& facts, std::uint32_t root, Arena& arena);

/// What an exit teaches about an instruction (`Tier1Code::graphNotes`).
namespace note {
enum : std::uint8_t {
    NotInt = 1,    ///< a value taken for an int32 was another number
    NotNum = 2,    ///< a value taken for a number was something else
    Shape = 4,     ///< a receiver, an array's kind or a function was another
    Ran = 8,       ///< the path the caches called cold has run; of an element: a check for several (`kFFirst`), or one before a loop that need not have come to it, has failed
    NoHoist = 16,  ///< a check made before the loop at this head has failed
    Overflow = 32, ///< an int32 result did not fit
    Miss = 64,     ///< an index out of bounds, a hole
    Other = 128,
};
}

// ---------------------------------------------------------------------------------------------------------------------
// The graph.

namespace nf {
enum : std::uint16_t {
    Pure = 1,       ///< the same inputs give the same value; no effect: may be shared and moved
    Guard = 2,      ///< leaves the code with `state` when it fails
    Load = 4,       ///< reads memory (`reads`)
    Effect = 8,     ///< writes memory or runs something: stays where it is
    Term = 16,      ///< ends a block
    Call = 32,      ///< machine registers a call does not keep are gone after it
    Cold = 64,      ///< may call the runtime out of line, with the registers kept (`state`: the frame it needs)
    JsCall = 128,   ///< runs script: no register but those of `kKeptJs` lives across it
    CCall = 256,    ///< calls a C function in line that runs no script (it may make a string, and so collect)
};
}

// name, representation of the value, flags
#define GRAPH_OPS(X)                                              \
    X(Dead, None, 0)                                              \
    X(KTag, Tag, nf::Pure)                                        \
    X(KI32, I32, nf::Pure)                                        \
    X(KF64, F64, nf::Pure)                                        \
    X(KPtr, Ptr, nf::Pure)                                        \
    X(TyBase, Ptr, nf::Pure)                                      \
    X(Param, Tag, 0)                                              \
    X(Phi, None, 0)                                               \
    /* `aux`: what it stands for is so wherever its inputs, checks, have been made. */ \
    X(Proof, None, 0)                                             \
    X(LdFrame, Tag, nf::Effect)                                   \
    /* `cond`: only a scan looks there for the cell. */ \
    X(StFrame, None, nf::Effect)                                  \
    X(StTarget, None, nf::Effect)                                 \
    X(BoxI32, Tag, nf::Pure)                                      \
    X(BoxF64, Tag, nf::Pure)                                      \
    X(BoxBool, Tag, nf::Pure)                                     \
    /* The value, or undefined for the hole. */ \
    X(Unhole, Tag, nf::Pure)                                      \
    X(UnboxI32, I32, nf::Pure | nf::Guard)                        \
    X(CkInt, None, nf::Pure | nf::Guard)                          \
    X(UnboxNum, F64, nf::Pure | nf::Guard)                        \
    X(UntagI32, I32, nf::Pure)                                    \
    X(UntagBool, I32, nf::Pure)                                   \
    X(I2F, F64, nf::Pure)                                         \
    X(U2F, F64, nf::Pure)                                         \
    X(F2I, I32, nf::Pure | nf::Guard)                             \
    X(TruncF, I32, nf::Pure)                                      \
    X(TruncTag, I32, nf::Pure | nf::Guard)                        \
    X(WholeTag, I32, nf::Pure | nf::Guard)                        \
    X(WholeL, I64, nf::Pure | nf::Guard)                          \
    X(SxL, I64, nf::Pure)                                         \
    X(UxL, I64, nf::Pure)                                         \
    X(TruncL, I32, nf::Pure)                                      \
    X(AddL, I64, nf::Pure)                                        \
    X(SubL, I64, nf::Pure)                                        \
    X(MulL, I64, nf::Pure)                                        \
    X(AddI, I32, nf::Pure)                                        \
    X(MAddI, I32, nf::Pure)                                       \
    X(MSubI, I32, nf::Pure)                                       \
    X(ShArith, I32, nf::Pure)                                     \
    X(Bits, I32, nf::Pure)                                        \
    X(SubI, I32, nf::Pure)                                        \
    X(MulI, I32, nf::Pure)                                        \
    X(AndI, I32, nf::Pure)                                        \
    X(OrI, I32, nf::Pure)                                         \
    X(XorI, I32, nf::Pure)                                        \
    X(ShlI, I32, nf::Pure)                                        \
    X(ShrI, I32, nf::Pure)                                        \
    X(UShrI, I32, nf::Pure)                                       \
    X(AddIO, I32, nf::Pure | nf::Guard)                           \
    X(SubIO, I32, nf::Pure | nf::Guard)                           \
    X(MulIO, I32, nf::Pure | nf::Guard)                           \
    X(DivIO, I32, nf::Pure | nf::Guard)                           \
    X(ModIO, I32, nf::Pure | nf::Guard)                           \
    X(NonNeg, I32, nf::Pure | nf::Guard)                          \
    X(AbsIO, I32, nf::Pure | nf::Guard)                           \
    X(MinI, I32, nf::Pure)                                        \
    X(MaxI, I32, nf::Pure)                                        \
    X(ClzI, I32, nf::Pure)                                        \
    X(AddF, F64, nf::Pure)                                        \
    X(SubF, F64, nf::Pure)                                        \
    X(MulF, F64, nf::Pure)                                        \
    X(DivF, F64, nf::Pure)                                        \
    X(CopyF, F64, nf::Pure)                                       \
    X(NegF, F64, nf::Pure)                                        \
    X(NegIfF, F64, nf::Pure)                                      \
    X(AbsF, F64, nf::Pure)                                        \
    X(SqrtF, F64, nf::Pure)                                       \
    X(FloorF, F64, nf::Pure)                                      \
    X(CeilF, F64, nf::Pure)                                       \
    X(TruncFF, F64, nf::Pure)                                     \
    X(RoundF, F64, nf::Pure)                                      \
    X(FroundF, F64, nf::Pure)                                     \
    X(MinF, F64, nf::Pure)                                        \
    X(MaxF, F64, nf::Pure)                                        \
    X(RandomF, F64, nf::Effect)                                   \
    X(ModF, F64, nf::Pure | nf::CCall)                            \
    X(MathFn, Ptr, nf::Pure | nf::Guard)                          \
    X(CallF1, F64, nf::Pure | nf::CCall)                          \
    X(CallF2, F64, nf::Pure | nf::CCall)                          \
    /* `in[2]` when `in[0]` compares so (`cond`) with `in[1]` or `imm`, else `in[3]` (`Pass::choices`). */ \
    X(PickI, I32, nf::Pure)                                       \
    X(CmpI, I32, nf::Pure)                                        \
    X(CmpF, I32, nf::Pure)                                        \
    X(CmpT, I32, nf::Pure)                                        \
    X(NotB, I32, nf::Pure)                                        \
    X(Nullish, I32, nf::Pure)                                     \
    X(Truth, I32, nf::Pure)                                       \
    X(IsType, I32, nf::Pure)                                      \
    X(TypeOf, Tag, nf::Pure | nf::CCall)                          \
    X(IsTypeOf, I32, nf::Pure)                                    \
    X(StrictEq, I32, nf::Pure | nf::CCall)                        \
    X(LooseEq, I32, nf::Pure | nf::CCall | nf::Guard)             \
    X(CkType, None, nf::Pure | nf::Guard)                         \
    X(CkShape, None, nf::Load | nf::Guard)                        \
    X(CkShapes, None, nf::Load | nf::Guard)                       \
    X(CkCls, None, nf::Load | nf::Guard)                          \
    X(CkBits, None, nf::Pure | nf::Guard)                         \
    X(CkNotBits, None, nf::Pure | nf::Guard)                      \
    /* The two arrays are not one. */                              \
    X(CkOther, None, nf::Pure | nf::Guard)                        \
    X(CkFn, None, nf::Load | nf::Guard)                           \
    X(CkPair, None, nf::Load | nf::Guard)                         \
    X(CkValid, None, nf::Load | nf::Guard)                        \
    X(CkEpoch, None, nf::Load | nf::Guard)                        \
    /* `aux`: made before a loop that need not come to it. */     \
    X(CkBound, None, nf::Pure | nf::Guard)                        \
    X(CkTyped, None, nf::Load | nf::Guard)                        \
    X(CkFlags, None, nf::Load | nf::Guard)                        \
    X(CkI, None, nf::Pure | nf::Guard)                            \
    X(CkHoleF, None, nf::Pure | nf::Guard)                        \
    X(CkFill, None, nf::Load | nf::Guard)                         \
    X(LdSlot, Tag, nf::Load)                                      \
    X(LdOut, Ptr, nf::Load)                                       \
    X(LdLen, I32, nf::Load)                                       \
    X(LdPacked, I32, nf::Load)                                    \
    X(LdElems, Ptr, nf::Load)                                     \
    X(LdElem, Tag, nf::Load)                                      \
    X(LdElemF, F64, nf::Load)                                     \
    X(LdTyLen, I32, nf::Load)                                     \
    X(LdTyData, Ptr, nf::Load)                                    \
    X(LdTyped, None, nf::Load)                                    \
    /* The same of a place that may be none, `in[2]`: the length; NaN there. And the value of that place, `in[0]`: that number. */ \
    X(LdTypedOr, F64, nf::Load)                                   \
    X(NumOrUndef, Tag, nf::Pure)                                  \
    /* `in[0]` and `in[1]` elements of `1 << aux` bytes, which may be below zero. */ \
    X(Address, Ptr, nf::Pure)                                     \
    X(CkView, None, nf::Load | nf::Guard)                         \
    X(LdViewLen, I32, nf::Load | nf::Guard)                       \
    X(LdViewData, Ptr, nf::Load)                                  \
    X(LdView, None, nf::Load)                                     \
    X(CkMem, None, nf::Load | nf::Guard)                          \
    X(LdLenAny, I32, nf::Load | nf::Guard)                        \
    X(LdElemAny, Tag, nf::Load | nf::Guard | nf::CCall)           \
    X(IsFn, I32, nf::Load)                                        \
    X(LdFnId, I32, nf::Pure)                                      \
    X(FnUid, Ptr, nf::Pure)                                       \
    X(IsShape, I32, nf::Load)                                     \
    /* (`aux`: the class byte, or with 256 the class `JSObject::cls` gives.) */ \
    X(IsCls, I32, nf::Load)                                       \
    X(IsArray, I32, nf::Load | nf::Guard | nf::CCall)             \
    X(IsTest, I32, nf::Load)                                      \
    X(LdStrLen, I32, nf::Pure)                                    \
    X(BigSign, I32, nf::Pure)                                     \
    /* Where the units of a string are, which stays so (a rope is joined for it, bytes are made units), and one of them: */ \
    /* `in[2]` says that it is inside; `in[3]` is the string, which must live as long as its text is read. */ \
    X(LdText, Ptr, nf::Pure | nf::Guard | nf::Cold)               \
    X(LdUnit, I32, nf::Pure)                                      \
    X(LdChar, I32, nf::Pure | nf::Guard | nf::Cold)               \
    /* Whether a string begins (`aux` & 1: ends) with the `aux` >> 1 units below 256 that are the bytes of `imm`. */ \
    X(HasText, I32, nf::Pure | nf::Guard)                         \
    X(CharStr, Tag, nf::Pure | nf::Guard)                         \
    X(NextChar, Tag, nf::Pure | nf::Guard | nf::Cold)             \
    X(Join, Tag, nf::Pure | nf::Guard | nf::Cold)                 \
    X(StrOrder, I32, nf::Pure | nf::Guard | nf::Cold)             \
    X(Append, Tag, nf::Effect | nf::Guard | nf::Cold)             \
    X(Unshare, None, nf::Effect | nf::Cold)                       \
    X(LdUpBox, Tag, nf::Pure)                                     \
    X(LdFnBox, Tag, nf::Pure)                                     \
    X(LdFn, Tag, nf::Pure)                                        \
    X(LdTarget, Tag, nf::Pure)                                    \
    X(LdBox, Tag, nf::Load)                                       \
    X(LdPoly, Tag, nf::Load | nf::Guard | nf::CCall)              \
    X(InstOf, I32, nf::Load | nf::Guard)                          \
    X(LdArgc, I32, nf::Pure)                                      \
    X(StSlot, None, nf::Effect)                                   \
    X(StPoly, None, nf::Effect | nf::Cold | nf::Guard | nf::CCall) \
    X(StOut, None, nf::Effect | nf::Cold)                         \
    X(StAdd, None, nf::Effect)                                    \
    X(StBox, None, nf::Effect | nf::Cold)                         \
    X(StTyped, None, nf::Effect)                                  \
    /* The same, `in[3]`: the length; nothing where there is no such place. */ \
    X(StTypedOr, None, nf::Effect)                                \
    X(StTypedAny, None, nf::Effect | nf::Guard)                   \
    /* `in[2]` elements of `1 << aux` bytes from `in[1]` to `in[0]`, there from the element `in[3]` on; they may overlap. */ \
    X(MoveB, None, nf::Effect | nf::Cold)                         \
    X(StView, None, nf::Effect)                                   \
    X(StElemI, None, nf::Effect)                                  \
    X(StElemF, None, nf::Effect)                                  \
    X(StElemN, None, nf::Effect | nf::Guard)                      \
    X(StLit, None, nf::Effect)                                    \
    /* One more element at the end of an array of values that a literal makes. */ \
    X(PushLit, None, nf::Effect | nf::Guard | nf::Cold)           \
    X(PutElem, None, nf::Effect | nf::Cold)                       \
    X(ArrCall, Tag, nf::Effect | nf::Cold)                        \
    X(TabFind, Ptr, nf::Load | nf::Guard | nf::CCall)             \
    X(TabVal, Tag, nf::Load)                                      \
    X(TabSize, I32, nf::Load | nf::Guard)                         \
    X(TabWalk, I32, nf::Load | nf::Guard | nf::CCall)             \
    X(TabStep, Ptr, nf::Load | nf::Guard | nf::CCall)             \
    X(TabSeq, I32, nf::Load)                                      \
    X(CkGenIter, None, nf::Load | nf::Guard)                      \
    /* The `Dictionary` of a plain object, or an empty one; `o[n]` of a whole number by its `ints` (`aux` 1: what is not there is undefined). */ \
    /* `for...in`: an object's shape id, a check that such a shape is `Shape::kListed`, that it gives a mark (`VM::chainMark`), and the slot of a whole number. */ \
    X(LdShape, I32, nf::Load)                                     \
    X(CkListed, None, nf::Load | nf::Guard)                       \
    X(CkChain, None, nf::Pure | nf::Guard)                        \
    X(LdNth, Tag, nf::Load)                                       \
    X(LdDict, Ptr, nf::Load)                                      \
    X(LdInt, Tag, nf::Load | nf::Guard | nf::CCall)               \
    X(StInt, None, nf::Effect | nf::Guard | nf::CCall)            \
    X(HasOwn, Tag, nf::Load | nf::Guard | nf::CCall)              \
    X(PxPart, Tag, nf::Load | nf::CCall)                          \
    X(PxOpen, None, nf::Load | nf::Guard | nf::CCall)             \
    X(IsGen, I32, nf::Effect)                                     \
    X(LdGen, Tag, nf::Effect)                                     \
    X(StGen, None, nf::Effect)                                    \
    X(CallC, Tag, nf::Effect | nf::Guard | nf::CCall)             \
    /* The same of what neither reads nor writes anything the program can change. */ \
    X(PureC, Tag, nf::Pure | nf::Guard | nf::CCall)               \
    /* And of what only calls change (a Date's time). */          \
    X(LdC, Tag, nf::Load | nf::Guard | nf::CCall)                 \
    /* A function of numbers through its second way in (`imm`: the `Context::NumberEntry`; the arguments are in `ext`). */ \
    X(CallN, None, nf::Effect | nf::Guard | nf::CCall)            \
    X(NewObj, Tag, nf::Effect | nf::Cold)                         \
    X(NewArr, Tag, nf::Effect | nf::Cold)                         \
    X(NewClos, Tag, nf::Effect | nf::Cold)                        \
    X(NewBox, Tag, nf::Effect | nf::Cold)                         \
    X(Generic, None, nf::Effect | nf::Call | nf::JsCall)          \
    X(CallJs, Tag, nf::Effect | nf::Call | nf::JsCall)            \
    X(Jump, None, nf::Term)                                       \
    X(Br, None, nf::Term)                                         \
    X(BrI, None, nf::Term)                                        \
    X(BrF, None, nf::Term)                                        \
    X(BrT, None, nf::Term)                                        \
    X(BrBits, None, nf::Term)                                     \
    X(Switch, None, nf::Term | nf::CCall)                                     \
    X(BrNull, None, nf::Term)                                     \
    X(BrTruth, None, nf::Term)                                    \
    X(BrType, None, nf::Term)                                     \
    X(BrTypeOf, None, nf::Term)                                   \
    X(BrFn, None, nf::Term)                                       \
    X(BrShape, None, nf::Term)                                    \
    X(BrTest, None, nf::Term)                                     \
    X(BrInst, None, nf::Term | nf::Guard)                         \
    X(BrStrict, None, nf::Term | nf::CCall)                       \
    X(BrLoose, None, nf::Term | nf::CCall | nf::Guard)            \
    X(BrGen, None, nf::Term | nf::Effect | nf::Call | nf::JsCall) \
    X(Ret, None, nf::Term)                                        \
    X(Leave, None, nf::Term | nf::Guard)                          \
    X(Stop, None, nf::Term)                                       \
    /* In no block: a sum of int32s that only a way out wants (`State`). `ext`: its parts, `aux`: a bit for each taken away, `imm`: what comes on top, `cond`: 1 when it wraps, `flag`: by how much it is shifted to the right. */ \
    X(Sum, I32, 0)                                                \
    /* An array that only ways out want, with the elements in `ext` (`Pass::literals`); `bc`: the instruction that makes it. Of the type */ \
    /* `Box`: the box of a variable, with its value there (`Pass::boxes`). `aux` 1: a function, with its boxes. */ \
    X(Lit, Tag, 0)

enum class NOp : std::uint8_t {
#define X(name, rep, flags) name,
    GRAPH_OPS(X)
#undef X
    Count
};

struct OpInfo
{
    const char* name;
    Rep rep;
    std::uint16_t flags;
};
extern const OpInfo kOps[std::size_t(NOp::Count)];

/// Kinds of memory, for what a load depends on and a store changes.
namespace mm {
enum : std::uint16_t {
    Shape = 1,   ///< shapes, classes, where the slots outside a cell are
    Slot = 2,    ///< the values of properties
    Elem = 4,    ///< the elements of plain arrays
    Len = 8,     ///< their length and where they are
    Typed = 16,  ///< the elements of typed arrays
    TyHdr = 32,  ///< their length and where they are
    Box = 64,
    Glob = 128,  ///< slots read by address, and validity cells
    Epoch = 256,
    Frame = 512, ///< the frame's registers
    All = 511,
};
}

/// The `cond` of a `CallJs` that is `f.call(that, ...)`: its window begins one register after the instruction's.
constexpr std::uint8_t kShifted = 2;

/// Conditions, by arm64's numbers.
/// The registers a function may have that a call of an unknown one runs (`GraphEmit::callAny`): the entry has seen to their room.
inline constexpr std::uint32_t kAnyCalleeRegs = CodeBlock::kBareRegs;
enum Cc : std::uint8_t { EQ = 0, NE = 1, HS = 2, LO = 3, MI = 4, PL = 5, VS = 6, VC = 7, HI = 8, LS = 9, GE = 10, LT = 11, GT = 12, LE = 13 };

struct Node
{
    NOp op = NOp::Dead;
    Rep rep = Rep::None;
    std::uint8_t cond = 0;      ///< a comparison's `Cc`; of a `CallJs` 1 for `new`, `kShifted`; other small things
    std::uint8_t flag = 0;      ///< `kF...`
    std::uint16_t type = 0;     ///< `ty`: what the value can be
    std::uint16_t uses = 0;     ///< counted when wanted (`countUses`), at most 0xFFFF
    Id in[4] = {kNo, kNo, kNo, kNo};
    std::uint32_t ext = kNo;    ///< more inputs: `Graph::lists` (a phi's, a call's)
    std::uint32_t state = kNo;  ///< a guard's way out, a cold call's frame: `Graph::states`
    std::uint32_t aux = 0;
    std::uint64_t imm = 0;
    std::uint32_t bc = 0;       ///< the instruction it is of, which an exit teaches something about
    std::uint32_t block = 0;
    Id alias = kNo;             ///< taken over by that node
};
inline constexpr std::uint8_t kFImm = 1;      ///< the second operand is `imm`
inline constexpr std::uint8_t kFKnown = 2;    ///< the input is known to be a cell (an object): no test of it
inline constexpr std::uint8_t kFIntKey = 2;   ///< TabFind: the key is an int32, as far as was known where it was made: the code asks
inline constexpr std::uint8_t kFDirty = 4;    ///< BoxF64: may be a NaN of another kind than the canonical one; MulIO: a zero may be negative
inline constexpr std::uint8_t kFWhole = 128;  ///< BoxF64: of a place that has made no fraction: a whole number as an int32
inline constexpr std::uint8_t kFTable = 128;  ///< LdPoly: another shape asks the megamorphic table (`imm`: the name)
inline constexpr std::uint8_t kReflects = 1;  ///< LdPoly's `cond`: `Reflect.get` of the object `in[0]`, where no getter answers
inline constexpr std::uint8_t kAnyValue = 2;  ///< LdPoly's `cond`: a number, a string or a truth value is read too
inline constexpr std::uint8_t kReflectsOr = 4;  ///< LdPoly's `cond`: as `kReflects`, and a hole where a getter answers (`Op::ReflectRead`)
inline constexpr std::uint8_t kArrays = 3;    ///< LdPoly's `cond`: arrays are among the objects, and a key may name an element
inline constexpr std::uint8_t kLengths = 5;   ///< LdPoly's `cond`: `length` of any value: an array's, a string's, or by the table (`scriptVmJitLength`)
inline constexpr std::uint8_t kFRun = 128;    ///< StPoly: `imm` is a `PutRun`
inline constexpr std::uint8_t kFAll = 16;     ///< LdPoly, StPoly: the shape is surely one of those listed
inline constexpr std::uint8_t kFMega = 8;     ///< LdPoly, StPoly without `kFAll`: a place of more shapes than are listed: the table at once
inline constexpr std::uint8_t kFNum = 8;      ///< a store: the old value is a number (nothing to let go of)
inline constexpr std::uint8_t kFRest = 16;    ///< PutElem, StElemN, ArrCall: the code rests on `Array.prototype` and `Object.prototype` having no elements
inline constexpr std::uint8_t kFAppends = 128; ///< PutElem: the place has put elements past the end
inline constexpr std::uint8_t kFLow = 16;     ///< MulIO, AddI, SubI: only the low 32 bits of the number are wanted
inline constexpr std::uint8_t kFHoisted = 32; ///< a guard made before the loop it was in
inline constexpr std::uint8_t kFOrdered = 128; ///< AddIO, SubIO: of a sum in an order of its own (`orderSums`)
inline constexpr std::uint8_t kFExact = 128;  ///< AddI, SubI: found not to wrap
inline constexpr std::uint8_t kFIndex = 16;   ///< AddI, after `lowSums`: does not wrap where it is an index inside
inline constexpr std::uint8_t kFFirst = 128;  ///< CkHoleF: also the check of what its value is made from; `state` and `bc` are those of the first. Of `Pass::holeTests`: made before its instruction
inline constexpr std::uint8_t kFPin = 64;     ///< stays in its block

struct State
{
    std::uint32_t bc = 0;     ///< where the baseline code goes on
    std::uint8_t kind = 0;    ///< 0: runs `bc` again; 1: goes on there as it is (nothing failed at `bc` itself)
    std::uint32_t first = 0, count = 0;  ///< in `Graph::regs`
    std::uint32_t made = 0, makes = 0;   ///< in `Graph::unmade`: the objects to make on the way out
    std::uint32_t walks = 0;             ///< in `Graph::walks`: the array iterators to make on the way out
};
/// The registers `reg` and `reg + 1` of a state are an array and the index a walk of it is at, in place of an iterator that is not made
/// (`GraphLower::arrayWalk`), and its `next`. `kind`: as its `nativeData`, 0 for the indices, 1 for the values, 2 for both.
struct ArrayWalk { std::uint16_t reg; std::uint8_t kind; };
/// A register, or a slot of an object, holds the object `v - kUnmade` of the state's.
inline constexpr Id kUnmade = 0x80000000u;
inline bool unmade(Id v) noexcept { return v >= kUnmade && v != kNo; }
/// Not a register: a slot of an object a way out makes.
inline constexpr std::uint16_t kSlotReg = 0xFFFF;
/// An object the code does not make (`Pass::objects`): a way out where it is wanted does.
struct Unmade
{
    std::uint32_t shape, aux;    ///< as `NewObj` has them; or `kClosure` and the instruction that makes it, its slots the variables' boxes
    static constexpr std::uint32_t kClosure = ~0u;
    static constexpr std::uint32_t kArray = ~1u;  ///< and the `NewArray`: its slots are the elements
    static constexpr std::uint32_t kBox = ~2u;    ///< the box of a variable: its one slot is the value
    std::uint32_t first, count;  ///< its slots, in `Graph::regs` from the state's `first` on, so that a copy of the state needs no other (the rest are undefined)
};

struct GBlock
{
    List<Id> code;                     ///< phis first, the terminator last
    List<std::uint32_t> preds, succs;  ///< succs[0]: taken when the condition holds
    std::uint32_t idom = kNo, loop = kNo, depth = 0;
    std::uint32_t domAt = 0, domSize = 0;  ///< its number in a walk of the tree of `idom`s, and the blocks from it down
    std::uint32_t bc = 0;
    bool header = false;
    bool gone = false;
    std::uint32_t state = kNo;  ///< what holds at its end, for what is moved there: before a loop, the way out to its head
};

/// What a node that runs a template or a call does with the frame.
struct CallFrame
{
    List<std::uint16_t> reads;   ///< slots it reads, those of live cells (a scan looks there) with them
    List<std::uint16_t> writes;
    std::uint32_t wipes = 0;            ///< the first slot that what it calls may use (the registers' number: none)
};

/// A C function `CallC` calls: it runs no script and makes no cell, and answers 0 for what it leaves to the baseline code.
/// What a store under several shapes does to an object of one of them (`StPoly`): the slot, of `aux` in the object itself; `next`: the
/// shape it goes to where it gains the property (0: it has it), while `valid` is.
struct PutEntry
{
    std::uint32_t shape, index, aux, next;
    const void* valid;
};
/// Stores one after another that give an object names it lacks (`this.a = x; this.b = y`), done as one step from the shape before
/// the first to the one after the last (`StPoly` with `kFRun`; the values but the first are plain stores behind it). `key` names the
/// step in the megamorphic table: a string that is no property's name.
struct PutRun
{
    Key key;
    std::uint32_t first;  ///< the slot of the first
    std::vector<Key> names;
};
struct CCallee
{
    std::uint64_t fn = 0;
    List<std::int64_t> args;  ///< 0 to 3: that input; `kVm`: the VM; `kImm` and up: a number
    /// `exec` (1), `test` (2) or `match` (3) of a RegExp and a string: no call when the first unit refuses, and the callee
    /// gets as its last argument whether the call's own checks held.
    std::uint8_t regexp = 0;
    /// What the emitter needs of the VM for that, found while the graph is made (`GraphLower::regexpCall`).
    std::uint64_t header = 0;               ///< the first bytes of a RegExp as a literal makes it; 0: none was made yet
    bool site = false;                      ///< the RegExp is a constant, the one of a literal's site, and `lastIndex` is no matter
    const std::uint32_t* starts = nullptr;  ///< with `site`: the units a match begins with, if it only looks at the start
    std::uint32_t units[8] = {};            ///< a copy of them, for a helper to read
    bool made = false;  ///< the answer is an array made in the call
    bool reads = false;  ///< its first input is only read, and nothing else learns of it
    static constexpr std::int64_t kVm = 4, kImm = 16;
};

/// What a read under several shapes finds in an object of one of them (`LdPoly`): `constant`, unless 0; else the slot `index` of the
/// object or of `holder`, of which `aux` are in the cell. Good while `valid` is.
struct GetEntry
{
    std::uint32_t shape, index, aux;
    std::uint64_t holder;
    const void* valid;
    std::uint64_t constant;
    std::uint64_t code;  ///< a constant function's: the `rootUid` of its code (else 0)
    bool operator==(const GetEntry& o) const
    {
        return shape == o.shape && index == o.index && holder == o.holder && valid == o.valid && constant == o.constant;
    }
};

/// Which way a value goes that is compared with one constant after another (`Switch`): `keys[k]` to `succs[k]`, others to the last.
/// Int32s, or the addresses of cells; among those `strings`: one not in the table of names is looked up there.
struct SwitchTable
{
    List<std::uint64_t> keys;
    bool cells = false, strings = false;
    std::uint64_t lengths = 0;  ///< a bit for each length its strings have; 0 when one has more than 63 units
};

struct Graph
{
    List<SwitchTable> switches;  ///< by the `aux` of a `Switch`
    List<CCallee> callees;  ///< of `CallC`, by their `aux`
    List<List<PutEntry>> puts;
    List<List<GetEntry>> gets;
    List<List<std::uint32_t>> sets;  ///< of shapes, in order: `CkShapes`, `IsShape` by their `aux`
    std::vector<std::unique_ptr<PutRun>> runs;
    const CodeBlock* code = nullptr;
    std::uint32_t arrayShape = 0;  ///< of a plain array
    const std::uint64_t* typeNames = nullptr;  ///< what `typeof` gives, by `VM::typeofName`'s numbers (none when nothing asks for one)
    List<Node> nodes;
    List<GBlock> blocks;  ///< in layout order, each after its dominator
    List<List<Id>> lists;
    List<State> states;
    List<CallFrame> calls;  ///< of the nodes that run something (`runsCode`), by their `aux`
    List<std::pair<std::uint16_t, Id>> regs;  ///< register and value, of all states
    List<Unmade> unmade;
    List<List<ArrayWalk>> walks;
    std::uint32_t walksAt = 0;  ///< where they are among those of all pieces of the code
    const char* why = nullptr;

    Id real(Id v) const
    {
        while (v != kNo && nodes[v].alias != kNo)
            v = nodes[v].alias;
        return v;
    }
    Node& at(Id v) { return nodes[v]; }
    const Node& at(Id v) const { return nodes[v]; }
    std::uint16_t flags(Id v) const { return kOps[std::size_t(nodes[v].op)].flags; }
    template <class F>
    void eachIn(const Node& n, F&& f) const
    {
        for (Id v : n.in)
            if (v != kNo)
                f(v);
        if (n.ext != kNo)
            for (Id v : lists[n.ext])
                if (v != kNo)
                    f(v);
    }
    /// (The slots of objects not made too, as `kSlotReg`, and the parts of a `Sum`.)
    template <class F>
    void eachState(const Node& n, F&& f) const
    {
        eachState(n, f, [](Id) { return false; });
    }
    /// (`had`: whether a value needs no look: states near each other name the same ones, each a line of the cache.)
    template <class F, class Had>
    void eachState(const Node& n, F&& f, Had&& had) const
    {
        if (n.state != kNo)
            for (std::uint32_t k = states[n.state].first, e = k + states[n.state].count; k < e; ++k)
                if (const Id x = regs[k].second; !graph::unmade(x) && !had(x)) {
                    if (nodes[x].op != NOp::Sum)
                        f(regs[k].first, x);
                    else
                        for (Id part : lists[nodes[x].ext])
                            f(kSlotReg, part);
                }
    }
    std::string dump() const;
};

inline bool runsCode(NOp op) noexcept { return op == NOp::Generic || op == NOp::CallJs || op == NOp::BrGen; }
/// Whether a node may, out of line, write the registers of its state to the frame (a scan looks there).
inline bool writesFrame(NOp op) noexcept
{
    return op == NOp::NewObj || op == NOp::NewArr || op == NOp::NewClos || op == NOp::NewBox || op == NOp::PutElem || op == NOp::ArrCall;
}
/// The test that ends a block, as an operation of its own (a truth value); `Dead` for one that has none.
inline NOp testOf(NOp op) noexcept
{
    switch (op) {
    case NOp::BrNull: return NOp::Nullish;
    case NOp::BrTruth: return NOp::Truth;
    case NOp::BrType: return NOp::IsType;
    case NOp::BrTypeOf: return NOp::IsTypeOf;
    case NOp::BrFn: return NOp::IsFn;
    case NOp::BrShape: return NOp::IsShape;
    case NOp::BrTest: return NOp::IsTest;
    case NOp::BrInst: return NOp::InstOf;
    case NOp::BrStrict: return NOp::StrictEq;
    case NOp::BrLoose: return NOp::LooseEq;
    default: return NOp::Dead;
    }
}
/// The memory a node reads (a load, a check) and writes.
std::uint16_t readsOf(const Node& n) noexcept;
std::uint16_t writesOf(const Node& n) noexcept;

/// The passes, in their order. `trace`: a name printed with each pass (debug builds).
void optimize(Graph& g, const std::vector<std::uint8_t>& notes);
/// Sums of int32s whose uses take the low 32 bits only are made without a check. Before ranges are looked for: such a sum has all.
void lowSums(Graph& g);
/// The parts of the sums in a loop in the order they are ready.
void orderSums(Graph& g, const std::vector<std::uint8_t>& notes);
/// Sums that only ways out want are made there.
/// (`held`: nodes that stay though nothing names them.)
void lateSums(Graph& g, const std::vector<std::uint8_t>& held);
/// Indexes of typed arrays a known number of elements from another name that one; false: none does. Before ranges are looked for.
bool nearIndexes(Graph& g);
/// Elements near each other share an address.
void addresses(Graph& g);
/// The last step before registers: an int32 read of a boxed value is that value (whoever uses it takes the low half), its
/// check a node of its own; the root's parameters first.
void prepare(Graph& g);
/// Every use names a node that dominates it, every phi has an input per way in...: null when so, else what is wrong.
const char* verify(const Graph& g);

// ---------------------------------------------------------------------------------------------------------------------
// Registers.

/// Where a value is: a machine register (arm64's number; 32 more for a double one), a place on the stack (-1 - slot), a
/// register of the frame (kFrameLoc - r), or nowhere (a constant, made where it is wanted).
using Loc = std::int32_t;
inline constexpr Loc kNowhere = INT32_MIN;
inline constexpr Loc kFrameLoc = -100000;
inline constexpr bool isReg(Loc l) { return l >= 0; }

/// What a node wants of registers, asked of the emitter (graph_emit_a64.cpp).
struct Wants
{
    std::uint64_t early = 0;  ///< written while the inputs are still wanted: no input is there, nothing lives across there
    std::uint64_t late = 0;   ///< written after the inputs are read
    std::uint8_t regIn = 15;  ///< which of `in` must be in registers (the others may be anywhere)
    bool outEarly = false;    ///< the result is written while the inputs are still wanted
    bool stateLate = false;   ///< the way out is taken after the result is written
    Loc out = kNowhere;       ///< the register the result should be in
};

struct Move
{
    Loc from, to;
    Id value;  ///< what moves: a constant when `from` is `kNowhere`
};

struct Allocation
{
    const char* why = nullptr;             ///< failed: why
    std::uint32_t slots = 0;               ///< stack slots of eight bytes
    List<Id> order;                 ///< the nodes as laid out
    List<std::uint32_t> placeOf;    ///< per node: its place in `order`
    struct Piece { std::uint32_t from, to; Loc loc; };
    List<List<Piece>> pieces;  ///< per node: where its value is, by position (four to a place)
    List<List<Move>> before;   ///< per place: moves made before the node, in parallel
    List<List<Move>> atStart, atEnd;  ///< per block: the moves of its one way in, or of its one way out
    List<Loc> spill;                  ///< per node: where it is stored too as it is made, or `kNowhere`
    List<std::uint64_t> across;       ///< per place of a node with a call out of line: registers that live on over it
    std::uint64_t used = 0;                  ///< registers used at all

    Loc at(Id v, std::uint32_t pos) const
    {
        for (const Piece& p : pieces[v])
            if (p.from <= pos && pos < p.to)
                return p.loc;
        return kNowhere;
    }
    /// Where an input of the node at `place` is; where its result goes.
    Loc in(Id v, std::uint32_t place) const { return at(v, 4 * place + 1); }
    Loc out(Id v) const { return pieces[v].empty() ? kNowhere : pieces[v].front().loc; }
};

using WantsFn = Wants (*)(const Graph& g, const Node& n);
Allocation allocate(Graph& g, WantsFn wants, std::uint64_t registers);
/// No two values in one place: null when so.
const char* verify(const Graph& g, const Allocation& a, WantsFn wants);

}  // namespace graph
}  // namespace vm
}  // namespace internal
}  // namespace script

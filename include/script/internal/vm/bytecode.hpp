// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The vm core's bytecode and the code block that holds it.
//
// Registers, not a stack: an instruction names the registers it reads and the one it writes. A frame is a window of
// registers on the VM stack; register 0 is `this`, 1..nparams the parameters, then locals and temporaries. Every
// register of a live frame holds an owned value (a count, if it is a cell), so a frame can be left at any instruction
// by releasing its registers.
//
// This is the fixed-width form: four 16-bit fields. The plan's variable-width narrow/wide encoding (C-1) is a size
// optimisation on top of the same operand kinds and is left for the interpreter-tuning phase.
#pragma once

#include <memory>
#include <string>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_set>

#include "script/internal/vm/vm.hpp"

namespace script {
namespace internal {
namespace vm {

enum class Op : std::uint16_t
{
#define OP(name, kinds) name,
#include "script/internal/vm/opcodes.def"
#undef OP
    Count
};

struct Ins
{
    std::uint16_t op;
    std::uint16_t a;
    std::uint16_t b;
    std::uint16_t c;

    Op opcode() const noexcept { return Op(op); }
    /// A jump's offset, in instructions from the one after this.
    std::int32_t jump() const noexcept { return std::int32_t(std::uint32_t(b) | (std::uint32_t(c) << 16)); }
    /// The offset of a fused compare-and-jump, which has two registers and so only 16 bits for the distance.
    std::int16_t jump16() const noexcept { return std::int16_t(c); }
    std::int16_t imm() const noexcept { return std::int16_t(b); }
    /// LoadK's constant: its index in two operands, low half first.
    std::uint32_t kIndex() const noexcept { return std::uint32_t(b) | (std::uint32_t(c) << 16); }
    static Ins make(Op op, std::uint16_t a = 0, std::uint16_t b = 0, std::uint16_t c = 0) noexcept
    {
        return Ins{std::uint16_t(op), a, b, c};
    }
    void setJump(std::int32_t offset) noexcept
    {
        b = std::uint16_t(std::uint32_t(offset) & 0xFFFF);
        c = std::uint16_t(std::uint32_t(offset) >> 16);
    }
};

/// Of a `Closure`: where the registers its captured variables name start, and the register with the function whose own variables it
/// takes besides (-1: the one that runs), which is the register before those in a function run in place.
constexpr std::uint16_t kClosureOfFn = 0x8000;
inline unsigned closureBase(const Ins& in) noexcept { return in.c & ~unsigned(kClosureOfFn); }
inline int closureFn(const Ins& in) noexcept { return in.c & kClosureOfFn ? int(closureBase(in)) - 1 : -1; }

/// Whether the `NewRegExp` at `in` makes the first argument of the call that follows it (`s.match(/a/)`), with nothing but
/// loads of the other arguments between them (`s.replace(/a/g, "b")`): the literal is then made by `bi::argRegExpLiteral`,
/// which looks at the callee and at `this`. (No `NewRegExp` ends a function, and neither does a load.)
inline bool regExpArgument(const Ins* in) noexcept
{
    const Ins* next = in + 1;
    for (;; ++next) {
        switch (next->opcode()) {
        case Op::LoadK: case Op::LoadInt: case Op::LoadUndef: case Op::LoadNull: case Op::LoadTrue: case Op::LoadFalse:
        case Op::GetUpval: case Op::Closure:
            break;
        case Op::Mov: case Op::GetBox:
            if (next->b == in->a)
                return false;
            break;
        case Op::Call: return next->b + 2u == in->a && next->c >= 1;
        default: return false;
        }
        if (next->a <= in->a)
            return false;
    }
}
static_assert(sizeof(Ins) == 8, "an instruction is eight bytes");

const char* opName(Op op) noexcept;

namespace elemprof {
inline constexpr std::uint8_t kArray = 1;
inline constexpr std::uint8_t kRead = 1;  ///< of a `StrCat`: the characters of a string it made were looked at
inline constexpr std::uint8_t kFloat64 = 2;
inline constexpr std::uint8_t kInt32 = 4;
inline constexpr std::uint8_t kUint8 = 8;
inline constexpr std::uint8_t kOtherTyped = 16;
inline constexpr std::uint8_t kOther = 32;
inline constexpr std::uint8_t kIntArray = 64;   ///< an array of int32s (`ObjClass::IntArray`)
inline constexpr std::uint8_t kNumArray = 128;  ///< an array of doubles (`ObjClass::NumArray`)
inline constexpr std::uint16_t kString = 256;   ///< a string (a character read): in the second byte
inline constexpr std::uint16_t kArguments = 512;  ///< an `arguments` object: in the second byte
inline constexpr std::uint16_t kNamed = 1024;  ///< an object without elements read by a name (`o[k]` of a string k)
/// Of an `IterNext`, which reads no element: the iterator was one of a Map's or a Set's keys or values, or another. Of an
/// `IterInit`: a Map or a Set began to be walked (`bi::tableWalk`), or something else that is no array. Of an `IterInit` or a
/// `GetIteratorObj`: a generator that iterates as made, or an iterator of the runtime (`bi::nativeIterates`). Of an `IterInit` or an `IterNext`: a typed array, of doubles or of a kind in
/// `CodeBlock::elemKinds`. Of a `JNotPairs`: the entries of an array. Of an `IterNext`: a Map's entries, each an array made for it;
/// `kArrayEntries` is for the iterator of an array's values, and with `kNativeIter` for that of its indices.
/// Of an `IterInit`, with `kTypedIter`: also one of a class that extends it (`VM::typedClassShape`).
inline constexpr std::uint8_t kTableIter = 1, kOtherIter = 2, kGenIter = 4, kTypedIter = 8, kDoublesIter = 16, kArrayEntries = 32,
                              kNativeIter = 64, kMapIter = 128, kClassIter = 128;
/// Of a `NewArray`: an array made there with no place for an element in its cell got one, and one made with a few got more than
/// those (`VM::literalPlaces`).
inline constexpr std::uint16_t kGrows = 2048, kGrowsMore = 4096;
}  // namespace elemprof

/// The index of an array's or a string's iteration whose end a pattern has met (`IterNext` with a c): no element is there, also
/// after the array has grown.
inline constexpr std::int32_t kIterEnded = 0x7FFFFFFF;

/// `CodeBlock::thisSlots`, counted on first use from the properties the code stores into `this`.
inline std::uint8_t thisSlotsOf(CodeBlock* c) noexcept;

/// The bit a BigInt sets besides the 8.
inline constexpr std::uint8_t kProfBig = 4;
inline std::uint8_t profBit(JSValue v) noexcept
{
    return v.isInt32() ? 1 : v.isDouble() ? 2 : v.isCell() && !isVmCell(v.asCell()) && cellKind(v.asCell()) == detail::CellKind::BigInt ? 8 | kProfBig : 8;
}
/// The operand kinds of `op`, three characters (see opcodes.def).
const char* opKinds(Op op) noexcept;

/// Where a closure finds a variable of an enclosing function: a register of the parent that holds the variable's box, or
/// an upvalue of the parent.
struct UpvalDesc
{
    std::uint16_t index;
    bool fromParentLocal;
};

/// A variable a direct `eval` can see: `atom` names it; its box is a register of the calling function (`local`) or one of
/// the function's upvalues.
struct EvalVar
{
    std::uint32_t atom;
    bool local;
    std::uint16_t index;
    /// The caller's scope that holds it, 0 the outermost: eval code makes the same nesting again, so that a `with`
    /// object (a hidden `%with#` variable of its scope) is looked in before the names outside it.
    std::uint16_t depth = 0;
    /// The call is in a parameter's default value, and this is a parameter (or the `arguments`) of that function, or this
    /// is a lexical declaration of the calling function: a `var` of the eval code cannot have its name.
    bool param = false;
    /// A parameter that an arguments object maps: its index, and the name of the hidden variable with the object.
    std::int16_t mapIndex = -1;
    std::uint32_t margs = 0;
    /// kOuter: a function around the calling function declares it (a `var` of sloppy eval code with its name is a new
    /// variable of the calling function). kConst, kFnName: a constant; the own name of a function expression. kChecked:
    /// a read needs the check of the dead zone. kCatch: the parameter of a catch clause (a `var` with its name is also a
    /// new variable of the calling function, which the code after the clause sees).
    enum : std::uint8_t { kConst = 1, kFnName = 2, kChecked = 4, kOuter = 8, kCatch = 16 };
    std::uint8_t flags = 0;
};

/// A protected range of instructions [start, end) and where an exception in it goes: `reg` receives the thrown value.
/// A call a block runs in place (`selfInline`): instructions [start, end) are the body of the function the `Call` at `site`
/// calls, which is the block's own function.
struct InlineSite
{
    std::uint32_t start;
    std::uint32_t end;
    std::uint32_t site;
    CodeBlock* callee = nullptr;  ///< the function run in place, when it is not the block's own (holds a count)
};

struct Handler
{
    std::uint32_t start;
    std::uint32_t end;
    std::uint32_t target;
    std::uint16_t reg;
    bool isCatch = false;  ///< a `catch` clause: a generator's `return` passes over it
};

/// What a property instruction learned, kept as data beside the code (ls-jsc.md, 4.6). `shape` is the receiver's shape id
/// (never 0, so an empty cache never hits). Four kinds, told apart by the other fields:
///   own property:        holder and validity null; the value is in slot `index` of the receiver
///   prototype property:  `holder` is the object that has it, `validity` says the chain is as it was
///   add a property:      `next` is the shape after the store (an object literal or a store that creates a property)
struct InlineCache
{
    static constexpr std::uint8_t kMegaSite = 1;
    static constexpr std::uint8_t kPrimitive = 8;
    static constexpr std::uint8_t kChange = 16;
    std::uint32_t shape = 0;
    std::uint32_t index = 0;
    std::uint32_t next = 0;
    std::uint16_t pad = 0;     ///< index + 1 of the site's `PolyCache`, 0 for none
    std::uint8_t aux = 0;      ///< the inline slot count of the receiver it learned on, + 1 (0: not known)
    std::uint8_t flags = 0;    ///< kMegaSite: reads or stores here go to the megamorphic table (they outgrow or escape this cache);
                               ///< kPrimitive: a read here was of a number, a truth value or a string (of no method);
                               ///< from kChange on: how often a definition here (`InitProp`) met another shape
    JSObject* holder = nullptr;
    ValidityCell* validity = nullptr;  ///< holds a count
};
/// What a property read or store remembers beyond its one inline cache: up to four more shapes (a site that sees several), and
/// a read's accessors. An entry is an own or inherited data property, or an own or inherited accessor; the inherited ones hold a count of
/// the validity cell of the chain. A site reaches its `PolyCache` by `InlineCache::pad` (index plus one; 0 for none).
struct PolyEntry
{
    /// A read site's kinds, then a store site's: a write to an own data property, and an add (from `shape` to `next`, with
    /// the validity of the chain when one is held). `Absent` is a read site's: the key is nowhere on the chain of objects of
    /// `shape` (undefined), good while `validity` (of the receiver's prototype; none when it has none) is valid.
    enum Kind : std::uint8_t { OwnData, ProtoData, OwnAccessor, ProtoAccessor, Write, Add, Absent };
    std::uint32_t shape = 0;
    std::uint32_t index = 0;
    JSObject* holder = nullptr;
    ValidityCell* validity = nullptr;  ///< holds a count (inherited kinds, an add)
    Kind kind = OwnData;
    std::uint8_t aux = 0;  ///< the inline slot count of the receiver it learned on, + 1 (0: not known or not one)
    std::uint32_t next = 0;  ///< the shape after an add; the code (`CodeBlock::uid`) of an own accessor's function, 0 for none
};
struct PolyCache
{
    PolyEntry e[4];
    std::uint8_t n = 0;
    std::uint8_t next = 0;  ///< the entry replaced when all four are taken
};
/// What a `base[#name]` site found last: an own data property (writable, at a store site) of objects of one shape in the
/// tree, under one private name; or, where a field is defined, the shape it moves objects of one shape to. The name is compared, not counted: the shape holds a count of it while it lives, and a
/// tree shape's id is never given to another.
struct PrivateCache
{
    const void* key = nullptr;
    std::uint32_t shape = 0;
    std::uint32_t index = 0;
    std::uint32_t next = 0;  ///< a definition's (`#x = v` in a class body): the shape after it adds the field at `index`
    /// The name was found in objects of another shape before. (The first miss is the only one: then the megamorphic table answers.)
    bool several = false;
};
/// What a `base[key]` read found last, where `key` is a string atom or a symbol: a data property or a getter (own, or of a prototype while
/// `validity` holds) of objects of one shape. The key is held (a count), compared by address. `misses` counts the times
/// the site could not learn: when it has seen too many keys it stops trying.
struct ElemCache
{
    static constexpr std::uint32_t kWays = 4;
    CellPtr key = nullptr;
    std::uint32_t shape = 0;
    std::uint32_t index = 0;
    JSObject* holder = nullptr;
    ValidityCell* validity = nullptr;  ///< holds a count
    std::uint8_t misses = 0;  ///< of the site, in its first entry
    std::uint8_t getter = 0;  ///< the slot holds an accessor: the read calls its getter
    std::uint32_t next = 0;   ///< at a store site: the shape after the store when it adds the property, else 0
};
/// What a `super.name` read found: the slot of a data property on the chain above `home`, good while `validity` (of
/// `home`'s chain) is valid. `home` is compared, not counted: a dead home object was a prototype, so its cell is cleared.
struct SuperCache
{
    const void* home = nullptr;
    JSValue* slot = nullptr;
    ValidityCell* validity = nullptr;
};
/// The id a property instruction carries in the word after it when it has no cache (too many in one function).
inline constexpr std::uint16_t kNoCache = 0xFFFF;

/// What compiling a stub later needs of the code around it: the names it captured when its closure was made, and where its text
/// starts.
struct LazyInfo
{
    internal::Vec<String> upvalNames;  ///< parallel to `CodeBlock::upvals`
    internal::Vec<std::uint8_t> upvalBits;     ///< 1 const, 2 the name of a function expression, 4 a read needs the hole check
    /// Parallel to `upvalNames` when one of them is an imported binding (`Binding::importName`; empty for the rest).
    internal::Vec<String> upvalImports;
    /// Parallel to `upvalNames` when one of them is a mapped parameter (`Binding::mapIndex`; -1 for the rest); `margsName`
    /// is then the hidden variable with its arguments object, one of `upvalNames` too.
    internal::Vec<std::int16_t> upvalMapIndex;
    String margsName;
    /// The `const` names of the program's top level (`Compiler::globalConsts_`), one set for every stub of the program.
    std::shared_ptr<const PoolSet<String>> globalConsts;
    /// The names the program's top level declares (`Compiler::globalDeclared_`), in the same way.
    std::shared_ptr<const PoolSet<String>> globalDeclared;
    /// The functions of the program that are left to compile, one table for all of them: the parser steps over them when it
    /// reads the text of this one again. Null: not known.
    std::shared_ptr<ecmascript::ProgramFunctions> functions;
    std::uint32_t line = 0;
    bool isDeclaration = false;
    bool isArrow = false;
    bool isMethod = false;
    bool strictOuter = false;
    bool typescript = false;  ///< the text is TypeScript: parsed again as such, and its types erased

    static void* operator new(std::size_t bytes) { return PoolAlloc<char>().allocate(bytes); }
    static void operator delete(void* p, std::size_t bytes) noexcept { PoolAlloc<char>().deallocate(static_cast<char*>(p), bytes); }
};

/// A source line and column (1-based; 0 unknown) in one word, as `CodeBlock::lines` holds them: no more memory than a
/// line alone. Bit 31 picks the layout: clear, the line in bits 0-18 (to 524,287) and the column in bits 19-30 (to
/// 4,095); set, the line in bits 0-10 (to 2,047) and the column in bits 11-30 (to 1,048,575), for minified sources. What
/// does not fit either is cut.
inline std::uint32_t packPosition(std::uint32_t line, std::uint32_t col) noexcept
{
    if (line < (1u << 19) && col < (1u << 12))
        return line | (col << 19);
    if (line < (1u << 11))
        return 0x80000000u | line | (std::min<std::uint32_t>(col, (1u << 20) - 1) << 11);
    return std::min<std::uint32_t>(line, (1u << 19) - 1);
}
inline std::uint32_t positionLine(std::uint32_t p) noexcept { return p & 0x80000000u ? p & 0x7FFu : p & 0x7FFFFu; }
inline std::uint32_t positionColumn(std::uint32_t p) noexcept { return p & 0x80000000u ? (p >> 11) & 0xFFFFFu : (p >> 19) & 0xFFFu; }

/// A program's text as its code blocks hold it (`CodeBlock::source`): it lives while a block names it.
inline std::shared_ptr<const std::string_view> ownSource(std::string_view text)
{
    struct Own
    {
        internal::Vec<char> text;
        std::string_view view;
    };
    auto own = std::allocate_shared<Own>(PoolAlloc<Own>());
    own->text.assign(text.data(), text.data() + text.size());
    own->view = std::string_view(own->text.data(), own->text.size());
    return std::shared_ptr<const std::string_view>(own, &own->view);
}

struct CodeBlock;

/// What a function that has not run yet needs of its code: a stub (`kSmall`) is this much of a block and no
/// more, and `VM::fullCode` puts a whole `CodeBlock` in its place at the first call. Everything read of the code of a
/// function before `VM::ensureCompiled` is here.
struct CodeHead
{
    /// A word that the program's thread and a helper that makes code of the block both use: of `flags`, a helper reads bits that stay
    /// as they are; `tier2Counter` it sets when the code is ready.
    template <class T>
    struct Word
    {
        T bits = 0;
        operator T() const noexcept { return __atomic_load_n(&bits, __ATOMIC_RELAXED); }
        Word& operator=(T b) noexcept
        {
            __atomic_store_n(&bits, b, __ATOMIC_RELAXED);
            return *this;
        }
        Word& operator|=(T b) noexcept { return *this = T(*this) | b; }
        Word& operator&=(T b) noexcept { return *this = T(*this) & b; }
        Word& operator-=(T b) noexcept { return *this = T(*this) - b; }
    };
    enum Flags : std::uint32_t
    {
        kStrict = 1,
        kArrow = 2,
        kProgram = 4,
        kUsesThis = 8,
        kClassConstructor = 32,  ///< calling it without `new` is an error
        kDerived = 64,           ///< a constructor of a class with `extends`
        kAsyncGen = 512,         ///< an async generator
        kAsync = 256,            ///< an async function: a generator that a promise drives
        kGenerator = 128,        ///< a call makes a generator object instead of running
        kNeedsArgs = 16,  ///< the call keeps every argument in an array, in the register after the parameters
        kNoThis = 1024,   ///< never reads `this` (found when the baseline code is made): a call need not make one
        kRestOnly = 4096,  ///< with `kNeedsArgs`: the register holds the rest parameter's array itself (nothing else uses `arguments`)
        kPrivate = 2048,  ///< names a private member: its element sites keep a `PrivateCache` each
        kImplicit = 16384,  ///< the constructor a class with `extends` gets without writing one: it passes its arguments on
        kLazy = 8192,     ///< a stub: the header and the upvalues are made, `code` is empty until `ensureCompiled` compiles it
        kInferredName = 65536,  ///< a class without a name of its own: `name` is what it was assigned to, and the error of a call without `new` leaves it out
        kSmall = 131072,  ///< the memory is a `CodeHead` only (a stub that has had one function at most)
        kArgCount = 32768,  ///< reads `arguments.length` (the frame's count, `Op::ArgCount`) and `arguments[1]` (its register) only
        /// Part of the engine, written in JavaScript (the loop of an array method that calls back): a stack shows no
        /// frame for it, and the optimizing tiers take no one callee for its calls.
        kBuiltin = 262144,
        /// A sloppy function with simple parameters that has an arguments object: the object's `callee` is the function.
        kArgsCallee = 524288,
        /// A program that has run (`runProgram`): the bits of `JSFunction::kRealmMask` have the realm it ran in, which
        /// its caches and its compiled code have learned. It runs in no other realm.
        kRealmKnown = 1048576,
        /// While there is baseline code (`VM::plainCall`): a call does nothing but push the frame and enter it, `kPlainThis` when
        /// `this` is an object. (Of no program, whose bits here are its realm's.)
        kPlain = 16777216,
        kPlainThis = 33554432,
        /// `kPlain`, and of no more registers than optimized code keeps room for (`kBareRegs`), and not `kArgCount`: its
        /// calls of functions it does not know ask for nothing else.
        kBare = 67108864,
        kPlainAll = kPlain | kBare,
        /// A getter that gives one variable of the function around it, as that of an export does: a read takes the value from the
        /// variable's box (`getsBox`). (Of no program either.)
        kGetsBox = 134217728,
        /// Code of the host (`ModuleInfo::hostScope`): its global names are the global object's properties, never the
        /// `let`, `const` and `class` that a program's scripts declare. So are those of the engine's own (`kBuiltin`).
        kHostScope = 2097152,
        /// A rest parameter that is only passed on (`f(x, ...rest)`): a call makes no array of the arguments past the fixed
        /// parameters. The next `kRestRoom` registers take them as parameters do, and `nparams` counts those and one more,
        /// where the array is of a call with more (`capturesArgs`). With `kRestOnly`; without it, a function with no parameter
        /// that only passes its `arguments` on (`f.apply(that, arguments)`), and the array is the arguments object.
        /// Also a rest parameter that is only read in branches: the first of them that runs makes the array (`kRestItself`).
        kRestRegs = 8388608,
        kOrphan = 4194304,  ///< nothing counts it: in `VM::orphanCode_` until a collection finds no function of it
    };
    static constexpr std::uint32_t kRestRoom = 4;
    static constexpr std::uint32_t kBareRegs = 256;  ///< see `kBare`
    static constexpr std::uint16_t kRestItself = 0xFFFF;  ///< `Op::RestList`'s c: the array of the rest parameter as it is, into b

    std::uint32_t refs = 1;  ///< holders of the block; its functions are not counted (a collection marks their blocks)
    std::uint16_t length = 0;  ///< the `length` property: parameters before the first default
    std::uint16_t markedAt = 0;  ///< the collection (`VM::markEpoch_`) that found it in use
    // (What a call from compiled code reads is next to each other, from here to `uid`: a call of many functions finds each
    // in one line of the cache, mostly. The one-byte members are in the gaps of the wider ones: a block is 48 bytes smaller.)
    Word<std::uint32_t> flags;
    std::uint32_t nregs = 1;
    std::uint16_t nparams = 0;
    std::uint8_t made = 0;       ///< see `only`
    bool singleAssumed = false;  ///< see `only`
    /// Full collections since its compiled code was last entered (0 on each call into it): `VM::dropColdCode`.
    std::uint8_t codeAge = 0;
    bool constructor = false;
    bool selfInlineTried = false;  ///< see `selfInlined`
    bool mergeTried = false;       ///< see `mergedFrom`
    /// Baseline machine code for this function, once it has run hot enough (jit.hpp); owned.
    struct Tier1Code* tier1 = nullptr;
    /// As `Tier1Code::entry`, for a caller that also has `this` and the first two arguments in registers (rax, rcx, rdx) beside
    /// their frame slots: optimized code takes them from there (`ssaDirectCall`). Other code ignores the registers. Null while
    /// `tier1` is.
    void* argsEntry = nullptr;
    std::uint64_t uid = 0;  ///< never reused; `VM::codeByUid` finds the block while it lives
    Key name = nullptr;        ///< holds a count; null for an anonymous function
    JSValue sourceText = JSValue::undefined();  ///< what `Function.prototype.toString` gave, made once; holds a count

    /// The function this is the code of, while there has been one only (`made`: none, one, more), so that its variables are
    /// always the same; not counted. `singleAssumed`: optimized code relies on that.
    struct JSFunction* only = nullptr;

    LeanVec<UpvalDesc> upvals;
    LazyInfo* lazy = nullptr;  ///< owned; while `kLazy` is set
    /// While `kLazy` is set without `lazy`: the body in an image that `readImage` left for the first call (not owned).
    const std::uint8_t* imageBody = nullptr;
    std::uint32_t imageBodyBytes = 0;
    /// Inline slots for the objects `new` makes for this function: 3, or 8 when it gives `this` more properties than
    /// that (0 until counted; see `thisSlotsOf`).
    std::uint8_t thisSlots = 0;
    std::uint8_t tier2Tries = 0;
    std::uint8_t tier2Matured = 0;  ///< optimized codes made so far that make way once sites that knew nothing have run
    bool tier1Failed = false;  ///< the compiler declined this function: never ask again
    /// The block a function of this one runs instead (`mergeInline`), or null. This one keeps the copy in use, with no count
    /// of it, so that the copy outlives the functions that run it (closures, each made for one call): `VM::dropCopies` cuts it off.
    CodeBlock* mergedCopy = nullptr;
    CodeBlock* selfInlined = nullptr;  ///< the block `selfInline` made from this one, while it lives
    /// The block `mergeInline` made this one from, taking the place of it in the function that was running it; holds a count.
    CodeBlock* mergedFrom = nullptr;
    std::uint64_t rootUid = 0;  ///< the uid of the first block this one was made from by merging, its own when there is none
    std::uint32_t rootId() const noexcept { return rootUid >> 32 ? 0 : std::uint32_t(rootUid); }  ///< (`JSFunction::root`)
    std::shared_ptr<const String> file;  ///< the name of the program's file, shared by the functions of it
    /// The program text, shared by every function of it, and where this function's own text lies in it (bytes).
    std::shared_ptr<const std::string_view> source;
    std::uint32_t srcStart = 0, srcEnd = 0;
    /// The block whose `children` has it (null once that block is gone, and for the code of a program): the functions of this one
    /// are made by its functions. `stubIndex`: of a `kSmall` stub, where in `children` the whole block goes in its place.
    CodeBlock* parent = nullptr;
    std::uint32_t stubIndex = 0;
    bool constructed = false;  ///< a frame `new` made of it has turned hot
    struct Tries
    {
        bool noHelper : 1;        ///< no helper thread writes its baseline code (`BaseJob::give`)
        bool mixedStrict : 1;     ///< a function run in place is strict and this one is not, or the other way round (`strictAt`)
        // Of a block that is no copy of another: whether a function was made of it, of its copies or of what starts it, whether
        // more than one was, and whether optimized code relies on that there was one only (`VM::sharedBox`).
        bool born : 1;
        bool bornMore : 1;
        bool bornAssumed : 1;
        bool codeDirty : 1;       ///< in `VM::dirtyCodeUids_` for the next minor collection
    } tries{false, false, false, false, false, false};
    struct Merges
    {
        std::uint8_t again : 4;  ///< how often merging took in a callee found hot later (`noteHot`)
        std::uint8_t waits : 4;  ///< how often `mergeTried` was put off: the hot loop had no calls, the function has
    } merges{0, 0};
    struct Kin
    {
        /// Of a constructor: the slots in place its objects take (3 to `kMostInPlace`), once a class or function made from the block has
        /// shown it (0: not yet; `VM::slotsOfKin`).
        std::uint8_t slots : 5;
        std::uint8_t home : 2;  ///< whether the code looks at its home object: 1 no, 2 yes, 0 not asked (`usesHome`)
        std::uint8_t manyMembers : 1;  ///< of a class's constructor: its prototype takes more than 8 slots (`makeClass`)
    } kin{0, 0, 0};
};

struct CodeBlock;
/// A generator's suspensions. Each register that is live at some stop has a slot of its own in the generator's state.
struct GenPlan
{
    static constexpr std::uint16_t kDead = 0xFFFF;
    LeanVec<std::uint32_t> at;    ///< for the instruction it resumes at, where in `regs` that stop's list is
    LeanVec<std::uint16_t> regs;  ///< lists of `CodeBlock::suspendMax` entries: the register of each slot, `kDead` where it is not live
    /// One step of the generator as an ordinary function (`stepBlock`), or null. In that block's own plan, `of` is the
    /// generator's block, and holds a count of it. (The generator's block keeps the step in use, with no count: `mergedCopy`.)
    CodeBlock* step = nullptr;
    CodeBlock* of = nullptr;
    bool stepTried = false;
    /// What a call of the generator or async function runs, an ordinary function (`startBlock`), or null; kept as `step` is.
    /// That block's own plan names in `starts` the block it was made from, and holds a count of it.
    CodeBlock* start = nullptr;
    CodeBlock* starts = nullptr;
    bool startTried = false;
    const std::uint16_t* liveAt(std::uint32_t pc) const noexcept { return regs.data() + at[pc]; }

    static void* operator new(std::size_t bytes) { return PoolAlloc<char>().allocate(bytes); }
    static void operator delete(void* p, std::size_t bytes) noexcept { PoolAlloc<char>().deallocate(static_cast<char*>(p), bytes); }
};

/// The positions of a block's instructions. Those of a block from an image that stays are read at the first use: an error's
/// stack, or an optimizing compile. One word: a block has it, called or not.
class LineTable
{
public:
    LineTable() noexcept : word_(0) {}
    ~LineTable()
    {
        if (!(word_.load(std::memory_order_relaxed) & 1))
            lines_.~LeanVec();
    }
    LineTable(const LineTable&) = delete;
    LineTable& operator=(const LineTable&) = delete;
    std::size_t size() const { return all().size(); }
    bool empty() const { return all().empty(); }
    std::uint32_t operator[](std::size_t i) const { return all()[i]; }
    void push_back(std::uint32_t line) { lines_.push_back(line); }
    void reserve(std::size_t n) { lines_.reserve(n); }
    LeanVec<std::uint32_t>& all() const
    {
        if (word_.load(std::memory_order_acquire) & 1)
            readNow();
        return lines_;
    }
    /// The positions are at `image`, after their count and their size in bytes, and stay there until they are read.
    void leave(const std::uint8_t* image) noexcept { word_.store(reinterpret_cast<std::uintptr_t>(image) << 1 | 1, std::memory_order_relaxed); }

private:
    void readNow() const;
    union
    {
        mutable LeanVec<std::uint32_t> lines_;
        mutable std::atomic<std::uintptr_t> word_;  ///< the vector's pointer, or the place in the image twice, and one
    };
};
static_assert(sizeof(LineTable) == sizeof(void*), "a vector is one pointer");

/// The value of instruction `at` in a table of (instruction, value) pairs in the order of the instructions, or null.
template <class T>
T* siteEntry(LeanVec<std::pair<std::uint32_t, T>>& table, std::size_t at) noexcept
{
    auto* const found = std::lower_bound(table.begin(), table.end(), at,
                                         [](const std::pair<std::uint32_t, T>& e, std::size_t i) { return e.first < i; });
    return found != table.end() && found->first == at ? &found->second : nullptr;
}

struct CodeBlock : CodeHead
{

    LeanVec<Ins> code;
    LeanVec<JSValue> consts;  ///< owned; strings are interned
    LeanVec<Key> atoms;       ///< property and global names; each holds a count
    LeanVec<CodeBlock*> children;  ///< each holds a count
    LeanVec<Vec<EvalVar>> evalScopes;  ///< what each direct `eval` call in the function sees
    LeanVec<std::uint8_t> evalHome;    ///< for each of them: 1 in a method, where `super.x` is allowed; 2 in a derived constructor, where `super()` is
    LeanVec<Handler> handlers;
    LineTable lines;  ///< the source position of each instruction (`packPosition`: line and column)
    LeanVec<InlineCache> caches;
    LeanVec<PolyCache> poly;
    LeanVec<SuperCache> superCaches;
    /// For an element site, the array shape it last met whose prototypes have no element (`VM::plainHoles`),
    /// other than a plain array's, with the validity cell that says so; compiled code reads and writes holes of such an
    /// array in place. Made on first need, never moved; each holds a count of its cell.
    LeanVec<std::pair<std::uint32_t, struct HoleRec*>> holeRecs;  ///< (instruction, record), in the instructions' order
    /// Per instruction, the allocation site (`VM::allocSiteFor`) of compiled code that makes an object there; 0: none yet.
    LeanVec<std::uint32_t> allocSites;
    /// Four entries to a site (`ElemCache::kWays`), made when a read by name first learns; `elemSite[at]` is the index of the
    /// first of the site at instruction `at` plus one, 0 for none yet.
    LeanVec<ElemCache> elemCaches;
    LeanVec<std::uint32_t> elemSite;
    /// (instruction, cache), one for each instruction that can name `#x`, made with the baseline code of a function that
    /// does (`ensurePrivCaches`). Compiled code names them by address: the table does not move after.
    LeanVec<std::pair<std::uint32_t, PrivateCache>> privCaches;
    /// The `uid` of the function the baseline code last called from each `Call` (0 for none): the optimizing compiler's hint
    /// for what to inline. One per instruction once the baseline code is made.
    LeanVec<std::uint64_t> callProf;
    /// The same for the functions such a call has called, up to four, and whether there were more: where in `callTargets` an
    /// instruction's are (one more than the index; 0: none). Made with the baseline code, and not moved after.
    struct CallTargets
    {
        std::uint64_t uid[4] = {0, 0, 0, 0};
        std::uint64_t more = 0;
        std::uint8_t viaCall = 0;  ///< the long way met `f.call(...)` of a script function here (`callPrepare`)
        /// `f.apply(that, list)` of a script function ran here with a plain array (`viaUid` names the function).
        std::uint8_t viaApply = 0;
        /// The long way met a bound script function here: one more than the number of its bound arguments (up to 4), or
        /// 0xFF for bound functions with different numbers, or with more.
        std::uint8_t viaBound = 0;
        /// The function `f.call(...)` or `f.apply(...)` ran here (its block's uid; ~0 when there were several): what the
        /// merging inliner runs in place behind a test of `call` or `apply`. Apart from `uid`, whose first entry the call templates take for the callee
        /// register's guess.
        std::uint64_t viaUid = 0;
        std::uint64_t viaMore[3] = {0, 0, 0};  ///< of an `f.call(...)`: the second to the fourth function that ran here
        /// What one call in 4096 ran here (`noteHot`): the block that most of the last ones ran, and by how many more.
        std::uint64_t hot = 0;
        std::uint64_t refused = 0;  ///< a block that merging did not take here: not asked for again
        std::uint8_t hits = 0;
        /// Merging left the callee for when it is found hot here (`comesLater`); much later: after more calls the longer the
        /// block is, all of which is compiled again for it (`smallerBody`, and calls past the last level).
        enum : std::uint8_t { kLater = 1, kMuchLater = 2 };
        std::uint8_t later = 0;
    };
    LeanVec<CallTargets> callTargets;
    LeanVec<std::uint32_t> callTargetAt;
    /// Where the baseline code of a `GetGlobal`/`PutGlobal` finds its data property of the global object: the slot's index,
    /// good while `epoch` is the VM's `globalEpoch`; the helper that runs when it is not writes it again. One for each
    /// such instruction once the baseline code is made (`ensureGlobalRecs`), and the table does not move after.
    struct GlobalRec
    {
        std::uint32_t epoch = 0xFFFFFFFFu;
        std::uint32_t index = 0;
    };
    LeanVec<std::pair<std::uint32_t, GlobalRec>> globalRecs;
    static bool namesGlobal(Op op) noexcept { return op == Op::GetGlobal || op == Op::GetGlobalOrUndef || op == Op::PutGlobal; }
    static bool namesPrivate(Op op) noexcept
    {
        return op == Op::GetElem || op == Op::PutElem || op == Op::DefPrivate || op == Op::DefPrivMethod || op == Op::In;
    }
    void ensureGlobalRecs();
    void ensurePrivCaches();
    /// The record of instruction `at`, or null.
    GlobalRec* globalRecAt(std::size_t at) noexcept { return siteEntry(globalRecs, at); }
    PrivateCache* privCacheAt(std::size_t at) noexcept { return siteEntry(privCaches, at); }
    const GlobalRec* globalRecAt(std::size_t at) const noexcept { return const_cast<CodeBlock*>(this)->globalRecAt(at); }
    const PrivateCache* privCacheAt(std::size_t at) const noexcept { return const_cast<CodeBlock*>(this)->privCacheAt(at); }
    /// What the instructions have made so far (profBit: 1 int32, 2 double, 8 anything else), one byte per instruction, then
    /// one per parameter for what calls passed: the optimizing compiler's type feedback. Empty until the code first runs.
    LeanVec<std::uint8_t> prof;
    /// What `GetElem` and `PutElem` have indexed (`elemprof` bits), one entry per instruction; made with the baseline code. Of a
    /// `CallSpread`: how many elements its list has had, a bit for each count below 15, which is any other.
    LeanVec<std::uint16_t> elemProf;
    /// Which typed-array kinds below Float64 (`ElemKind` Int8 to Float32, which `elemprof::kOtherTyped` lumps together) each
    /// of those instructions has indexed: a bit per kind, so the optimizing compiler can take the one a site sees.
    LeanVec<std::uint8_t> elemKinds;
    /// The instructions that make a program's empty arrays, each with its number in `VM::arraySites_`, in their order.
    LeanVec<std::pair<std::uint32_t, std::uint32_t>> arraySites;
    /// The optimizing compiler's code for this function (jit.hpp), once the baseline code has run hot; owned.
    struct Tier2Code* tier2 = nullptr;
    Word<std::int32_t> tier2Counter;  ///< entries and back edges of the baseline code left before the optimizing compiler is asked
    std::uint32_t optExits = 0;     ///< guards of the optimizing code that failed
    /// Runs left of optimized-code sites that had learned nothing when it was made, before it makes way for a new compile.
    std::int32_t tier2Budget = 0;
    /// Runs before there is baseline code. Then `tier2Counter` as it was when a call last entered that code, or when it was
    /// set in a loop: how many rounds the call has made as the counter runs out (`scriptVmJitTier2`).
    std::uint32_t hotness = 0;
    /// Counts a call without compiled code: whether it is time to make it (`VM::tier1Threshold`). Long code waits longer: the
    /// time to compile grows with its length, and code that runs straight through gains little from each call.
    bool callsMature(std::uint32_t threshold) noexcept
    {
        return threshold && ++hotness >= threshold + (threshold > 1 ? std::uint32_t(code.size() / 64) : 0);
    }
    /// The same, and once half of it has passed as well: a helper thread writes the code until it is due (`compileTier1`).
    bool callsNear(std::uint32_t threshold) noexcept
    {
        const bool due = callsMature(threshold);
        return due || (!tries.noHelper && threshold >= kHelperFrom && hotness >= threshold / 8 &&
                       ((hotness - threshold / 8) & 15u) == 0);
    }
    static constexpr std::uint32_t kHelperFrom = 64;  ///< the least threshold with that
    /// The block this one was made from by `selfInline`, which runs the function's calls of itself in place one level deep;
    /// holds a count. Null for a block the compiler made.
    CodeBlock* inlinedFrom = nullptr;
    LeanVec<InlineSite> inlineSites;
    /// The function run in place, the innermost, that instruction `index` is of; null for the block's own.
    const InlineSite* siteAt(std::size_t index) const noexcept
    {
        const InlineSite* in = nullptr;
        for (const InlineSite& s : inlineSites)
            if (index >= s.start && index < s.end && (!in || s.start > in->start))
                in = &s;
        return in;
    }
    /// Where the guard of `s` goes when it fails: the call left behind it, or the next guard of that call. What the call or the
    /// guard needs first is before it: `this`, or a RegExp literal.
    std::uint32_t leftBehind(const InlineSite& s) const noexcept
    {
        std::uint32_t at = s.end;
        while (at + 1 < code.size() && (code[at].opcode() == Op::LoadUndef || code[at].opcode() == Op::LoadK || code[at].opcode() == Op::NewRegExp))
            ++at;
        return at;
    }
    /// Whether the code of instruction `index` is strict: that of the function run in place there, or the block's own.
    bool strictAt(std::size_t index) const noexcept
    {
        const InlineSite* const in = tries.mixedStrict ? siteAt(index) : nullptr;
        return ((in && in->callee ? in->callee->flags : flags) & kStrict) != 0;
    }
    struct GenPlan* gen = nullptr;  ///< what a suspended frame of a generator keeps (`planSuspends`); owned
    // (A constructor is no generator: the same words.)
    union
    {
        std::uint32_t suspendMax = 0;  ///< how many values that is; 0 until planned
        std::uint32_t firstTree;  ///< of a constructor: the tree of the first objects of the one made first (`VM::newThis`)
    };
    union
    {
        std::uint32_t generatorShape = 0;  ///< the root shape of its generators' prototype, when last made (`VM::rootShapeIdFor`)
        /// Of a class's constructor: its shape with `length`, `name` and `prototype`, once a class has been made from it.
        std::uint32_t classShape;
    };
    /// Of a block `mergeInline` made: pairs, each loop head of the block it was made from (`mergedFrom`) and where that loop
    /// head is in this one, so that a frame running a loop of the other moves here (`enterCopiedLoop`).
    LeanVec<std::uint32_t> loopHeads;

    CodeBlock() = default;
    ~CodeBlock();
    CodeBlock(const CodeBlock&) = delete;
    CodeBlock& operator=(const CodeBlock&) = delete;
};

/// Whether the `InitProp` at `i` defines a class's field, on an object that may refuse it; a literal's object takes all.
inline bool definesField(const CodeBlock& code, std::uint32_t i)
{
    return code.code[i + 1].b != 0;
}

/// The flags of the function that `c` is the code of, which say what kind it is: a generator's or an async function's own
/// block has them, not the one that starts it (`GenPlan::start`).
inline std::uint32_t kindFlags(const CodeBlock* c) noexcept
{
    return !(c->flags & CodeBlock::kSmall) && c->gen && c->gen->starts ? static_cast<const CodeBlock*>(c->gen->starts)->flags : c->flags;
}

/// Whether a call of `c` with `argc` arguments puts an array of them in register `capturedAt(c)`.
inline bool capturesArgs(const CodeHead* c, std::uint32_t argc) noexcept
{
    return (c->flags & CodeHead::kNeedsArgs) || ((c->flags & CodeHead::kRestRegs) && argc >= c->nparams);
}
/// The parameters before the rest parameter of a block with `kRestRegs`.
inline std::uint32_t restFrom(const CodeHead* c) noexcept { return c->nparams - CodeHead::kRestRoom - 1u; }
inline std::uint32_t capturedAt(const CodeHead* c) noexcept { return (c->flags & CodeHead::kRestRegs) ? c->nparams : c->nparams + 1u; }

/// The instructions of a block, one per line, with its constants and children after them.
std::string dump(const CodeBlock& block);

/// The most slots an object of a class or a literal has in place, a cell of 512 bytes, and the slots in place for `n` properties: a cell
/// is a multiple of 16 bytes, so their number is odd.
inline constexpr unsigned kMostInPlace = 61;
constexpr std::uint8_t slotsFor(std::size_t n) noexcept { return n <= 3 ? 3 : n < kMostInPlace ? std::uint8_t(n | 1) : kMostInPlace; }

/// How many properties the code gives `this`, as far as its text says (at most `kMostInPlace`).
inline unsigned thisStoresOf(const CodeBlock* c) noexcept
{
    if (c->flags & CodeBlock::kSmall)
        return 0;  // a stub: no code yet, as any function left to compile
    Key seen[kMostInPlace];
    unsigned n = 0, privates = 0;
    for (std::size_t j = 0; j < c->code.size() && n + privates < kMostInPlace; ++j) {
        const Ins& in = c->code[j];
        const Op op = in.opcode();
        if (in.a != 0)
            continue;
        if (op == Op::PutProp || op == Op::InitProp) {
            const Key k = c->atoms[in.b];
            bool dup = false;
            for (unsigned m = 0; m < n; ++m)
                dup = dup || seen[m] == k;
            if (!dup)
                seen[n++] = k;
        } else if (op == Op::DefPrivate || op == Op::DefPrivMethod) {
            ++privates;
        }
    }
    return n + privates;
}

inline std::uint8_t thisSlotsOf(CodeBlock* c) noexcept
{
    if (c->thisSlots)
        return c->thisSlots;
    c->thisSlots = slotsFor(thisStoresOf(c));
    return c->thisSlots;
}

/// The inline slots for `this` of `new` of code `c` with prototype root `root`: what the code stores, or what objects of the
/// tree have grown to.
inline std::uint8_t newSlotsOf(CodeBlock* c, const Shape* root) noexcept
{
    const std::uint8_t own = thisSlotsOf(c);
    return root && root->base && root->base->slotHint > own ? root->base->slotHint : own;
}

/// A constructor (or a field initializer) that only stores arguments and constants into `this`, after calling the class's
/// field initializer: by name, or as `this.#x = v` (the private name read from its variable right before). What it gives
/// `this` shows in its text (`VM::newThis`), and the optimizing tier runs it in place of `new` itself (`ssaNewPlan`), as
/// merging it would make its stores the long way.
bool plainConstructor(const CodeBlock& code) noexcept;

/// The same for `new f`, where the tree's hint comes from the text at first: of what `f` and the classes it extends give
/// `this`, their fields with it.
std::uint8_t newSlotsOf(VM& vm, struct JSFunction* f, Shape* root) noexcept;

}  // namespace vm
}  // namespace internal
}  // namespace script

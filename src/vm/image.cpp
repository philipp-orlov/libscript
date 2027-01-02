// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "script/internal/vm/image.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <cstring>
#include <unordered_map>

#include "base/hash.hpp"
#include "script/internal/ecmascript/function_texts.hpp"
#include "script/internal/ecmascript/parser.hpp"
#include "script/internal/vm/compiler.hpp"
#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/operators.hpp"
#include "script/internal/vm/vm.hpp"

namespace script {
namespace internal {
namespace vm {

namespace {

constexpr std::uint32_t kMagic = 0x494A534Cu;  // "LSJI"
constexpr std::uint32_t kFormat = 12;  // 12: the numbers of a long literal are one constant; 11: the instructions as they are, the size of the positions, a table of where each string is; 10: a spread call has the arguments before its list in registers; 9: the names of an iteration are in `atoms` (`writeAtom`); 7: a rest parameter that is only passed on has `kRestOnly` too; 6: a block's name is in its body; the heads of a block's functions, then their bodies;
                                      // 7: a stub's mapped parameters (`LazyInfo::upvalMapIndex`, `margsName`)

/// A number that changes when the instruction set does: an image is for the build that wrote it.
constexpr std::uint64_t opsHash() noexcept
{
    constexpr const char* text =
#define OP(name, kinds) #name ":" kinds ","
#include "script/internal/vm/opcodes.def"
#undef OP
        "";
    std::uint64_t h = 1469598103934665603ull;  // not kFnv64Offset (a digit short), but images record this hash
    for (const char* p = text; *p; ++p)
        h = (h ^ static_cast<unsigned char>(*p)) * base::kFnv64Prime;
    return h;
}

enum : std::uint8_t { kConstBits = 0, kConstString = 1, kConstBigInt = 2, kConstTemplate = 3, kConstNumbers = 4 };

/// The names and string constants of the image being written, each once: a block names one by its number.
struct WriterStrings
{
    std::unordered_map<StringView, std::uint32_t> index;
    std::vector<StringView> list;
};

struct Writer
{
    std::vector<std::uint8_t>& out;
    VM& vm;
    WriterStrings& strings;

    void raw(const void* p, std::size_t n)
    {
        const auto* b = static_cast<const std::uint8_t*>(p);
        out.insert(out.end(), b, b + n);
    }
    void u8(std::uint8_t v) { out.push_back(v); }
    void u32(std::uint32_t v) { raw(&v, sizeof v); }
    void u64(std::uint64_t v) { raw(&v, sizeof v); }
    /// A count or an operand in seven bits a byte, low bits first: most are below 128.
    void var(std::uint32_t v)
    {
        for (; v >= 0x80; v >>= 7)
            out.push_back(std::uint8_t(v | 0x80));
        out.push_back(std::uint8_t(v));
    }
    /// The length and whether the units are a byte each (no unit above 255), then the units.
    void text(StringView s)
    {
        bool narrow = true;
        for (const Char c : s)
            narrow = narrow && c < 0x100;
        var(std::uint32_t(s.size() << 1) | (narrow ? 0u : 1u));
        if (!narrow) {
            raw(s.data(), s.size() * sizeof(Char));
            return;
        }
        for (const Char c : s)
            out.push_back(std::uint8_t(c));
    }
    /// The number of a string in the image's table. The cell outlives the writer.
    std::uint32_t number(const StringCell* s)
    {
        const auto at = strings.index.emplace(s->text(), std::uint32_t(strings.list.size()));
        if (at.second)
            strings.list.push_back(s->text());
        return at.first->second;
    }
    void string(const StringCell* s) { var(number(s)); }
};

bool isStringKey(Key k) noexcept { return k && cellKind(k) == detail::CellKind::String; }

/// A name of `CodeBlock::atoms`: 0 for `Symbol.iterator` and 1 for `Symbol.asyncIterator`, which the code of an iteration
/// reads, else 2 more than the number of the string. False for another symbol.
bool writeAtom(Writer& w, Key k)
{
    const bool async = k == w.vm.atoms.symAsyncIterator;
    if (async || k == w.vm.atoms.symIterator) {
        w.var(async ? 1 : 0);
        return true;
    }
    if (!isStringKey(k))
        return false;
    w.var(w.number(asStringCell(k)) + 2);
    return true;
}

bool writeBody(Writer& w, const CodeBlock& b);

/// The head of a block: what a closure of it needs. Its body is apart, so that a reader can leave the body for the
/// function's first call (`readImage` with `lazy`).
bool writeHead(Writer& w, const CodeBlock& b)
{
    if (!b.evalScopes.empty() || !b.evalHome.empty())
        return false;
    // A body not read yet (`readImage` with `lazy`) names strings of the image it came from: it is read first.
    if (b.imageBody && !readImageBody(w.vm, const_cast<CodeBlock*>(&b)))
        return false;
    if (b.name && !isStringKey(b.name))
        return false;
    w.var(b.length);
    w.u8(b.constructor ? 1 : 0);
    // `kNoThis` is what the baseline code found, not what the compiler wrote: an image is the same before and after a run.
    // The realm a program ran in is not the image's either: what reads the image runs it in a realm of its own.
    w.var(b.flags & ~std::uint32_t(CodeBlock::kNoThis | CodeBlock::kSmall | CodeBlock::kRealmKnown | JSFunction::kRealmMask));
    w.var(b.nparams);
    w.var(b.nregs);
    w.var(b.srcStart);
    w.var(b.srcEnd - b.srcStart);
    w.var(std::uint32_t(b.upvals.size()));
    for (const UpvalDesc& d : b.upvals)
        w.var((std::uint32_t(d.index) << 1) | (d.fromParentLocal ? 1u : 0u));
    const bool lazy = (b.flags & CodeBlock::kLazy) != 0;
    if (lazy != (b.lazy != nullptr))
        return false;
    if (lazy) {
        const LazyInfo& info = *b.lazy;
        w.var(std::uint32_t(info.upvalNames.size()));
        for (const String& name : info.upvalNames)
            w.text(name);
        w.raw(info.upvalBits.data(), info.upvalBits.size());
        w.var(std::uint32_t(info.upvalImports.size()));
        for (const String& name : info.upvalImports)
            w.text(name);
        w.var(std::uint32_t(info.upvalMapIndex.size()));
        for (const std::int16_t index : info.upvalMapIndex)
            w.var(std::uint32_t(index + 1));
        w.text(info.margsName);
        // (`globalConsts` is not kept: a stub read from an image does not see an assignment to a top-level const as one.)
        w.var(info.line);
        w.u8(std::uint8_t((info.isDeclaration ? 1 : 0) | (info.isArrow ? 2 : 0) | (info.strictOuter ? 4 : 0) | (info.typescript ? 8 : 0) | (info.isMethod ? 16 : 0)));
        if (info.upvalBits.size() != info.upvalNames.size())
            return false;
    }
    return true;
}

/// The positions as runs of one position: the change of the line (sign in the low bit) with a bit for a run of more
/// than one, the column (its change, when the line is the same), and the instructions of the run after the second.
bool writePositions(Writer& w, const CodeBlock& b)
{
    if (b.lines.size() != b.code.size())
        return false;
    std::uint32_t line = 0, column = 0;
    for (std::size_t i = 0; i < b.lines.size();) {
        const std::uint32_t at = b.lines[i];
        if (packPosition(positionLine(at), positionColumn(at)) != at)
            return false;
        std::size_t run = 1;
        while (i + run < b.lines.size() && b.lines[i + run] == at)
            ++run;
        const std::int32_t delta = std::int32_t(positionLine(at)) - std::int32_t(line);
        w.var((((std::uint32_t(delta) << 1) ^ std::uint32_t(delta >> 31)) << 1) | (run > 1 ? 1u : 0u));
        const std::int32_t across = std::int32_t(positionColumn(at)) - std::int32_t(column);
        w.var(delta ? positionColumn(at) : (std::uint32_t(across) << 1) ^ std::uint32_t(across >> 31));
        if (run > 1)
            w.var(std::uint32_t(run - 2));
        line = positionLine(at);
        column = positionColumn(at);
        i += run;
    }
    return true;
}

bool writeBody(Writer& w, const CodeBlock& b)
{
    // The name first: a stub reads it with its body, or alone when it is asked for before (`readImageName`).
    w.u8(b.name ? 1 : 0);
    if (b.name)
        w.string(asStringCell(b.name));
    w.var(std::uint32_t(b.code.size()));
    w.raw(b.code.data(), b.code.size() * sizeof(Ins));  // (a copy of them reads in a tenth of the time of smaller numbers)
    w.var(std::uint32_t(b.consts.size()));
    for (const JSValue v : b.consts) {
        if (!v.isCell()) {
            w.u8(kConstBits);
            w.u64(v.bits);
        } else if (isString(v)) {
            w.u8(kConstString);
            w.string(asString(v));
        } else if (isBigInt(v)) {
            // As its decimal digits: a literal has no sign.
            VM& vm = internal::ContextImpl::ofCell(v.asCell())->vm();
            const JSValue digits = bigintToString(vm, v, 10);
            if (digits.isException() || !isString(digits))
                return false;
            w.u8(kConstBigInt);
            w.text(asString(digits)->text());
            release(digits);
        } else if (isArray(v)) {
            // The frozen array of a tagged template (`NK::TemplateObject`): each piece as written and cooked.
            VM& vm = w.vm;
            const auto* cooked = static_cast<const JSArray*>(static_cast<const void*>(v.asCell()));
            Key rawKey = vm.internKey(std::string_view("raw"));
            const JSValue* rawSlot = const_cast<JSArray*>(cooked)->findOwn(vm, rawKey);
            detail::decRef(rawKey);
            if (!rawSlot) {
                // Or the numbers of a literal (`NK::NumberRun`).
                w.u8(kConstNumbers);
                w.var(cooked->length);
                for (std::uint32_t k = 0; k < cooked->length; ++k) {
                    const JSValue number = cooked->get(k);
                    if (!number.isNumber())
                        return false;
                    w.u64(number.bits);
                }
                continue;
            }
            if (!isArray(*rawSlot))
                return false;
            const auto* raw = static_cast<const JSArray*>(static_cast<const void*>(rawSlot->asCell()));
            if (raw->length != cooked->length)
                return false;
            w.u8(kConstTemplate);
            w.var(cooked->length);
            for (std::uint32_t k = 0; k < cooked->length; ++k) {
                const JSValue c = cooked->get(k), r = raw->get(k);
                if (!isString(r) || !(isString(c) || c.isUndefined()))
                    return false;
                w.u8(isString(c) ? 1 : 0);
                if (isString(c))
                    w.text(asString(c)->text());
                w.text(asString(r)->text());
            }
        } else {
            return false;
        }
    }
    w.var(std::uint32_t(b.atoms.size()));
    for (const Key k : b.atoms)
        if (!writeAtom(w, k))
            return false;
    w.var(std::uint32_t(b.handlers.size()));
    for (const Handler& h : b.handlers) {
        w.var(h.start);
        w.var(h.end);
        w.var(h.target);
        w.var((std::uint32_t(h.reg) << 1) | (h.isCatch ? 1u : 0u));
    }
    std::vector<std::uint8_t> positions;
    Writer pw{positions, w.vm, w.strings};
    if (!writePositions(pw, b))
        return false;
    w.var(std::uint32_t(b.lines.size()));
    w.var(std::uint32_t(positions.size()));
    w.raw(positions.data(), positions.size());
    w.var(std::uint32_t(b.caches.size()));
    // The heads of the functions inside, each with the size of its body, then the bodies: a reader that leaves the
    // bodies where they are reads the heads from pages next to each other.
    w.var(std::uint32_t(b.children.size()));
    std::vector<std::vector<std::uint8_t>> bodies(b.children.size());
    for (std::size_t i = 0; i < b.children.size(); ++i) {
        Writer bw{bodies[i], w.vm, w.strings};
        w.vm.fullCode(b.children[i]);  // a stub's body is read to be written: the whole block, in its place here
        if (!writeHead(w, *b.children[i]) || !writeBody(bw, *b.children[i]))
            return false;
        w.var(std::uint32_t(bodies[i].size()));
    }
    for (const std::vector<std::uint8_t>& body : bodies)
        w.raw(body.data(), body.size());
    return true;
}

struct Reader
{
    const std::uint8_t* p;
    const std::uint8_t* end;
    ImageStrings* strings = nullptr;
    bool ok = true;

    bool raw(void* to, std::size_t n)
    {
        if (!ok || std::size_t(end - p) < n) {
            ok = false;
            return false;
        }
        if (n)
            std::memcpy(to, p, n);
        p += n;
        return true;
    }
    std::uint8_t u8()
    {
        std::uint8_t v = 0;
        raw(&v, sizeof v);
        return v;
    }
    std::uint32_t u32()
    {
        std::uint32_t v = 0;
        raw(&v, sizeof v);
        return v;
    }
    std::uint64_t u64()
    {
        std::uint64_t v = 0;
        raw(&v, sizeof v);
        return v;
    }
    std::uint32_t var()
    {
        std::uint32_t v = 0;
        for (unsigned shift = 0; shift < 35; shift += 7) {
            if (!ok || p == end) {
                ok = false;
                return 0;
            }
            const std::uint8_t byte = *p++;
            v |= std::uint32_t(byte & 0x7F) << shift;
            if (!(byte & 0x80))
                return v;
        }
        ok = false;
        return 0;
    }
    /// A count of things that each take at least `each` bytes of what is left: a damaged count cannot ask for the world.
    std::uint32_t count(std::size_t each)
    {
        const std::uint32_t n = var();
        if (ok && std::size_t(end - p) / each < n)
            ok = false;
        return ok ? n : 0;
    }
    bool text(String& s)
    {
        const std::uint32_t head = var();
        const std::uint32_t n = head >> 1;
        const std::size_t width = (head & 1) ? sizeof(Char) : 1;
        if (!ok || std::size_t(end - p) / width < n) {
            ok = false;
            return false;
        }
        s.resize(n);
        if (head & 1)
            return raw(s.data(), std::size_t(n) * sizeof(Char));  // copied: the image need not be aligned for them
        for (std::uint32_t i = 0; i < n; ++i)
            s[i] = Char(p[i]);
        p += n;
        return true;
    }
};

/// Where string `index` of the image is.
Reader textAt(const ImageStrings& s, std::uint32_t index)
{
    std::uint32_t at = 0;
    std::memcpy(&at, s.table + std::size_t(index) * sizeof at, sizeof at);
    const std::uint8_t* const texts = s.table + s.keys.size() * sizeof at;
    return Reader{at <= std::size_t(s.end - texts) ? texts + at : s.end, s.end};
}

/// String `index` of the image as a key, made at its first use; no count for the caller. Null for a number the table
/// does not have.
Key keyAt(VM& vm, Reader& r, std::uint32_t index)
{
    ImageStrings& s = *r.strings;
    if (!r.ok || index >= s.keys.size()) {
        r.ok = false;
        return nullptr;
    }
    if (!s.keys[index]) {
        Reader at = textAt(s, index);
        String text;
        if (!at.text(text)) {
            r.ok = false;
            return nullptr;
        }
        s.keys[index] = vm.internKey(StringView(text));
    }
    return s.keys[index];
}

/// The table at `r`: how many strings there are, their size, where each starts, and the strings. False when the bytes do not make sense.
bool readStrings(Reader& r, ImageStrings& s)
{
    const std::uint32_t count = r.count(sizeof(std::uint32_t) + 1), bytes = r.u32();
    if (!r.ok || std::size_t(r.end - r.p) != count * sizeof(std::uint32_t) + bytes)
        return false;
    s.table = r.p;
    s.end = r.end;
    s.keys.resize(count);
    return true;
}

void releaseStrings(ImageStrings& s) noexcept
{
    for (Key k : s.keys)
        if (k)
            detail::decRef(k);
    s.keys.clear();
}

CodeBlock* readHead(VM& vm, Reader& r, const std::shared_ptr<const String>& file, const std::shared_ptr<const std::string_view>& source, unsigned depth,
                    bool lazy);
bool placeBody(VM& vm, Reader& r, CodeBlock* b, const std::shared_ptr<const String>& file, const std::shared_ptr<const std::string_view>& source,
               unsigned depth, bool lazy);

/// What `readBlock` leaves for the function's first call (`readImageBody`), on success; false when the bytes do not make
/// sense.
bool readBody(VM& vm, Reader& r, CodeBlock* b, const std::shared_ptr<const String>& file, const std::shared_ptr<const std::string_view>& source,
              unsigned depth, bool lazy)
{
    String scratch;
    const auto fail = [&]() {
        r.ok = false;
        return false;
    };
    if (r.u8()) {
        Key name = keyAt(vm, r, r.var());
        if (!name)
            return fail();
        if (!b->name) {  // (`readImageName` may have read it)
            detail::incRef(name);
            b->name = name;
        }
    }
    b->code.resize(r.count(sizeof(Ins)));
    if (!r.raw(b->code.data(), b->code.size() * sizeof(Ins)))
        return fail();
    bool known = true;
    for (const Ins& i : b->code)
        known &= i.op < std::uint16_t(Op::Count);
    if (!known)
        return fail();
    const std::uint32_t consts = r.count(2);
    b->consts.reserve(consts);
    for (std::uint32_t i = 0; i < consts; ++i) {
        const std::uint8_t tag = r.u8();
        if (tag == kConstBits) {
            JSValue v;
            v.bits = r.u64();
            if (!r.ok || v.isCell())
                return fail();
            b->consts.push_back(v);
        } else if (tag == kConstString) {
            const std::uint32_t index = r.var();
            if (!r.ok || index >= r.strings->keys.size())
                return fail();
            if (Key key = r.strings->keys[index]) {
                // A name of the same text: the string `str` gives for a short text, and as good for a long one.
                detail::incRef(key);
                b->consts.push_back(JSValue::cell(key));
            } else {
                Reader at = textAt(*r.strings, index);
                if (!at.text(scratch))
                    return fail();
                b->consts.push_back(fromValue(vm, vm.ctx.str(StringView(scratch))));
            }
        } else if (tag == kConstTemplate) {
            // As the compiler makes it: two frozen arrays, the second the first's `raw`.
            const std::uint32_t n = r.count(2);
            JSArray* cooked = vm.newArray(vm.protos.array, 0, n);
            const JSValue handle = toJSValue(cooked);
            JSArray* raw = vm.newArray(vm.protos.array, 0, n);
            const JSValue rawHandle = toJSValue(raw);
            bool good = r.ok;
            for (std::uint32_t k = 0; good && k < n; ++k) {
                const bool hasCooked = r.u8() != 0;
                if (hasCooked) {
                    good = r.text(scratch);
                    cooked->append(vm, good ? fromValue(vm, vm.ctx.str(StringView(scratch))) : JSValue::undefined());
                } else {
                    cooked->append(vm, JSValue::undefined());
                }
                good = good && r.text(scratch);
                if (good)
                    raw->append(vm, fromValue(vm, vm.ctx.str(StringView(scratch))));
            }
            for (JSArray* a : {cooked, raw}) {
                a->h.flags |= cellflags::kFrozen | cellflags::kNotExtensible;
                a->packed = 0;
            }
            Key rawKey = vm.internKey(std::string_view("raw"));
            cooked->putOwn(vm, rawKey, rawHandle, 0);
            detail::decRef(rawKey);
            b->consts.push_back(handle);
            if (!good || !r.ok)
                return fail();
        } else if (tag == kConstNumbers) {
            const std::uint32_t n = r.count(8);
            JSArray* const all = vm.newArray(vm.protos.array, 0, n);
            b->consts.push_back(toJSValue(all));
            for (std::uint32_t k = 0; r.ok && k < n; ++k) {
                JSValue number;
                number.bits = r.u64();
                if (!number.isNumber())
                    return fail();
                all->append(vm, number);
            }
        } else if (tag == kConstBigInt) {
            bool ok = false;
            if (!r.text(scratch))
                return fail();
            const JSValue v = bigintFromText(vm, StringView(scratch), &ok);
            if (!ok)
                return fail();
            b->consts.push_back(v);
        } else {
            return fail();
        }
    }
    const std::uint32_t atoms = r.count(1);
    b->atoms.reserve(atoms);
    for (std::uint32_t i = 0; i < atoms; ++i) {
        const std::uint32_t n = r.var();
        const Key key = n >= 2 ? keyAt(vm, r, n - 2) : n ? vm.atoms.symAsyncIterator : vm.atoms.symIterator;
        if (!key)
            return fail();
        detail::incRef(key);  // a count the block keeps
        if (n >= 2)
            asStringCell(key)->markInSource();
        b->atoms.push_back(key);
    }
    const std::uint32_t handlers = r.count(4);
    b->handlers.reserve(handlers);
    for (std::uint32_t i = 0; i < handlers; ++i) {
        Handler h;
        h.start = r.var();
        h.end = r.var();
        h.target = r.var();
        const std::uint32_t v = r.var();
        if (!r.ok || (v >> 1) > 0xFFFF)
            return fail();
        h.reg = std::uint16_t(v >> 1);
        h.isCatch = (v & 1) != 0;
        b->handlers.push_back(h);
    }
    const std::uint8_t* const sizes = r.p;
    const bool whole = r.var() == b->code.size();
    const std::uint32_t positions = r.count(1);
    if (!r.ok || !whole)
        return fail();
    b->lines.leave(sizes);
    r.p += positions;
    if (!lazy)
        b->lines.size();  // (the bytes go)
    const std::uint32_t caches = r.var();
    if (!r.ok || caches > kNoCache)
        return fail();
    b->caches.resize(caches);
    const std::uint32_t children = r.count(2);
    b->children.reserve(children);
    for (std::uint32_t i = 0; i < children; ++i) {
        CodeBlock* child = readHead(vm, r, file, source, depth + 1, lazy);
        if (!child)
            return fail();
        child->parent = b;
        child->stubIndex = i;
        b->children.push_back(child);
    }
    for (CodeBlock* child : b->children)
        if (!placeBody(vm, r, child, file, source, depth + 1, lazy))
            return fail();
    return r.ok;
}

/// A block marked lazy that has no `lazy` and no `imageBody` yet (its bytes did not make sense) must not be read as a stub.
void notAStub(CodeBlock* b) noexcept
{
    if (!b->lazy && !b->imageBody)
        b->flags &= ~std::uint32_t(CodeBlock::kLazy);
}

/// The head of one block, with the size of its body in `imageBodyBytes` for `placeBody`. Null (with nothing kept) when
/// the bytes end early or do not make sense.
CodeBlock* readHead(VM& vm, Reader& r, const std::shared_ptr<const String>& file, const std::shared_ptr<const std::string_view>& source, unsigned depth,
                    bool lazy)
{
    if (depth > 512) {
        r.ok = false;
        return nullptr;
    }
    const std::uint32_t length = r.var();
    const bool constructor = r.u8() != 0;
    const std::uint32_t flags = r.var();
    // A block whose body stays in the image is a stub: a head and no more, and not in the VM's list of blocks by number
    // until its body is read (nothing looks for it before it runs). One left to compile from the source is a whole block.
    const bool stub = lazy && depth > 0 && !(flags & CodeBlock::kLazy);
    CodeBlock* b = stub ? vm.newCodeStub() : vm.newCodeBlock(nullptr, 0, false, /*listed=*/!(lazy && depth > 0));
    b->length = length;
    b->constructor = constructor;
    b->flags |= flags & ~std::uint32_t(CodeBlock::kSmall);
    b->nparams = std::uint16_t(r.var());
    b->nregs = r.var();
    b->srcStart = r.var();
    b->srcEnd = b->srcStart + r.var();
    b->file = file;
    b->source = source;
    const auto fail = [&]() -> CodeBlock* {
        r.ok = false;
        notAStub(b);
        vm.releaseCode(b);
        return nullptr;
    };
    if (!r.ok || (source && (b->srcEnd > source->size() || b->srcStart > b->srcEnd)))
        return fail();
    const std::uint32_t upvals = r.count(1);
    if (upvals > 0xFFFF)
        return fail();
    b->upvals.reserve(upvals);
    for (std::uint32_t i = 0; i < upvals; ++i) {
        const std::uint32_t v = r.var();
        if (!r.ok || (v >> 1) > 0xFFFF)
            return fail();
        UpvalDesc d;
        d.index = std::uint16_t(v >> 1);
        d.fromParentLocal = (v & 1) != 0;
        b->upvals.push_back(d);
    }
    if (b->flags & CodeBlock::kLazy) {
        auto info = std::make_unique<LazyInfo>();
        String scratch;
        const std::uint32_t names = r.count(2);
        if (names != b->upvals.size())
            return fail();
        info->upvalNames.resize(names);
        for (String& n : info->upvalNames) {
            if (!r.text(scratch))
                return fail();
            n.assign(scratch.data(), scratch.size());
        }
        info->upvalBits.resize(names);
        if (!r.raw(info->upvalBits.data(), names))
            return fail();
        const std::uint32_t imports = r.count(1);
        if (imports != 0 && imports != names)
            return fail();
        info->upvalImports.resize(imports);
        for (String& n : info->upvalImports) {
            if (!r.text(scratch))
                return fail();
            n.assign(scratch.data(), scratch.size());
        }
        const std::uint32_t mapped = r.count(1);
        if (mapped != 0 && mapped != names)
            return fail();
        info->upvalMapIndex.resize(mapped);
        for (std::int16_t& index : info->upvalMapIndex) {
            const std::uint32_t v = r.var();
            if (v > 32)
                return fail();
            index = std::int16_t(int(v) - 1);
        }
        if (!r.text(scratch))
            return fail();
        info->margsName.assign(scratch.data(), scratch.size());
        info->line = r.var();
        const std::uint8_t bits = r.u8();
        info->isDeclaration = (bits & 1) != 0;
        info->isArrow = (bits & 2) != 0;
        info->strictOuter = (bits & 4) != 0;
        info->typescript = (bits & 8) != 0;
        info->isMethod = (bits & 16) != 0;
        if (!r.ok || !source)
            return fail();
        b->lazy = info.release();
    }
    b->imageBodyBytes = r.var();
    if (!r.ok)
        return fail();
    return b;
}

/// The body of `b`, which is at `r`. With `lazy` the body of a block inside the top one is left where it is, for its
/// first call: the block is a stub (`kLazy`) that names its body (`imageBody`), and the bytes must outlive it. False when
/// the bytes end early or do not make sense; the block stays its owner's.
bool placeBody(VM& vm, Reader& r, CodeBlock* b, const std::shared_ptr<const String>& file, const std::shared_ptr<const std::string_view>& source,
               unsigned depth, bool lazy)
{
    const std::uint32_t bodyBytes = b->imageBodyBytes;
    b->imageBodyBytes = 0;
    if (!r.ok || std::size_t(r.end - r.p) < bodyBytes) {
        notAStub(b);
        return r.ok = false;
    }
    if (lazy && depth > 0 && !(b->flags & CodeBlock::kLazy)) {
        b->imageBody = r.p;
        b->imageBodyBytes = bodyBytes;
        b->flags |= CodeBlock::kLazy;
        r.p += bodyBytes;
        if (b->flags & CodeBlock::kClassConstructor)
            readImageName(vm, b);  // the error of a call without `new` says it
        return true;
    }
    if (lazy && depth > 0)
        vm.listCode(b);
    Reader body{r.p, r.p + bodyBytes, r.strings};
    r.p += bodyBytes;
    if (!readBody(vm, body, b, file, source, depth, lazy) || body.p != body.end) {
        notAStub(b);
        return r.ok = false;
    }
    vm.dirtyCode(b);
    return true;
}

}  // namespace

void LineTable::readNow() const
{
    // (A thread that compiles may ask at the same time.)
    static std::mutex reading;
    std::lock_guard<std::mutex> lock(reading);
    const std::uintptr_t word = word_.load(std::memory_order_relaxed);
    if (!(word & 1))
        return;
    const auto* const image = reinterpret_cast<const std::uint8_t*>(word >> 1);
    Reader sizes{image, image + 10};  // (`readBody` has read both)
    const std::uint32_t count = sizes.var(), bytes = sizes.var();
    LineTable made;
    made.lines_.resize(count);
    Reader r{sizes.p, sizes.p + bytes};
    std::uint32_t line = 0, column = 0;
    for (std::uint32_t i = 0; i < count;) {
        const std::uint32_t head = r.var(), delta = head >> 1, across = r.var();
        line += (delta >> 1) ^ (0u - (delta & 1));
        column = delta ? across : column + ((across >> 1) ^ (0u - (across & 1)));
        const std::uint32_t run = std::min((head & 1) ? r.var() + 2 : 1, count - i);
        if (!r.ok)
            break;  // (a damaged image: the rest has no position)
        std::fill_n(made.lines_.begin() + i, run, packPosition(line, column));
        i += run;
    }
    word_.store(made.word_.exchange(0, std::memory_order_relaxed), std::memory_order_release);
}

bool writeImage(VM& vm, const CodeBlock& code, std::vector<std::uint8_t>& out)
{
    const std::size_t before = out.size();
    WriterStrings strings;
    Writer w{out, vm, strings};
    w.u32(kMagic);
    w.u32(kFormat);
    w.u64(opsHash());
    w.u32(std::uint32_t(sizeof(Ins)));
    w.u64(code.source ? base::hashBytes64(code.source->data(), code.source->size()) : 0);
    w.u64(code.source ? code.source->size() : 0);
    const std::size_t tableAt = out.size();
    w.u32(0);  // where the table of strings starts, written below
    std::vector<std::uint8_t> body;
    Writer bw{body, vm, strings};
    if (!code.source || !writeHead(w, code) || !writeBody(bw, code) || out.size() - before + body.size() > 0xFFFFFFFFu) {
        out.resize(before);
        return false;
    }
    w.var(std::uint32_t(body.size()));
    w.raw(body.data(), body.size());
    const std::uint32_t table = std::uint32_t(out.size() - before);
    std::memcpy(out.data() + tableAt, &table, sizeof table);
    w.var(std::uint32_t(strings.list.size()));
    std::vector<std::uint8_t> texts;
    Writer tw{texts, vm, strings};
    std::vector<std::uint32_t> at;
    for (const StringView s : strings.list) {
        at.push_back(std::uint32_t(texts.size()));
        tw.text(s);
    }
    w.u32(std::uint32_t(texts.size()));
    w.raw(at.data(), at.size() * sizeof(std::uint32_t));
    w.raw(texts.data(), texts.size());
    return true;
}

CodeBlock* readImage(VM& vm, const std::uint8_t* data, std::size_t size, std::string_view file,
                     std::shared_ptr<const std::string_view> source, bool lazy)
{
    const VM::NoCollect noCollect(vm.ctx);
    Reader r{data, data + size};
    if (r.u32() != kMagic || r.u32() != kFormat || r.u64() != opsHash() || r.u32() != sizeof(Ins) || !source)
        return nullptr;
    const std::uint64_t hash = r.u64();
    const std::uint64_t length = r.u64();
    // A host that keeps the bytes made the image from this source: its text is not read here.
    if (!r.ok || length != source->size() || (!lazy && hash != base::hashBytes64(source->data(), source->size())))
        return nullptr;
    const std::uint32_t table = r.u32();
    if (!r.ok || table < std::size_t(r.p - data) || table > size)
        return nullptr;
    // The strings live as long as the stubs that name them: with `lazy`, as long as `vm`.
    auto strings = std::make_unique<ImageStrings>();
    strings->image = data;
    Reader tableReader{data + table, data + size};
    if (!readStrings(tableReader, *strings))
        return nullptr;
    r.end = data + table;
    r.strings = strings.get();
    if (lazy)
        vm.imageStrings.push_back(strings.get());
    const auto name = std::make_shared<const String>(fromUtf8(file));
    CodeBlock* code = readHead(vm, r, name, source, 0, lazy);
    const bool whole = code && placeBody(vm, r, code, name, source, 0, lazy);
    if (lazy)
        strings.release();
    else
        releaseStrings(*strings);
    if (code && (!whole || r.p != r.end)) {
        vm.releaseCode(code);
        return nullptr;
    }
    return code;
}

namespace {

struct HostImage
{
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
    const HostImage* older = nullptr;
};
/// The records of `setBuiltinImage` are kept for good (a VM on another thread may read the one before), in one list,
/// newest first, so that none is lost to a leak check; an image given again is the record it already has.
HostImage* g_imageRecords = nullptr;  // (only under `g_imageWriters`)
std::mutex g_imageWriters;
std::atomic<const HostImage*> g_builtinImages[std::size_t(BuiltinText::Count)];

/// The stub of a text that is one function `function (N, module) { ... }`, as `lazyBuiltin` makes it. It runs once:
/// no machine code is made for it.
CodeBlock* moduleStub(VM& vm, std::string_view text, std::string_view file, std::string_view name)
{
    CodeBlock* code = lazyBuiltin(vm, text, std::make_shared<const String>(fromUtf8(file)), name, 2, 2, {});
    code->hotness = 0;
    return code;
}

}  // namespace

void setBuiltinImage(BuiltinText which, const std::uint8_t* data, std::size_t size)
{
    std::lock_guard<std::mutex> lock(g_imageWriters);
    if (!data || !size) {
        g_builtinImages[std::size_t(which)].store(nullptr, std::memory_order_release);
        return;
    }
    const HostImage* record = g_imageRecords;
    while (record && !(record->data == data && record->size == size))
        record = record->older;
    if (!record)
        record = g_imageRecords = new HostImage{data, size, g_imageRecords};
    g_builtinImages[std::size_t(which)].store(record, std::memory_order_release);
}

namespace {

/// The image of `which` the process has: the host's, or one `make` wrote at the first use. Null when none can be made
/// (`make` says no, or there is no memory for it under the limits of this context).
template <class Make>
const HostImage* imageOf(BuiltinText which, Make&& make)
{
    const std::size_t at = std::size_t(which);
    if (const HostImage* image = g_builtinImages[at].load(std::memory_order_acquire))
        return image;
    // Each is written once and kept for good, as the host's: a VM may read one while the process ends.
    static std::vector<std::uint8_t>* const own = new std::vector<std::uint8_t>[std::size_t(BuiltinText::Count)];
    std::vector<std::uint8_t> made;
    bool had;
    {
        std::lock_guard<std::mutex> lock(g_imageWriters);
        had = !own[at].empty();
    }
    if (!had) {
        // Not under the lock: compiling collects, and a collection runs the host's code.
        try {
            if (!make(made))
                return nullptr;
        } catch (const Error&) {
            return nullptr;
        } catch (const std::bad_alloc&) {
            return nullptr;
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_imageWriters);
        if (own[at].empty())
            own[at] = std::move(made);
    }
    setBuiltinImage(which, own[at].data(), own[at].size());
    return g_builtinImages[at].load(std::memory_order_acquire);
}

CodeBlock* readBuiltin(VM& vm, const HostImage* image, std::string_view text, std::string_view file)
{
    return image ? readImage(vm, image->data, image->size, file, std::make_shared<const std::string_view>(text), /*lazy=*/true)
                 : nullptr;
}

/// A program's text compiled, its functions left for their first calls when `lazy`.
CodeBlock* compileText(VM& vm, std::string_view text, std::string_view file, bool lazy)
{
    FunctionNotes notes(text, ecmascript::FunctionTexts::kProgramBytes);
    ecmascript::TreeMemory memory(notes.names());
    ecmascript::Parser parser(text, std::string(file), /*typescript=*/false);
    parser.useNumberRuns();
    notes.watch(parser);
    const ecmascript::NodePtr tree = parser.parseProgram();
    return compileProgram(vm, *tree, file, std::make_shared<const std::string_view>(text), lazy, false, false, notes.functions());
}

}  // namespace

CodeBlock* builtinModule(VM& vm, BuiltinText which, std::string_view text, std::string_view file, std::string_view name)
{
    const HostImage* const image = imageOf(which, [&](std::vector<std::uint8_t>& out) { return builtinModuleImage(vm, text, file, name, out); });
    if (CodeBlock* code = readBuiltin(vm, image, text, file))
        return code;
    return moduleStub(vm, text, file, name);
}

bool builtinModuleImage(VM& vm, std::string_view text, std::string_view file, std::string_view name,
                        std::vector<std::uint8_t>& out)
{
    CodeBlock* code = moduleStub(vm, text, file, name);
    compileLazy(vm, code, /*lazy=*/false);
    const bool written = writeImage(vm, *code, out);
    vm.releaseCode(code);
    return written;
}

CodeBlock* builtinProgram(VM& vm, BuiltinText which, std::string_view text, std::string_view file)
{
    const HostImage* const image = imageOf(which, [&](std::vector<std::uint8_t>& out) { return builtinProgramImage(vm, text, file, out); });
    if (CodeBlock* code = readBuiltin(vm, image, text, file))
        return code;
    return compileText(vm, text, file, /*lazy=*/true);
}

bool builtinProgramImage(VM& vm, std::string_view text, std::string_view file, std::vector<std::uint8_t>& out)
{
    CodeBlock* code = compileText(vm, text, file, /*lazy=*/false);
    const bool written = writeImage(vm, *code, out);
    vm.releaseCode(code);
    return written;
}

void releaseImageStrings(VM& vm) noexcept
{
    for (ImageStrings* s : vm.imageStrings) {
        releaseStrings(*s);
        delete s;
    }
    vm.imageStrings.clear();
}

/// The body of a stub, in the image that has it.
static Reader bodyOf(const VM& vm, const CodeBlock* stub)
{
    const auto in = std::find_if(vm.imageStrings.begin(), vm.imageStrings.end(),
                                 [&](const ImageStrings* s) { return s->image <= stub->imageBody && stub->imageBody < s->table; });
    return Reader{stub->imageBody, stub->imageBody + stub->imageBodyBytes, in == vm.imageStrings.end() ? nullptr : *in, in != vm.imageStrings.end()};
}

void readImageName(VM& vm, CodeBlock* stub)
{
    if (!stub->imageBody || stub->name)
        return;
    Reader r = bodyOf(vm, stub);
    if (!r.u8())
        return;
    if (Key name = keyAt(vm, r, r.var())) {
        detail::incRef(name);
        stub->name = name;
        if (!(stub->flags & CodeBlock::kSmall))
            vm.dirtyCode(stub);
        else if (stub->parent)
            vm.dirtyCode(stub->parent);
    }
}

bool readImageBody(VM& vm, CodeBlock* stub)
{
    const VM::NoCollect noCollect(vm.ctx);
    vm.listCode(stub);
    Reader r = bodyOf(vm, stub);
    stub->imageBody = nullptr;
    stub->imageBodyBytes = 0;
    stub->flags &= ~std::uint32_t(CodeBlock::kLazy);
    // Its children's bodies stay where they are in turn: the bytes outlive the stub.
    if (readBody(vm, r, stub, stub->file, stub->source, 1, true) && r.p == r.end)
        return true;
    // Bytes that do not make sense: no code to run. What was read is kept, and freed with the block.
    stub->code.clear();
    return false;
}

}  // namespace vm
}  // namespace internal
}  // namespace script

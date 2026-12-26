// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// JSON the short way (part of builtins.cpp). `JsonFastReader` reads valid text and `JsonFastWriter` writes plain data.
// Both run no script. What they do not take they give up as a whole, with nothing done, and the caller goes the long way
// (`JsonReaderOf`, `JsonWriter`), which also throws the errors.

// ----------------------------------------------------------------------- reader ---

/// Whether the `n` units at `at` are those at `have`.
template <class Ch>
[[gnu::always_inline]] inline bool jsonSame(const Ch* at, const char16_t* have, std::size_t n) noexcept
{
    std::size_t k = 0;
#if defined(__aarch64__)
    const auto eight = [&](std::size_t i) {
        uint16x8_t c;
        if constexpr (sizeof(Ch) == 1)
            c = vmovl_u8(vld1_u8(at + i));
        else
            c = vld1q_u16(reinterpret_cast<const std::uint16_t*>(at + i));
        const uint16x8_t d = veorq_u16(c, vld1q_u16(reinterpret_cast<const std::uint16_t*>(have + i)));
        return (vgetq_lane_u64(vreinterpretq_u64_u16(d), 0) | vgetq_lane_u64(vreinterpretq_u64_u16(d), 1)) == 0;
    };
    if (n >= 8) {
        for (; k + 8 <= n; k += 8)
            if (!eight(k))
                return false;
        return k == n || eight(n - 8);
    }
#endif
    for (; k < n; ++k)
        if (at[k] != have[k])
            return false;
    return true;
}

/// Whether the `n` units at `a` are those at `b`.
template <class Ch>
[[gnu::always_inline]] inline bool jsonSameSource(const Ch* a, const Ch* b, std::size_t n) noexcept
{
    const char* p = reinterpret_cast<const char*>(a);
    const char* q = reinterpret_cast<const char*>(b);
    n *= sizeof(Ch);
    const auto word = [&](std::size_t i) {
        std::uint64_t x, y;
        std::memcpy(&x, p + i, 8);
        std::memcpy(&y, q + i, 8);
        return x ^ y;
    };
    if (n >= 8) {
        std::size_t k = 0;
        for (; k + 16 <= n; k += 16)
            if (word(k) | word(k + 8))
                return false;
        return !((k + 8 <= n ? word(k) : 0) | word(n - 8));
    }
    for (std::size_t k = 0; k < n; ++k)
        if (p[k] != q[k])
            return false;
    return true;
}

/// The shape of the objects of exactly the properties of `from`, a shape of plain objects with `kJsonAux` slots in place,
/// that have room in place for all of them (up to 31). It is `from` when there is no such shape.
constexpr std::uint8_t kJsonAux = 3;
[[gnu::noinline]] std::uint32_t jsonFinalShapeSlow(VM& vm, std::uint32_t from)
{
    Shape* s = vm.shapeById(from);
    Shape* to = vm.rootShapeFor(s->proto, std::uint8_t(std::min(s->count | 1, 31u)));
    for (std::uint32_t i = 0; i < s->count && to; ++i) {
        const Entry e = s->entryAt(i);
        to = to->after(vm, e.key, e.attrs);
    }
    const std::uint32_t id = to ? to->id : from;
    vm.jsonFinals[from % VM::kJsonFinals] = {from, id};
    return id;
}

template <class Ch>
struct JsonFastReader
{
    static constexpr std::uint32_t kMaxDepth = 2000;  ///< as `JsonReaderOf`
    static constexpr std::size_t kTexts = 256;
    static constexpr std::size_t kSmallValues = 128, kSmallLevels = 32;

    /// An array or an object that is being read. Its values wait in `values` from `base` on.
    struct Level
    {
        std::uint32_t base;
        std::uint32_t shape;  ///< of an object: with the names read so far; an array has 0
        VM::JsonStep* step;  ///< of an object: its last one, of the name whose value is read; of an array: that of the array
        JSObject* slow;       ///< an object whose names no shape takes: it is made already, and owned
        Key key;              ///< of `slow`: the name of the value that is read (counted), or null
    };

    JsonFastReader(VM& vm, const Ch* begin, std::size_t size, bool utf8, bool literal)
        : vm(vm), begin(begin), end(begin + size), utf8(utf8), literal(literal)
    {}
    ~JsonFastReader()
    {
        while (top > values)
            release(*--top);
        for (std::uint32_t i = 0; i < depth; ++i) {
            if (levels[i].key)
                detail::decRef(levels[i].key);
            if (levels[i].slow)
                release(toJSValue(levels[i].slow));
        }
        if (values != smallValues)
            LocalAlloc<JSValue>().deallocate(values, std::size_t(limit - values));
        if (levels != smallLevels)
            LocalAlloc<Level>().deallocate(levels, levelRoom);
    }

    VM& vm;
    const Ch* const begin;
    const Ch* end;
    const bool utf8;     ///< bytes of 0x80 and up are parts of characters
    const bool literal;  ///< source text of an `eval`: `__proto__` has a meaning there
    std::uint32_t depth = 0, levelRoom = kSmallLevels;
    Level* levels = smallLevels;
    /// Values with no place yet. (The collector sees them: this reader is on the machine stack, and the larger buffers are
    /// `LocalAlloc`'s.)
    JSValue* values = smallValues;
    JSValue* top = smallValues;
    JSValue* limit = smallValues + kSmallValues;
    /// Texts made in this parse, by what the source has at their place: one met again is the same string. Not counted:
    /// what is being read holds each of them, until a property is given a value a second time (then all are forgotten).
    struct Text
    {
        std::uint64_t first, last;  ///< its first and its last eight bytes in the source (both the whole of a shorter one)
        const Ch* at;
        std::uint32_t length;
        JSValue value;
    };
    std::uint64_t textsUsed[kTexts / 64] = {};
    Text texts[kTexts];  // (where `textsUsed` has the bit)
    JSValue smallValues[kSmallValues];
    Level smallLevels[kSmallLevels];

    /// Room for one more: `v`, owned, waits outside.
    [[gnu::noinline]] void growValues(JSValue v)
    {
        Handle keep = Handle::adopt(v);
        const std::size_t used = std::size_t(top - values), room = std::size_t(limit - values);
        JSValue* to = LocalAlloc<JSValue>().allocate(room * 2);
        std::memcpy(static_cast<void*>(to), values, used * sizeof(JSValue));
        if (values != smallValues)
            LocalAlloc<JSValue>().deallocate(values, room);
        values = to;
        top = to + used;
        limit = to + room * 2;
        keep.take();
    }
    [[gnu::noinline]] void growLevels()
    {
        Level* to = LocalAlloc<Level>().allocate(std::size_t(levelRoom) * 2);
        std::memcpy(static_cast<void*>(to), levels, depth * sizeof(Level));
        if (levels != smallLevels)
            LocalAlloc<Level>().deallocate(levels, levelRoom);
        levels = to;
        levelRoom *= 2;
    }

    /// Where the characters of a string that stand for themselves end, from `p` on: at a quote, a backslash, a control
    /// character, a byte of 0x80 and up of UTF-8, or the end of the text.
    [[gnu::always_inline]] const Ch* plainEnd(const Ch* p) const noexcept
    {
#if defined(__aarch64__)
        if constexpr (sizeof(Ch) == 1) {
            const uint8x16_t space = vdupq_n_u8(0x20), quote = vdupq_n_u8('"'), slash = vdupq_n_u8('\\'), last = vdupq_n_u8(utf8 ? 0x7F : 0xFF);
            for (; end - p >= 16; p += 16) {
                const uint8x16_t c = vld1q_u8(p);
                const uint8x16_t odd = vorrq_u8(vorrq_u8(vcltq_u8(c, space), vcgtq_u8(c, last)), vorrq_u8(vceqq_u8(c, quote), vceqq_u8(c, slash)));
                if (const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(odd), 4)), 0))
                    return p + (__builtin_ctzll(mask) >> 2);
            }
        } else {
            const uint16x8_t space = vdupq_n_u16(0x20), quote = vdupq_n_u16(u'"'), slash = vdupq_n_u16(u'\\');
            for (; end - p >= 8; p += 8) {
                const uint16x8_t c = vld1q_u16(reinterpret_cast<const std::uint16_t*>(p));
                const uint16x8_t odd = vorrq_u16(vorrq_u16(vcltq_u16(c, space), vceqq_u16(c, quote)), vceqq_u16(c, slash));
                if (const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(odd, 4)), 0))
                    return p + (__builtin_ctzll(mask) >> 3);
            }
        }
        while (p < end && *p != u'"' && *p != u'\\' && *p >= 0x20 && !(sizeof(Ch) == 1 && utf8 && *p >= 0x80))
            ++p;
        return p;
#else
        return begin + JsonReaderOf<Ch>{vm, view(begin, std::size_t(end - begin)), utf8}.plainEnd(std::size_t(p - begin));
#endif
    }
    static typename JsonReaderOf<Ch>::View view(const Ch* p, std::size_t n) noexcept
    {
        if constexpr (sizeof(Ch) == 1)
            return JsonBytes{p, n};
        else
            return StringView(p, n);
    }
    static void widen(char16_t* to, const Ch* from, std::size_t n) noexcept
    {
#if defined(__aarch64__)
        if constexpr (sizeof(Ch) == 1) {
            const auto eight = [&](std::size_t i) { vst1q_u16(reinterpret_cast<std::uint16_t*>(to + i), vmovl_u8(vld1_u8(from + i))); };
            if (n >= 8) {
                std::size_t k = 0;
                for (; k + 16 <= n; k += 16) {
                    const uint8x16_t c = vld1q_u8(from + k);
                    vst1q_u16(reinterpret_cast<std::uint16_t*>(to + k), vmovl_u8(vget_low_u8(c)));
                    vst1q_u16(reinterpret_cast<std::uint16_t*>(to + k + 8), vmovl_high_u8(c));
                }
                if (k + 8 <= n)
                    eight(k);
                eight(n - 8);
                return;
            }
        }
#endif
        for (std::size_t k = 0; k < n; ++k)
            to[k] = char16_t(from[k]);
    }
    JSValue made(StringCell* cell) { return fromValue(vm, detail::Access::adopt(Type::String, cell)); }

    /// The text of a string with an escape (or UTF-8 past ASCII) in `out`; `p` is past its first quote, and goes past
    /// the closing one. False when it is not valid.
    [[gnu::noinline]] bool decode(const Ch*& p, String& out)
    {
        JsonReaderOf<Ch> reader{vm, view(begin, std::size_t(end - begin)), utf8};
        reader.quiet = true;
        reader.i = std::size_t(p - begin) - 1;
        if (reader.string(&out).isException())
            return false;
        p = begin + reader.i;
        return true;
    }
    /// A string that is a value: `p` is past its first quote, and goes past the closing one. An exception when it is not
    /// valid.
    [[gnu::always_inline]] JSValue text(const Ch*& p)
    {
        const Ch* const from = p;
        const Ch* const to = plainEnd(from);
        if (to == end) [[unlikely]]
            return JSValue::exception();
        if (*to != u'"') [[unlikely]] {
            String out;
            const Ch* at = p;  // (so that `p` can stay in a register)
            if (!decode(at, out))
                return JSValue::exception();
            p = at;
            return out.size() <= 1 ? makeString(vm, StringView(out)) : fromValue(vm, vm.ctx.fresh(StringView(out)));
        }
        p = to + 1;
        const std::size_t n = std::size_t(to - from);
        if (n <= 1) {
            const char16_t one = n ? char16_t(*from) : 0;
            return makeString(vm, StringView(&one, n));
        }
        const std::size_t bytes = n * sizeof(Ch);
        std::uint64_t first, last;
        if (std::size_t(end - from) * sizeof(Ch) >= 8) [[likely]] {
            std::memcpy(&first, from, 8);
            if (bytes >= 8)
                std::memcpy(&last, reinterpret_cast<const char*>(from) + bytes - 8, 8);
            else
                last = first &= (std::uint64_t(1) << bytes * 8) - 1;  // (little endian)
        } else {
            first = 0;
            std::memcpy(&first, from, bytes);
            last = first;
        }
        const std::size_t hash = ((first * 0x9E3779B97F4A7C15ull) ^ (last + n) * 0xC2B2AE3D27D4EB4Full) >> 56;
        static_assert(kTexts == 256);
        Text& seen = texts[hash];
        std::uint64_t& used = textsUsed[hash / 64];
        const std::uint64_t bit = std::uint64_t(1) << hash % 64;
        if ((used & bit) && seen.length == n && seen.first == first && seen.last == last &&
            (bytes <= 16 || jsonSameSource(seen.at, from, n - 8 / sizeof(Ch)))) {
            retain(seen.value);
            return seen.value;
        }
        StringCell* cell = vm.ctx.newStringUnset(n);
        widen(cell->mutableChars(), from, n);
        const JSValue v = made(cell);
        used |= bit;
        seen = Text{first, last, from, std::uint32_t(n), v};
        return v;
    }
    /// A number: `p` is at its first character (a sign or a digit), and goes past the last. An exception when it is not
    /// valid. (The text does not end with it.)
    [[gnu::always_inline]] JSValue number(const Ch*& at)
    {
        const Ch* p = at;
        const bool negative = *p == u'-';
        p += negative;
        const auto digit = [&]() { return unsigned(*p) - '0' < 10u; };
        if (!digit()) [[unlikely]]
            return JSValue::exception();
        std::uint64_t m = 0;  // the digits as a number, right while there are 19 or fewer
        const Ch* const whole = p;
        if (*p == u'0')
            ++p;
        else
            do
                m = m * 10 + (*p++ - u'0');
            while (digit());
        std::ptrdiff_t digits = p - whole;
        if (*p != u'.' && (*p | 0x20) != u'e') [[likely]] {
            if (digits <= 9 && (m || !negative)) {
                at = p;
                return JSValue::int32(negative ? -std::int32_t(m) : std::int32_t(m));
            }
        }
        std::ptrdiff_t exponent = 0;
        if (*p == u'.') {
            ++p;
            const Ch* const from = p;
#if defined(__aarch64__) || defined(__x86_64__)
            if constexpr (sizeof(Ch) == 1) {
                // Eight digits at a time (little endian).
                while (end - p >= 8) {
                    std::uint64_t w;
                    std::memcpy(&w, p, 8);
                    w ^= 0x3030303030303030ull;
                    if ((w | (w + 0x7676767676767676ull)) & 0x8080808080808080ull)
                        break;
                    w = (w * 10 + (w >> 8)) & 0x00FF00FF00FF00FFull;
                    w = (w * 100 + (w >> 16)) & 0x0000FFFF0000FFFFull;
                    w = (w * 10000 + (w >> 32)) & 0xFFFFFFFFull;
                    m = m * 100000000 + w;
                    p += 8;
                }
            }
#endif
            while (digit())
                m = m * 10 + (*p++ - u'0');
            if (p == from)
                return JSValue::exception();
            exponent = from - p;
            digits -= exponent;
        }
        if ((*p | 0x20) == u'e') {
            ++p;
            const bool minus = *p == u'-';
            p += *p == u'-' || *p == u'+';
            if (!digit())
                return JSValue::exception();
            std::ptrdiff_t e = 0;
            do
                e = e < 100000 ? e * 10 + (*p - u'0') : e;
            while (++p, digit());
            exponent += minus ? -e : e;
        }
        const Ch* const start = at;
        at = p;
        double v;
        if (digits > 19 || (m && (exponent < -27 || exponent > decimal::Powers::kMost)))
            return numberByLibrary(start, std::size_t(p - start));
        v = m ? decimal::toDouble(m, int(exponent)) : 0;
        return JSValue::boxNumber(negative ? -v : v);
    }
    [[gnu::noinline]] JSValue numberByLibrary(const Ch* from, std::size_t n)
    {
        JsonReaderOf<Ch> reader{vm, view(from, n), utf8};
        reader.quiet = true;
        return reader.number();
    }

    /// Whether the text at `p`, past a quote, goes on with the name of `step` (one with no escape) and a quote.
    bool follows(const VM::JsonStep& step, const Ch* p) const noexcept
    {
        return std::size_t(end - p) > step.length && p[step.length] == u'"' && (step.ascii || !utf8) &&
               jsonSame(p, static_cast<StringCell*>(step.key)->text().data(), step.length);
    }
    /// The same for bytes with a colon after the quote, and for a step from `shape`: a few instructions.
    [[gnu::always_inline]] bool followsClose(const VM::JsonStep& step, std::uint32_t shape, const Ch* p) const noexcept
    {
        if constexpr (sizeof(Ch) != 1)
            return false;
        if (step.close != shape || end - p < 16)
            return false;
        std::uint64_t at[2];
        std::memcpy(at, p, 16);
        return (((at[0] ^ step.text[0]) & step.mask[0]) | ((at[1] ^ step.text[1]) & step.mask[1])) == 0;
    }
    /// The place in `VM::jsonSteps` of the steps from `shape` by the name at `p`, of which two characters are there.
    static std::size_t stepAt(std::uint32_t shape, const Ch* p) noexcept
    {
        return std::size_t((shape * 0x9E3779B1u ^ (p[0] * 31u + p[1]) * 0x85EBCA6Bu) >> (32 - VM::kJsonStepBits)) * 2;
    }
    /// The name at `p` (past its first quote), of which `level.step` does not say that it is next. `p` goes past the
    /// closing quote. False when it is not for here.
    [[gnu::noinline]] bool name(const Ch*& p, Level& level)
    {
        if (end - p < 2)
            return false;
        if (!level.slow) {
            VM::JsonStep* const steps = &vm.jsonSteps[stepAt(level.shape, p)];
            for (VM::JsonStep* step = steps; step < steps + 2; ++step)
                if (step->from == level.shape && follows(*step, p) && (!literal || step->length != 9)) {
                    p += step->length + 1;
                    level.shape = step->to;
                    level.step = step;
                    return true;
                }
        }
        const Ch* const from = p;
        const Ch* const to = plainEnd(from);
        const bool plain = to < end && *to == u'"';
        String scratch;
        if (plain) {
            scratch.resize(std::size_t(to - from));
            widen(scratch.data(), from, scratch.size());
            p = to + 1;
        } else if (!decode(p, scratch)) {
            return false;
        }
        if (literal && scratch == u"__proto__")
            return false;  // the prototype, in a literal
        const Key key = vm.internKey(StringView(scratch));
        if (!level.slow) {
            Shape* shape = vm.shapeById(level.shape);
            Shape* next = shape->findTransition(key, attr::kDefault);
            std::uint32_t index;
            if (!next && shape->count < kMaxFastProperties && !arrayIndexOf(key, &index) && shape->indexOf(key) < 0)
                next = shape->after(vm, key, attr::kDefault);
            if (next && !next->isDictionary()) {
                level.shape = next->id;
                // The newest step first, the one before it second: two shapes that share a bucket (or two names after
                // one shape) are both kept. (A name with an escape may hold a quote.)
                if (plain) {
                    VM::JsonStep* made = &vm.jsonSteps[stepAt(shape->id, from)];
                    if (made[1].key)
                        detail::decRef(made[1].key);
                    made[1] = made[0];
                    made[0] = VM::JsonStep{};
                    made[0].from = shape->id;
                    made[0].to = next->id;
                    made[0].length = std::uint32_t(scratch.size());
                    made[0].key = key;
                    std::uint32_t units = 0;
                    for (const char16_t c : scratch)
                        units |= c;
                    made[0].ascii = units < 0x80;
                    if (made[0].ascii && scratch.size() <= 14 && scratch != u"__proto__") {
                        std::uint8_t text[16] = {}, mask[16] = {};
                        for (std::size_t i = 0; i < scratch.size(); ++i)
                            text[i] = std::uint8_t(scratch[i]);
                        text[scratch.size()] = '"';
                        text[scratch.size() + 1] = ':';
                        std::memset(mask, 0xFF, scratch.size() + 2);
                        std::memcpy(made[0].text, text, 16);
                        std::memcpy(made[0].mask, mask, 16);
                        made[0].close = shape->id;
                    }
                    level.step = made;
                } else {
                    detail::decRef(key);
                }
                return true;
            }
            // A name written twice, an index, or too many names: an object from here on.
            try {
                level.slow = object(level);
            } catch (...) {
                detail::decRef(key);
                throw;
            }
        }
        level.key = key;
        level.shape = ~0u;
        return true;
    }
    /// The object of the names and values of `level`, whose values are no longer waiting.
    [[gnu::always_inline]] JSObject* object(const Level& level)
    {
        JSValue* const from = values + level.base;
        const std::uint32_t n = std::uint32_t(top - from);
        std::uint32_t shape = level.shape;
        std::uint8_t aux = kJsonAux;
        if (n > kJsonAux) {
            const VM::JsonFinal& known = vm.jsonFinals[shape % VM::kJsonFinals];
            Shape* const* const table = vm.shapeTable();
            if (const Shape* s = table[known.to & kShapeIndexMask]; known.from == shape && s && s->id == known.to)
                shape = known.to;
            else
                shape = jsonFinalShapeSlow(vm, shape);
            aux = table[shape & kShapeIndexMask]->aux;
        }
        auto* o = static_cast<JSObject*>(vm.allocCell(JSObject::bytesFor(aux), Kind::Object, ObjClass::Plain, aux));
        o->h.shape = shape;
        o->slots = nullptr;
        if (n > aux) [[unlikely]] {
            o->h.shape = vm.rootShapeFor(vm.protos.object, aux)->id;  // (no property yet, should the buffer not be had)
            Handle keep = Handle::adopt(toJSValue(o));
            o->reserveSlot(vm, n - 1);
            keep.take();
            o->h.shape = shape;
        }
        const std::uint32_t inside = std::min<std::uint32_t>(n, aux);
        for (std::uint32_t i = 0; i < inside; ++i)
            o->inl()[i] = from[i];
        for (std::uint32_t i = inside; i < n; ++i)
            o->slots[i - aux] = from[i];
        top = from;
        return o;
    }
    [[gnu::always_inline]] JSArray* array(const Level& level)
    {
        JSValue* const from = values + level.base;
        const std::uint32_t n = std::uint32_t(top - from);
        JSArray* a = vm.newArray(vm.protos.array, 0, n);
        std::uint32_t numbers = 0;
        for (std::uint32_t i = 0; i < n; ++i) {
            a->store[i] = from[i];
            numbers += std::uint32_t((numbers == i) & from[i].isNumber());
        }
        a->length = n;
        a->packed = numbers;
        top = from;
        return a;
    }

    /// The value of the text up to `*stop` (the whole of it when null): owned, or a hole when it is not for here.
    JSValue read(const Ch* p, const Ch** stop)
    {
        const JSValue failed = JSValue::hole();
        const auto blank = [](Ch c) { return c == u' ' || c == u'\n' || c == u'\r' || c == u'\t'; };
        while (end > begin && blank(end[-1]))
            --end;
        // What is outside an array or an object is seldom worth a short way. So the text ends with a bracket: where the
        // cursor is at a character that is not the one that closes the first level, there is another one after it.
        if (end == begin || (end[-1] != u'}' && end[-1] != u']'))
            return failed;
        const auto skipped = [&](const Ch* q) {
            while (blank(*q))
                ++q;
            return q;
        };
        constexpr std::uint32_t kSlow = ~0u;  // the shape of a level with an object (`Level::slow`)
        const std::uint32_t root = vm.rootShapeFor(vm.protos.object, kJsonAux)->id;
        // What `levels[depth - 1]` has, but for a level that is not the last one: its shape and its step.
        std::uint32_t shape = 0;
        VM::JsonStep* step = &vm.jsonSteps[0];
        VM::JsonStep* expected = step;  // the one that comes next, most likely
        Level* level = levels;          // the last one
        JSValue* to = top;              // (`top`, in a register)
        JSValue v;
        Ch c;
        p = skipped(p);
        if (*p != u'{' && *p != u'[')
            return failed;
    value:
        c = *p;
        if (c == u'"') {
            ++p;
            v = text(p);
            if (v.isException()) [[unlikely]]
                return failed;
        } else if (unsigned(c) - '0' < 10u || c == u'-') {
            v = number(p);
            if (v.isException()) [[unlikely]]
                return failed;
        } else if (c == u'{' || c == u'[') {
            if (depth == kMaxDepth)
                return failed;
            if (depth == levelRoom)
                growLevels();
            level = levels + depth;
            if (depth) {
                level[-1].shape = shape;
                level[-1].step = step;
            }
            shape = 0;
            if (c == u'{') {
                shape = root;
                expected = &vm.jsonSteps[step->child];
            }
            *level = Level{std::uint32_t(to - values), shape, step, nullptr, nullptr};
            ++depth;
            ++p;
            if (*p <= u' ')
                p = skipped(p);
            if (*p == (shape ? u'}' : u']'))
                goto close;
            if (shape)
                goto name;
            goto value;
        } else if (blank(c)) {
            p = skipped(p);
            goto value;
        } else {
            const auto word = [&](std::u16string_view w) {
                if (std::size_t(end - p) <= w.size() || !jsonSame(p, w.data(), w.size()))
                    return false;
                p += w.size();
                return true;
            };
            if (word(u"true"))
                v = JSValue::boolean(true);
            else if (word(u"false"))
                v = JSValue::boolean(false);
            else if (word(u"null"))
                v = JSValue::null();
            else
                return failed;
        }
    have:
        // A value is read: `v`, owned.
        if (shape == kSlow) [[unlikely]] {
            const Key key = level->key;
            level->key = nullptr;
            defineOwn(vm, level->slow, key, v, attr::kDefault);
            detail::decRef(key);
            std::memset(textsUsed, 0, sizeof textsUsed);  // (a name met twice lets go of its first value)
        } else {
            if (to == limit) [[unlikely]] {
                growValues(v);
                to = top;
            }
            *to++ = v;
            top = to;
        }
    after:
        c = *p;
        if (c == u',') {
            ++p;
            if (!shape)
                goto value;
            if (*p != u'"')
                p = skipped(p);
            goto name;
        }
        if (c != (shape ? u'}' : u']')) {
            if (!blank(c))
                return failed;
            p = skipped(p);
            goto after;
        }
    close:
        ++p;
        level->shape = shape;
        v = level->slow ? toJSValue(level->slow) : shape ? toJSValue(object(*level)) : toJSValue(array(*level));
        to = top;
        if (--depth) {
            --level;
            shape = level->shape;
            step = level->step;
            expected = &vm.jsonSteps[step->next];
            if (p == end) [[unlikely]] {
                release(v);
                return failed;
            }
            goto have;
        }
        if (!stop && p != end) {
            release(v);
            return failed;
        }
        if (stop)
            *stop = p;
        return v;
    name:
        // The object like this one had a name after the last one: when it follows here too, the next shape is known with
        // no lookup.
        if (*p != u'"') [[unlikely]]
            return failed;
        ++p;
        if (followsClose(*expected, shape, p)) [[likely]] {
            step = expected;
            expected = &vm.jsonSteps[step->next];
            p += step->length + 2;
            shape = step->to;
            goto value;
        }
        {
            level->shape = shape;
            VM::JsonStep* const last = step;
            const Ch* at = p;  // (so that `p` can stay in a register)
            if (!name(at, *level))
                return failed;
            p = at;
            to = top;
            const bool first = shape == root;
            shape = level->shape;
            if (!level->slow) {
                step = level->step;
                expected = &vm.jsonSteps[step->next];
                const std::uint16_t place = std::uint16_t(step - vm.jsonSteps);
                if (!first)
                    last->next = place;
                else if (depth > 1)
                    level[-1].step->child = place;
            }
        }
        p = skipped(p);
        if (*p != u':') [[unlikely]]
            return failed;
        ++p;
        goto value;
    }
};

/// The value of a JSON text, owned; a hole when it is not valid, or not for the short way.
template <class Ch>
JSValue jsonParseFast(VM& vm, const Ch* text, std::size_t size, bool utf8)
{
    JsonFastReader<Ch> reader{vm, text, size, utf8, false};
    return reader.read(text, nullptr);
}

// ----------------------------------------------------------------------- writer ---

/// JSON.stringify of plain data with no replacer and no indent, as bytes: a text of units below 256.
struct JsonFastWriter
{
    static constexpr std::uint32_t kMaxDepth = 1000;  ///< as `jsonSerializeSlow`
    static constexpr std::size_t kShort = 48;    ///< a value takes no more, but for a long string
    static constexpr std::size_t kSlack = 96;    ///< room past what is asked for: a value, brackets, and writes in blocks
    struct Level
    {
        JSObject* o;
        std::uint32_t next;  ///< the element, or the property, that comes next
    };
    explicit JsonFastWriter(VM& vm, Key toJson) : vm(vm), toJson(toJson) {}
    ~JsonFastWriter()
    {
        if (data)
            PoolAlloc<std::uint8_t>().deallocate(data, cap);
    }
    VM& vm;
    const Key toJson;
    std::uint8_t* data = nullptr;
    std::uint8_t* to = nullptr;     ///< the end of the text, when it is whole
    std::uint8_t* limit = nullptr;  ///< `kSlack` before the end of the room; the text may go past it
    std::size_t cap = 0;
    std::uint32_t cleanArray = 0;  ///< a shape of arrays with no `toJSON`
    std::uint32_t lastShape = 0;   ///< the shape of the last plain object, and what is written of one
    const VM::JsonShapeKeys* lastKeys = nullptr;
    Level levels[kMaxDepth];

    // The cursor is a value of `write` that these take and give back, so that it can stay in a register.

    /// Room for `more` bytes at `p`.
    [[gnu::noinline]] std::uint8_t* grow(std::uint8_t* p, std::size_t more)
    {
        const std::size_t used = std::size_t(p - data), room = std::max(used + more + kSlack, 2 * cap);
        std::uint8_t* d = data ? static_cast<std::uint8_t*>(payload_cache::regrow(data, cap, room)) : nullptr;
        if (!d) {
            d = PoolAlloc<std::uint8_t>().allocate(room);
            if (data) {
                std::memcpy(d, data, used);
                PoolAlloc<std::uint8_t>().deallocate(data, cap);
            }
        }
        data = d;
        cap = room;
        limit = d + room - kSlack;
        return d + used;
    }
    static constexpr char kPairs[] = "0001020304050607080910111213141516171819202122232425262728293031323334353637383940414243444546474849"
                                     "5051525354555657585960616263646566676869707172737475767778798081828384858687888990919293949596979899";
    /// The `count` digits of `n` at `at`.
    [[gnu::always_inline]] static void digits(std::uint8_t* at, std::uint64_t n, int count) noexcept
    {
        std::uint8_t* p = at + count;
        while (n >= 100000000) {
            std::uint32_t low = std::uint32_t(n % 100000000);
            n /= 100000000;
            for (int i = 0; i < 4; ++i, low /= 100)
                std::memcpy(p -= 2, kPairs + low % 100 * 2, 2);
        }
        std::uint32_t m = std::uint32_t(n);
        for (; m >= 100; m /= 100)
            std::memcpy(p -= 2, kPairs + m % 100 * 2, 2);
        if (m >= 10)
            std::memcpy(p - 2, kPairs + m * 2, 2);
        else
            p[-1] = std::uint8_t('0' + m);
    }
    [[gnu::always_inline]] static int digitCount(std::uint64_t n) noexcept
    {
        static constexpr std::uint64_t kTens[] = {0,
                                                  10,
                                                  100,
                                                  1000,
                                                  10000,
                                                  100000,
                                                  1000000,
                                                  10000000,
                                                  100000000,
                                                  1000000000,
                                                  10000000000,
                                                  100000000000,
                                                  1000000000000,
                                                  10000000000000,
                                                  100000000000000,
                                                  1000000000000000,
                                                  10000000000000000,
                                                  100000000000000000,
                                                  1000000000000000000};
        const int guess = (64 - __builtin_clzll(n | 1)) * 1233 >> 12;
        return guess + (n >= kTens[guess] ? 1 : 0);
    }
    [[gnu::always_inline]] static std::uint8_t* int32(std::uint8_t* p, std::int32_t n) noexcept
    {
        const std::uint32_t u = n < 0 ? 0u - std::uint32_t(n) : std::uint32_t(n);
        *p = '-';
        p += n < 0;
        if (u < 10) {
            *p = std::uint8_t('0' + u);
            return p + 1;
        }
        const int count = digitCount(u);
        digits(p, u, count);
        return p + count;
    }
    /// A number that is no int32 (room for `kMaxNumberText` is there).
    static std::uint8_t* number(std::uint8_t* p, double d) noexcept
    {
        if (!std::isfinite(d)) {
            std::memcpy(p, "null", 4);
            return p + 4;
        }
        const double a = std::fabs(d);
        if (!(a >= 1e-6 && a < 9007199254740992.0) || a == std::trunc(a))
            return other(p, d);
        *p = '-';
        p += d < 0;
        int exponent;
        const std::uint64_t n = decimal::shortest(a, &exponent);
        // (A fraction of this size has digits after its point, 21 at most, and fewer than 17 before it.)
        const int count = digitCount(n), point = count + exponent;
        if (point <= 0) {
            std::memcpy(p, "0.00000000", 10);
            p += 2 - point;
            digits(p, n, count);
            return p + count;
        }
        digits(p, n, count);
        char after[16];  // (16 digits at most)
        std::memcpy(after, p + point, 16);
        std::memcpy(p + point + 1, after, 16);
        p[point] = '.';
        return p + count + 1;
    }
    [[gnu::noinline]] static std::uint8_t* other(std::uint8_t* p, double d) noexcept
    {
        char16_t text[script::internal::kMaxNumberText];
        const std::size_t n = script::internal::formatNumber(d, text);
        for (std::size_t i = 0; i < n; ++i)
            *p++ = std::uint8_t(text[i]);
        return p;
    }
    /// The `n` units at `s` as bytes at `p`; false when one is past 255 or has an escape.
    template <class U>
    [[gnu::always_inline]] static bool plain(std::uint8_t* p, const U* s, std::size_t n) noexcept
    {
        for (std::size_t k = 0; k < n; ++k) {
            const unsigned c = s[k];
            if (c < 0x20 || c == '"' || c == '\\' || c > 0xFF)
                return false;
            p[k] = std::uint8_t(c);
        }
        return true;
    }
#if defined(__aarch64__)
    [[gnu::always_inline]] static uint8x16_t oddBytes(uint8x16_t c) noexcept
    {
        return vorrq_u8(vorrq_u8(vcltq_u8(c, vdupq_n_u8(0x20)), vceqq_u8(c, vdupq_n_u8('"'))), vceqq_u8(c, vdupq_n_u8('\\')));
    }
    [[gnu::always_inline]] static uint8x16_t bytesOf(uint16x8_t a, uint16x8_t b) noexcept
    {
        return vuzp1q_u8(vreinterpretq_u8_u16(a), vreinterpretq_u8_u16(b));
    }
    /// The eight units at `at`, of which only the first `n` are in the string.
    [[gnu::always_inline]] static uint16x8_t eightAt(const std::uint16_t* at, std::size_t n) noexcept
    {
#if !defined(__SANITIZE_ADDRESS__)
        if ((reinterpret_cast<std::uintptr_t>(at) & 4095) <= 4096 - 16) [[likely]]
            return vld1q_u16(at);  // (in one page)
#endif
        std::uint16_t units[8] = {};
        for (std::size_t k = 0; k < n; ++k)
            units[k] = at[k];
        return vld1q_u16(units);
    }
    /// Not zero for each of 16 units that is past 255 or has an escape.
    [[gnu::always_inline]] static uint8x16_t oddUnits(uint16x8_t a, uint16x8_t b) noexcept
    {
        return vorrq_u8(oddBytes(bytesOf(a, b)), vuzp2q_u8(vreinterpretq_u8_u16(a), vreinterpretq_u8_u16(b)));
    }
#endif
    /// The units at `s` in quotes; null when one is past 255. (Room for `kShort` of them is there.)
    template <class U>
    [[gnu::always_inline]] std::uint8_t* quote(std::uint8_t* p, const U* s, std::size_t n)
    {
        if (n > kShort && limit - p < std::ptrdiff_t(n)) [[unlikely]]
            p = grow(p, n);
        *p = '"';
#if defined(__aarch64__)
        bool clean = true;
        if constexpr (sizeof(U) == 2) {
            const auto* at = reinterpret_cast<const std::uint16_t*>(s);
            if (n >= 8) {
                uint8x16_t odd = vdupq_n_u8(0);
                std::size_t i = 0;
                for (; i + 16 <= n; i += 16) {
                    const uint16x8_t a = vld1q_u16(at + i), b = vld1q_u16(at + i + 8);
                    vst1q_u8(p + 1 + i, bytesOf(a, b));
                    odd = vorrq_u8(odd, oddUnits(a, b));
                }
                if (i < n) {
                    // Fewer than 16: eight from where the blocks end, and the eight that end the text.
                    const std::size_t k = i + 8 <= n ? i : n - 8;
                    const uint16x8_t a = vld1q_u16(at + k), b = vld1q_u16(at + n - 8);
                    vst1_u8(p + 1 + k, vget_low_u8(bytesOf(a, b)));
                    vst1_u8(p + 1 + n - 8, vget_high_u8(bytesOf(a, b)));
                    odd = vorrq_u8(odd, oddUnits(a, b));
                }
                clean = !vmaxvq_u32(vreinterpretq_u32_u8(odd));
            } else {
                const uint16x8_t a = eightAt(at, n);
                vst1_u8(p + 1, vmovn_u16(a));
                const uint16x8_t odd = vorrq_u16(vorrq_u16(vcgtq_u16(vsubq_u16(a, vdupq_n_u16(0x20)), vdupq_n_u16(0xDF)), vceqq_u16(a, vdupq_n_u16('"'))),
                                                 vceqq_u16(a, vdupq_n_u16('\\')));
                const std::uint64_t each = vget_lane_u64(vreinterpret_u64_u8(vmovn_u16(odd)), 0);
                clean = !(each & ((std::uint64_t(1) << n * 8) - 1));
            }
        } else if (n >= 16) {
            for (std::size_t i = 0;; i = std::min(i + 16, n - 16)) {
                const uint8x16_t c = vld1q_u8(s + i);
                vst1q_u8(p + 1 + i, c);
                clean = clean && !vmaxvq_u8(oddBytes(c));
                if (i == n - 16)
                    break;
            }
        } else {
            clean = plain(p + 1, s, n);
        }
#else
        const bool clean = plain(p + 1, s, n);
#endif
        if (!clean) [[unlikely]]
            return escaped(p, s, n);
        p[n + 1] = '"';
        return p + n + 2;
    }
    template <class U>
    [[gnu::noinline]] std::uint8_t* escaped(std::uint8_t* p, const U* s, std::size_t n)
    {
        if (limit - p < std::ptrdiff_t(n * 6)) [[unlikely]]
            p = grow(p, n * 6);
        *p++ = '"';
        for (std::size_t k = 0; k < n; ++k) {
            const unsigned c = s[k];
            if (c > 0xFF)
                return nullptr;
            if (c >= 0x20 && c != '"' && c != '\\') {
                *p++ = std::uint8_t(c);
                continue;
            }
            *p++ = '\\';
            switch (c) {
                case '\b': *p++ = 'b'; break;
                case '\f': *p++ = 'f'; break;
                case '\n': *p++ = 'n'; break;
                case '\r': *p++ = 'r'; break;
                case '\t': *p++ = 't'; break;
                case '"': case '\\': *p++ = std::uint8_t(c); break;
                default:
                    std::memcpy(p, "u00", 3);
                    p[3] = std::uint8_t('0' + (c >> 4));
                    p[4] = std::uint8_t("0123456789abcdef"[c & 15]);
                    p += 5;
            }
        }
        *p++ = '"';
        return p;
    }
    /// The value `v` that is not undefined and no object; null when it is not for here. (Room for `kShort` bytes is there.)
    [[gnu::always_inline]] std::uint8_t* leaf(std::uint8_t* p, JSValue v)
    {
        if (v.isInt32())
            return int32(p, v.asInt32());
        if (isString(v)) {
            const StringCell* cell = asString(v);
            const Char* units = reinterpret_cast<const Char*>(cell + 1);
            if (cell->bits & StringCell::kOutOfLine) [[unlikely]] {
                if (const std::uint8_t* bytes = cell->latin1())
                    return quote(p, bytes, cell->length);
                units = cell->text().data();
            }
            return quote(p, units, cell->length);
        }
        if (v.isNumber())
            return number(p, v.asNumber());
        if (v.isNull() || v.isBool()) {
            const bool no = v == JSValue::boolean(false);
            std::memcpy(p, v.isNull() ? "null" : no ? "fals" : "true", 4);
            p[4] = 'e';
            return p + 4 + no;
        }
        return nullptr;
    }
    /// Whether `o` is an array for here.
    bool plainArray(JSObject* o)
    {
        if (o->h.shape == cleanArray) [[likely]]
            return true;
        const Shape* shape = o->shapeOf(vm);
        if (shape->isDictionary() || shape->proto != vm.protos.array || const_cast<Shape*>(shape)->indexOf(toJson) >= 0)
            return false;
        cleanArray = o->h.shape;
        return true;
    }
    /// What to write of `o`, a plain object; null when it is not for here.
    const VM::JsonShapeKeys* keysOf(JSObject* o)
    {
        if (o->h.flags & cellflags::kHasRare)
            return nullptr;
        if (o->h.shape == lastShape) [[likely]]
            return lastKeys;
        const VM::JsonShapeKeys* keys = jsonKeysOf(vm, o->h.shape);
        if (!keys) {
            if (o->isDictionary(vm))
                return nullptr;
            keys = jsonLearnKeys(vm, o, toJson);  // (no script runs)
        }
        if (!keys || !keys->clean || keys->written.size() != keys->slots.size() || (!vm.realms_.empty() && o->proto(vm) != vm.protos.object))
            return nullptr;
        lastShape = o->h.shape;
        lastKeys = keys;
        return keys;
    }
    /// Write `root`; false when it is not for here.
    bool write(JSValue root)
    {
        std::uint8_t* p = grow(nullptr, std::max<std::size_t>(vm.jsonRoom, 256));
        if (!isObject(root)) {
            p = leaf(p, root);
            to = p;
            return p;
        }
        std::uint32_t depth = 0;
        JSObject* o = asObject(root);
        // Each element and each property is written with its comma in front. The first one's place is `first`, where the
        // bracket then goes; past the first one it is `none`.
        std::uint8_t none;
        std::uint8_t* first;
    open:
        // A cycle comes back to the object at the last power of two of the depth (the long way throws for it).
        if (depth == kMaxDepth || (depth && levels[(1u << (31 - __builtin_clz(depth))) - 1].o == o)) [[unlikely]]
            return false;
        levels[depth++].o = o;
        std::uint32_t next = 0;
        first = p;
    more:
        if (o->cls() == ObjClass::Array) {
            if (!plainArray(o)) [[unlikely]]
                return false;
            auto* a = static_cast<JSArray*>(o);
            for (std::uint32_t i = next; i < a->length; ++i) {
                if (p >= limit) [[unlikely]]
                    p = grow(p, 1);
                *p++ = i ? ',' : '[';
                const JSValue v = a->get(i);
                if (isObject(v)) {
                    levels[depth - 1].next = i + 1;
                    o = asObject(v);
                    goto open;
                }
                p = leaf(p, v.isUndefined() ? JSValue::null() : v);
                if (!p) [[unlikely]]
                    return false;
            }
            if (!a->length)
                *p++ = '[';
            *p++ = ']';
        } else {
            const VM::JsonShapeKeys* const keys = o->cls() == ObjClass::Plain ? keysOf(o) : nullptr;
            if (!keys) [[unlikely]]
                return false;
            const VM::JsonShapeKeys::Name* name = keys->written.data() + next;
            const VM::JsonShapeKeys::Name* const end = keys->written.data() + keys->written.size();
            for (; name < end; ++name) {
                const JSValue v = *o->slotAt(name->slot);
                if (v.isUndefined())
                    continue;
                const std::size_t n = name->length;
                if (limit - p < std::ptrdiff_t(n)) [[unlikely]] {
                    const bool begins = p == first;
                    p = grow(p, n);
                    first = begins ? p : &none;
                }
                std::memcpy(p, name->start, 16);
                for (std::size_t k = 16; k < n; k += 16) [[unlikely]]
                    std::memcpy(p + k, keys->bytes.data() + name->from + k, 16);
                *first = '{';
                first = &none;
                p += n;
                if (isObject(v)) {
                    levels[depth - 1].next = std::uint32_t(name + 1 - keys->written.data());
                    o = asObject(v);
                    goto open;
                }
                p = leaf(p, v);
                if (!p) [[unlikely]]
                    return false;
            }
            if (p == first)
                *p++ = '{';
            *p++ = '}';
        }
        if (--depth) {
            if (p >= limit) [[unlikely]]
                p = grow(p, 1);
            o = levels[depth - 1].o;
            next = levels[depth - 1].next;
            first = &none;
            goto more;
        }
        to = p;
        return true;
    }
    /// What is written, as a string.
    JSValue text()
    {
        const std::size_t n = std::size_t(to - data);
        vm.jsonRoom = n >= 4096 && n <= (std::size_t(16) << 20) ? n + n / 16 : 0;
        if (n < ContextImpl::kLatin1Length) {
            if (n <= 1) {
                const char16_t one = n ? char16_t(*data) : 0;
                return makeString(vm, StringView(&one, n));
            }
            StringCell* cell = vm.ctx.newStringUnset(n);
            JsonFastReader<std::uint8_t>::widen(cell->mutableChars(), data, n);
            return fromValue(vm, detail::Access::adopt(Type::String, cell));
        }
        if (n > 0xFFFFFFF0u)
            throw Error(ErrorCode::OutOfMemory, "string too long");
        // The buffer becomes the string's when its block is the one a buffer of `n` has. (As `ContextImpl::newStringLatin1`,
        // with a buffer that is there. A string's smaller buffers are in the traced heap.)
        if (void* whole = n > TraceHeap::kMaxSmall ? payload_cache::regrow(data, cap, n) : nullptr) {
            data = static_cast<std::uint8_t*>(whole);
            cap = n;
            vm.ctx.reserve(n);
            StringCell* cell = vm.ctx.newCellSized<StringCell>(StringCell::kRopeBytes, StringCell::Latin1{}, nullptr, 0u);
            vm.ctx.owners.push_back(cell);
            *reinterpret_cast<void**>(cell + 1) = data;
            cell->length = std::uint32_t(n);
            vm.ctx.charge(n);
            data = nullptr;
            return fromValue(vm, detail::Access::adopt(Type::String, cell));
        }
        StringCell* cell = vm.ctx.newStringLatin1(n);
        std::memcpy(const_cast<std::uint8_t*>(cell->latin1()), data, n);
        return fromValue(vm, detail::Access::adopt(Type::String, cell));
    }
};

JSValue jsonStringifyFast(VM& vm, JSValue v)
{
    if (!vm.jsonToJson)
        vm.jsonToJson = vm.internKey(std::string_view("toJSON"));
    if (!JsonWriter::protosClean(vm, vm.jsonToJson))
        return JSValue::hole();
    JsonFastWriter writer{vm, vm.jsonToJson};
    return writer.write(v) ? writer.text() : JSValue::hole();
}

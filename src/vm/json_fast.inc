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
    static constexpr std::size_t kSmallValues = 128;

    // The cursor is a value that the functions here take and give back, so that it can stay in a register. An array is a
    // call of `array`, an object one of `object`.

    /// What a part of the text gave: the place after it, null when it is not for here, and the value, owned.
    struct Got
    {
        const Ch* p;
        JSValue v;
    };

    JsonFastReader(VM& vm, const Ch* begin, std::size_t size, bool utf8, bool literal)
        : vm(vm), begin(begin), end(begin + size), utf8(utf8), literal(literal)
    {
        forgetTexts();
    }
    ~JsonFastReader()
    {
        while (top > values)
            release(*--top);
        if (values != smallValues)
            LocalAlloc<JSValue>().deallocate(values, std::size_t(limit - values));
    }

    VM& vm;
    const Ch* const begin;
    const Ch* end;
    const bool utf8;     ///< bytes of 0x80 and up are parts of characters
    const bool literal;  ///< source text of an `eval`: `__proto__` has a meaning there
    std::uint32_t root = 0;  ///< the shape of an object with no name yet
    /// The values, with no place yet, of the arrays and the objects that are being read. (The collector sees them: this
    /// reader is on the machine stack, and the larger buffers are `LocalAlloc`'s.)
    JSValue* values = smallValues;
    JSValue* top = smallValues;
    JSValue* limit = smallValues + kSmallValues;
    VM::JsonStep outer, escaped;  ///< for the value that is the whole text; of a name with an escape
    JSValue smallValues[kSmallValues];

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
    [[gnu::always_inline]] void push(JSValue v)
    {
        if (BASE_UNLIKELY(top == limit))
            growValues(v);
        *top++ = v;
    }

    static bool blank(Ch c) noexcept { return c == u' ' || c == u'\n' || c == u'\r' || c == u'\t'; }
    static const Ch* skipped(const Ch* p) noexcept
    {
        while (blank(*p))
            ++p;
        return p;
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
    JSValue made(StringCell* cell) { return fromValue(vm, detail::Access::adopt(Type::String, asCell(cell))); }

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
    /// The texts made so far are not looked for again.
    void forgetTexts() noexcept
    {
        if (++vm.jsonTurn == 0)
            for (VM::JsonText& t : vm.jsonTexts)
                t.length = 0;
    }
    /// The first bytes of a text, eight at most, that are the last ones of the source.
    [[gnu::noinline]] static std::uint64_t firstBytes(const Ch* from, std::size_t bytes) noexcept
    {
        std::uint64_t first = 0;
        std::memcpy(&first, from, std::min<std::size_t>(bytes, 8));
        return first;
    }
    /// A string that `text` does not take: one with an escape, or with UTF-8 past ASCII.
    [[gnu::noinline]] Got decodedText(const Ch* p)
    {
        String out;
        if (!decode(p, out))
            return {};
        return {p, out.size() <= 1 ? makeString(vm, StringView(out)) : fromValue(vm, vm.ctx.fresh(StringView(out)))};
    }
    /// A string that is a value: `from` is past its first quote.
    [[gnu::noinline]] Got text(const Ch* const from)
    {
        const Ch* const to = plainEnd(from);
        if (BASE_UNLIKELY(to == end))
            return {};
        if (BASE_UNLIKELY(*to != u'"'))
            return decodedText(from);
        const std::size_t n = std::size_t(to - from);
        if (n <= 1) {
            const std::size_t which = n ? from[0] : 256;
            if (BASE_LIKELY(sizeof(Ch) == 1 || n == 0 || which < 256))
                if (const JSValue known = vm.smallStrings[which]; BASE_LIKELY(!known.isUndefined()))
                    return {to + 1, known};
            return newText(from, n, 0, 0, nullptr);
        }
        const std::size_t bytes = n * sizeof(Ch);
        std::uint64_t first, last;
        if (BASE_LIKELY(std::size_t(end - from) * sizeof(Ch) >= 8))
            std::memcpy(&first, from, 8);
        else
            first = firstBytes(from, bytes);
        if (bytes >= 8)
            std::memcpy(&last, reinterpret_cast<const char*>(from) + bytes - 8, 8);
        else
            last = first &= (std::uint64_t(1) << bytes * 8) - 1;  // (little endian)
        const std::size_t bucket = ((first * 0x9E3779B97F4A7C15ull) ^ (last + n) * 0xC2B2AE3D27D4EB4Full) >> 56;
        static_assert(VM::kJsonTexts == 512);
        VM::JsonText* const texts = &vm.jsonTexts[bucket * 2];
        for (const VM::JsonText* seen = texts; seen < texts + 2; ++seen)
            if (seen->first == first && seen->last == last && seen->length == n && seen->turn == vm.jsonTurn &&
                (bytes <= 16 || jsonSameSource(static_cast<const Ch*>(seen->at), from, n - 8 / sizeof(Ch))))
                return {to + 1, seen->value};
        return newText(from, n, first, last, texts);
    }
    /// The same for `n` characters that are in no `VM::JsonText` yet: they go to `bucket`, but for one character and none.
    [[gnu::noinline]] Got newText(const Ch* from, std::size_t n, std::uint64_t first, std::uint64_t last, VM::JsonText* bucket)
    {
        if (!bucket) {
            const char16_t one = n ? char16_t(*from) : 0;
            return {from + n + 1, makeString(vm, StringView(&one, n))};
        }
        StringCell* cell = nullptr;
        if constexpr (sizeof(Ch) == 1) {
            if (n >= ContextImpl::kLatin1Length) {
                cell = vm.ctx.newStringLatin1(n);  // (a long one stays bytes, half the memory of its units)
                std::memcpy(const_cast<std::uint8_t*>(cell->latin1()), from, n);
            }
        }
        if (!cell) {
            cell = vm.ctx.newStringUnset(n);
            widen(cell->mutableChars(), from, n);
        }
        cell->bits |= StringCell::kPlainJson;
        const JSValue v = made(cell);
        bucket[1] = bucket[0];
        bucket[0] = VM::JsonText{first, last, from, std::uint32_t(n), vm.jsonTurn, v};
        return {from + n + 1, v};
    }
    /// A number, from its first character (a sign or a digit) on. (The text does not end with it.)
    [[gnu::noinline]] Got number(const Ch* const start)
    {
        const Ch* p = start;
        const bool negative = *p == u'-';
        p += negative;
        const auto digit = [&]() { return unsigned(*p) - '0' < 10u; };
        if (BASE_UNLIKELY(!digit()))
            return {};
        std::uint64_t m = 0;  // the digits as a number, right while there are 19 or fewer
        const Ch* const whole = p;
        if (*p == u'0')
            ++p;
        else
            do
                m = m * 10 + (*p++ - u'0');
            while (digit());
        std::ptrdiff_t digits = p - whole;
        if (BASE_LIKELY(*p != u'.' && (*p | 0x20) != u'e')) {
            if (digits <= 9 && (m || !negative))
                return {p, JSValue::int32(negative ? -std::int32_t(m) : std::int32_t(m))};
        }
        std::ptrdiff_t exponent = 0;
        if (*p == u'.') {
            ++p;
            const Ch* const from = p;
#if defined(__aarch64__) || defined(__x86_64__)
            if constexpr (sizeof(Ch) == 1) {
                // Eight digits at a time, then those that are left (little endian).
                for (int count = 8; count == 8 && end - p >= 8; p += count) {
                    std::uint64_t w;
                    std::memcpy(&w, p, 8);
                    w ^= 0x3030303030303030ull;
                    if (const std::uint64_t other = (w | (w + 0x7676767676767676ull)) & 0x8080808080808080ull) {
                        count = __builtin_ctzll(other) >> 3;
                        w = w << 1 << (63 - 8 * count);
                    }
                    w = (w * 10 + (w >> 8)) & 0x00FF00FF00FF00FFull;
                    w = (w * 100 + (w >> 16)) & 0x0000FFFF0000FFFFull;
                    w = (w * 10000 + (w >> 32)) & 0xFFFFFFFFull;
                    m = m * decimal::kTens[count] + w;
                }
            }
#endif
            while (digit())
                m = m * 10 + (*p++ - u'0');
            if (p == from)
                return {};
            exponent = from - p;
            digits -= exponent;
        }
        if ((*p | 0x20) == u'e') {
            ++p;
            const bool minus = *p == u'-';
            p += *p == u'-' || *p == u'+';
            if (!digit())
                return {};
            std::ptrdiff_t e = 0;
            do
                e = e < 100000 ? e * 10 + (*p - u'0') : e;
            while (++p, digit());
            exponent += minus ? -e : e;
        }
        if (digits > 19 || (m && (exponent < -27 || exponent > decimal::Powers::kMost)))
            return numberByLibrary(start, std::size_t(p - start));
        const double v = m ? decimal::toDouble(m, int(exponent)) : 0;
        return {p, JSValue::boxNumber(negative ? -v : v)};
    }
    [[gnu::noinline]] Got numberByLibrary(const Ch* from, std::size_t n)
    {
        JsonReaderOf<Ch> reader{vm, view(from, n), utf8};
        reader.quiet = true;
        const JSValue v = reader.number();
        return {v.isException() ? nullptr : from + n, v};
    }

    /// Whether the text at `p`, past a quote, goes on with the name of `step` (one with no escape) and a quote.
    bool follows(const VM::JsonStep& step, const Ch* p) const noexcept
    {
        return std::size_t(end - p) > step.length && p[step.length] == u'"' && (step.ascii || !utf8) &&
               jsonSame(p, asStringCell(step.key)->text().data(), step.length);
    }
    /// The same for bytes with a colon after the quote, and for a step from `shape`: a few instructions.
    [[gnu::always_inline]] bool followsClose(const VM::JsonStep& step, std::uint32_t shape, const Ch* p) const noexcept
    {
        if constexpr (sizeof(Ch) != 1)
            return false;
        if (step.close != shape || end - p < 16)
            return false;
#if defined(__aarch64__)
        const uint8x16_t other = veorq_u8(vld1q_u8(reinterpret_cast<const std::uint8_t*>(p)), vreinterpretq_u8_u64(vld1q_u64(step.text)));
        const bool same = !vmaxvq_u32(vreinterpretq_u32_u8(vandq_u8(other, vreinterpretq_u8_u64(vld1q_u64(step.mask)))));
#else
        std::uint64_t at[2];
        std::memcpy(at, p, 16);
        const bool same = (((at[0] ^ step.text[0]) & step.mask[0]) | ((at[1] ^ step.text[1]) & step.mask[1])) == 0;
#endif
        return same && (step.length <= 14 || followsLong(step, p));
    }
    [[gnu::noinline]] bool followsLong(const VM::JsonStep& step, const Ch* p) const noexcept
    {
        return follows(step, p) && p[step.length + 1] == u':';  // (the text does not end with a quote)
    }
    /// The place in `VM::jsonSteps` of the steps from `shape` by the name at `p`, of which two characters are there.
    static std::size_t stepAt(std::uint32_t shape, const Ch* p) noexcept
    {
        return std::size_t((shape * 0x9E3779B1u ^ (p[0] * 31u + p[1]) * 0x85EBCA6Bu) >> (32 - VM::kJsonStepBits)) * VM::kJsonStepWays;
    }
    /// The place after a colon that comes next, null when none does.
    static const Ch* pastColon(const Ch* p) noexcept
    {
        p = skipped(p);
        return *p == u':' ? p + 1 : nullptr;
    }
    /// The characters of the name at `p` (past its first quote) in `out`; `p` goes past the closing quote. False when it is
    /// not valid. `plain`: with no escape.
    bool nameText(const Ch*& p, String& out, bool& plain)
    {
        const Ch* const from = p;
        const Ch* const to = plainEnd(from);
        plain = to < end && *to == u'"';
        if (!plain)
            return decode(p, out);
        out.resize(std::size_t(to - from));
        widen(out.data(), from, out.size());
        p = to + 1;
        return true;
    }
    struct Named
    {
        const Ch* p;         ///< past the colon; null when the text is not for here
        VM::JsonStep* step;  ///< null: no shape takes the name (`slowObject`)
        std::uint32_t shape;
    };
    /// The name at `p` (past its first quote) of an object with `shape`, of which `last` does not say that it is next: the
    /// step of the name before it, or of the value that the object is.
    [[gnu::noinline]] Named name(const Ch* p, std::uint32_t from, VM::JsonStep* last)
    {
        Named to = stepOf(p, from);
        if (to.p && to.step && to.step != &escaped) {
            const std::uint16_t place = std::uint16_t(to.step - vm.jsonSteps);
            (from == root ? last->child : last->next) = place;
        }
        return to;
    }
    Named stepOf(const Ch* p, std::uint32_t from)
    {
        if (end - p < 2)
            return {};
        VM::JsonStep* const steps = &vm.jsonSteps[stepAt(from, p)];
        for (VM::JsonStep* step = steps; step < steps + VM::kJsonStepWays; ++step)
            if (step->from == from && follows(*step, p) && (!literal || step->length != 9))
                return {pastColon(p + step->length + 1), step, step->to};
        String scratch;
        bool plain;
        if (!nameText(p, scratch, plain))
            return {};
        if (literal && scratch == u"__proto__")
            return {};  // the prototype, in a literal
        p = pastColon(p);
        if (!p)
            return {};
        const Key key = vm.internKey(StringView(scratch));
        Shape* shape = vm.shapeById(from);
        Shape* next = shape->findTransition(key, attr::kDefault);
        std::uint32_t index;
        if (!next && shape->count < kMaxFastProperties && !arrayIndexOf(key, &index) && shape->indexOf(key) < 0)
            next = shape->after(vm, key, attr::kDefault);
        if (!next || next->isDictionary()) {
            detail::decRef(key);
            return {p, nullptr, 0};  // a name written twice, an index, or too many names
        }
        // The newest step first, the ones before it after it: shapes that share a bucket (or names after one shape) are all
        // kept. (A name with an escape may hold a quote: its step is for this once.)
        VM::JsonStep* const made = plain ? steps : &escaped;
        if (plain) {
            if (made[VM::kJsonStepWays - 1].key)
                detail::decRef(made[VM::kJsonStepWays - 1].key);
            for (std::size_t k = VM::kJsonStepWays - 1; k; --k)
                made[k] = made[k - 1];
        }
        made[0] = VM::JsonStep{};
        made[0].from = shape->id;
        made[0].to = next->id;
        if (!plain) {
            detail::decRef(key);
            return {p, made, next->id};
        }
        made[0].length = std::uint32_t(scratch.size());
        made[0].key = key;
        std::uint32_t units = 0;
        for (const char16_t c : scratch)
            units |= c;
        made[0].ascii = units < 0x80;
        if (made[0].ascii && scratch != u"__proto__") {
            std::uint8_t text[16] = {}, mask[16] = {};
            const std::size_t n = std::min<std::size_t>(scratch.size() + 2, 16);
            for (std::size_t i = 0; i < n; ++i)
                text[i] = i < scratch.size() ? std::uint8_t(scratch[i]) : i == scratch.size() ? '"' : ':';
            std::memset(mask, 0xFF, n);
            std::memcpy(made[0].text, text, 16);
            std::memcpy(made[0].mask, mask, 16);
            made[0].close = shape->id;
        }
        return {p, made, next->id};
    }
    /// The object with the names of `shape` and the values from `base` on, which are no longer waiting.
    [[gnu::always_inline]] JSObject* madeObject(std::uint32_t shape, std::size_t base)
    {
        JSValue* const from = values + base;
        const std::uint32_t n = std::uint32_t(top - from);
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
        if (BASE_UNLIKELY(n > aux)) {
            o->h.shape = vm.rootShapeFor(vm.protos.object, aux)->id;  // (no property yet, should the buffer not be had)
            Handle keep = Handle::adopt(toJSValue(o));
            o->reserveSlot(vm, n - 1);
            keep.take();
            o->h.shape = shape;
        }
        const std::uint32_t inside = std::min<std::uint32_t>(n, aux);
        std::uint32_t at = 0;
        for (; at + 2 <= inside; at += 2)
            std::memcpy(static_cast<void*>(o->inl() + at), from + at, 16);
        if (at < inside)
            o->inl()[at] = from[at];
        for (std::uint32_t i = inside; i < n; ++i)
            o->slots[i - aux] = from[i];
        top = from;
        return o;
    }
    [[gnu::always_inline]] JSArray* madeArray(std::size_t base)
    {
        JSValue* const from = values + base;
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

    [[gnu::noinline]] Got word(const Ch* p)
    {
        const auto is = [&](std::u16string_view w) { return std::size_t(end - p) > w.size() && jsonSame(p, w.data(), w.size()); };
        if (is(u"true"))
            return {p + 4, JSValue::boolean(true)};
        if (is(u"false"))
            return {p + 5, JSValue::boolean(false)};
        if (is(u"null"))
            return {p + 4, JSValue::null()};
        return {};
    }
    /// Any value, in `depth` arrays and objects: that of the name (or of an element of the array that is that) of `step`.
    [[gnu::always_inline]] Got value(const Ch* p, VM::JsonStep* step, std::uint32_t depth)
    {
        if (BASE_UNLIKELY(blank(*p)))
            p = skipped(p);
        const Ch c = *p;
        if (c == u'"')
            return text(p + 1);
        if (unsigned(c) - '0' < 10u) {
            if (p[1] == u',' || p[1] == u'}')
                return {p + 1, JSValue::int32(std::int32_t(c - u'0'))};
            return number(p);
        }
        if (c == u'{')
            return object(p + 1, step, depth);
        if (c == u'[')
            return array(p + 1, step, depth);
        if (c == u'-')
            return number(p);
        return word(p);
    }
    /// Whether there is room for one more level.
    [[gnu::always_inline]] static bool fits(std::uint32_t depth) noexcept
    {
        return depth % 8 != 0 || (depth < kMaxDepth && !nativeStackLow(2 * kStackReserve));
    }
    /// What comes after a value: `p` goes to where the next one (or its name) is, or past `close`, and then it is the last
    /// one. Null when the text is not for here.
    [[gnu::always_inline]] static const Ch* after(const Ch* p, char16_t close, bool& last) noexcept
    {
        if (*p != u',') {
            if (BASE_UNLIKELY(blank(*p)))
                p = skipped(p);
            last = *p == close;
            if (BASE_UNLIKELY(!last && *p != u','))
                return nullptr;
        }
        return p + 1;
    }
    /// An array from what is past its bracket on, and an object.
    [[gnu::noinline]] Got array(const Ch* p, VM::JsonStep* step, std::uint32_t depth)
    {
        if (BASE_UNLIKELY(!fits(depth)))
            return {};
        const std::size_t base = std::size_t(top - values);
        if (*p <= u' ')
            p = skipped(p);
        bool last = *p == u']';
        p += last;
        while (!last) {
            const Got got = value(p, step, depth + 1);
            if (BASE_UNLIKELY(!got.p))
                return got;
            push(got.v);
            p = after(got.p, u']', last);
            if (BASE_UNLIKELY(!p))
                return {};
        }
        if (BASE_UNLIKELY(p == end && depth))
            return {};
        return {p, toJSValue(madeArray(base))};
    }
    [[gnu::noinline]] Got object(const Ch* p, VM::JsonStep* step, std::uint32_t depth)
    {
        if (BASE_UNLIKELY(!fits(depth)))
            return {};
        const std::size_t base = std::size_t(top - values);
        std::uint32_t shape = root;
        if (*p <= u' ')
            p = skipped(p);
        bool last = *p == u'}';
        p += last;
        // The object like this one had a name after the last one: when it follows here too, the next shape is known with
        // no lookup.
        for (VM::JsonStep* expected = &vm.jsonSteps[step->child]; !last; expected = &vm.jsonSteps[step->next]) {
            if (*p != u'"') {
                p = skipped(p);
                if (BASE_UNLIKELY(*p != u'"'))
                    return {};
            }
            ++p;
            if (BASE_LIKELY(followsClose(*expected, shape, p))) {
                step = expected;
                shape = step->to;
                p += step->length + 2;
            } else {
                const Named to = name(p, shape, step);
                if (BASE_UNLIKELY(!to.p))
                    return {};
                if (BASE_UNLIKELY(!to.step))
                    return slowObject(p, toJSValue(madeObject(shape, base)), step, depth);
                step = to.step;
                shape = to.shape;
                p = to.p;
            }
            const Got got = value(p, step, depth + 1);
            if (BASE_UNLIKELY(!got.p))
                return got;
            push(got.v);
            p = after(got.p, u'}', last);
            if (BASE_UNLIKELY(!p))
                return {};
        }
        if (BASE_UNLIKELY(p == end && depth))
            return {};
        return {p, toJSValue(madeObject(shape, base))};
    }
    /// The rest of an object one of whose names no shape takes: from that name on, past its first quote. `o` has what came
    /// before it.
    [[gnu::noinline]] Got slowObject(const Ch* p, JSValue o, VM::JsonStep* step, std::uint32_t depth)
    {
        for (bool last = false; !last;) {
            String name;
            bool plain;
            if (!nameText(p, name, plain) || (literal && name == u"__proto__"))
                return {};
            p = pastColon(p);
            if (!p)
                return {};
            const Got got = value(p, step, depth + 1);
            if (!got.p)
                return got;
            const Key key = vm.internKey(StringView(name));
            defineOwn(vm, asObject(o), key, got.v, attr::kDefault);
            detail::decRef(key);
            forgetTexts();  // (a name met twice lets go of its first value)
            p = after(got.p, u'}', last);
            if (!p)
                return {};
            if (!last) {
                p = skipped(p);
                if (*p++ != u'"')
                    return {};
            }
        }
        if (p == end && depth)
            return {};
        return {p, o};
    }

    /// The value of the text up to `*stop` (the whole of it when null): owned, or a hole when it is not for here.
    JSValue read(const Ch* p, const Ch** stop)
    {
        while (end > begin && blank(end[-1]))
            --end;
        // What is outside an array or an object is seldom worth a short way. So the text ends with a bracket: where the
        // cursor is at a character that is not the one that closes the first level, there is another one after it.
        if (end == begin || (end[-1] != u'}' && end[-1] != u']'))
            return JSValue::hole();
        p = skipped(p);
        if (*p != u'{' && *p != u'[')
            return JSValue::hole();
        root = vm.rootShapeFor(vm.protos.object, kJsonAux)->id;
        const Got got = value(p, &outer, 0);
        if (!got.p || (!stop && got.p != end))
            return JSValue::hole();
        if (stop)
            *stop = got.p;
        return got.v;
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
    static constexpr std::size_t kInline = 4096;
    explicit JsonFastWriter(VM& vm, Key toJson) : vm(vm), toJson(toJson), oneRealm(vm.realms_.empty()) {}
    ~JsonFastWriter()
    {
        if (data != small)
            PoolAlloc<std::uint8_t>().deallocate(data, cap);
    }
    VM& vm;
    const Key toJson;
    const bool oneRealm;
    std::uint8_t* data = small;  ///< the text; a short one needs no buffer
    std::size_t cap = kInline;
    std::uint8_t* to = nullptr;  ///< its end, when it is whole
    std::uint8_t* limit = small + kInline - kSlack;  ///< `kSlack` before the end of the room; the text may go past it
    std::uint32_t cleanArray = 0;  ///< a shape of arrays with no `toJSON`
    JSObject* objects[kMaxDepth];  ///< those being written, the outermost first
    std::uint8_t small[kInline];

    // The cursor is a value that these take and give back, so that it can stay in a register. An object is a call of
    // `plain`, an array one of `array`: what they keep past a value in it is then in registers too.

    /// Room for `more` bytes at `p`.
    [[gnu::noinline]] std::uint8_t* grow(std::uint8_t* p, std::size_t more)
    {
        const std::size_t used = std::size_t(p - data);
        if (used > ContextImpl::kMaxStringLength)
            throw JsonTooLong();
        std::size_t room = std::max(used + more + kSlack, 2 * cap);
        // A large text goes on in a new block of 2 MiB, which is one page fault: the block grown in place has one for each 4 KiB.
        const bool huge = cap >= (std::size_t(512) << 10) && room < (std::size_t(2) << 20);
        if (huge)
            room = std::size_t(2) << 20;
        std::uint8_t* d = data != small && !huge ? static_cast<std::uint8_t*>(payload_cache::regrow(data, cap, room)) : nullptr;
        if (!d) {
            d = PoolAlloc<std::uint8_t>().allocate(room);
            std::memcpy(d, data, used);
            if (data != small)
                PoolAlloc<std::uint8_t>().deallocate(data, cap);
        }
        data = d;
        cap = room;
        limit = d + room - kSlack;
        return d + used;
    }
    [[gnu::always_inline]] static std::uint8_t* int32(std::uint8_t* p, std::int32_t n) noexcept
    {
        if (std::uint32_t(n) < 10) {
            *p = std::uint8_t('0' + n);
            return p + 1;
        }
        *p = '-';
        return decimal::writeWhole(p + (n < 0), n < 0 ? 0u - std::uint32_t(n) : std::uint32_t(n));
    }
    /// A number that is no int32 (room for `decimal::kFractionRoom` is there).
    static std::uint8_t* number(std::uint8_t* p, double d) noexcept
    {
        const double a = std::fabs(d);
        if (BASE_UNLIKELY(!(a >= 1e-6 && a < 9007199254740992.0)))
            return other(p, d);
        const std::uint64_t whole = std::uint64_t(a);
        if (BASE_UNLIKELY(a == double(whole)))
            return other(p, d);
        *p = '-';
        return decimal::writeFraction(p + (d < 0), a, whole);
    }
    [[gnu::noinline]] static std::uint8_t* other(std::uint8_t* p, double d) noexcept
    {
        if (!std::isfinite(d)) {
            std::memcpy(p, "null", 4);
            return p + 4;
        }
        char16_t text[script::internal::kMaxNumberText];
        const std::size_t n = script::internal::formatNumber(d, text);
        for (std::size_t i = 0; i < n; ++i)
            *p++ = std::uint8_t(text[i]);
        return p;
    }
    /// The `n` units at `s` as bytes at `p`; false when one is past 255 or has an escape.
    template <class U>
    [[gnu::always_inline]] static bool copy(std::uint8_t* p, const U* s, std::size_t n) noexcept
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
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SCRIPT_JSON_CHECKED_READS 1
#endif
#endif
#if !defined(__SANITIZE_ADDRESS__) && !defined(SCRIPT_JSON_CHECKED_READS)
        // (In one page with the unit before them: an empty string can end at the end of the memory there is.)
        if (BASE_LIKELY(((reinterpret_cast<std::uintptr_t>(at) - 2) & 4095) <= 4096 - 18))
            return vld1q_u16(at);
#endif
        return eightByOne(at, n);
    }
    /// (Not in line: an array on the stack is a stack check at the end of the function, and that is one for each object.)
    [[gnu::noinline]] static uint16x8_t eightByOne(const std::uint16_t* at, std::size_t n) noexcept
    {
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
    /// The units at `s`, of `cell`, in quotes; null when one is past 255. (Room for `kShort` of them is there.) `kKnown`:
    /// `cell` has `kPlainJson`.
    template <bool kKnown = false, class U>
    [[gnu::always_inline]] std::uint8_t* quote(std::uint8_t* p, StringCell* cell, const U* s)
    {
        const std::size_t n = cell->length;
        if (BASE_UNLIKELY(n > kShort && limit - p < std::ptrdiff_t(n)))
            p = grow(p, n);
        *p = '"';
#if defined(__aarch64__)
        bool clean = true;
        if constexpr (sizeof(U) == 2) {
            const auto* at = reinterpret_cast<const std::uint16_t*>(s);
            if (n >= 8) {
                [[maybe_unused]] uint8x16_t odd = vdupq_n_u8(0);
                std::size_t i = 0;
                for (; i + 16 <= n; i += 16) {
                    const uint16x8_t a = vld1q_u16(at + i), b = vld1q_u16(at + i + 8);
                    vst1q_u8(p + 1 + i, bytesOf(a, b));
                    if constexpr (!kKnown)
                        odd = vorrq_u8(odd, oddUnits(a, b));
                }
                if (i < n) {
                    // Fewer than 16: eight from where the blocks end, and the eight that end the text.
                    const std::size_t k = i + 8 <= n ? i : n - 8;
                    const uint16x8_t a = vld1q_u16(at + k), b = vld1q_u16(at + n - 8);
                    vst1_u8(p + 1 + k, vget_low_u8(bytesOf(a, b)));
                    vst1_u8(p + 1 + n - 8, vget_high_u8(bytesOf(a, b)));
                    if constexpr (!kKnown)
                        odd = vorrq_u8(odd, oddUnits(a, b));
                }
                if constexpr (!kKnown)
                    clean = !vmaxvq_u32(vreinterpretq_u32_u8(odd));
            } else {
                const uint16x8_t a = eightAt(at, n);
                vst1_u8(p + 1, vmovn_u16(a));
                if constexpr (!kKnown) {
                    const uint16x8_t odd = vorrq_u16(vorrq_u16(vcgtq_u16(vsubq_u16(a, vdupq_n_u16(0x20)), vdupq_n_u16(0xDF)), vceqq_u16(a, vdupq_n_u16('"'))),
                                                     vceqq_u16(a, vdupq_n_u16('\\')));
                    const std::uint64_t each = vget_lane_u64(vreinterpret_u64_u8(vmovn_u16(odd)), 0);
                    clean = !(each & ((std::uint64_t(1) << n * 8) - 1));
                }
            }
        } else if constexpr (kKnown) {
            std::memcpy(p + 1, s, n);
        } else if (n >= 16) {
            uint8x16_t odd = vdupq_n_u8(0);
            for (std::size_t i = 0;; i = std::min(i + 16, n - 16)) {
                const uint8x16_t c = vld1q_u8(s + i);
                vst1q_u8(p + 1 + i, c);
                odd = vorrq_u8(odd, oddBytes(c));
                if (i == n - 16)
                    break;
            }
            clean = !vmaxvq_u32(vreinterpretq_u32_u8(odd));
        } else {
            clean = copy(p + 1, s, n);
        }
#else
        bool clean = true;
        if constexpr (sizeof(U) == 1 && kKnown)
            std::memcpy(p + 1, s, n);
        else
            clean = copy(p + 1, s, n);
#endif
        if (BASE_UNLIKELY(!clean))
            return escaped(p, s, n);
        if (BASE_UNLIKELY(!kKnown && cell->traced() &&
                          !(cell->bits & (StringCell::kRope | StringCell::kSlice | StringCell::kAppendable | StringCell::kSole)) &&
                          !cell->readsHost()))
            cell->bits |= StringCell::kPlainJson;
        p[n + 1] = '"';
        return p + n + 2;
    }
    template <class U>
    [[gnu::noinline]] std::uint8_t* escaped(std::uint8_t* p, const U* s, std::size_t n)
    {
        if (BASE_UNLIKELY(limit - p < std::ptrdiff_t(n * 6)))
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
    /// The value `v` that is not undefined, no int32 and no object; null when it is not for here. (Room for `kShort` bytes
    /// is there.)
    [[gnu::always_inline]] std::uint8_t* leaf(std::uint8_t* p, JSValue v)
    {
        if (isString(v)) {
            StringCell* cell = asString(v);
            const Char* units = reinterpret_cast<const Char*>(cell + 1);
            if (BASE_UNLIKELY(cell->bits & StringCell::kOutOfLine)) {
                if (const std::uint8_t* bytes = cell->latin1())
                    return (cell->bits & StringCell::kPlainJson) ? quote<true>(p, cell, bytes) : quote(p, cell, bytes);
                units = cell->text().data();
            }
            if (cell->bits & StringCell::kPlainJson)
                return quote<true>(p, cell, units);
            return quote(p, cell, units);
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
        if (BASE_LIKELY(o->h.shape == cleanArray))
            return true;
        const Shape* shape = o->shapeOf(vm);
        if (shape->isDictionary() || shape->proto != vm.protos.array || const_cast<Shape*>(shape)->indexOf(toJson) >= 0)
            return false;
        cleanArray = o->h.shape;
        return true;
    }
    /// The names of `o`, a plain object at `depth` whose shape has none kept; null when it is not for here.
    [[gnu::noinline]] const VM::JsonShapeKeys* learn(JSObject* o, std::uint32_t depth)
    {
        if (o->isDictionary(vm))
            return nullptr;
        // (They may take the place of others, but not of those of an object being written.)
        const auto hold = [&](int by) {
            for (std::uint32_t i = 0; i < depth; ++i)
                if (objects[i]->cls() == ObjClass::Plain)
                    jsonKeysOf(vm, objects[i]->h.shape)->busy += by;
        };
        hold(1);
        const VM::JsonShapeKeys* const keys = jsonLearnKeys(vm, o, toJson);  // (no script runs)
        hold(-1);
        return keys;
    }
    /// Whether `o` may be written at `depth`, a multiple of 8. A cycle comes back, at one of those, to the object at the last
    /// power of two before it, or it is as deep as `kMaxDepth` (the long way throws for it).
    [[gnu::noinline]] bool fits(JSObject* o, std::uint32_t depth) const
    {
        const std::uint32_t power = depth ? 1u << (31 - __builtin_clz(depth)) : 0;
        return depth == power ? !nativeStackLow(2 * kStackReserve) : depth < kMaxDepth && objects[power] != o;
    }
    /// A value that is not undefined, in an object or an array at `depth` - 1; null when it is not for here.
    [[gnu::always_inline]] std::uint8_t* value(std::uint8_t* p, JSValue v, std::uint32_t depth)
    {
        if (v.isInt32())
            return int32(p, v.asInt32());
        if (!isObject(v))
            return leaf(p, v);
        JSObject* const o = asObject(v);
        return o->cls() == ObjClass::Plain ? plain(p, o, depth) : o->cls() == ObjClass::Array ? array(p, o, depth) : nullptr;
    }
    // What goes in front of an element or a property is a comma, but for the first one: the bracket.
    [[gnu::noinline]] std::uint8_t* array(std::uint8_t* p, JSObject* o, std::uint32_t depth)
    {
        if (BASE_UNLIKELY(!plainArray(o) || (depth % 8 == 0 && !fits(o, depth))))
            return nullptr;
        objects[depth] = o;
        std::uint8_t before = '[';
        auto* const a = static_cast<JSArray*>(o);
        for (std::uint32_t i = 0; i < a->length; ++i) {
            if (BASE_UNLIKELY(p >= limit))
                p = grow(p, 1);
            *p++ = before;
            before = ',';
            const JSValue v = a->get(i);
            p = value(p, v.isUndefined() ? JSValue::null() : v, depth + 1);
            if (BASE_UNLIKELY(!p))
                return nullptr;
        }
        return close(p, before, ']');
    }
    [[gnu::noinline]] std::uint8_t* plain(std::uint8_t* p, JSObject* o, std::uint32_t depth)
    {
        const VM::JsonShapeKeys* keys = jsonKeysOf(vm, o->h.shape);
        if (BASE_UNLIKELY(!keys))
            keys = learn(o, depth);
        // (An object that compiled code watches has a `Rare` with nothing of its own in it.)
        const Rare* const rare = o->rare();
        if (BASE_UNLIKELY(!keys || !keys->bytewise || (rare && (rare->dict || rare->ext)) || (depth % 8 == 0 && !fits(o, depth)) ||
            (!oneRealm && o->proto(vm) != vm.protos.object)))
            return nullptr;
        objects[depth] = o;
        std::uint8_t before = '{';
        const VM::JsonShapeKeys::Name* name = keys->written.data();
        const VM::JsonShapeKeys::Name* const end = name + keys->written.size();
        for (; name < end; ++name) {
            const std::int32_t at = name->at;
            const JSValue v = at >= 0 ? *reinterpret_cast<const JSValue*>(reinterpret_cast<const char*>(o) + at) : o->slots[~at];
            if (BASE_UNLIKELY(v.isUndefined()))
                continue;
            const std::size_t n = name->length;
            if (BASE_UNLIKELY(limit - p < std::ptrdiff_t(n)))
                p = grow(p, n);
            std::memcpy(p, name->start, 16);
            for (std::size_t k = 16; k < n; k += 16)
                std::memcpy(p + k, keys->bytes.data() + name->from + k, 16);
            *p = before;
            before = ',';
            p = value(p + n, v, depth + 1);
            if (BASE_UNLIKELY(!p))
                return nullptr;
        }
        return close(p, before, '}');
    }
    [[gnu::always_inline]] std::uint8_t* close(std::uint8_t* p, std::uint8_t before, char bracket)
    {
        if (BASE_UNLIKELY(p >= limit))
            p = grow(p, 1);
        if (BASE_UNLIKELY(before != ','))
            *p++ = before;
        *p++ = std::uint8_t(bracket);
        return p;
    }
    /// Write `root`; false when it is not for here.
    bool write(JSValue root)
    {
        to = value(vm.jsonRoom > kInline ? grow(data, vm.jsonRoom) : data, root, 0);
        return to;
    }
    /// What is written, as a string.
    JSValue text()
    {
        const std::size_t n = std::size_t(to - data);
        // (The whole block that this text stays in: the next one takes the one of a text that died.)
        vm.jsonRoom = n >= 4096 && n <= (std::size_t(16) << 20) ? payload_cache::blockBytes(n + kSlack) - kSlack : 0;
        if (n < ContextImpl::kLatin1Length) {
            if (n <= 1) {
                const char16_t one = n ? char16_t(*data) : 0;
                return makeString(vm, StringView(&one, n));
            }
            StringCell* cell = vm.ctx.newStringUnset(n);
            JsonFastReader<std::uint8_t>::widen(cell->mutableChars(), data, n);
            return fromValue(vm, detail::Access::adopt(Type::String, asCell(cell)));
        }
        if (n > ContextImpl::kMaxStringLength)
            throw JsonTooLong();
        // The buffer becomes the string's when its block is the one a buffer of `n` has. (As `ContextImpl::newStringLatin1`,
        // with a buffer that is there. A string's smaller buffers are in the traced heap.)
        if (void* whole = data != small && n > TraceHeap::kMaxSmall ? payload_cache::regrow(data, cap, n) : nullptr) {
            data = static_cast<std::uint8_t*>(whole);
            cap = n;
            vm.ctx.reserve(n);
            StringCell* cell = vm.ctx.newCellSized<StringCell>(StringCell::kRopeBytes, StringCell::Latin1{}, nullptr, 0u);
            vm.ctx.owners.push_back(asCell(cell));
            *reinterpret_cast<void**>(cell + 1) = data;
            cell->length = std::uint32_t(n);
            vm.ctx.charge(n);
            data = small;
            return fromValue(vm, detail::Access::adopt(Type::String, asCell(cell)));
        }
        StringCell* cell = vm.ctx.newStringLatin1(n);
        std::memcpy(const_cast<std::uint8_t*>(cell->latin1()), data, n);
        return fromValue(vm, detail::Access::adopt(Type::String, asCell(cell)));
    }
    /// Write what was serialized directly to `sink` as UTF-8 without allocating a `StringCell`.
    JSValue toSink(VM::JsonSink& sink)
    {
        const std::size_t n = std::size_t(to - data);
        vm.jsonRoom = n >= 4096 && n <= (std::size_t(16) << 20) ? payload_cache::blockBytes(n + kSlack) - kSlack : 0;
        if (!n)
            return JSValue::undefined();
        std::size_t start = 0;
        for (std::size_t k = 0; k < n; ++k) {
            const std::uint8_t u = data[k];
            if (BASE_LIKELY(u < 0x80))
                continue;
            if (k > start)
                sink.write(sink.context, reinterpret_cast<const char*>(data + start), k - start);
            const char utf8[2] = {char(0xC0 | (u >> 6)), char(0x80 | (u & 0x3F))};
            sink.write(sink.context, utf8, 2);
            start = k + 1;
        }
        if (start < n)
            sink.write(sink.context, reinterpret_cast<const char*>(data + start), n - start);
        return JSValue::undefined();
    }
};

JSValue jsonStringifyFast(VM& vm, JSValue v)
{
    if (!vm.jsonToJson)
        vm.jsonToJson = vm.internKey(std::string_view("toJSON"));
    if (!JsonWriter::protosClean(vm, vm.jsonToJson))
        return JSValue::hole();
    JsonFastWriter writer{vm, vm.jsonToJson};
    try {
        if (!writer.write(v))
            return JSValue::hole();
        if (VM::JsonSink* const sink = std::exchange(vm.jsonSink, nullptr))
            return writer.toSink(*sink);
        return writer.text();
    } catch (const JsonTooLong&) {
        return vm.throwError(ErrorCode::RangeError, "Invalid string length");
    }
}

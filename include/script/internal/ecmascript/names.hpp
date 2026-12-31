// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The names of a program: one object for each text, so that the parser and the compiler compare names by address.
#pragma once

#include "base/hash.hpp"
#include "script/internal/common.hpp"

#include <cstdint>
#include <cstring>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

namespace script {
namespace internal {
namespace ecmascript {

enum class Tok : std::uint8_t;
/// Maps an identifier to its keyword token, or `Tok::Identifier`.
Tok keywordOf(StringView word) noexcept;

struct Name
{
    explicit Name(String t = {}) : text(std::move(t)) {}
    /// A long string constant in ASCII: the bytes of the source, which are made units when somebody asks (`NameRef::str`).
    explicit Name(std::string_view source) : bytes(source) {}
    String text;
    std::string_view bytes;
    std::uint64_t head = 0;      ///< the first eight characters, a byte each, of a name in ASCII
    std::uint32_t hash = 0;
    std::uint32_t mark = 0;      ///< the last list that took it (`NameTable::unique`)
    std::uint32_t decl = 0;      ///< for `PreParser`: its innermost declaration
    std::uint32_t atomOf = 0;    ///< for the compiler: the function it has `atom` in
    std::uint16_t atom = 0;
    Tok keyword{};               ///< of a name in a table: the word it is, `Tok::Identifier` for no keyword
    bool ascii = false;
    bool only = false;           ///< in a `NameTable`: no other name there has this text
};
using Names = Vec<Name*>;

class NameTable
{
public:
    NameTable() = default;
    NameTable(const NameTable&) = delete;
    NameTable& operator=(const NameTable&) = delete;

    /// The one `Name` of this text. It stays where it is.
    Name* name(StringView text);
    /// The same of the `size` bytes at `text`, all ASCII. `end` is where the memory that may be read ends.
    Name* ascii(const char* text, std::size_t size, const char* end)
    {
        const std::uint64_t head = headOf(text, size, end);
        const std::uint32_t hash = hashOf(text, size, head);
        for (std::size_t i = hash;; ++i) {
            const Slot& s = slots_[i & (slots_.size() - 1)];
            if (!s.name)
                return add(String(text, text + size), hash, head, true);
            if (s.hash == hash && s.name->head == head && s.name->text.size() == size && s.name->ascii &&
                (size <= 8 || sameTail(s.name->text, text)))
                return s.name;
        }
    }
    /// Leaves each name of `list` from `from` on once, and none of `gone`.
    void unique(Names& list, const Names& gone, std::size_t from = 0);
    std::uint32_t newMark() noexcept { return ++mark_; }

private:
    struct Slot
    {
        Name* name = nullptr;
        std::uint32_t hash = 0;
    };
    static std::uint64_t headOf(const char* text, std::size_t size, const char* end) noexcept
    {
        std::uint64_t w = 0;
        if (size >= 8) {
            std::memcpy(&w, text, 8);
        } else if (end - text >= 8) {
            std::memcpy(&w, text, 8);
            w &= (std::uint64_t(1) << (size * 8)) - 1;
        } else {
            std::memcpy(&w, text, size);
        }
        return w;
    }
    static std::uint32_t hashOf(const char* text, std::size_t size, std::uint64_t head) noexcept
    {
        std::uint64_t h = (head ^ size) * base::kGoldenRatio64;
        for (std::size_t i = 8; i < size; i += 8) {
            std::uint64_t w;
            std::memcpy(&w, text + (i + 8 <= size ? i : size - 8), 8);
            h = (h ^ (h >> 32) ^ w) * base::kGoldenRatio64;
        }
        return std::uint32_t(h >> 32);
    }
    static bool sameTail(const String& name, const char* text) noexcept
    {
        const Char* const a = name.data();
        for (std::size_t i = 8; i < name.size(); ++i)
            if (a[i] != static_cast<unsigned char>(text[i]))
                return false;
        return true;
    }
    Name* add(String text, std::uint32_t hash, std::uint64_t head, bool ascii);

    std::deque<Name, PoolAlloc<Name>> names_;
    Vec<Slot> slots_{64};  ///< a power of two of them
    std::uint32_t mark_ = 0;

public:
    Name* const arguments = name(StringView(u"arguments"));
    Name* const eval = name(StringView(u"eval"));
    Name* const self = name(StringView(u"this"));
    Name* const all = name(StringView(u"%all"));
    Name* const newTarget = name(StringView(u"%newtarget"));
    Name* const proto = name(StringView(u"__proto__"));
};

}  // namespace ecmascript
}  // namespace internal
}  // namespace script

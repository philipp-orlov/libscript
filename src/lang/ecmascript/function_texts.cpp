// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "script/internal/ecmascript/function_texts.hpp"

#include <algorithm>
#include <cstring>
#include <functional>
#include <utility>

namespace script {
namespace internal {
namespace ecmascript {

MentionedName* NameTable::name(StringView text)
{
    if (names_.size() * 2 >= slots_.size()) {
        std::vector<MentionedName*> old(slots_.empty() ? 64 : slots_.size() * 4);
        old.swap(slots_);
        for (MentionedName* n : old)
            if (n) {
                std::size_t i = std::hash<StringView>()(n->text);
                while (slots_[i & (slots_.size() - 1)])
                    ++i;
                slots_[i & (slots_.size() - 1)] = n;
            }
    }
    for (std::size_t i = std::hash<StringView>()(text);; ++i) {
        MentionedName*& slot = slots_[i & (slots_.size() - 1)];
        if (!slot) {
            names_.push_back(MentionedName{String(text)});
            return slot = &names_.back();
        }
        if (slot->text == text)
            return slot;
    }
}

void NameTable::unique(MentionedNames& list, const std::vector<String>& gone, std::size_t from)
{
    ++mark_;
    for (const String& text : gone)
        name(text)->mark = mark_;
    list.erase(std::remove_if(list.begin() + std::ptrdiff_t(from), list.end(),
                              [&](MentionedName* n) { return std::exchange(n->mark, mark_) == mark_; }),
               list.end());
}

std::uint64_t FunctionTexts::hashOf(std::string_view text) noexcept
{
    std::uint64_t h = 0;
    for (std::size_t i = 0; i < kHashed; i += 8) {
        std::uint64_t w;
        std::memcpy(&w, text.data() + i, 8);
        h = (h ^ w) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 32;
    }
    return h;
}

void FunctionTexts::begin()
{
    ++program_;
    open_ = true;
    for (auto it = functions_.begin(); it != functions_.end();) {
        auto& list = it->second;
        const std::size_t before = list.size();
        list.erase(std::remove_if(list.begin(), list.end(), [&](const auto& f) { return f->used + kKept < program_; }), list.end());
        count_ -= before - list.size();
        it = list.empty() ? functions_.erase(it) : std::next(it);
    }
    seenBefore_.swap(seen_);
    seen_.assign(kSeenWords, 0);
}

const FunctionText* FunctionTexts::find(std::string_view rest, bool isDeclaration)
{
    if (!count_ || rest.size() < kFunctionBytes)
        return nullptr;
    const auto it = functions_.find(hashOf(rest));
    if (it == functions_.end())
        return nullptr;
    for (const auto& f : it->second)
        if (f->isDeclaration == isDeclaration && f->size <= rest.size() && std::memcmp(f->text().data(), rest.data(), f->size) == 0) {
            f->used = program_;
            return f.get();
        }
    return nullptr;
}

bool FunctionTexts::wanted(std::string_view text)
{
    if (!open_ || text.size() < kFunctionBytes)
        return false;
    const std::uint64_t h = hashOf(text);
    const std::size_t word = (h >> 6) % kSeenWords;
    const std::uint64_t bit = std::uint64_t(1) << (h & 63);
    seen_[word] |= bit;
    if (seenBefore_.empty() || !(seenBefore_[word] & bit) || count_ >= kMost)
        return false;
    const auto it = functions_.find(h);
    return it == functions_.end() || it->second.size() < kAlike;
}

void FunctionTexts::add(std::unique_ptr<FunctionText> function)
{
    function->used = program_;
    functions_[hashOf(function->text())].push_back(std::move(function));
    ++count_;
}

}  // namespace ecmascript
}  // namespace internal
}  // namespace script

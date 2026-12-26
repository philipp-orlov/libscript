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
    for (auto p = programs_.begin(); p != programs_.end();) {
        if (p->used + kKept >= program_) {
            ++p;
            continue;
        }
        if (p->listed)
            for (auto it = functions_.begin(); it != functions_.end();) {
                auto& list = it->second;
                const std::size_t before = list.size();
                list.erase(std::remove_if(list.begin(), list.end(), [&](const Known& k) { return k.program == &*p; }), list.end());
                count_ -= before - list.size();
                it = list.empty() ? functions_.erase(it) : std::next(it);
            }
        p = programs_.erase(p);
    }
    for (Program& p : programs_)
        if (!p.listed)
            list(p);
}

void FunctionTexts::list(Program& program)
{
    program.listed = true;
    for (const auto& [start, f] : program.functions->functions) {
        if (f.isArrow || f.size < kKnownBytes || count_ >= kMost)
            continue;
        auto& list = functions_[hashOf(program.source->substr(start))];
        if (list.size() < kAlike) {
            list.push_back(Known{&f, &program});
            ++count_;
        }
    }
}

const FunctionSummary* FunctionTexts::find(std::string_view rest, bool isDeclaration)
{
    if (!count_ || rest.size() < kKnownBytes)
        return nullptr;
    const auto it = functions_.find(hashOf(rest));
    if (it == functions_.end())
        return nullptr;
    for (const Known& k : it->second) {
        const FunctionSummary& f = *k.function;
        if (f.isDeclaration == isDeclaration && f.size <= rest.size() && std::memcmp(k.program->source->data() + f.start, rest.data(), f.size) == 0) {
            k.program->used = lastFound_ = program_;
            return &f;
        }
    }
    return nullptr;
}

void FunctionTexts::keep(std::shared_ptr<const std::string_view> source, std::shared_ptr<const ProgramFunctions> functions)
{
    if (source && functions && !functions->functions.empty())
        programs_.push_back(Program{std::move(source), std::move(functions), program_});
}

}  // namespace ecmascript
}  // namespace internal
}  // namespace script

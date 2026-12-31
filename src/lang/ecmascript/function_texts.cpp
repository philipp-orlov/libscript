// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "base/hash.hpp"
#include "script/internal/ecmascript/function_texts.hpp"

#include <algorithm>
#include <cstring>
#include <functional>
#include <utility>

namespace script {
namespace internal {
namespace ecmascript {

std::uint64_t FunctionTexts::hashOf(std::string_view text) noexcept
{
    std::uint64_t h = 0;
    for (std::size_t i = 0; i < kHashed; i += 8) {
        std::uint64_t w;
        std::memcpy(&w, text.data() + i, 8);
        h = (h ^ w) * base::kGoldenRatio64;
        h ^= h >> 32;
    }
    return h;
}

std::list<FunctionTexts::Program>::iterator FunctionTexts::drop(std::list<Program>::iterator p) noexcept
{
    if (p->listed)
        for (auto it = functions_.begin(); it != functions_.end();) {
            auto& list = it->second;
            const std::size_t before = list.size();
            list.erase(std::remove_if(list.begin(), list.end(), [&](const Known& k) { return k.program == &*p; }), list.end());
            count_ -= before - list.size();
            it = list.empty() ? functions_.erase(it) : std::next(it);
        }
    retainedBytes_ -= p->source->size();
    return programs_.erase(p);
}

void FunctionTexts::clear() noexcept
{
    functions_.clear();
    programs_.clear();
    count_ = 0;
    retainedBytes_ = 0;
}

void FunctionTexts::begin(std::size_t bytes)
{
    ++program_;
    idle_ = 0;
    late_ = bytes >= kLateBytes;
    for (auto p = programs_.begin(); p != programs_.end();)
        p = p->used + kKept >= program_ ? std::next(p) : drop(p);
    for (Program& p : programs_)
        if (!p.listed)
            list(p);
}

void FunctionTexts::list(Program& program)
{
    program.listed = true;
    for (const auto& [start, f] : program.functions->functions) {
        if (f.isArrow || f.isMethod || f.known || f.size < kFunctionBytes || count_ >= kMost)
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
    if (!count_ || rest.size() < kFunctionBytes)
        return nullptr;
    const auto it = functions_.find(hashOf(rest));
    if (it == functions_.end())
        return nullptr;
    for (const Known& k : it->second) {
        const FunctionSummary& f = *k.function;
        if (f.isDeclaration == isDeclaration && (late_ || f.checked) && f.size <= rest.size() &&
            std::memcmp(k.program->source->data() + f.start, rest.data(), f.size) == 0) {
            k.program->used = program_;
            return &f;
        }
    }
    return nullptr;
}

void FunctionTexts::keep(std::shared_ptr<const std::string_view> source, std::shared_ptr<const ProgramFunctions> functions)
{
    if (!source || !functions || functions->functions.empty() || source->size() > kMaxSourceBytes)
        return;
    retainedBytes_ += source->size();
    programs_.push_back(Program{std::move(source), std::move(functions), program_});
    // (The oldest go first; not while an outer parse may hold what `find` gave from them.)
    while (retainedBytes_ > kMaxSourceBytes && programs_.size() > 1 && users_ <= 1)
        drop(programs_.begin());
}

}  // namespace ecmascript
}  // namespace internal
}  // namespace script

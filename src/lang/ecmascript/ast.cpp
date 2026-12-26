// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Where syntax trees live, and the names in them.
#include "script/internal/ecmascript/ast.hpp"

#include "script/internal/common.hpp"

#include <algorithm>
#include <cstdint>
#include <new>

namespace script {
namespace internal {
namespace ecmascript {

// ---------------------------------------------------------------- names ---

Name* NameTable::add(String text, std::uint32_t hash, std::uint64_t head, bool ascii)
{
    if ((names_.size() + 1) * 2 > slots_.size()) {
        std::vector<Slot> old(slots_.size() * 4);
        old.swap(slots_);
        for (const Slot& s : old)
            if (s.name) {
                std::size_t i = s.hash;
                while (slots_[i & (slots_.size() - 1)].name)
                    ++i;
                slots_[i & (slots_.size() - 1)] = s;
            }
    }
    Name& n = names_.emplace_back(std::move(text));
    n.hash = hash;
    n.head = head;
    n.ascii = ascii;
    n.only = true;
    n.keyword = ascii ? keywordOf(n.text) : Tok::Identifier;
    std::size_t i = hash;
    while (slots_[i & (slots_.size() - 1)].name)
        ++i;
    slots_[i & (slots_.size() - 1)] = {&n, hash};
    return &n;
}

Name* NameTable::name(StringView text)
{
    const auto isAscii = [](Char c) { return c < 0x80; };
    if (std::all_of(text.begin(), text.end(), isAscii)) {
        char narrow[64];
        if (text.size() <= sizeof(narrow)) {
            std::copy(text.begin(), text.end(), narrow);
            return ascii(narrow, text.size(), narrow + sizeof(narrow));
        }
        const std::string all(text.begin(), text.end());
        return ascii(all.data(), all.size(), all.data() + all.size());
    }
    const auto hash = std::uint32_t(std::hash<StringView>()(text));
    for (std::size_t i = hash;; ++i) {
        const Slot& s = slots_[i & (slots_.size() - 1)];
        if (!s.name)
            return add(String(text), hash, 0, false);
        if (s.hash == hash && s.name->text == text)
            return s.name;
    }
}

void NameTable::unique(Names& list, const Names& gone, std::size_t from)
{
    ++mark_;
    for (Name* n : gone)
        n->mark = mark_;
    list.erase(std::remove_if(list.begin() + std::ptrdiff_t(from), list.end(),
                              [&](Name* n) { return std::exchange(n->mark, mark_) == mark_; }),
               list.end());
}

const String& NameRef::none() noexcept
{
    static const String empty;
    return empty;
}

// ---------------------------------------------------------------- trees ---

namespace {

/// A block is a mapping of the compilers' pool, not memory of the general allocator: the tree of a large program goes back
/// to the pool whole, and the pool gives idle mappings back to the system.
constexpr std::size_t kBlockBytes = std::size_t(128) << 10;

/// The blocks of a large tree (`TreeMemory::large`): large enough for the system's huge pages, so that a tree of
/// hundreds of megabytes takes a page fault for each 2 MiB and not for each 4 KiB (a third of the time to parse a
/// source of 9 MB went to those faults). A block does not start on a boundary of 2 MiB, and a huge page does: the objects
/// are carved only from the part between the block's first such boundary and its last (6 MiB or more of the 8).
constexpr std::size_t kLargeBytes = std::size_t(8) << 20;
constexpr std::size_t kHugePage = std::size_t(2) << 20;

/// The freed blocks a thread keeps for its next trees: the memory of the last small compiles, which has its pages already.
struct Spare
{
    static constexpr std::size_t kMost = 4;
    mem::SizeClassPool::Block blocks[kMost];
    std::size_t count = 0;
    ~Spare()
    {
        while (count)
            compilePool().release(blocks[--count]);
    }
};
thread_local Spare t_spare;

/// (For the sanitizer: memory that no object has.)
void unused([[maybe_unused]] char* from, [[maybe_unused]] char* to) noexcept
{
#if defined(__SANITIZE_ADDRESS__)
    __asan_poison_memory_region(from, std::size_t(to - from));
#endif
}

}  // namespace

TreeMemory::TreeMemory(NameTable* names)
    : own_(names ? nullptr : std::make_unique<NameTable>()), names_(names ? names : own_.get()), outer_(newest())
{
    newest() = this;
}

TreeMemory::~TreeMemory()
{
    rewind(Mark{nullptr, nullptr, nullptr});
    newest() = outer_;
}

void TreeMemory::more(std::size_t bytes)
{
    mem::SizeClassPool::Block raw;
    const std::size_t least = bytes + sizeof(Block);
    if (large_ && least <= kLargeBytes - 2 * kHugePage)
        raw = compilePool().acquire(kLargeBytes);  // throws std::bad_alloc
    else if (Spare& s = t_spare; s.count && s.blocks[s.count - 1].capacity >= least)
        raw = s.blocks[--s.count];
    else
        raw = compilePool().acquire(std::max(least, kBlockBytes));
    auto* block = ::new (raw.data) Block{block_, raw.capacity};
    block_ = block;
    at_ = static_cast<char*>(raw.data) + sizeof(Block);
    end_ = static_cast<char*>(raw.data) + raw.capacity;
    if (raw.capacity >= kLargeBytes && large_) {
        const auto base = reinterpret_cast<std::uintptr_t>(raw.data);
        const std::uintptr_t first = (base + kHugePage - 1) & ~(kHugePage - 1);
        at_ += std::max(first, base + sizeof(Block)) - (base + sizeof(Block));
        end_ = at_ + (((base + raw.capacity) & ~(kHugePage - 1)) - std::max(first, base + sizeof(Block)));
    }
    unused(at_, end_);
}

void TreeMemory::rewind(const Mark& mark) noexcept
{
    while (owned_ != mark.owned) {
        Owned* const o = owned_;
        owned_ = o->before;
        o->destroy(o);
    }
    while (block_ != mark.block) {
        Block* const b = block_;
        block_ = b->before;
        const std::size_t capacity = b->capacity;
        used(b, capacity);
        const mem::SizeClassPool::Block raw{b, capacity};
        if (Spare& s = t_spare; s.count < Spare::kMost && capacity <= kBlockBytes)
            s.blocks[s.count++] = raw;
        else
            compilePool().release(raw);
        end_ = block_ ? reinterpret_cast<char*>(block_) + block_->capacity : nullptr;
    }
    at_ = mark.at;
    unused(at_, end_);
}

const NodeExtra& Node::noExtra() noexcept
{
    static const NodeExtra none;
    return none;
}

}  // namespace ecmascript
}  // namespace internal
}  // namespace script

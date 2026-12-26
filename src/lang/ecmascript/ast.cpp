// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Where syntax tree nodes live.
#include "script/internal/ecmascript/ast.hpp"

#include "script/internal/common.hpp"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <new>

namespace script {
namespace internal {
namespace ecmascript {

namespace {

/// A block of nodes, carved in order. Each node is preceded by a pointer to its block, which it gives back to when it
/// goes; the block is freed when the last of its nodes has. A block is a mapping of the compilers' pool, not memory of the
/// general allocator: the tree of a large program goes back to the pool whole, and the pool gives idle mappings back to
/// the system. (Blocks from `malloc` left the memory of a large tree free inside the allocator for good.)
struct NodeBlock
{
    static constexpr std::size_t kBytes = std::size_t(128) << 10;
    std::size_t capacity = 0;  ///< what the pool gave, for its release
    /// While the block is carved from, `kCarving` less the nodes deleted; after, the nodes handed out and not yet deleted.
    /// The carver counts what it hands out and settles once, when it moves on. Atomic since a tree may be dropped on
    /// another thread than the one that made it.
    static constexpr std::uint32_t kCarving = std::uint32_t(1) << 30;
    std::atomic<std::uint32_t> live{kCarving};
};

/// The blocks of a large tree (`Node::largeTree`): large enough for the system's huge pages, so that a tree of
/// hundreds of megabytes takes a page fault for each 2 MiB and not for each 4 KiB (a third of the time to parse a
/// source of 9 MB went to those faults). A block does not start on a boundary of 2 MiB, and a huge page does: the nodes
/// are carved only from the part between the block's first such boundary and its last (6 MiB or more of the 8).
constexpr std::size_t kLargeBytes = std::size_t(8) << 20;
constexpr std::size_t kHugePage = std::size_t(2) << 20;
thread_local bool carveLarge = false;

constexpr std::size_t kAlign = alignof(std::max_align_t) > alignof(Node) ? alignof(std::max_align_t) : alignof(Node);
constexpr std::size_t kFirst = (sizeof(NodeBlock) + kAlign - 1) / kAlign * kAlign;
/// A node's slot: the pointer to its block, then the node.
constexpr std::size_t kHeader = (sizeof(NodeBlock*) + alignof(Node) - 1) / alignof(Node) * alignof(Node);
constexpr std::size_t kSlot = (kHeader + sizeof(Node) + alignof(Node) - 1) / alignof(Node) * alignof(Node);
static_assert(kFirst + kSlot <= NodeBlock::kBytes, "a block holds at least one node");

/// One freed block a thread keeps for its next one: the memory of the last small compile, still in the cache.
struct Spare
{
    void* data = nullptr;
    std::size_t capacity = 0;
    ~Spare()
    {
        if (data)
            compilePool().release(mem::SizeClassPool::Block{data, capacity});
    }
};
thread_local Spare spare;

/// `count` nodes of `block` are gone. The last ones free it: to the thread's spare, or (with `keep` false, for a
/// thread that ends) to the pool.
void release(NodeBlock* block, std::uint32_t count = 1, bool keep = true) noexcept
{
    if (block->live.fetch_sub(count, std::memory_order_acq_rel) == count) {
        const std::size_t capacity = block->capacity;
        block->~NodeBlock();
        if (keep && capacity <= NodeBlock::kBytes) {
            Spare& s = spare;
            if (!s.data) {
                s.data = block;
                s.capacity = capacity;
                return;
            }
        }
        compilePool().release(mem::SizeClassPool::Block{block, capacity});
    }
}

/// The nodes this thread deleted of the block it deleted from last, not yet taken off the block's count. A tree goes
/// node after node, mostly in the order its nodes were carved, so a run of deletes is one atomic operation and not
/// one for each node (the tree of a 9 MB source has a million). What waits here is settled when a delete names
/// another block and when the thread ends; until then the block stays (one block of 128 KiB a thread, at most).
struct DeletedRun
{
    NodeBlock* block = nullptr;
    std::uint32_t count = 0;
    ~DeletedRun()
    {
        if (block)
            release(block, count, false);  // (the thread's spare may be gone already)
    }
};
thread_local DeletedRun deletedRun;

/// The block this thread carves from, and where in it.
struct Carver
{
    NodeBlock* block = nullptr;
    std::size_t used = 0;
    std::size_t first = 0;  ///< where the block's part for nodes starts
    std::size_t bytes = 0;  ///< and where it ends
    std::size_t alive = 0;  ///< the nodes this thread made less those it deleted
    std::uint32_t carved = 0;
    /// Moves on from the block: it now counts only the nodes it handed out.
    void retire() noexcept { release(block, NodeBlock::kCarving - carved); }
    ~Carver()
    {
        if (block)
            retire();
    }
};

thread_local Carver carver;

}  // namespace

const NodeExtra& Node::noExtra() noexcept
{
    static const NodeExtra none;
    return none;
}

void* Node::operator new(std::size_t size)
{
#if defined(__SANITIZE_ADDRESS__)
    // One allocation each, for the sanitizer to watch.
    return ::operator new(size);
#endif
    (void)size;
    // Nothing derives from Node, so every one is this size.
    Carver& c = carver;
    if (!c.block || c.used + kSlot > c.bytes) {
        mem::SizeClassPool::Block raw;
        if (carveLarge) {
            raw = compilePool().acquire(kLargeBytes);  // throws std::bad_alloc
        } else if (Spare& s = spare; s.data) {
            raw = mem::SizeClassPool::Block{s.data, s.capacity};
            s.data = nullptr;
        } else {
            raw = compilePool().acquire(NodeBlock::kBytes);  // throws std::bad_alloc
        }
        // The old block is let go of as a carver; its nodes keep it until they go.
        if (c.block)
            c.retire();
        c.block = new (raw.data) NodeBlock();
        c.block->capacity = raw.capacity;
        c.used = kFirst;
        c.bytes = raw.capacity;
        if (raw.capacity > NodeBlock::kBytes) {
            const auto base = reinterpret_cast<std::uintptr_t>(raw.data);
            const std::size_t first = ((base + kHugePage - 1) & ~(kHugePage - 1)) - base;
            c.used = first > kFirst ? first : kFirst;
            c.bytes = ((base + raw.capacity) & ~(kHugePage - 1)) - base;
        }
        c.first = c.used;
        c.carved = 0;
    }
    char* slot = reinterpret_cast<char*>(c.block) + c.used;
    c.used += kSlot;
    ++c.carved;
    ++c.alive;
    *reinterpret_cast<NodeBlock**>(slot) = c.block;
    return slot + kHeader;
}

Node::Mark Node::mark() noexcept
{
    return Mark{carver.block, carver.used, carver.alive};
}

void Node::rewind(const Mark& mark) noexcept
{
    Carver& c = carver;
    if (c.block && c.alive == mark.alive)
        c.used = c.block == mark.block ? mark.used : c.first;
}

void Node::largeTree(bool on) noexcept
{
    carveLarge = on;
    // The small trees that come next do not hold a large block.
    Carver& c = carver;
    if (!on && c.block && c.bytes > NodeBlock::kBytes) {
        c.retire();
        c.block = nullptr;
    }
}

void Node::operator delete(void* p) noexcept
{
#if defined(__SANITIZE_ADDRESS__)
    ::operator delete(p);
    return;
#endif
    if (!p)
        return;
    --carver.alive;
    NodeBlock* block = *reinterpret_cast<NodeBlock**>(static_cast<char*>(p) - kHeader);
    DeletedRun& run = deletedRun;
    if (run.block == block) {
        ++run.count;
        return;
    }
    if (run.block)
        release(run.block, run.count);
    run.block = block;
    run.count = 1;
}

}  // namespace ecmascript
}  // namespace internal
}  // namespace script

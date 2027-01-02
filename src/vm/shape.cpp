// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "script/internal/vm/shape.hpp"

#include <algorithm>
#include <cstring>

#include "script/internal/heap.hpp"
#include "script/internal/vm/jit.hpp"
#include "script/internal/vm/object.hpp"
#include "sys/vm.hpp"

namespace script {
namespace internal {
namespace vm {

// ---------------------------------------------------------------- dictionary ---

/// Whether `key` is a whole number as text, which goes into `n`.
static bool wholeName(Key key, std::uint32_t* n) noexcept
{
    return cellKind(key) == detail::CellKind::String && startsAsIndex(key) && arrayIndexOf(key, n);
}

std::uint32_t Dictionary::append(Key key, std::uint8_t attrs)
{
    const std::uint32_t index = std::uint32_t(entries.size());
    if (entries.capacity() == 0)
        entries.reserve(kScanLimit);
    entries.push_back(Entry{key, attrs});
    keyBits |= keyBit(key);
    if (index >= kScanLimit && !table.insert(base::hashPointer(key), index))
        rebuild();
    ++live;
    return index;
}

std::uint32_t Dictionary::add(Key key, std::uint8_t attrs)
{
    const std::uint32_t index = append(key, attrs);
    if (std::uint32_t n; ints && wholeName(key, &n)) {
        if (attrs != attr::kDefault) {
            ++intKeys;
            dropInts();
            intTried = ~0u;
        } else {
            gainInt(n, index);
        }
    }
    return index;
}

std::uint32_t Dictionary::addInt(Key key, std::uint32_t n)
{
    const std::uint32_t index = append(key, attr::kDefault);
    gainInt(n, index);
    return index;
}

void Dictionary::gainInt(std::uint32_t n, std::uint32_t index) noexcept
{
    ++intKeys;
    if (n < intCount) {
        intAt(n, index);
        return;
    }
    ++intFar;
    if (n >= intsMost() || 2 * intsMost() < 3 * intCount)
        return;
    if (intFar != 1)
        return indexInts();
    // (All the others are in `ints`: it only gets longer.)
    std::uint32_t* const was = ints;
    const std::uint32_t had = intCount, count = std::min(2 * n + 2, intsMost());
    try {
        ints = PoolAlloc<std::uint32_t>().allocate(count);
    } catch (...) {
        return;
    }
    std::memcpy(ints, was, had * sizeof(std::uint32_t));
    std::memset(ints + had, 0, (count - had) * sizeof(std::uint32_t));
    PoolAlloc<std::uint32_t>().deallocate(was, had);
    intCount = count;
    intAt(n, index);
    intFar = 0;
}

void Dictionary::dropInts() noexcept
{
    if (ints)
        PoolAlloc<std::uint32_t>().deallocate(ints, intCount);
    ints = nullptr;
    intCount = 0;
}

void Dictionary::indexInts() noexcept
{
    dropInts();
    intKeys = intFar = 0;
    std::uint32_t n;
    for (const Entry& e : entries)
        if (e.key && wholeName(e.key, &n)) {
            if (e.attrs != attr::kDefault) {
                intTried = ~0u;
                return;
            }
            ++intKeys;
        }
    std::uint32_t within = 0, highest = 0;
    for (const Entry& e : entries)
        if (e.key && wholeName(e.key, &n) && n < intsMost()) {
            ++within;
            highest = std::max(highest, n);
        }
    if (!within || 2 * within < intKeys)
        return;
    const std::uint32_t count = std::min(2 * highest + 2, intsMost());
    try {
        ints = PoolAlloc<std::uint32_t>().allocate(count);
    } catch (...) {
        return;
    }
    intCount = count;
    std::memset(ints, 0, count * sizeof(std::uint32_t));
    for (std::uint32_t i = 0; i < entries.size(); ++i)
        if (entries[i].key && wholeName(entries[i].key, &n)) {
            if (n < count)
                intAt(n, i);
            else
                ++intFar;
        }
}

void Dictionary::erase(std::uint32_t index) noexcept
{
    if (std::uint32_t n; ints && wholeName(entries[index].key, &n)) {
        --intKeys;
        if (n < intCount)
            ints[n] = 0;
        else
            --intFar;
    }
    // The table keeps pointing at the hole, which no key matches: a tombstone until the next rebuild.
    entries[index].key = nullptr;
    --live;
}

void Dictionary::rebuild()
{
    const bool scan = entries.size() <= kScanLimit;
    if (scan)
        table.clear();
    else
        table.reset(std::max<std::size_t>(entries.size() + 1, entries.capacity()));
    keyBits = 0;
    for (std::uint32_t i = 0; i < entries.size(); ++i)
        if (const Key key = entries[i].key) {
            keyBits |= keyBit(key);
            if (!scan)
                table.insert(base::hashPointer(key), i);
        }
}

// --------------------------------------------------------------------- shape ---

void Shape::buildTable()
{
    std::shared_ptr<Table> made = makeTable();
    More* const more = ::new (static_cast<void*>(PoolAlloc<More>().allocate(1))) More{std::move(made), jsonKeys_};
    more_ = more;
    flags |= kHasTable;
}

std::shared_ptr<Shape::Table> Shape::makeTable()
{
    // The table of the nearest shape before this one that has a table, when it ends there: the entries since go after it. (The
    // shapes between were not asked for a name that `keyBits` could not tell to be absent.)
    Shape* from = parent;
    while (from && from->count > kScanLimit && !(from->flags & kHasTable))
        from = from->parent;
    if (from && from->count > kScanLimit && from->more_->table->entries.size() == from->count) {
        std::shared_ptr<Table> table = from->more_->table;
        const std::uint32_t had = from->count;
        table->entries.resize(count);
        for (Shape* s = this; s != from; s = s->parent)
            table->entries[s->count - 1] = Entry{s->key, s->attrs};
        bool fits = true;
        for (std::uint32_t i = had; fits && i < count; ++i)
            fits = table->lookup.insert(base::hashPointer(table->entries[i].key), i);
        if (fits)
            return table;
        // Full: larger, with every entry again (amortized, as a vector grows).
        table->lookup.reset(count * 2);
        for (std::uint32_t i = 0; i < count; ++i)
            table->lookup.insert(base::hashPointer(table->entries[i].key), i);
        return table;
    }
    std::shared_ptr<Table> table = std::allocate_shared<Table>(PoolAlloc<Table>());
    table->entries.resize(count);
    for (Shape* s = this; s->count; s = s->parent)
        table->entries[s->count - 1] = Entry{s->key, s->attrs};
    table->lookup.reset(count);
    for (std::uint32_t i = 0; i < count; ++i)
        table->lookup.insert(base::hashPointer(table->entries[i].key), i);
    return table;
}

std::int32_t Shape::indexOf(Key k, std::uint8_t* outAttrs)
{
    if (!(keyBits & keyBit(k)))
        return -1;
    if (count <= kScanLimit) {
        for (Shape* s = this; s->count; s = s->parent) {
            if (s->key == k) {
                if (outAttrs)
                    *outAttrs = s->attrs;
                return std::int32_t(s->count - 1);
            }
        }
        return -1;
    }
    if (!(flags & kHasTable))
        buildTable();
    const Table& t = *more_->table;
    const std::uint32_t n = count;
    const std::uint32_t slot = t.lookup.find(base::hashPointer(k), [&](std::uint32_t i) { return i < n && t.entries[i].key == k; });
    if (!slot)
        return -1;
    if (outAttrs)
        *outAttrs = t.entries[slot - 1].attrs;
    return std::int32_t(slot - 1);
}

Entry Shape::entryAt(std::uint32_t index)
{
    if (count > kScanLimit) {
        if (!(flags & kHasTable))
            buildTable();
        return more_->table->entries[index];
    }
    Shape* s = this;
    while (s->count - 1 != index)
        s = s->parent;
    return Entry{s->key, s->attrs};
}

Shape* Shape::findTransition(Key k, std::uint8_t a) const noexcept
{
    const std::unique_ptr<IndexTable>* const index = transitions.index();
    if (transitions.size() <= kScanLimit || !*index) {
        for (std::size_t i = 0, n = transitions.size(); i < n; ++i)
            if (const Transition t = transitions[i]; t.key == k && t.attrs == a && (count || t.next->count == 1))  // (`moved`)
                return t.next;
        return nullptr;
    }
    const std::uint32_t slot = (*index)->find(base::hashPointer(k) ^ a, [&](std::uint32_t i) {
        return transitions[i].key == k && transitions[i].attrs == a && (count || transitions[i].next->count == 1);
    });
    return slot ? transitions[slot - 1].next : nullptr;
}

Shape* Shape::after(VM& vm, Key k, std::uint8_t a)
{
    if (Shape* t = findTransition(k, a))
        return t;
    if (vm.shapesAlive() >= vm.maxShapes)
        return nullptr;
    // A name the program's source spells is as many as the source has; one made at run time can be as many as the
    // program likes, and an object keyed by them is a dictionary, not a tree.
    const bool runtimeName = cellKind(k) == detail::CellKind::String && !(asStringCell(k)->bits & StringCell::kInSource);
    if (runtimeName ? runtimeTransitions >= (vm.shapesAlive() < kManyShapes ? kMaxRuntimeTransitions : kScanLimit)
                    : transitions.size() - runtimeTransitions >= kMaxSourceTransitions)
        return nullptr;

    Shape* n = vm.newShape();
    n->count = count + 1;
    n->proto = proto;
    n->parent = this;
    n->root = root;
    n->aux = aux;
    n->key = k;
    n->attrs = a;
    n->keyBits = keyBits | keyBit(k);
    if (k == vm.atoms.symHasInstance) {
        if (!vm.hasInstanceSeen)
            vm.epochMoved();  // (optimized code walks prototypes for `instanceof` while there is none)
        vm.hasInstanceSeen = true;
        vm.clearInstanceCache();
    }
    if ((count == 2 && k == vm.atoms.prototype && !(a & attr::kAccessor)) || (count > 2 && (flags & kProtoAt2)))
        n->flags |= kProtoAt2;
    std::uint32_t index;
    if ((flags & kIndexNames) || arrayIndexOf(k, &index))
        n->flags |= kIndexNames;
    if ((marks & kPinned) || (!(a & attr::kConfigurable) && (a & (attr::kAccessor | attr::kWritable)) != attr::kWritable))
        n->marks = kPinned;
    if ((marks & kSymbolNames) || cellKind(k) != detail::CellKind::String)
        n->marks |= kSymbolNames;
    detail::incRef(k);
    if (transitions.empty() && (marks & kTaken))
        vm.epochMoved(VM::endKey(this));

    try {
        transitions.push_back(Transition{k, a, n});
    } catch (...) {
        detail::decRef(k);
        vm.freeShape(n);
        throw;
    }
    if (transitions.size() > kScanLimit) {
        const std::uint32_t last = std::uint32_t(transitions.size() - 1);
        std::unique_ptr<IndexTable>& transitionIndex = *transitions.index();
        if (!transitionIndex)
            transitionIndex = std::make_unique<IndexTable>();
        if (transitionIndex->empty() || !transitionIndex->insert(base::hashPointer(k) ^ a, last)) {
            transitionIndex->reset(transitions.size());
            for (std::uint32_t i = 0; i < transitions.size(); ++i)
                transitionIndex->insert(base::hashPointer(transitions[i].key) ^ transitions[i].attrs, i);
        }
    }
    if (runtimeName)
        ++runtimeTransitions;
    return n;
}

bool VM::prototypeAt2(const JSObject* f) const noexcept
{
    return (shapeById(f->h.shape)->flags & (Shape::kProtoAt2 | Shape::kDictionary)) == Shape::kProtoAt2;
}

Shape* Shape::withLastAttrs(VM& vm, std::uint8_t newAttrs)
{
    Shape* const before = first(vm, count - 1);
    return before ? before->after(vm, key, newAttrs) : nullptr;
}

Shape* Shape::first(VM& vm, std::uint32_t n)
{
    Shape* s = this;
    while (s->count > n)
        s = s->parent;
    if (s->root == root)
        return s;
    s = root;
    for (std::uint32_t i = 0; s && i < n; ++i) {
        const Entry e = entryAt(i);
        s = s->after(vm, e.key, e.attrs);
    }
    return s;
}

Shape* Shape::moved(VM& vm, const Shape* s)
{
    // (The first realm's functions keep their prototype, and its shapes, for as long as there is a VM.)
    if (s->count < 2 || (s->root->flags & kOwnRoot) || vm.realmBits || s->parent->proto != vm.protos.function || s->key == vm.atoms.symHasInstance)
        return nullptr;
    if (!transitions.empty()) {
        Shape* const n = transitions.next(0);
        return n->parent == s->parent && n->key == s->key && n->attrs == s->attrs ? n : nullptr;
    }
    if (vm.shapesAlive() >= vm.maxShapes)
        return nullptr;
    Shape* const n = vm.newShape();
    n->count = s->count;
    n->proto = proto;
    n->parent = s->parent;
    n->root = root;
    n->aux = aux;
    n->key = s->key;
    n->attrs = s->attrs;
    n->keyBits = s->keyBits;
    n->flags = s->flags & (kProtoAt2 | kIndexNames);
    n->marks = s->marks & (kPinned | kSymbolNames);
    detail::incRef(n->key);
    try {
        transitions.push_back(Transition{n->key, n->attrs, n});
    } catch (...) {
        detail::decRef(n->key);
        vm.freeShape(n);
        throw;
    }
    return n;
}

// ------------------------------------------------------------------------ vm ---

void* VM::ShapeBlocks::take()
{
    if (free.empty())
        return PoolAlloc<Shape>().allocate(1);
    void* const block = free.back();
    free.pop_back();
    least = std::min(least, free.size());
    if (free.size() >= 4) {  // (a collection has freed it long ago)
        __builtin_prefetch(free[free.size() - 4], 1);
        __builtin_prefetch(static_cast<const char*>(free[free.size() - 4]) + 64, 1);
    }
    return block;
}

void VM::ShapeBlocks::give(void* block) noexcept
{
    try {
        if (free.size() < kMost) {
            free.push_back(block);
            return;
        }
    } catch (...) {
    }
    PoolAlloc<Shape>().deallocate(static_cast<Shape*>(block), 1);
}

void VM::ShapeBlocks::trim() noexcept
{
    for (; least; --least, free.pop_back())
        PoolAlloc<Shape>().deallocate(static_cast<Shape*>(free.back()), 1);
}

VM::ShapeBlocks::~ShapeBlocks()
{
    least = free.size();
    trim();
}

Shape* VM::newShape()
{
    std::uint32_t id;
    if (freeShapeHead_ < freeShapeIds_.size()) {
        id = freeShapeIds_[freeShapeHead_++];
        if (freeShapeHead_ == freeShapeIds_.size()) {
            freeShapeIds_.clear();
            freeShapeHead_ = 0;
        } else if (freeShapeHead_ >= 1024 && freeShapeHead_ * 2 >= freeShapeIds_.size()) {
            freeShapeIds_.erase(freeShapeIds_.begin(), freeShapeIds_.begin() + std::ptrdiff_t(freeShapeHead_));
            freeShapeHead_ = 0;
        }
    } else {
        constexpr std::size_t kCommitStep = std::size_t(64) << 10;
        // The last index is left unused: with the highest count above it, its id would be `kNoShape` of the RegExp slots.
        std::size_t limit = shapeRegionBytes_ / sizeof(Shape*) - 2;
        if (shapeIndexLimit && shapeIndexLimit < limit)
            limit = shapeIndexLimit;
        if (shapeCount_ >= limit)
            throw Error(ErrorCode::OutOfMemory, "too many shapes");
        if (shapeCount_ >= shapeCommitted_) {
            sys::vmCommit(reinterpret_cast<char*>(shapeRegionBase_) + shapeCommitted_ * sizeof(Shape*), kCommitStep);
            shapeCommitted_ += std::uint32_t(kCommitStep / sizeof(Shape*));
        }
        // No multiple of 8: the first word of a cell of the old family, the low half of a vtable's address, is one, so a cell
        // whose first word is a shape's id is an object.
        if (!(shapeCount_ & 7))
            ++shapeCount_;
        id = shapeCount_++;
    }
    Shape* s;
    try {
        s = ::new (shapeBlocks_.take()) Shape();
    } catch (...) {
        freeShapeIds_.push_back(id);
        throw;
    }
    s->id = id;
    shapeTable_[id & kShapeIndexMask] = s;
    noteYoungShape(id);
    ctx.hastenCollection(sizeof(Shape));  // (it goes with its prototype)
    return s;
}

/// The id of a shape that is gone goes back to be used, as the next of its index: the count above the index goes up by one.
/// An index that has been used as many times as the id has room for is not used again.
void VM::releaseShapeId(std::uint32_t id) noexcept
{
    if (id == assignFrom || id == assignOver)
        assignFrom = assignOver = 0;  // (`Object.assign`'s pair, likewise)
    if (id == argumentsCalleeShape)
        argumentsCalleeShape = 0;  // (`captureArgumentsFor` gives it to no further object)
    for (RealmSlot& r : realms_) {
        // (The same of the realms that do not run.)
        if (!r.state)
            continue;
        if (id == r.state->assignFrom || id == r.state->assignOver)
            r.state->assignFrom = r.state->assignOver = 0;
        if (id == r.state->argumentsCalleeShape)
            r.state->argumentsCalleeShape = 0;
    }
    if (BASE_UNLIKELY(takenIds >> (id & 63) & 1))
        forgetTaken();  // (`JSObject::takeAllFrom` trusts the table while its ids are alive)
    for (FunctionShapes& f : functionShapes)
        if (id == f.from || id == f.to || id == f.root || id == f.holder)
            f = FunctionShapes();
    if ((id >> kShapeIndexBits) + 1 >= shapeGenerations) {
        // Worn out: kept aside until everything that may hold one of its ids has forgotten them (`recycleShapeIds`).
        ++retiredShapes_;
        try {
            retiredShapeIndexes_.push_back(id & kShapeIndexMask);
        } catch (...) {
            return;  // (lost for good)
        }
        // Once a quarter of the indexes handed out are worn out (and not for a handful).
        if (retiredShapeIndexes_.size() >= 64 && retiredShapeIndexes_.size() * 4 >= shapeCount_)
            shapeRecycleDue_ = true;
        return;
    }
    try {
        freeShapeIds_.push_back(id + (1u << kShapeIndexBits));
    } catch (...) {
        ++retiredShapes_;  // the id is lost
    }
}

void VM::recycleShapeIds() noexcept
{
    shapeRecycleDue_ = false;
    if (retiredShapeIndexes_.empty())
        return;
    if (!forgetShapeIds()) {
        shapeRecycleDue_ = true;  // (at the next atHost)
        return;
    }
    // No id of these indexes is held anywhere now: they start again at generation 0, after the free ones.
    try {
        freeShapeIds_.insert(freeShapeIds_.end(), retiredShapeIndexes_.begin(), retiredShapeIndexes_.end());
    } catch (...) {
        return;  // (kept aside for the next time)
    }
    retiredShapes_ -= std::uint32_t(std::min<std::size_t>(retiredShapes_, retiredShapeIndexes_.size()));
    retiredShapeIndexes_.clear();
    retiredShapeIndexes_.shrink_to_fit();
    ++shapeRecycles;
}

void VM::destroyShape(Shape* shape) noexcept
{
    if (!(shape->flags & Shape::kRoot) && shape->key)
        detail::decRef(shape->key);
    if ((shape->flags & Shape::kRoot) && shape->proto)
        detail::decRef(reinterpret_cast<CellPtr>(shape->proto));
    shape->~Shape();
    shapeBlocks_.give(shape);
}

void VM::retireDeadShapes() noexcept
{
    shapeBlocks_.trim();
    // (Each behind those that wait, none of which is in the cache.)
    Vec<Shape*>& pending = deadRoots_;
    for (std::size_t i = 0; i < pending.size(); ++i) {
        if (i + 8 < pending.size()) {
            __builtin_prefetch(pending[i + 8]);
            __builtin_prefetch(reinterpret_cast<const char*>(pending[i + 8]) + 64);
        }
        Shape* s = pending[i];
        try {
            for (std::size_t k = 0, n = s->transitions.size(); k < n; ++k)
                pending.push_back(s->transitions.next(k));
            if ((s->flags & Shape::kRoot) && s->dictShape)
                pending.push_back(s->dictShape);
            if ((s->flags & Shape::kRoot) && s->nextAux)
                pending.push_back(s->nextAux);
        } catch (...) {
            // What cannot be listed stays, as it did.
        }
        const std::uint32_t id = s->id;
        shapeTable_[id & kShapeIndexMask] = nullptr;
        s->proto = nullptr;
        destroyShape(s);
        releaseShapeId(id);
    }
    shapeBlocks_.least = shapeBlocks_.free.size();
    pending.clear();
}

void VM::freeShape(Shape* shape) noexcept
{
    const std::uint32_t id = shape->id;
    if (shape->flags & Shape::kCachedDict)
        --cachedDictionaries;  // the budget counts those alive
    shapeTable_[id & kShapeIndexMask] = nullptr;
    // A dictionary's shape is private and holds nothing; a tree shape that fails to be made has no key yet.
    shape->~Shape();
    shapeBlocks_.give(shape);
    releaseShapeId(id);
}

Shape* VM::sharedDictShape(JSObject* proto, std::uint8_t aux)
{
    Shape* root = rootShapeFor(proto, aux);
    if (!root->dictShape) {
        Shape* ds = newShape();
        ds->flags = Shape::kDictionary | Shape::kSharedDict;
        ds->proto = proto;  // (the root holds the count)
        ds->aux = aux;
        root->dictShape = ds;
    }
    return root->dictShape;
}

void VM::noteProtoChain(JSObject* proto)
{
    if (proxyAsProto)
        return;
    for (JSObject* o = proto; o; o = o->proto(*this))
        if (proxyOf(o)) {
            proxyAsProto = true;
            epochMoved();  // (optimized code walks prototypes for `instanceof` while there is none)
            clearInstanceCache();
            return;
        }
}

bool VM::inheritsHasInstance(JSObject* o)
{
    for (; o; o = o->proto(*this))
        if (o != protos.function && !proxyOf(o) && o->findOwn(*this, atoms.symHasInstance))
            return true;
    return false;
}

void VM::hasInstanceGained()
{
    epochMoved();  // (optimized code walks prototypes for `instanceof` of a function that inherits none)
    hasInstanceSeen = true;
    clearInstanceCache();
}

Shape* VM::rootShapeMiss(JSObject* proto, std::uint8_t aux)
{
    RootHit& hit = rootHits_[rootHitOf(proto, aux)];
    Shape* const found = rootShapeSlow(proto, aux);
    if (proto)
        hit = RootHit{proto, found, found->id, aux};
    return found;
}

Shape* VM::rootShapeSlow(JSObject* proto, std::uint8_t aux)
{
    Shape** first = &nullRoot_;
    if (proto)
        first = &proto->rareOf(*this).childRoot;
    std::uint32_t* const id = *first ? (*first)->auxId(aux) : nullptr;
    if (id && *id)
        return shapeById(*id);
    for (Shape* s = *first; s; s = s->nextAux)
        if (s->aux == aux && !(s->flags & Shape::kOwnRoot)) {
            if (id)
                *id = s->id;
            return s;
        }
    Shape* root = newShape();
    root->root = root;
    root->flags = Shape::kRoot;
    root->aux = aux;
    if (proto) {
        root->proto = proto;
        detail::incRef(reinterpret_cast<CellPtr>(proto));
    }
    if (*first) {
        root->base = *first;
        root->nextAux = (*first)->nextAux;
        (*first)->nextAux = root;
    } else {
        root->base = root;
        root->slotHint = Shape::kUnsettled;
        if (proto) {
            proto->h.flags |= cellflags::kIsProto;
            proto->leaveDictionary(*this);
            noteProtoChain(proto->proto(*this));  // a proxy as `proto` itself is met by the walks that fill the cache
            first = &proto->rareOf(*this).childRoot;
        }
        *first = root;
    }
    if (std::uint32_t* const at = root->base->auxId(aux))
        *at = root->id;
    return root;
}

bool VM::ownTree(JSObject* o)
{
    Shape* s = o->shapeOf(*this);
    if (s->isDictionary()) {
        o->dictionaryChanging(*this);  // a shape no cache has
        return true;
    }
    // (A new tree each time: the write that ended the watch before may have put the shapes of the last one in a cache.)
    Shape* first = rootShapeFor(s->proto, o->h.aux);
    Shape* root = newShape();
    root->root = root;
    root->flags = Shape::kRoot | Shape::kOwnRoot;
    root->aux = o->h.aux;
    if (s->proto) {
        root->proto = s->proto;
        detail::incRef(reinterpret_cast<CellPtr>(s->proto));
    }
    root->base = first->base;
    root->nextAux = first->base->nextAux;
    first->base->nextAux = root;
    Shape* t = root;
    // (A `Symbol.hasInstance` copied here is no new one.)
    const bool seen = std::exchange(hasInstanceSeen, true);
    for (std::uint32_t i = 0; t && i < s->count; ++i) {
        const Entry e = s->entryAt(i);
        t = t->after(*this, e.key, e.attrs);
    }
    hasInstanceSeen = seen;
    if (!t)
        return false;
    // (`o` does not come back to the shapes it had without a mark on them: `setProto`, `leaveDictionary`.)
    if (s->count)
        t->replaced = s->replaced;
    if (s->marks & Shape::kTaken)
        restsFollow(o, s, t);
    o->h.shape = t->id;
    return true;
}

void VM::slotReplaced(const JSObject* o, const JSValue* slot) noexcept
{
    if (Shape* const s = o->shapeOf(*this); !s->isDictionary())
        slotReplaced(s, const_cast<JSObject*>(o)->indexOfSlot(slot));
}

void VM::shapeLeft(Shape* s) noexcept
{
    static_assert(sizeof(Shape) > 64, "each key is an address in the shape");
    // (The object had those before it too, and may come to them again. What is before one that has the mark has it.)
    for (; s && !(s->marks & Shape::kLeft); s = s->flags & Shape::kRoot ? nullptr : s->parent) {
        s->marks |= Shape::kLeft;
        for (std::uint32_t i = 0; i < 64 && i < s->count; ++i)
            slotReplaced(s, i);
        if (s->marks & Shape::kTaken)
            epochMoved(endKey(s));
    }
}

void VM::restsFollow(const JSObject* o, const Shape* s, Shape* t)
{
    const auto follow = [&](Vec<const void*>& rests) {
        const std::size_t n = rests.size();
        bool any = false;
        for (std::size_t k = 0; k < n; ++k)
            any = any || rests[k] == o;
        if (!any)
            return false;
        for (std::size_t k = 0; k < n; ++k) {
            const auto* const at = static_cast<const char*>(rests[k]);
            if (at >= slotKey(s, 0) && at < endKey(s))
                rests.push_back(slotKey(t, std::uint32_t(at - reinterpret_cast<const char*>(s))));
        }
        rests.push_back(endKey(t));
        t->marks |= Shape::kTaken;
        return true;
    };
    for (Tier2Code* c : epochCodes)
        if (follow(c->rests))
            std::sort(c->rests.begin(), c->rests.end(), std::less<const void*>());
    if (compileRests)
        follow(*compileRests);
    noteMoved(o);  // (what a helper compiles is made again)
}

bool VM::constantSlot(JSObject* o, std::uint32_t index, bool* stays) noexcept
{
    Shape* const s = o->shapeOf(*this);
    if (s->isDictionary() || (s->marks & Shape::kLeft) || index >= 64 || (s->replaced >> index & 1))
        return false;
    s->marks |= Shape::kTaken;
    restOn(slotKey(s, index));
    *stays = s->transitions.empty();
    if (*stays) {
        restOn(endKey(s));
        restOn(o);  // (`restsFollow`)
    }
    return true;
}

bool VM::watchMethod(JSObject* first, JSObject* holder)
{
    for (JSObject* p = first; p; p = p->proto(*this)) {
        if (p->rareOf(*this).watchBroken >= 3)
            return false;
        if (p == holder)
            break;
    }
    Rare& h = *holder->rare();
    const bool fresh = !h.watched || !h.ownShapes;
    // (A field that a cached store writes and that holds a method now: with new shapes no store goes past the watch.)
    if (fresh || !noteFields(holder, false)) {
        if (!ownTree(holder))
            return false;
        h.storedFields = 0;
        if (fresh)
            noteFields(holder, true);
    }
    h.ownShapes = true;
    for (JSObject* p = first; p; p = p->proto(*this)) {
        Rare& r = p->rareOf(*this);
        r.watched = true;
        restOn(&r);
        p->h.flags |= cellflags::kIsProto;
        if (p == holder)
            break;
    }
    return true;
}

bool VM::noteFields(JSObject* o, bool fresh)
{
    Rare& r = *o->rare();
    if (fresh)
        r.fields = r.storedFields = 0;
    else if (!(r.fields | r.storedFields))
        return true;
    std::uint64_t now = 0;
    const bool lazy = o->cls() == ObjClass::Function && (static_cast<JSFunction*>(o)->flags & JSFunction::kLazyProps);
    if (!lazy && !o->isDictionary(*this)) {
        Shape* const s = o->shapeOf(*this);
        for (std::uint32_t i = std::min<std::uint32_t>(s->count, 64); i-- > 0;) {
            const Entry e = s->entryAt(i);
            // (What a constructor makes and who made an object is asked by code that watches them.)
            if (cellKind(e.key) == detail::CellKind::String && e.key != atoms.prototype && e.key != atoms.constructor &&
                (e.attrs & attr::kWritable) && !(e.attrs & attr::kAccessor) && !isFunction(*o->slotAt(i)))
                now |= std::uint64_t(1) << i;
        }
    }
    r.fields = fresh ? now : r.fields & now;
    return !(r.storedFields & ~r.fields);
}

bool VM::watchField(JSObject* holder, std::uint32_t index) noexcept
{
    Rare& r = *holder->rare();
    if (index >= 64)
        return true;
    const std::uint64_t bit = std::uint64_t(1) << index;
    if (r.storedFields & bit)
        return false;
    r.fields &= ~bit;
    return true;
}

void VM::watchedChanged(Rare& r) noexcept
{
    r.watched = r.ownShapes = false;
    if (r.watchBroken < 255)
        ++r.watchBroken;
    epochMoved(&r);
}

}  // namespace vm
}  // namespace internal
}  // namespace script

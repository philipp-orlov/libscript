// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Validity cells: one load and compare says whether a prototype chain is as it was when something learned from it.
//
// `validityOf(P)` is registered with every object above `P` (and `P` itself), so a change to any of them reaches it
// directly: no walk down from the changed object, and no global epoch that one freed prototype anywhere would move.
#include <memory>
#include <utility>

#include "script/internal/vm/census.hpp"
#include "script/internal/vm/bytecode.hpp"
#include "script/internal/vm/object.hpp"

namespace script {
namespace internal {
namespace vm {

ValidityCell* VM::allocValidity()
{
    ValidityCell* cell = validityFree_;
    if (cell) {
        validityFree_ = *reinterpret_cast<ValidityCell**>(cell);
    } else if (validityNext_ != validityEnd_) {
        cell = validityNext_++;
    } else {
        validityChunks_.reserve(validityChunks_.size() + 1);
        void* chunk = allocPayload(kValidityChunkBytes);
        validityChunks_.push_back(chunk);
        cell = static_cast<ValidityCell*>(chunk);
        validityNext_ = cell + 1;
        validityEnd_ = cell + kValidityChunkBytes / sizeof(ValidityCell);
    }
    cell->refs = 1;
    cell->valid = 1;
    cell->holes = 0;
    cell->reads = 0;
    return cell;
}

void VM::freeValidity(ValidityCell* cell) noexcept
{
    *reinterpret_cast<ValidityCell**>(cell) = validityFree_;  // (through its first two words)
    validityFree_ = cell;
}

void VM::releaseValidity(ValidityCell* cell) noexcept
{
    if (--cell->refs == 0)
        freeValidity(cell);
}

// A list names an entry `i` by `2 * i + 1`, or `2 * i + 2` as the one whose `absent` the cell is.
void VM::megaLink(std::uint32_t i) noexcept
{
    megaDirty_ = true;
    MegaEntry& e = megaRead->entry[i];
    for (std::uint32_t k = 0; k < 2; ++k) {
        ValidityCell* const cell = k ? e.absent : e.validity;
        if (!cell)
            continue;
        e.before[k] = 0;
        e.after[k] = std::uint16_t(cell->reads);
        cell->reads = 2 * i + k + 1;
        if (const std::uint32_t n = e.after[k])
            megaRead->entry[(n - 1) / 2].before[(n - 1) % 2] = std::uint16_t(cell->reads);
    }
}

void VM::megaUnlink(std::uint32_t i) noexcept
{
    MegaEntry& e = megaRead->entry[i];
    for (std::uint32_t k = 0; k < 2; ++k) {
        ValidityCell* const cell = k ? e.absent : e.validity;
        if (!cell || !cell->valid)  // (`endValidity` left no list)
            continue;
        if (const std::uint32_t n = e.after[k])
            megaRead->entry[(n - 1) / 2].before[(n - 1) % 2] = e.before[k];
        if (const std::uint32_t n = e.before[k])
            megaRead->entry[(n - 1) / 2].after[(n - 1) % 2] = e.after[k];
        else
            cell->reads = e.after[k];
    }
}

void VM::megaDrop(std::uint32_t i) noexcept
{
    MegaEntry& e = megaRead->entry[i];
    if (!megaRead->place[i].tag && !e.validity && !e.absent && !e.key && !e.missed)
        return;
    megaUnlink(i);
    megaRead->place[i].tag = 0;
    if (e.validity)
        releaseValidity(e.validity);
    if (e.absent)
        releaseValidity(e.absent);
    if (e.key)
        detail::decRef(e.key);
    e = MegaEntry{};
}

MegaEntry* VM::megaFoundSecond(std::uint32_t i) const noexcept
{
    const std::uint32_t second = megaSecond(i);
    if (++megaRead->entry[second].missed < kMegaOften)
        return &megaRead->entry[second];
    VM& vm = const_cast<VM&>(*this);
    if (!megaRead->place[i].tag)
        vm.megaDrop(i);
    for (const std::uint32_t k : {i, second})
        vm.megaUnlink(k);
    std::swap(megaRead->entry[i], megaRead->entry[second]);
    std::swap(megaRead->place[i], megaRead->place[second]);
    for (const std::uint32_t k : {i, second}) {
        MegaEntry& e = megaRead->entry[k];
        e.missed = 0;
        vm.megaLink(k);
        if (e.index >= kMegaValue)
            megaRead->place[k].where = reinterpret_cast<std::int64_t>(&e.value);
    }
    return &megaRead->entry[i];
}

MegaStore* VM::storeOf(std::uint32_t shape, const void* key) noexcept
{
    const std::uint32_t i = megaSlot(shape, key);
    MegaStore &first = megaStores[i], &second = megaStores[megaSecond(i)];
    if (first.shape == shape && first.key == key)
        return &first;
    if (second.shape != shape || second.key != key)
        return nullptr;
    if (++second.missed < kMegaOften)
        return &second;
    std::swap(first, second);
    first.missed = second.missed = 0;
    return &first;
}

MegaStore& VM::storePlace(std::uint32_t shape, const void* key) noexcept
{
    megaDirty_ = true;
    const std::uint32_t i = megaSlot(shape, key);
    MegaStore& first = megaStores[i];
    return !first.shape || (first.shape == shape && first.key == key) || (first.validity && !first.validity->valid) ? first : megaStores[megaSecond(i)];
}

void VM::endValidity(ValidityCell* cell) noexcept
{
    cell->valid = 0;
    for (std::uint32_t n = std::exchange(cell->reads, 0); n; n = megaRead->entry[(n - 1) / 2].after[(n - 1) % 2])
        megaRead->place[(n - 1) / 2].tag = 0;
}

void VM::protoLosesNames() noexcept
{
    constexpr std::uint64_t kMost = 16;
    if (!chainMark)
        return;
    chainMark += std::uint64_t(1) << 48;
    if (chainMark >= kChainMark + (kMost << 48))
        chainMark = 0;
    if (ValidityCell* const cell = std::exchange(chainNames_, nullptr)) {
        endValidity(cell);
        releaseValidity(cell);
    }
}

ValidityCell* VM::absenceOf(JSObject* o)
{
    Dictionary& d = *o->rare()->dict;
    if (!d.absent) {
        d.absent = allocValidity();
        d.absent->refs = 1;
        d.absent->valid = 1;
    }
    return d.absent;
}

void VM::dictionaryGains(Dictionary& d) noexcept
{
    if (!d.absent)
        return;
    endValidity(d.absent);
    releaseValidity(d.absent);
    d.absent = nullptr;
}

ValidityCell* VM::validityOf(JSObject* proto)
{
    Rare& own = proto->rareOf(*this);
    if (own.validity) {
        if (own.validity->valid)
            return own.validity;
        releaseValidity(own.validity);  // the cell is gone from here; whatever holds it goes on holding it
        own.validity = nullptr;
    }
    // Make room in every list first, so that a failure leaves nothing half registered.
    for (JSObject* a = proto; a; a = a->proto(*this)) {
        Rare& r = a->rareOf(*this);
        if (r.protoUsers.size() == r.protoUsers.capacity()) {
            // Cells nobody but this list refers to, and cells of a prototype that is gone (no longer valid), are dead
            // weight: drop them before growing. (Each list holds a count of its cells: a chain's other lists drop theirs
            // as they grow, and the cell is free once the last lets go.)
            std::size_t kept = 0;
            for (ValidityCell* c : r.protoUsers) {
                if (c->refs == 1 || !c->valid)
                    releaseValidity(c);
                else
                    r.protoUsers[kept++] = c;
            }
            r.protoUsers.resize(kept);
            r.protoUsers.reserve(kept < 4 ? 4 : kept * 2);
        } else if (r.protoUsers.capacity() == 0) {
            r.protoUsers.reserve(4);
        }
        a->h.flags |= cellflags::kIsProto;
    }
    ValidityCell* cell = allocValidity();
    own.validity = cell;
    for (JSObject* a = proto; a; a = a->proto(*this)) {
        ++cell->refs;
        a->rare()->protoUsers.push_back(cell);
    }
    return cell;
}

ValidityCell* VM::holeStoreCell()
{
    JSObject* const ap = protos.array;
    if (!ap || ap->proto(*this) != protos.object)
        return nullptr;
    if (!holeCell_ || !holeCell_->valid) {
        if (holeCell_)
            releaseValidity(holeCell_);
        holeCell_ = validityOf(ap);
        retainValidity(holeCell_);
        bool plain = true;
        for (JSObject* o = ap; o && plain; o = o->proto(*this))
            o->forEachOwn(*this, [&](Key key, std::uint8_t, JSValue) {
                std::uint32_t index;
                if (arrayIndexOf(key, &index))
                    plain = false;
            });
        holePlain_ = plain;
    }
    return holePlain_ ? holeCell_ : nullptr;
}

const VM::DescriptorSlots* VM::descriptorSlotsOf(JSObject* o)
{
    if (o->cls() != ObjClass::Plain || !protos.object)
        return nullptr;
    DescriptorSlots& d = descriptorSlots[o->h.shape % std::size(descriptorSlots)];
    const bool above = descriptorAbove && descriptorAbove->valid;
    if (above && d.shape == o->h.shape)
        return &d;
    Shape* const s = o->shapeOf(*this);
    if (s->isDictionary() || s->proto != protos.object || proxyOf(protos.object))
        return nullptr;
    if (!above) {
        for (DescriptorSlots& e : descriptorSlots)
            e.shape = 0;
        ValidityCell* const cell = validityOf(protos.object);
        retainValidity(cell);
        if (descriptorAbove)
            releaseValidity(descriptorAbove);
        descriptorAbove = cell;
    }
    d.shape = 0;
    const Key names[] = {atoms.enumerable, atoms.configurable, atoms.value, atoms.writable, atoms.get, atoms.set};
    for (std::size_t k = 0; k < std::size(names); ++k) {
        std::uint8_t attrs = 0;
        const std::int32_t at = s->indexOf(names[k], &attrs);
        if (at < 0 ? protos.object->findOwn(*this, names[k]) != nullptr : (attrs & attr::kAccessor) != 0)
            return nullptr;
        d.at[k] = std::int16_t(at);
    }
    d.shape = o->h.shape;
    return &d;
}

bool VM::plainHoleStores()
{
    if (!holeStoreCell())
        return false;
    JSObject* const ap = protos.array;
    return ap->cls() != ObjClass::Array || static_cast<JSArray*>(ap)->length == 0;
}

bool VM::plainHoles(JSArray* a)
{
    const Shape* s = a->shapeOf(*this);
    if ((s->flags & (Shape::kDictionary | Shape::kIndexNames)) || !s->proto)
        return false;
    if (s->proto == protos.array)
        return plainHoleStores();
    const Rare* r = s->proto->rare();
    ValidityCell* c = r && r->validity && r->validity->valid ? r->validity : validityOf(s->proto);
    if (!c->holes) {
        bool plain = true;
        for (JSObject* o = s->proto; o && plain; o = o->proto(*this)) {
            plain = o == protos.array || o->cls() == ObjClass::Plain;
            o->forEachOwn(*this, [&](Key key, std::uint8_t, JSValue) {
                std::uint32_t index;
                if (arrayIndexOf(key, &index))
                    plain = false;
            });
        }
        c->holes = plain ? 1 : 2;
    }
    JSObject* const ap = protos.array;
    return c->holes == 1 && (ap->cls() != ObjClass::Array || static_cast<JSArray*>(ap)->length == 0);
}

HoleRec* VM::holeRecAt(CodeBlock* code, std::uint32_t index)
{
    if (HoleRec** const found = siteEntry(code->holeRecs, index))
        return *found;
    auto rec = std::make_unique<HoleRec>();
    const auto* const after = std::lower_bound(code->holeRecs.begin(), code->holeRecs.end(), index,
                                               [](const std::pair<std::uint32_t, HoleRec*>& e, std::uint32_t at) { return e.first < at; });
    code->holeRecs.insert(after, std::make_pair(index, rec.get()));
    return rec.release();
}

void VM::noteHoleShape(CodeBlock* code, std::uint32_t index, JSArray* a)
{
    const Shape* s = a->shapeOf(*this);
    if (!s->proto || a->h.shape == rootShapeFor(protos.array, 0)->id)
        return;  // a plain array's: compiled code knows it without a record
    ValidityCell* c;
    if (s->proto == protos.array) {
        // An array with properties of its own by name: `Array.prototype`'s cell says as much as `plainHoleStores`.
        c = holeStoreCell();
        if (c)
            c->holes = 1;
    } else {
        const Rare* r = s->proto->rare();
        c = r ? r->validity : nullptr;
    }
    if (!c || !c->valid || c->holes != 1)
        return;
    HoleRec* rec = holeRecAt(code, index);
    if (rec->shape == a->h.shape && rec->cell == c)
        return;
    retainValidity(c);
    if (rec->cell)
        releaseValidity(rec->cell);
    rec->shape = a->h.shape;
    rec->cell = c;
}

void VM::invalidateChain(JSObject* proto)
{
    if (!(proto->h.flags & cellflags::kIsProto))
        return;
    Rare* r = proto->rare();
    if (!r)
        return;
    SCRIPT_VM_CENSUS(ChainInvalidated);
    if (r->watched)
        watchedChanged(*r);
    if (r->validity) {
        endValidity(r->validity);
        releaseValidity(r->validity);
        r->validity = nullptr;
    }
    // Each of these cells is registered with every object of its chain, so this list reaches all of them: no walk
    // down to the objects that inherit from this one.
    for (ValidityCell* c : r->protoUsers) {
        endValidity(c);
        releaseValidity(c);
    }
    r->protoUsers.clear();
}

}  // namespace vm
}  // namespace internal
}  // namespace script

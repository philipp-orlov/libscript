// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// V-11: validity cells.
#include <algorithm>

#include "fixture.hpp"

using namespace vmtest;

namespace {

struct Chain
{
    Fixture f;
    JSObject *a, *b, *c;  // a <- b <- c: a is the root
    Chain()
    {
        a = f.vm.newObject(static_cast<JSObject*>(nullptr));
        b = f.vm.newObject(a);
        c = f.vm.newObject(b);
        a->putOwn(f.vm, f.key("m"), num(1));
        hold(toJSValue(c));
    }
    ~Chain() { unhold(toJSValue(c)); }
};

}  // namespace

TEST(aNewCellIsValidAndStaysTheSameCell)
{
    Chain t;
    ValidityCell* cell = t.f.vm.validityOf(t.c);
    CHECK(cell->valid);
    CHECK(t.f.vm.validityOf(t.c) == cell);
    CHECK(t.f.vm.validityOf(t.b) != cell);
    CHECK(t.c->isProto());
    CHECK(t.a->isProto());
}

TEST(addingAPropertyToAnAncestorInvalidatesTheChain)
{
    Chain t;
    ValidityCell* forC = t.f.vm.validityOf(t.c);
    ValidityCell* forB = t.f.vm.validityOf(t.b);
    ValidityCell* forA = t.f.vm.validityOf(t.a);
    // A cache's own counts: without them a cell is gone as soon as it is invalid.
    t.f.vm.retainValidity(forC);
    t.f.vm.retainValidity(forB);
    t.f.vm.retainValidity(forA);
    t.a->putOwn(t.f.vm, t.f.key("added"), num(2));
    CHECK(!forC->valid);
    CHECK(!forB->valid);
    CHECK(!forA->valid);
    ValidityCell* again = t.f.vm.validityOf(t.c);
    CHECK(again->valid);
    CHECK(again != forC);
    t.f.vm.releaseValidity(forC);
    t.f.vm.releaseValidity(forB);
    t.f.vm.releaseValidity(forA);
}

TEST(changingAValueDoesNotInvalidate)
{
    Chain t;
    ValidityCell* cell = t.f.vm.validityOf(t.c);
    t.a->putOwn(t.f.vm, t.f.key("m"), num(5));
    CHECK(cell->valid);
    CHECK(setProperty(t.f.vm, toJSValue(t.a), t.f.key("m"), num(6)));
    CHECK(cell->valid);
}

TEST(deletingChangingAttributesAndMovingThePrototypeInvalidate)
{
    {
        Chain t;
        ValidityCell* cell = t.f.vm.validityOf(t.c);
        t.f.vm.retainValidity(cell);
        CHECK(t.b->deleteOwn(t.f.vm, t.f.key("none")));  // nothing there: nothing changes
        CHECK(cell->valid);
        CHECK(t.a->deleteOwn(t.f.vm, t.f.key("m")));
        CHECK(!cell->valid);
        t.f.vm.releaseValidity(cell);
    }
    {
        Chain t;
        ValidityCell* cell = t.f.vm.validityOf(t.c);
        t.f.vm.retainValidity(cell);
        CHECK(t.a->setAttrs(t.f.vm, t.f.key("m"), attr::kEnumerable));
        CHECK(!cell->valid);
        t.f.vm.releaseValidity(cell);
    }
    {
        Chain t;
        ValidityCell* cell = t.f.vm.validityOf(t.c);
        t.f.vm.retainValidity(cell);
        JSObject* other = t.f.vm.newObject(static_cast<JSObject*>(nullptr));
        t.b->setProto(t.f.vm, other);
        CHECK(!cell->valid);
        t.f.vm.releaseValidity(cell);
        ValidityCell* fresh = t.f.vm.validityOf(t.c);
        CHECK(fresh->valid);
        t.a->putOwn(t.f.vm, t.f.key("late"), num(1));  // a is no longer on the chain
        CHECK(fresh->valid);
        other->putOwn(t.f.vm, t.f.key("late"), num(1));
        CHECK(!fresh->valid);
        release(toJSValue(other));
    }
}

TEST(anObjectThatIsNobodysPrototypeInvalidatesNothing)
{
    Fixture f;
    JSObject* lone = f.vm.newObject(static_cast<JSObject*>(nullptr));
    CHECK(!lone->isProto());
    lone->putOwn(f.vm, f.key("x"), num(1));
    CHECK(lone->rare() == nullptr || lone->rare()->protoUsers.empty());
    release(toJSValue(lone));
}

TEST(cellsNobodyHoldsAreReclaimedWhenAListGrows)
{
    Chain t;
    // Many short-lived chains under one root: the root's list must not grow without bound.
    for (int i = 0; i < 5000; ++i) {
        JSObject* leaf = t.f.vm.newObject(t.a);
        t.f.vm.validityOf(leaf);
        if (i % 50 == 49)
            t.f.ctx.collectGarbage();
    }
    CHECK(t.a->rare()->protoUsers.size() < 100);
}

TEST(aCellOutlivesItsObjectWhileSomethingHoldsIt)
{
    Fixture f;
    JSObject* a = f.vm.newObject(static_cast<JSObject*>(nullptr));
    JSObject* b = f.vm.newObject(a);
    ValidityCell* cell = f.vm.validityOf(b);
    f.vm.retainValidity(cell);
    hold(toJSValue(a));
    f.ctx.collectGarbage();
    // Its prototype is gone: what was learned from that chain holds no longer (a shape id it was learned with may be
    // given out again), but the cell stays readable for as long as something holds it.
    CHECK(!cell->valid);
    CHECK_EQ(cell->refs, std::uint32_t(2));  // ours, and the root's list
    a->putOwn(f.vm, f.key("x"), num(1));
    CHECK(!cell->valid);
    f.vm.releaseValidity(cell);
    unhold(toJSValue(a));
}

TEST(cellsOfGonePrototypesLeaveEveryListOfALongChain)
{
    // Short-lived prototypes under a chain of three long-lived objects: each object's list holds a count of every cell,
    // so a gone prototype's cell is held by three lists and never reaches one count. Its being invalid lets them go.
    Fixture f;
    JSObject* top = f.vm.newObject(static_cast<JSObject*>(nullptr));
    JSObject* mid = f.vm.newObject(top);
    JSObject* low = f.vm.newObject(mid);
    hold(toJSValue(low));
    for (int i = 0; i < 5000; ++i) {
        JSObject* leaf = f.vm.newObject(low);
        f.vm.validityOf(leaf);
        if (i % 50 == 49)
            f.ctx.collectGarbage();
    }
    CHECK(low->rare()->protoUsers.size() < 100);
    CHECK(mid->rare()->protoUsers.size() < 100);
    CHECK(top->rare()->protoUsers.size() < 100);
    unhold(toJSValue(low));
}

TEST(aCompileInFlightIsRefusedWhenWhatItRestsOnMoves)
{
    Chain t;
    VM& vm = t.f.vm;
    // What a compile rests on: a method of a prototype, and a variable.
    vm::Box box{};
    box.value = num(1);
    vm::Vec<const void*> rests;
    vm.compileRests = &rests;
    CHECK(vm.watchMethod(t.b, t.a));
    vm.watchBox(&box);
    vm.compileRests = nullptr;
    std::sort(rests.begin(), rests.end(), std::less<const void*>());
    CHECK_EQ(rests.size(), std::size_t(3));

    std::size_t since = vm.compileBegins();
    CHECK(vm.compileEnds(rests, since));  // nothing moved
    since = vm.compileBegins();
    int other = 0;
    vm.epochMoved(&other);
    CHECK(vm.compileEnds(rests, since));  // something else moved
    since = vm.compileBegins();
    vm.epochMoved();
    CHECK(!vm.compileEnds(rests, since));  // a change that names nothing
    since = vm.compileBegins();
    vm.boxWritten(&box);
    CHECK(!vm.compileEnds(rests, since));
    since = vm.compileBegins();
    t.a->putOwn(vm, t.f.key("m"), num(2));
    CHECK(vm.compileEnds(rests, since));  // data that nothing took for a constant
    CHECK(vm.watchField(t.a, t.a->indexOfSlot(t.a->findOwn(vm, t.f.key("m")))));
    since = vm.compileBegins();
    t.a->putOwn(vm, t.f.key("m"), num(2));
    CHECK(vm.compileEnds(rests, since));  // what it holds already
    since = vm.compileBegins();
    t.a->putOwn(vm, t.f.key("m"), num(3));
    CHECK(!vm.compileEnds(rests, since));

    // Two in flight: a change counts for those begun before it, and is forgotten with the last.
    since = vm.compileBegins();
    vm.epochMoved(rests[0]);
    const std::size_t later = vm.compileBegins();  // (not for one begun after it)
    vm.epochMoved(rests[1]);
    CHECK(!vm.compileEnds(rests, since));
    CHECK(!vm.compileEnds(rests, later));
    since = vm.compileBegins();
    CHECK(vm.compileEnds(rests, since));
    since = vm.compileBegins();
    vm.epochMoved(rests[0]);
    const std::size_t last = vm.compileBegins();
    CHECK(vm.compileEnds(rests, last));
    CHECK(!vm.compileEnds(rests, since));
}

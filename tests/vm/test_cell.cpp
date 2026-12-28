// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// V-3: cell header, allocation, destruction.
#include "fixture.hpp"
#include "script/internal/vm/bytecode.hpp"

using namespace vmtest;

TEST(headerIsSixteenBytesWithTheCountAtEight)
{
    CHECK_EQ(sizeof(CellHeader), std::size_t(16));
    CHECK_EQ(offsetof(CellHeader, rc), script::detail::kCellCountOffset);
}

TEST(aNewCellKnowsItsFamilyKindAndOwner)
{
    Fixture f;
    vm::Box* box = f.vm.newBox(num(1));
    CellPtr cell = reinterpret_cast<CellPtr>(box);
    CHECK(isVmCell(cell));
    CHECK(kindOf(cell) == Kind::Box);
    CHECK_EQ(int(headerOf(cell)->kind), 0x80 | int(Kind::Box));
    CHECK_EQ(headerOf(cell)->rc, std::uint32_t(0));  // nothing outside the heap holds it
    CHECK(&vmOf(cell) == &f.vm);
    CHECK_EQ(cellBytesOf(cell), sizeof(vm::Box));
    CHECK(reinterpret_cast<std::uintptr_t>(cell) % 16 == 0);
    CHECK(reinterpret_cast<std::uintptr_t>(cell) + sizeof(vm::Box) <= kAddressLimit);
    // An old cell is not mistaken for one.
    script::Value s = f.ctx.impl()->str("hello");
    CHECK(!isVmCell(script::detail::Access::ptr(s)));
    hold(JSValue::cell(cell));
    CHECK_EQ(headerOf(cell)->rc, std::uint32_t(1));
    CHECK_EQ(f.cells(), std::uint64_t(1));
    unhold(JSValue::cell(cell));
    CHECK_EQ(f.cells(), std::uint64_t(0));
}

TEST(aMillionBoxesNobodyHoldsAreCollected)
{
    Fixture f;
    const std::uint64_t bytes = f.heapBytes();
    for (int i = 0; i < 1000000; ++i)
        f.vm.newBox(num(i));
    CHECK_EQ(f.cells(), std::uint64_t(0));
    CHECK(f.heapBytes() <= bytes + 4096);
    std::vector<JSValue> held;
    for (int i = 0; i < 100000; ++i) {
        held.push_back(JSValue::cell(reinterpret_cast<CellPtr>(f.vm.newBox(num(i)))));
        hold(held.back());
    }
    CHECK_EQ(f.cells(), std::uint64_t(100000));
    for (int i = 0; i < 100000; ++i)
        CHECK_EQ(reinterpret_cast<vm::Box*>(held[i].asCell())->value.asInt32(), i);
    for (JSValue v : held)
        unhold(v);
    CHECK_EQ(f.cells(), std::uint64_t(0));
}

TEST(aLongChainOfBoxesIsMarkedWithoutRecursing)
{
    Fixture f;
    JSValue head = JSValue::undefined();
    for (int i = 0; i < 300000; ++i)
        head = JSValue::cell(reinterpret_cast<CellPtr>(f.vm.newBox(head)));
    hold(head);
    CHECK_EQ(f.cells(), std::uint64_t(300000));
    unhold(head);
    CHECK_EQ(f.cells(), std::uint64_t(0));
}

TEST(aLongChainOfObjectsIsMarkedWithoutRecursing)
{
    Fixture f;
    Key next = f.key("next");
    JSValue head = JSValue::null();
    for (int i = 0; i < 200000; ++i) {
        JSObject* o = f.vm.newObject(static_cast<JSObject*>(nullptr));
        o->putOwn(f.vm, next, head);
        head = toJSValue(o);
    }
    hold(head);
    CHECK_EQ(f.cells(), std::uint64_t(200000));
    unhold(head);
    CHECK_EQ(f.cells(), std::uint64_t(0));
}

TEST(aCellKeepsAStringThatOnlyItKnows)
{
    Fixture f;
    ContextImpl& rt = *f.ctx.impl();
    vm::Box* box = f.vm.newBox(JSValue::undefined());
    hold(JSValue::cell(reinterpret_cast<CellPtr>(box)));
    f.ctx.collectGarbage();
    const std::uint64_t strings = rt.traced->countCells(TraceHeap::Space::Leaves);
    box->value = JSValue::cell(rt.newString(u"a string only the box knows"));
    f.ctx.collectGarbage();
    CHECK_EQ(rt.traced->countCells(TraceHeap::Space::Leaves), strings + 1);
    CHECK(asString(box->value)->text() == StringView(u"a string only the box knows"));
    unhold(JSValue::cell(reinterpret_cast<CellPtr>(box)));
    f.ctx.collectGarbage();
    CHECK_EQ(rt.traced->countCells(TraceHeap::Space::Leaves), strings);
}

TEST(aFormatterOfRelativeTimesKeepsWhatItIsMadeWithThroughACollection)
{
    Fixture f;
    if (f.ctx.eval("typeof Intl").toString() != "object")
        return;
    f.ctx.impl()->gcStress = 1;
    CHECK_EQ(f.ctx.eval("JSON.stringify(new Intl.RelativeTimeFormat('en').formatToParts(3, 'day'))").toString(),
             std::string(R"([{"type":"literal","value":"in "},{"type":"integer","value":"3","unit":"day"},{"type":"literal","value":" days"}])"));
}

TEST(aCellThatOnlyTheMachineStackNamesLivesThroughACollectionTheEngineStarts)
{
    // A collection that a program's allocations bring looks at the stack of the C++ code that runs, and so at `o`.
    Fixture f;
    JSObject* o = f.vm.newObject(static_cast<JSObject*>(nullptr));
    o->putOwn(f.vm, f.key("a"), num(7));
    f.vm.collect(true);
    CHECK_EQ(f.ctx.impl()->traced->countCells(TraceHeap::Space::Cells) >= f.baseCells + 1, true);
    CHECK_EQ(o->findOwn(f.vm, f.key("a"))->asInt32(), 7);
}

TEST(cellsStillAliveWhenTheContextEndsAreFreedWithIt)
{
    // A handle the embedder forgot, and a cycle: the teardown frees both, which ASAN checks.
    script::Context::Options options = Fixture::options();
    auto ctx = std::make_unique<script::Context>(options);
    VM& vm = ctx->impl()->vm();
    Key self = vm.internKey("self");
    for (int i = 0; i < 1000; ++i) {
        JSObject* a = vm.newObject(static_cast<JSObject*>(nullptr));
        JSObject* b = vm.newObject(static_cast<JSObject*>(nullptr));
        retain(toJSValue(b));
        a->putOwn(vm, self, toJSValue(b));
        retain(toJSValue(a));
        b->putOwn(vm, self, toJSValue(a));
        JSArray* arr = vm.newArray(nullptr);
        arr->append(vm, toJSValue(a));
        arr->append(vm, JSValue::int32(5));
        hold(toJSValue(arr));  // forgotten
    }
    ctx.reset();
}

#if !defined(__SANITIZE_ADDRESS__)  // (there every buffer comes from the system)
TEST(aSmallPayloadTakesASmallBlock)
{
    // The payload pool has classes from 16 bytes: of many blocks of one size, some two are that class apart.
    Fixture f;
    script::internal::payload_cache::treeArena(false);  // (`startArena` cuts them closer)
    static const std::size_t sizes[][2] = {{16, 16}, {24, 32}, {40, 48}, {50, 64}, {100, 128}, {432, 448}};
    for (const std::size_t* p : sizes) {
        std::vector<std::uintptr_t> at;
        for (int i = 0; i < 256; ++i)
            at.push_back(reinterpret_cast<std::uintptr_t>(f.vm.allocPayload(p[0])));
        std::sort(at.begin(), at.end());
        std::uintptr_t least = ~std::uintptr_t(0);
        for (std::size_t i = 1; i < at.size(); ++i)
            least = std::min(least, at[i] - at[i - 1]);
        CHECK_EQ(least, std::uintptr_t(p[1]));
        CHECK_EQ(at[0] % 16, std::uintptr_t(0));
        for (std::uintptr_t block : at)
            f.vm.freePayload(reinterpret_cast<void*>(block), p[0]);
    }
}
#endif

TEST(leanVecIsAVectorInOnePointer)
{
    using script::internal::LeanVec;
    CHECK_EQ(sizeof(LeanVec<std::string>), sizeof(void*));
    LeanVec<std::string> v;
    CHECK(v.empty());
    CHECK(v.data() == nullptr);
    for (int i = 0; i < 100; ++i)
        v.push_back(std::to_string(i));
    while (v.size() < v.capacity())
        v.push_back("pad");
    const std::size_t full = v.size();
    v.push_back(v[0]);  // one of its own elements, while the buffer moves
    CHECK_EQ(v.size(), full + 1);
    CHECK_EQ(v.back(), std::string("0"));
    v.insert(v.begin() + 1, std::string("x"));
    CHECK_EQ(v[1], std::string("x"));
    CHECK_EQ(v[2], std::string("1"));
    v.erase(v.begin() + 1);
    CHECK_EQ(v[1], std::string("1"));
    v.resize(3);
    LeanVec<std::string> copy = v;
    LeanVec<std::string> moved = std::move(v);
    CHECK(v.empty());
    CHECK_EQ(moved.size(), std::size_t(3));
    CHECK_EQ(copy[2], std::string("2"));
    copy.resize(5, "y");
    CHECK_EQ(copy[4], std::string("y"));
    copy.assign(std::size_t(2), "z");
    CHECK_EQ(copy.size(), std::size_t(2));
    CHECK_EQ(copy[1], std::string("z"));
    copy = moved;
    CHECK_EQ(copy[0], std::string("0"));
    copy.clear();
    CHECK(copy.empty());
    CHECK(copy.capacity() >= 3);
    copy.shrink_to_fit();
    CHECK(copy.data() == nullptr);

    LeanVec<std::uint32_t> n;
    n.resize(7);
    for (const std::uint32_t x : n)
        CHECK_EQ(x, std::uint32_t(0));
    const std::uint32_t some[3] = {1, 2, 3};
    n.assign(some, some + 3);
    n.insert(n.begin(), some + 1, some + 3);
    CHECK_EQ(n.size(), std::size_t(5));
    CHECK_EQ(n[0], std::uint32_t(2));
    CHECK_EQ(n[1], std::uint32_t(3));
    CHECK_EQ(n[2], std::uint32_t(1));
    n.erase(n.begin(), n.begin() + 2);
    CHECK_EQ(n.front(), std::uint32_t(1));
    n.pop_back();
    CHECK_EQ(n.back(), std::uint32_t(2));
}

TEST(aCodeBlockStaysSmall)
{
    // A program has a block for each function, called or not: one pointer for each vector, no gaps around the flags.
    CHECK(sizeof(vm::CodeBlock) <= 448);
    // A function of an image that has not run is a head only.
    CHECK(sizeof(vm::CodeHead) <= 192);
}
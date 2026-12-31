// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// V-4: shapes.
#include <random>

#include "fixture.hpp"

using namespace vmtest;

namespace {

std::int32_t bruteForce(Shape* s, Key k)
{
    for (std::uint32_t i = 0; i < s->count; ++i)
        if (s->entryAt(i).key == k)
            return std::int32_t(i);
    return -1;
}

}  // namespace

TEST(sameKeysInTheSameOrderShareAShape)
{
    Fixture f;
    Shape* root = f.vm.rootShapeFor(nullptr, 3);
    Key a = f.key("a"), b = f.key("b");
    Shape* ab1 = root->after(f.vm, a, attr::kDefault)->after(f.vm, b, attr::kDefault);
    Shape* ab2 = root->after(f.vm, a, attr::kDefault)->after(f.vm, b, attr::kDefault);
    Shape* ba = root->after(f.vm, b, attr::kDefault)->after(f.vm, a, attr::kDefault);
    CHECK(ab1 == ab2);
    CHECK(ab1 != ba);
    CHECK_EQ(ab1->count, std::uint32_t(2));
    CHECK(ab1->root == root);
    CHECK_EQ(ab1->indexOf(a), 0);
    CHECK_EQ(ab1->indexOf(b), 1);
    CHECK_EQ(ba->indexOf(a), 1);
    CHECK_EQ(ba->indexOf(b), 0);
    CHECK_EQ(ab1->indexOf(f.key("c")), -1);
    // The attributes are part of the transition.
    Shape* ro = root->after(f.vm, a, attr::kEnumerable);
    CHECK(ro != root->after(f.vm, a, attr::kDefault));
    std::uint8_t attrs = 0;
    CHECK_EQ(ro->indexOf(a, &attrs), 0);
    CHECK_EQ(int(attrs), int(attr::kEnumerable));
}

TEST(shapesAreFoundByIdAndHoldThePrototype)
{
    Fixture f;
    JSObject* proto = f.vm.newObject(static_cast<JSObject*>(nullptr));
    Shape* root = f.vm.rootShapeFor(proto, 3);
    CHECK(root->proto == proto);
    CHECK(f.vm.rootShapeFor(proto, 3) == root);
    CHECK(f.vm.rootShapeFor(nullptr, 3) != root);
    CHECK(f.vm.shapeById(root->id) == root);
    CHECK(proto->isProto());
    Shape* child = root->after(f.vm, f.key("x"), attr::kDefault);
    CHECK(child->proto == proto);
    CHECK(f.vm.shapeById(child->id) == child);
    // An object of the shape keeps the prototype; with none left, both go.
    JSObject* o = f.vm.newObject(proto);
    const std::uint32_t shapes = f.vm.shapesAlive();
    hold(toJSValue(o));
    CHECK_EQ(f.cells(), std::uint64_t(2));
    CHECK(f.vm.rootShapeFor(proto, 3) == root);
    unhold(toJSValue(o));
    CHECK_EQ(f.cells(), std::uint64_t(0));
    CHECK(f.vm.shapesAlive() < shapes);
}

TEST(indexOfAgreesWithABruteForceScanForOneTo300Properties)
{
    Fixture f;
    std::vector<Key> keys;
    for (int i = 0; i < 400; ++i)
        keys.push_back(f.key("k" + std::to_string(i)));
    Shape* s = f.vm.rootShapeFor(nullptr, 3);
    std::mt19937 rng(5);
    for (std::uint32_t n = 1; n <= 300; ++n) {
        s = s->after(f.vm, keys[n - 1], std::uint8_t(1 + rng() % 7));
        if (!s) {
            // The run-time-name limit applies to one shape's transitions, never to a chain of single ones.
            CHECK(false);
            return;
        }
        CHECK_EQ(s->count, n);
        if (n <= 12 || n % 17 == 0) {
            for (Key k : keys) {
                const std::int32_t want = bruteForce(s, k);
                std::uint8_t attrs = 0;
                CHECK_EQ(s->indexOf(k, &attrs), want);
                if (want >= 0)
                    CHECK_EQ(int(attrs), int(s->entryAt(std::uint32_t(want)).attrs));
            }
        }
    }
}

TEST(aNameMadeAtRunTimeIsLimitedToSoManyTransitionsPerShape)
{
    Fixture f;
    JSObject* proto = f.vm.newObject(static_cast<JSObject*>(nullptr));
    Shape* root = f.vm.rootShapeFor(proto, 3);  // a root of its own: the built-ins used up the shared one's names
    std::uint32_t made = 0;
    for (std::uint32_t i = 0; i < kMaxRuntimeTransitions + 10; ++i) {
        StringCell* name = f.ctx.impl()->intern(script::internal::fromUtf8("dyn" + std::to_string(i)));
        if (root->after(f.vm, asCell(name), attr::kDefault))
            ++made;
    }
    CHECK_EQ(made, kMaxRuntimeTransitions);
    // A name the source spells has no such limit.
    for (int i = 0; i < 40; ++i) {
        StringCell* name = f.ctx.impl()->intern(script::internal::fromUtf8("src" + std::to_string(i)));
        name->bits |= StringCell::kInSource;
        CHECK(root->after(f.vm, asCell(name), attr::kDefault) != nullptr);
    }
}

TEST(manyTransitionsFromOneShapeAreAllFound)
{
    Fixture f;
    Shape* root = f.vm.rootShapeFor(nullptr, 3);
    std::vector<std::pair<Key, Shape*>> made;
    for (int i = 0; i < 200; ++i) {
        StringCell* name = f.ctx.impl()->intern(script::internal::fromUtf8("t" + std::to_string(i)));
        name->bits |= StringCell::kInSource;
        made.push_back({asCell(name), root->after(f.vm, asCell(name), attr::kDefault)});
    }
    for (auto& [k, s] : made)
        CHECK(root->after(f.vm, k, attr::kDefault) == s);
}

TEST(theShapeTableIsCappedAndObjectsBecomeDictionaries)
{
    Fixture f;
    f.vm.maxShapes = f.vm.shapesAlive() + 5;
    JSObject* o = f.vm.newObject(static_cast<JSObject*>(nullptr));
    for (int i = 0; i < 20; ++i)
        o->putOwn(f.vm, f.key("m" + std::to_string(i)), num(i));
    CHECK(o->isDictionary(f.vm));
    for (int i = 0; i < 20; ++i) {
        JSValue* slot = o->findOwn(f.vm, f.key("m" + std::to_string(i)));
        CHECK(slot && slot->asInt32() == i);
    }
    release(toJSValue(o));
}

TEST(shapeIdsOfDictionariesAreReused)
{
    Fixture f;
    const std::uint32_t before = f.vm.shapesAlive();
    for (int round = 0; round < 50; ++round) {
        JSObject* o = f.vm.newObject(static_cast<JSObject*>(nullptr));
        o->putOwn(f.vm, f.key("x"), num(1));
        o->toDictionary(f.vm);
        CHECK(o->isDictionary(f.vm));
        f.ctx.collectGarbage();
    }
    CHECK(f.vm.shapesAlive() <= before + 3);
}

TEST(aShapeIsOneBlockOf128Bytes)
{
    // A program of thousands of functions and object literals has tens of thousands of shapes.
    CHECK(sizeof(vm::Shape) <= 128);
}

TEST(aShapeWithManyTransitionsFindsEachOfThem)
{
    Fixture f;
    // Past `kScanLimit` transitions a shape finds one through its index, made then (30: fewer than `kMaxRuntimeTransitions`).
    Shape* root = f.vm.rootShapeFor(nullptr, 3);
    std::vector<Shape*> made;
    std::vector<Key> keys;
    for (int i = 0; i < 30; ++i) {
        keys.push_back(f.key("transition" + std::to_string(i)));
        made.push_back(root->after(f.vm, keys.back(), attr::kDefault));
        CHECK(made.back() != nullptr);
    }
    for (int i = 0; i < 30; ++i) {
        CHECK(root->findTransition(keys[i], attr::kDefault) == made[i]);
        CHECK(root->findTransition(keys[i], attr::kWritable) == nullptr);
    }
}
TEST(dictionariesOfOnePrototypeShareOneShapeAndSpendNoId)
{
    Fixture f;
    const std::uint32_t used = f.vm.memoryFigures().shapeIdsUsed;
    JSObject* first = nullptr;
    for (int round = 0; round < 1000; ++round) {
        JSObject* o = f.vm.newObject(static_cast<JSObject*>(nullptr));
        o->putOwn(f.vm, f.key("x"), num(1));
        o->toDictionary(f.vm);
        CHECK(o->isDictionary(f.vm));
        CHECK(o->shapeOf(f.vm)->flags & Shape::kSharedDict);
        if (!first)
            first = o;
        else {
            CHECK_EQ(o->h.shape, first->h.shape);
            release(toJSValue(o));
        }
    }
    release(toJSValue(first));
    CHECK(f.vm.memoryFigures().shapeIdsUsed <= used + 4);
}

TEST(theBudgetOfCachedDictionariesCountsThoseAlive)
{
    // More dictionaries than the budget, each read often enough for a cache, made and dropped one after another: the last
    // is still cached (the count is of those alive, not of those ever made).
    Fixture f;
    script::Value make = f.ctx.eval("(function () { var o = {}; for (var i = 0; i < 600; i++) o['p' + i] = i;"
                                    " var s = 0; function rd(x) { return x.p5; } for (var k = 0; k < 16; k++) s += rd(o); return s; })",
                                    "<t>", script::Language::JavaScript);
    for (int i = 0; i < 20000; ++i)
        (void)make.call({});
    f.ctx.collectGarbage();
    CHECK(f.vm.cachedDictionaries < 64);
}

// Shape ids are recycled once their indexes wear out: with two uses an index and 4,096 indexes, a class made in each
// of many calls from the host (cycles collected now and then) would run out of ids at once without it.
TEST(wornOutShapeIdsAreRecycledAtTheHost)
{
    Fixture f;
    f.vm.shapeGenerations = 2;
    f.vm.shapeIndexLimit = f.vm.shapesAlive() + 4096;
    f.ctx.eval("var total = 0; function make(i) { class A { constructor() { this.x = i; } get y() { return this.x + 1; } }"
               " const p = { k: i }; const o = Object.create(p); o['n' + (i & 3)] = i; return new A().y + o.k + Object.keys(o).length; }");
    for (int round = 0; round < 3000; ++round) {
        const int got = f.ctx.eval("var s = 0; for (var i = 0; i < 20; i++) s += make(i); total += s; s").toInt();
        if (round % 10 == 9)
            f.ctx.collectGarbage();  // (a class and its prototype are a cycle: they go when cycles are collected)
        CHECK_EQ(got, 20 + 2 * 190 + 20);
        if (got != 20 + 2 * 190 + 20)
            break;
    }
    CHECK(f.vm.shapeRecycles > 0);
    CHECK_EQ(f.ctx.eval("total").toDouble(), 3000.0 * (20 + 2 * 190 + 20));
}

// What is kept by a shape's id (the names of `Object.keys`, the tables and typed arrays that iterate as made) goes before the
// id is another shape's.
TEST(whatAShapeIdStoodForGoesWhenItIsRecycled)
{
    Fixture f;
    f.vm.shapeGenerations = 2;
    f.ctx.eval("var bad = 0; function round(r) { for (let i = 0; i < 8; i++) { const n = (r * 7 + i * 5) % 11 + 1, p = { k: i }, own = r + i & 1;"
               " for (let t = 0; t < 4; t++) { const o = Object.create(p); for (let j = 0; j < n; j++) o['n' + j] = j; if (Object.keys(o).length !== n) bad++; }"
               " const M = own ? class extends Map { *[Symbol.iterator]() { yield 7; } } : class extends Map {};"
               " const U = own ? class extends Uint8Array { *[Symbol.iterator]() { yield 7; } } : class extends Uint8Array {};"
               " for (let t = 0; t < 4; t++) { let c = 0; for (const x of new M([[1, 2], [3, 4]])) c++; for (const x of new U(3)) c++;"
               " if (c !== (own ? 2 : 5)) bad++; } } }");
    for (int round = 0; round < 3000; ++round) {
        f.ctx.eval("round(" + std::to_string(round) + ")");
        if (round % 10 == 9)
            f.ctx.collectGarbage();
    }
    CHECK(f.vm.shapeRecycles > 0);
    CHECK_EQ(f.ctx.eval("bad").toInt(), 0);
}

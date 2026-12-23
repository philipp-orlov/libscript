function* a() { const x = yield 1; const y: string = yield "a"; return true; }
a().next().value.foo; for (const x of a()) x.foo; const r = a().next(); if (r.done) r.value.foo; else r.value.foo;
function* b(): Generator<1 | 2, string, number> { const x = yield 1; x.foo; yield 3; return 1; } b().next("x");
b().next(1);
b().return(1);
b().throw(1).value.foo;
function* c(): Iterator<number> { yield "a"; }
function* d(): IterableIterator<number> { yield* ["a"]; yield* a(); yield* 1; }
function* e() { const x = yield* b(); x.foo; yield* e2(); }
function* e2() { yield 1n; }
for (const x of e()) x.foo;
function* f() { } f().next().value.foo;
function* g() { yield; }
function* h() { while (true) { const c = yield 1; if (c) return c; } }
function* i(): Generator { const x = yield 1; x.foo; }
const j = function* <T>(x: T) { yield x; return [x]; };
for (const x of j("a")) x.foo;
const k: () => Iterable<string> = function* () { yield 1; };
const l: () => Generator<number, void, string> = function* () { const x = yield 1; x.foo; };
function take<T>(g: () => Generator<T, unknown, T>) { return null! as T; } take(function* () { yield 1; }).foo;

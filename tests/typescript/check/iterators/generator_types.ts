function* a() { const x = yield 1; x.foo; return "r"; }
const g = a();
g.next().value.foo;
g.next(1).foo;
function* b(): Generator<number, string, boolean> { const x = yield "a"; x.foo; yield 1; return 2; }
b().next("x");
function* c(): Iterable<string> { yield 1; yield* [1]; yield* ["x"]; yield* c(); }
function* d(): number { yield 1; }
const e = function* () { yield* a(); };
for (const x of e()) x.foo;
function* f() { const r = yield* a(); r.foo; }
function* h(): Generator<1> { yield; yield 2; }
function* i() { yield Promise.resolve(1); }
for (const x of i()) x.foo;
function* j<T>(xs: T[]): Generator<T> { for (const x of xs) yield [x]; }
const [k] = j(["a"]);
k.foo;
function* l() { }
l().next().value.foo;

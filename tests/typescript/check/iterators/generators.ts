function* a() { yield 1; yield "s"; return true; }
const ia = a();
const n: number = ia.next().value;
for (const x of a()) x.foo;
function* b(): Generator<number, string, boolean> { const q = yield 1; q.foo; yield "s"; return 1; }
b().next(1); b().next(true);
function* c(): Iterable<number> { yield "x"; }
function* d(): number { yield 1; }
function* e() { const x = yield; const y: string = yield 1; yield* [1, 2]; const r = yield* b(); r.foo; yield* 1; }
const g = { *gen() { yield 1; }, *[Symbol.iterator]() { yield "a"; } };
for (const x of g) x.foo;
[...g.gen()].foo;
function* f(): IterableIterator<string> { return 1; }
function* h() { yield* h(); }
function* i(): Iterator<number> { yield* ["a"]; }
const [p, q] = a();
p.foo;

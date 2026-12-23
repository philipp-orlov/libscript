async function* a() { yield 1; yield Promise.resolve("s"); return true; }
async function b() { for await (const x of a()) x.foo; const r = await a().next(); r.value.foo; a().next().value; }
async function* c(): AsyncGenerator<number> { yield "s"; }
async function* d(): AsyncIterable<string> { yield 1; yield* a(); yield* ["a"]; yield* [Promise.resolve("s")]; }
async function* e(): Generator<number> { yield 1; }
async function* f(): Promise<number> { yield 1; }
class A { async *[Symbol.asyncIterator]() { yield this; } async *m(): AsyncIterableIterator<number> { const x = yield 1; } }
async function g() { for await (const x of new A()) x.foo; for (const x of new A()) {} [...new A()]; }
const bad = { [Symbol.asyncIterator]() { return { next() { return { value: 1, done: false }; } }; } };
async function h() { for await (const x of bad) {} }

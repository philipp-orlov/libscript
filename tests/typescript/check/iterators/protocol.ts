class A { [Symbol.iterator]() { return { next: () => ({ done: false, value: 1 }) }; } }
class B { [Symbol.iterator]() { return { next: () => 1 }; } }
class C { [Symbol.iterator]() { return {}; } }
class D { [Symbol.iterator] = 1; }
class E { [Symbol.iterator](x: number) { return [1].values(); } }
class F { *[Symbol.iterator]() { yield "a"; yield 1; } }
for (const x of new A()) x.foo;
for (const x of new B()) x;
for (const x of new C()) x;
for (const x of new D()) x;
for (const x of new E()) x;
for (const x of new F()) x.foo;
for (const x of {}) x;
for (const x of 1) x;
for (const x of null) x;
for (const x of [1] as number[] | undefined) x;
for (const x of "abc") x.foo;
for (const x of new Map([["a", 1]])) x.foo;
const [p] = new B();
const [q, r] = new F();
q.foo;
const s = [...new F()];
s[0].foo;
const t = [...new C()];
Array.from(new F()).foo;
new Set(new F()).foo;
Math.max(...new F());
declare const u: string[] | Set<number>; for (const x of u) x.foo; [...u].foo;

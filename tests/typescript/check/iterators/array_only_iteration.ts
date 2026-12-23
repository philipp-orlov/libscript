// @lib: es5
declare let o: { a: number }, u: string | number[], n: never, s: string, t: [1, "a"], maybe: undefined | number[];
declare let arrayLike: { length: number; [i: number]: string };
for (const x of o);
for (const x of u) x.foo;
for (const x of n);
for (const x of s) x.foo;
for (const x of t) x.foo;
for (const x of maybe);
for (const x of arrayLike);
const [a] = o;
const [b] = u;
const [d] = s;
const [e, f, g] = t;
const [h] = maybe;
const [i] = arrayLike;
const spread = [...o, ...u, ...s, ...t];
spread.foo;
let q: number;
[q] = s;
for (q of s);
const [...rest] = t;
rest.foo;
Math.max(...o);
Math.max(...s);
function* gen() { const x = yield 1; return 2; }
for (const x of gen());

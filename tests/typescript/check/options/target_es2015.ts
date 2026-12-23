// @target: es2015
// @lib: es2015
export class A { static #p = 1; x = 1; static { } #m() { } accessor q = 1; }
async function f() { }
async function* g() { yield 1; }
const { a, ...b } = { a: 1, c: 2 };
const c = 1 ** 2;
const d = a ?? 1;
let e = a?.toFixed();
e ||= "x";
const h = 1n;
const i = 1_000;
/(?<x>a)/u;
/a/s;
/a/d;
/a/v;
/(?<=a)b/;
try { } catch { }
import("x");
await 1;
for await (const x of []) { } [1].includes(1);
import.meta;
const s = `a`;
class B { async *m() { } get [Symbol.toStringTag]() { return "x"; } } using r = null;

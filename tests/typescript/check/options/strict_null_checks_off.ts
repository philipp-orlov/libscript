// @strictNullChecks: false
let n: number = null;
n = undefined;
let s: string | null;
s.length;
let u = undefined;
let nl = null;
u.foo;
declare const o: { a?: { b: number } };
o.a.b.foo;
[1].find(x => x > 1).toFixed();
function f(x?: number) { return x.toFixed(); } f(null);
f();
const a = [null, 1];
a[0].foo;
const never: never = null;
function g(): number { }
function h(): string { return null; }
if (n === null) n.foo;
let x: null = 1;
let un: undefined = "s";
type T = string | undefined;
const t: T = 1;
let v: void = null;
const arr = [];
arr.push(1);
arr;
let w;
w = null;
w.foo;
enum E { A }
const e: E = null;
class K { p: number; }
const { q } = { q: null };
q.foo;
null + 1;
undefined.x;
null.x;

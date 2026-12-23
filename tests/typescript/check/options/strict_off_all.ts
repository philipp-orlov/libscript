// @strict: false
let a: string = null;
let b: number = undefined;
a.foo;
function c(x, y?) { return x; } c(1).foo;
c();
let d = null;
d = 1;
d.foo;
let e = [];
e.push("a");
e = 1;
class K { x: string; y; }
new K().x.length;
function f() { this.z; }
const g: { a: string } = { a: null };
g.a = undefined;
let h: (x: string) => void = (x: "a") => { };
try { } catch (e) { e.foo; }
function i(x: string | undefined) { x.length; const y: string = x; x.foo; }
const { j } = {} as { j?: number };
j.toFixed();
null + 1;
let k: never = 1;
f.call(1, 2, 3);
const l = { p: null };
l.p = 1;
const m: string[] = [null, 1];
type T = string | null;
declare let n: T;
n.foo;
type U = NonNullable<undefined>;
declare let o: U;
o.foo;
[].push(1);
const q = undefined;
q.foo;
undefined.foo;
let r = { v: undefined };
r.v.foo;

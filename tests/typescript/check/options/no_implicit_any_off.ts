// @noImplicitAny: false
function f(a, { b }, ...c) { a.x; b.y; c[0].z; }
let x;
x = 1;
x.foo;
const o = {};
o["a"];
({ a: 1 })["b"];
const g = a => a;
declare const k: string;
({ a: 1 })[k];
let arr = [];
arr.push(1);
arr.push("s");
arr.foo;
class K { p; m(q) { this.zz; } }
import y from "nope";
function h() { return h(); }
function t() { this.x; }
new f(1, {});
let n = null;
n = 1;
for (const q in o) o[q];

// @checkJs: true
// @strict: false
function f(a, b) { return a.x; } f(1);
f();
f(1, 2, 3);
let n = null;
n = 1;
n = "s";
let u;
u = 1;
u.foo;
let arr = [];
arr.push(1);
arr.push("s");
arr[0].foo;
const o = { a: 1 };
o.b;
o.b = 1;
/** @type {string} */ let s = null;
s = 1;
class K { m() { this.x = 1; } n() { this.x.foo; this.zz; } } parseInt(1);
document.getElementById("a").value;
[1].map(x => x.foo);

// @checkJs: true
/** @type {{ a: number, b?: string }} */
let o = { a: 1 };
o.a = "x"; o.b.length; o.c = 1;
const e = {}; e.x = 1; e.x.foo; e.y;
let u; u = 1; u.foo; let n = null; n = "a"; n.foo;
var arr = []; arr.push(1); arr[0].foo;
function f(a, b) { return a + b; } f(1); f(1, 2, 3).foo;
function g() { return arguments.length; } g(1, 2).foo;
/** @param {string} [x] */ function h(x) { x.length; } h(); h(1);
/** @param {...number} xs */ function i(...xs) { xs.foo; } i(1, "a");
/** @returns {string} */ function j() { return 1; }
/** @type {function(string): number} */ const k = x => x.foo;
/** @type {(x: string) => number} */ const l = x => x;
class A { constructor() { this.v = 1; this.w = null; } m() { this.v.foo; this.w; this.z; this.q = 1; } }
new A().q.foo;
new A().v = "a";

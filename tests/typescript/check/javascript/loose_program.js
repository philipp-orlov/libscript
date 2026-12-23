// @checkJs: true
// @strict: false
class A { constructor() { this.a = null; this.b = undefined; this.c = []; this.d = {}; } m() { this.a = 1; this.b = "s"; this.c.push(1); this.d.x = 1; this.d.y.zz; this.a.zz; this.nope; } }
const a = new A(); a.a.zz; a.b.zz; a.c.zz; a.c[0].zz; a.d.q;
function P(x) { this.x = x; if (!(this instanceof P)) return new P(x); } P.prototype.f = function (y) { return this.x + y; }; var p = new P(1); p.f(2).zz; p.x.zz; p.nope; P(1).zz;
var o = { a: 1 }; o.b = 2; o.b.zz; o.a = "s"; var o2 = {}; o2.x = 1; o2.y.z; let n = null; n = 1; n.zz; let u; u.zz; u = "s"; u.zz; let e = []; e.push("s"); e[0].zz; e = 1;
function f(a, b) { return a + b; } f(1); f(1, 2, 3); f().zz; const g = (x = 1, { y } = {}) => x + y; g("s"); g(1, { y: 1, z: 2 });
var x1 = x1 || {}; x1.a = 1; x1.a.zz; if (typeof window !== "undefined") { window.foo = 1; } global1 = 2; module.zz; arguments;
switch (n) { case "a": break; } for (var k in o) { k.zz; o[k].zz; } const { q, r: { s } } = o; [1, 2].map(x => x.zz); JSON.parse("").a.b; new Date() - 1; "a" * 1; !n.a.b; null.x; undefined.y;

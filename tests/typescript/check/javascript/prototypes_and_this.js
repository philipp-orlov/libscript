// @checkJs: true
function Point(x, y) { this.x = x; this.y = y; }
Point.prototype.norm = function () { return Math.sqrt(this.x * this.x + this.y * this.y); };
Point.prototype = { ...Point.prototype, dist(p) { return p.x - this.x; } };
Point.origin = new Point(0, 0);
const p = new Point(1, 2); p.norm().zz; p.dist(p).zz; p.zz; Point.origin.x.zz; Point.zz;
class A { constructor() { this.a = 1; this.b = null; this.c = []; this.d = undefined; if (this.a) this.e = "s"; } m() { this.a = "s"; this.f = 1; this.e.zz; this.b = 1; this.c.push("x"); } }
const a = new A(); a.a.zz; a.b.zz; a.c.zz; a.d.zz; a.e.zz; a.f.zz; a.g;
A.prototype.extra = 1; a.extra; A.stat = 1; A.stat.zz;
class B extends A { constructor() { super(); this.a.zz; this.h = this.a; } m() { super.m(); return 1; } }
new B().h.zz;
var ns = ns || {}; ns.x = 1; ns.sub = ns.sub || {}; ns.sub.f = function () { return 1; }; ns.sub.f().zz; ns.y;
var N = {}; N.K = class { constructor() { this.v = 1; } }; new N.K().v.zz; /** @type {N.K} */ let nk;
const fn = () => 1; fn.meta = "x"; fn.meta.zz; fn.nope;
function outer() { outer.count = (outer.count || 0) + 1; return outer.count; } outer.count.zz;
const o = {}; Object.defineProperty(o, "ro", { value: 1, writable: false }); o.ro = 2; o.ro.zz;
Object.defineProperty(o, "acc", { get() { return "s"; }, set(v) { } }); o.acc.zz; o.acc = 1;
let e = Object.create(null); e.x = 1; e.x.zz;
let u; u = 1; u.zz; u = "s"; u.zz;
let arr = []; arr.push(1); arr.zz; arr[0].zz;

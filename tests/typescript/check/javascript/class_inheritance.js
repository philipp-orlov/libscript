// @checkJs: true
class A { m() { return 1; } get g() { return 1; } get s() { return 1; } set s(v) { } static st = 1; o = { a: 1 }; }
class B extends A { x() { this.m = () => 2; this.g = 2; this.s = "x"; this.o = { a: "s" }; this.o.a.zz; this.m().zz; this.nw = 1; } static y() { this.st = "s"; this.st.zz; this.ns = 1; } }
class C extends A { constructor() { super(); this.m = () => 2; this.g = 2; this.s = "x"; this.o = { a: "s" }; this.o.a.zz; } static { this.st = "s"; this.ns = 1; } }
new B().nw.zz; B.ns.zz; C.ns.zz; new B().m().zz; new C().o.a.zz; new C().g.zz;
class D { constructor() { this.a = 1; this["b"] = 1; this["c" + 1] = 1; const self = this; self.d = 1; (() => { this.e = 1; })(); function f() { this.f = 1; } } }
const d = new D(); d.a.zz; d.b.zz; d.c1; d.d; d.e.zz; d.f;
class E { init() { this.x = 1; } reset() { this.x = null; this.y = undefined; this.z = []; } use() { this.x.zz; this.y.zz; this.z.zz; this.z.push(1); } }
class F extends (class { constructor() { this.k = 1; } }) { u() { this.k.zz; this.k = "s"; } }
class G { a = 1; constructor() { this.a = "s"; this.b = this.a; } get c() { return this.b; } }
new G().b.zz; new G().c.zz;
class H { constructor(n) { this.n = n; this.o = n || 1; this.p = n ? "a" : 2; this.q = [1]; this.r = {}; this.r.s = 1; this.t = new Map(); this.u = () => this.n; } }
const h = new H(1); h.n.zz; h.o.zz; h.p.zz; h.q.zz; h.r.s; h.t.zz; h.t.get(1).zz; h.u().zz;
class I { static #c = 0; static inc() { return ++this.#c; } #priv() { return 1; } pub() { return this.#priv().zz; } } I.inc().zz; new I().#priv;
class J extends Unknown { m() { this.x.zz; } } new J().any;
class K extends Array { m() { this.push(1); this[0].zz; } } new K().m(); class L extends null { }
/** @template T */ class Stack { constructor() { /** @type {T[]} */ this.items = []; } /** @param {T} x */ push(x) { this.items.push(x); return this; } /** @returns {T | undefined} */ pop() { return this.items.pop(); } }
/** @type {Stack<number>} */ const st = new Stack(); st.push("s"); st.pop().zz; new Stack().push(1).pop().zz;

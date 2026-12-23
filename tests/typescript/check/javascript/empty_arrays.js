// @checkJs: true
// @noImplicitAny: false
const a = []; a.push(1); a[0].foo; let b = []; b = [1]; b.zz; function f(p = [], q = null, r = undefined, s = {}) { p.push(1); p[0].foo; q.foo; r.foo; s.foo; q = 1; } f([1], 1, 1, 1);
class A { a = []; b = null; c = undefined; d; e = {}; constructor() { this.f = []; this.g = null; this.h = undefined; this.d = 1; this.d.foo; this.i = 1; this.i.foo; this.j = {}; } m() { this.a.push(1); this.a[0].foo; this.b.foo; this.c.foo; this.d.foo; this.e.foo; this.f.push(1); this.f[0].foo; this.g.foo; this.h.foo; this.i.foo; this.j.foo; } }
const o = { a: [], b: null, c: undefined }; o.a.push(1); o.a[0].foo; o.b = 1; o.b.foo; o.c = 1; let u; u.foo; u = 1; u.foo; let n = null; n.foo; n = 1; n.foo; let un = undefined; un.foo; var k; k.foo;
const ae = {}; ae.x = []; ae.x.push(1); ae.y = null; ae.y.foo; function g() { return []; } g().push(1); const h = () => null; h().foo; const [d1 = []] = []; d1.push(1);
export {};

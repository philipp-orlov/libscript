function f() { return { a: f.zz, b: 1 }; }
const o = { m() { return [this.zz, 1]; }, k: 1 };
const h = () => ({ q: h.zz });
function g(a = [g.zz, 1]) { return { a, b: g.yy }; }
class A { static s() { return { x: A.s.zz }; } n() { return { y: this.n.zz }; } }
const q = { get p() { return { z: this.zz }; }, t() { return { u() { return this.zz; } }; } };
function w() { const x: number = w; return { x, y: w.zz }; }
function v() { if (v.zz) return 1; return { a: v.yy }; }
export {};

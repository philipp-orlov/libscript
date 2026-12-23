// @checkJs: true
exports.a = 1; exports.b = "s"; exports.c = true; exports.d = 1n; exports.e = [1]; exports.f = { x: 1 }; exports.g = null; exports.h = undefined; exports.i = -1; exports.j = `t`;
exports.a.zz; exports.b.zz; exports.c.zz; exports.d.zz; exports.e.zz; exports.f.zz; exports.g.zz; exports.h.zz; exports.i.zz; exports.j.zz; exports.k = [];
const x = 1; let y = 1; const z = { q: 1 }; exports.l = x; exports.m = y; exports.n = z; exports.o = z.q; exports.p = x + 1; exports.l.zz; exports.m.zz; exports.n.zz; exports.o.zz; exports.p.zz;
exports.r = 1; exports.r = 2; exports.r.zz; exports.s = 1; exports.s = "x"; exports.s.zz; module.exports.zz; exports.t = exports.u = 1; exports.t.zz; exports.u.zz; 
function f() { exports.v = 1; exports.v.zz; } exports.v.zz; exports.w = Symbol(); exports.w.zz; exports.x1 = /** @type {number} */ (1); exports.x1.zz;
/** @type {number} */ exports.y1 = 1; exports.y1.zz; exports["z z"] = 1; exports["z z"].zz; exports.default = 1; exports.default.zz;

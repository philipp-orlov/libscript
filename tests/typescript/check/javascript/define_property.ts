// @allowJs: true
// @checkJs: true
// @filename: a.js
Object.defineProperty(exports, "d", { value: 1 }); Object.defineProperty(exports, "w", { value: 1, writable: true }); exports.d++; exports.d += 1; exports.w++; function f() { exports.d = 1; }
Object.defineProperty(exports, "__esModule", { value: true }); exports.__esModule.zz;
// @filename: c.js
const m = require("./a"); m.d = 5; m.w = 5; m.w = "s"; m.d.zz; const { d } = require("./a"); m.zz;
// @filename: e.js
let foo; module.exports = foo = { a: 1 }; foo.zz; module.exports.zz;
// @filename: f.js
/** @type {{a: number|string}} */ let foo; module.exports = foo = { a: 1 }; foo.zz; module.exports.zz; module.exports.a.zz;
// @filename: g.js
var x, y; exports.p = x = y = 1; exports.p.zz; exports.q = exports.r = { u: 1 }; exports.q.zz; exports.r.zz;
// @filename: h.js
const o = {}; o.a = o.b = 1; o.a.zz; o.zz; let v; o.c = v = 2; o.zz; class C { constructor() { this.x = this.y = null; this.z = this.w = 1; } m() { this.x.zz; this.y; this.z.zz; } }
// @filename: i.js
exports.a = 1; exports.a = 2; exports.a = "s"; exports.b = 1; if (exports.a) exports.b = 2; exports.default = 1; exports.default = 2;

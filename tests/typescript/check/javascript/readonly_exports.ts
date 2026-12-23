// @allowJs: true
// @checkJs: true
// @filename: a.js
Object.defineProperty(exports, "d", { value: 1 }); exports.d++; 
// @filename: b.js
Object.defineProperty(exports, "d", { value: 1 }); exports.d = 5;
// @filename: c.js
Object.defineProperty(exports, "d", { value: 1 }); module.exports.d = 5; module.exports.d += 5;
// @filename: d.js
Object.defineProperty(module.exports, "d", { value: 1 }); const e = exports; e.d = 5; e.d++; exports["d"]++; delete exports.d; const o = exports; o.d = 1; o.d++;
// @filename: e.js
Object.defineProperty(module.exports, "d", { get() { return 1; } }); exports.d++; exports.d = 1; module.exports.d++;
// @filename: f.js
const x = {}; Object.defineProperty(x, "d", { value: 1 }); x.d++; x.d = 5; x["d"] = 1; function g() { x.d = 6; } const y = x; y.d++;
// @filename: g.js
const x = { d: 1 }; Object.defineProperty(x, "d", { value: 1 }); x.d++; Object.defineProperty(x, "e", { value: 1 }); x.e; class C {} Object.defineProperty(C, "q", { value: 1 }); C.q = 2; C.q++; Object.defineProperty(C.prototype, "r", { value: 1 }); new C().r;

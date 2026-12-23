// @allowJs: true
// @checkJs: true
// @filename: a.js
exports.a = 1; exports = { b: 1 }; exports = 5; exports.b;
// @filename: b.js
module.exports = { a: 1 }; exports = { b: 1 }; exports = module.exports; module = 1; module.exports = 5; exports.a;
// @filename: c.js
exports.self = exports; exports.self.zz; exports.m = module.exports; exports.fn = function () { return module.exports.fn; }; exports.fn.zz;
// @filename: d.js
module.exports = { a: 1, me() { return module.exports; }, b: () => module.exports.a }; module.exports.me().zz; module.exports.b().zz;
// @filename: e.js
module.exports = module.exports.x = { a: 1 };
// @filename: f.cjs
this.x = 1; this.zz; const g = () => this; exports.z = 1; function k() { return this; } var globalThing = 1; module.id; require.resolve("x"); require.main; __dirname;
// @filename: g.cjs
this.zz; const x = 1;
// @filename: h.mjs
this.zz; const x = 1; exports.a = 1; module.exports = 1; require("./a"); const m = require("./a"); m.zz;
// @filename: i.js
var exports = {}; exports.a = 1; exports.zz;
// @filename: j.js
const module = { exports: { q: 1 } }; module.exports.q = 2; module.exports.r;
// @filename: k.js
function f(exports, module) { exports.a = 1; module.exports = 1; } f(1);
// @filename: l.js
if (typeof module !== "undefined" && module.exports) { module.exports = { a: 1 }; } else { window.zz = 1; }
// @filename: m.js
(function (root, factory) { if (typeof define === "function" && define.amd) define([], factory); else if (typeof exports === "object") module.exports = factory(); else root.returnExports = factory(); })(this, function () { return { a: 1 }; });

// @allowJs: true
// @checkJs: true
// @filename: a.js
module.exports = { a: 1 }; exports.zz; exports = module.exports; exports.zz;
// @filename: b.js
if (Math.random()) module.exports = 5; else module.exports = { a: 1 }; exports.zz; exports = module.exports; exports.zz; module.exports.zz;
// @filename: c.js
module.exports = { a: 1 }; module.exports = 5; exports.zz; module.exports.zz; exports = { a: 1 }; exports.zz; function f() { exports.zz; }
// @filename: d.js
exports.a = 1; exports.b = "s"; let q = exports; q.zz; exports = { a: 1, b: "s" }; exports.a.zz; exports.zz; exports.b = 1;
// @filename: e.js
exports.a = 1; exports.a = 5; exports.a = "s"; exports.a++; exports.c = { x: 1 }; exports.c.y = 1; exports.c.x = "s"; exports.C = class { m() {} }; exports.C.s = 1; new exports.C().zz; exports.F = function () {}; exports.F.t = 1; exports.F.zz; exports.E = {}; exports.E.x = 1; exports.E.zz;
// @filename: f.js
const m = require("./e"); m.c.y; m.C.s; m.C.zz; m.F.t.zz; m.F.zz; m.E.x.zz; m.E.zz; new m.C().m().zz; /** @type {m.C} */ let c; c.zz;

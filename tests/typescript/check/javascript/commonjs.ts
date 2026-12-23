// @allowJs: true
// @checkJs: true
// @module: commonjs
// @filename: a.js
exports.x = 1; exports.f = function (/** @type {number} */ a) { return a; }; module.exports.y = "s"; exports.x.foo;
// @filename: b.js
class K { constructor() { this.p = 1; } } module.exports = K; module.exports.stat = 1;
// @filename: c.js
module.exports = { a: 1, b() { return "s"; }, K: require("./b") };
// @filename: main.js
const a = require("./a");
const { x, f, z } = require("./a");
const K = require("./b");
const c = require("./c");
const miss = require("./miss");
const j = require("fs");
a.x.foo;
f("s");
a.y.foo;
a.nope;
new K().p.foo;
K.stat.foo;
c.a.foo;
c.b().foo;
new c.K().p.foo;
__filename;
require(1);
module.id;
exports.q = 1;
// @filename: esm.js
import a, { x } from "./a";
import K from "./b";
import * as c from "./c";
x.foo;
new K().p.foo;
c.a.foo;
export const e = 1;
module.exports = 2;
// @filename: t.ts
import { x, f } from "./a"; import K = require("./b"); x.foo; f("s"); new K().p.foo; import c from "./c"; c.a.foo;

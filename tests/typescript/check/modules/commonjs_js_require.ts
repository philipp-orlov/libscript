// @allowJs: true
// @checkJs: true
// @module: commonjs
// @filename: a.js
const x = 1;
exports.x = x;
exports.f = function (/** @type {string} */ s) { return s.length; };
module.exports.y = "a";
exports.x.foo;
exports.none;
// @filename: b.js
module.exports = { a: 1, m() { return "x"; } }; module.exports.a.foo;
// @filename: c.js
class K { constructor() { this.v = 1; } } module.exports = K;
// @filename: d.js
module.exports = function (n) { return n; };
// @filename: main.js
const { x, f, y, z } = require("./a");
const b = require("./b");
const K = require("./c");
const d = require("./d");
x.foo;
f(1).foo;
y.foo;
b.a.foo;
b.m().foo;
b.n;
new K().v.foo;
d(1);
require("./none");
require("path-none");
const n = "./a";
require(n).any;
// @filename: main.ts
import a = require("./a");
import { x } from "./a";
import b from "./b";
import K from "./c";
a.y.foo;
x.foo;
b.a.foo;
new K().v.foo;
let k: K = 1;
import { a as ba, m } from "./b";
m().foo;

// @allowJs: true
// @checkJs: true
// @module: nodenext
// @filename: package.json
{ "type": "commonjs" }
// @filename: lib.js
const helper = require("./helper"); const { a, missing } = require("./helper"); const esm = require("./esm.mjs"); const dts = require("./typed");
helper.a.zz; a.zz; helper.fn("s"); new helper.Cls().p.zz; helper.nope; dts.x.zz; dts.nope; esm.default.zz; esm.named.zz;
module.exports = { helper, own: 1, fn(a) { return a; } }; module.exports.later = "s"; exports.ignored = 1;
module.exports.own.zz; exports.own;
const fs = require("fs"); const nf = require("./nf"); const json = require("./data.json"); json.k.zz; json.nope;
// @filename: helper.js
exports.a = 1; exports.fn = /** @param {number} x */ (x) => x; exports.Cls = class { constructor() { this.p = 1; } }; module.exports.b = 2; this.c = 1;
exports.__esModule = true; exports["str"] = 1; Object.defineProperty(exports, "def", { value: 1 }); Object.assign(exports, { q: 1 });
// @filename: func.js
module.exports = function (x) { return x; }; module.exports.prop = 1; module.exports.zz;
// @filename: cls.js
class Foo { constructor() { /** @type {number} */ this.x = 1; } } module.exports = Foo; module.exports.Bar = class { }; Foo.st = 1;
/** @typedef {{ t: 1 }} T */
// @filename: esm.mjs
export default 1; export const named = 1; import lib from "./lib.js"; import { own, nope } from "./lib.js"; import * as ns from "./helper.js"; lib.own.zz; ns.a.zz; ns.default.a.zz; require("./x"); exports.z = 1; import Foo, { Bar } from "./cls.js"; new Foo().x.zz; import f from "./func.js"; f(1); f.prop.zz;
// @filename: typed.js
exports.x = "never seen";
// @filename: typed.d.ts
export const x: number;
// @filename: data.json
{ "k": 1 }
// @filename: main.ts
import lib = require("./lib"); import * as h from "./helper"; import Foo = require("./cls"); import func = require("./func"); import { own } from "./lib";
lib.own.zz; lib.later.zz; lib.fn(1, 2); h.a.zz; h.def.zz; h.str.zz; h.q; h.c; const foo: Foo = new Foo(); foo.x.zz; new Foo.Bar(); Foo.st.zz; func.prop.zz; func(1); own.zz; let t: import("./cls").T = { t: 2 }; let t2: Foo.T;

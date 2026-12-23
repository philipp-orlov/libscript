// @module: nodenext
// @filename: package.json
{ "name": "me", "type": "module", "exports": { ".": "./main.js", "./self": "./a.js" }, "imports": { "#int": "./a.js", "#dep": "exp", "#bad": "./none.js" } }
// @filename: a.ts
export const a = 1; export default 2;
// @filename: c.cts
export const c = 1; import x = require("./a.js"); import { a } from "./a.js"; x.a.foo;
// @filename: dir/index.ts
export const i = 1;
// @filename: node_modules/exp/package.json
{ "name": "exp", "version": "1.0.0", "exports": { ".": { "import": "./i.mjs", "require": "./r.cjs" }, "./only-import": { "import": "./i.mjs" } } }
// @filename: node_modules/exp/i.d.mts
export const kind: "import";
// @filename: node_modules/exp/r.d.cts
export const kind: "require";
// @filename: node_modules/cjs/package.json
{ "name": "cjs", "version": "1.0.0", "types": "index.d.ts" }
// @filename: node_modules/cjs/index.d.ts
declare const d: { v: number }; export default d; export const named: string;
// @filename: main.ts
import { a } from "./a.js";
import { a as a2 } from "./a";
import { a as a3 } from "./a.ts";
import { i } from "./dir";
import { i as i2 } from "./dir/index.js";
import { kind } from "exp";
import cjs, { named } from "cjs";
import { a as si } from "#int"; import { kind as dk } from "#dep"; import bad from "#bad"; import nop from "#nop";
import { a as self } from "me/self"; import nos from "me/zzz";
import { c } from "./c.cjs"; import c2 from "./c.cjs";
import req = require("exp");
kind.foo; cjs.v; cjs.default.v.foo; named.foo; si.foo; dk.foo; self.foo; c.foo; c2.c.foo; req.kind.foo;
const m = await import("./a.js"); m.default.foo; import.meta.url.foo; require("x"); module.exports = 1; __dirname;

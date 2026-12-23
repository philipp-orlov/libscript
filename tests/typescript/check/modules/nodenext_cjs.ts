// @module: nodenext
// @filename: package.json
{ "name": "me" }
// @filename: node_modules/esm/package.json
{ "name": "esm", "version": "1.0.0", "type": "module", "exports": { ".": "./index.js" } }
// @filename: node_modules/esm/index.d.ts
export const e: number; declare const _d: { q: 1 }; export default _d;
// @filename: node_modules/dual/package.json
{ "name": "dual", "version": "1.0.0", "exports": { "import": { "types": "./i.d.mts" }, "require": { "types": "./r.d.cts" } } }
// @filename: node_modules/dual/i.d.mts
export const k: "i";
// @filename: node_modules/dual/r.d.cts
export const k: "r";
// @filename: util.ts
export const u = 1;
// @filename: mod.mts
import { u } from "./util";
import * as ns from "./util.js";
import def from "./util.js";
ns.u.foo;
def.u.foo;
import { k } from "dual";
k.foo;
// @filename: main.ts
import { u } from "./util"; import { e } from "esm"; import esm from "esm"; import { k } from "dual";
import type { e as te } from "esm"; import type { e as te2 } from "esm" with { "resolution-mode": "import" };
u.foo;
e.foo;
esm.q.foo;
k.foo;
await 1;
import.meta;
const x = import("dual");
x.then(m => m.k.foo);
import r = require("esm");
r.e.foo;

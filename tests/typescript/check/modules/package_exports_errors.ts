// @module: nodenext
// @filename: package.json
{ "type": "module", "imports": { "#in": "./src/in.ts", "#dir/*": "./src/*.ts", "#bad": "./none.ts" } }
// @filename: src/in.ts
export const inn = 1;
// @filename: node_modules/p/package.json
{ "name": "p", "exports": { ".": { "types": "./index.d.ts", "import": "./index.js" }, "./sub/*": { "types": "./sub/*.d.ts" }, "./hidden": null, "./req": { "require": { "types": "./req.d.cts" } }, "./jsonly": "./jsonly.js" } }
// @filename: node_modules/p/index.d.ts
export const p: 1;
// @filename: node_modules/p/sub/a.d.ts
export const a: 1;
// @filename: node_modules/p/hidden.d.ts
export const h: 1;
// @filename: node_modules/p/req.d.cts
export const r: 1;
// @filename: node_modules/p/jsonly.js
export const j = 1;
// @filename: main.ts
import { p } from "p";
import { a } from "p/sub/a";
import { h } from "p/hidden";
import { r } from "p/req";
import { j } from "p/jsonly";
import { x } from "p/index.js";
import { b } from "p/sub/b";
import { inn } from "#in";
import { inn as i2 } from "#dir/in";
import { q } from "#bad";
import { w } from "#none";
import { s } from "./src/in";
import { t } from "./src/in.js";
p.foo; a.foo; inn.foo; i2.foo;

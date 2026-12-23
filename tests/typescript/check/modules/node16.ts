// @module: node16
// @filename: package.json
{ "name": "me" }
// @filename: node_modules/esm/package.json
{ "name": "esm", "version": "1.0.0", "type": "module", "exports": "./index.js" }
// @filename: node_modules/esm/index.d.ts
export const e: number;
// @filename: a.mts
export const a = 1;
// @filename: main.ts
import { e } from "esm";
import { a } from "./a.mjs";
import x = require("./a.mjs");
e.foo;
a.foo;
import("esm").then(m => m.e.foo);
import json from "./x.json" with { type: "json" };
import type { e as E } from "esm";

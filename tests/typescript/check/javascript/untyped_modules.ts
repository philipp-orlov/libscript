// @filename: node_modules/untyped/index.js
module.exports = 1;
// @filename: node_modules/untyped/package.json
{ "name": "untyped", "version": "1.0.0" }
// @filename: node_modules/typed/index.js
module.exports = 1;
// @filename: node_modules/typed/index.d.ts
declare const x: number; export default x;
// @filename: local.js
export const a = 1;
// @filename: local2.jsx
export const a = 1;
// @filename: main.ts
import u from "untyped"; import t from "typed"; import { a } from "./local"; import { a as b } from "./local2"; import * as l3 from "./local.js"; import("untyped").then(x => x.zz); const r = require("untyped"); t.zz; import "untyped"; import "./local"; export * from "./local";
declare module "untyped" { export const q: number }

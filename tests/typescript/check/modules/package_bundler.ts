// @filename: node_modules/main-pkg/package.json
{ "name": "main-pkg", "version": "1.0.0", "main": "./lib/x.js", "types": "./lib/x.d.ts" }
// @filename: node_modules/main-pkg/lib/x.d.ts
export const x: number; export default function (a: string): void;
// @filename: node_modules/main-pkg/lib/sub.d.ts
export const sub: string;
// @filename: node_modules/exp/package.json
{ "name": "exp", "version": "1.0.0", "exports": { ".": { "import": "./i.mjs", "require": "./r.cjs" }, "./sub/*": "./s/*.js", "./no-types": "./nt.js", "./blocked": null } }
// @filename: node_modules/exp/i.d.mts
export const kind: "import";
// @filename: node_modules/exp/r.d.cts
export const kind: "require";
// @filename: node_modules/exp/s/a.d.ts
export const a: 1;
// @filename: node_modules/exp/nt.js
export const n = 1;
// @filename: node_modules/js-only/index.js
module.exports = {};
// @filename: node_modules/js-only/package.json
{ "name": "js-only", "version": "1.0.0" }
// @filename: node_modules/@types/typed/index.d.ts
export const t: number;
// @filename: node_modules/@scope/p/index.d.ts
export const s: "scoped";
// @filename: main.ts
import f, { x } from "main-pkg";
import { sub } from "main-pkg/lib/sub";
import { kind } from "exp";
import { a } from "exp/sub/a";
import nt from "exp/no-types";
import bl from "exp/blocked";
import un from "exp/i.mjs";
import js from "js-only";
import { t } from "typed";
import { s } from "@scope/p";
import n1 from "not-here";
import n2 from "@scope/q";
import n3 from "main-pkg/zzz";
f(1); x.foo; sub.foo; kind.foo; a.foo; t.foo; s.foo; js.anything;

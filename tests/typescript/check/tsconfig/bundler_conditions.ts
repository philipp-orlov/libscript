// @filename: tsconfig.json
{ "compilerOptions": { "module": "preserve", "moduleResolution": "bundler", "customConditions": ["mine"] } }
// @filename: node_modules/c/package.json
{ "name": "c", "exports": { ".": { "mine": "./mine.d.ts", "types": "./index.d.ts" }, "./r": { "require": "./req.d.ts", "import": "./imp.d.ts" } } }
// @filename: node_modules/c/mine.d.ts
export const v: "mine";
// @filename: node_modules/c/index.d.ts
export const v: "index";
// @filename: node_modules/c/req.d.ts
export const r: "require";
// @filename: node_modules/c/imp.d.ts
export const r: "import";
// @filename: main.ts
import { v } from "c"; import { r } from "c/r"; import q = require("c/r"); v.foo; r.foo; q.r.foo;

// @filename: tsconfig.json
{ "compilerOptions": { "rootDirs": ["src", "gen"], "customConditions": ["my"], "moduleSuffixes": [".ios", ""] } }
// @filename: src/a.ts
import { g } from "./g";
import { p } from "./plat";
import { c } from "cond";
g.foo;
p.foo;
c.foo;
import { n } from "./n";
// @filename: gen/g.ts
export const g = 1;
// @filename: src/plat.ios.ts
export const p = "ios";
// @filename: src/plat.ts
export const p = 1;
// @filename: node_modules/cond/package.json
{ "name": "cond", "version": "1.0.0", "exports": { "my": "./my.d.ts", "default": "./def.d.ts" } }
// @filename: node_modules/cond/my.d.ts
export const c: "my";
// @filename: node_modules/cond/def.d.ts
export const c: "def";

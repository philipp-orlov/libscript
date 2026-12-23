// @filename: node_modules/v/package.json
{ "name": "v", "version": "2.0.0", "types": "./index.d.ts", "typesVersions": { ">=5.0": { "*": ["new/*"] }, "<5.0": { "*": ["old/*"] } } }
// @filename: node_modules/v/index.d.ts
export const which: "root";
// @filename: node_modules/v/new/index.d.ts
export const which: "new";
// @filename: node_modules/v/new/sub.d.ts
export const sub: "newsub";
// @filename: node_modules/v/old/index.d.ts
export const which: "old";
// @filename: main.ts
import { which } from "v"; import { sub } from "v/sub"; which.foo; sub.foo; import { none } from "v/none";

// @filename: tsconfig.json
{ "references": [{ "path": "./lib" }, { "path": "./none" }], "include": ["src"] }
// @filename: lib/tsconfig.json
{ "compilerOptions": { "composite": false } }
// @filename: lib/l.ts
export const l = 1;
// @filename: src/a.ts
import { l } from "../lib/l"; l.foo;

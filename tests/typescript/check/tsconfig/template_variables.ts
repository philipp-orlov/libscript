// @filename: tsconfig.json
{ "extends": "./cfg/base.json" }
// @filename: cfg/base.json
{ "compilerOptions": { "paths": { "~/*": ["${configDir}/src/*"], "rel/*": ["../src/*"] }, "strict": true }, "include": ["${configDir}/src"] }
// @filename: src/a.ts
import { b } from "~/b"; import { b as b2 } from "rel/b"; b.foo; b2.foo;
// @filename: src/b.ts
export const b = 1;
// @filename: other.ts
const z: string = 1;

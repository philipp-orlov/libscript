// @filename: conf/base.json
{ "compilerOptions": { "paths": { "@lib/*": ["../lib/*"], "@bad/*": ["./none/*"] } }, "include": ["../src"] }
// @filename: tsconfig.json
{ "extends": "./conf/base.json" }
// @filename: lib/a.ts
export const a = 1;
// @filename: src/main.ts
import { a } from "@lib/a"; import { b } from "@lib/b"; import { c } from "@bad/c"; a.foo;
// @filename: other.ts
const s: string = 1;

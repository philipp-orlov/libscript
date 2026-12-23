// @filename: tsconfig.json
{ "include": ["main.ts"], "exclude": ["lib"] }
// @filename: main.ts
import { a } from "./lib/a"; a.foo;
// @filename: lib/a.ts
export const a: string = 1;
// @filename: lib/b.ts
export const b: string = 1;

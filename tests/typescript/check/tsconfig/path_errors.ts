// @filename: tsconfig.json
{ "compilerOptions": { "paths": { "a*b*": ["./x"], "c": "x", "d": [], "e/*": ["./y*/*z*"], "f": [1], "g": ["g"], "h/*": ["./lib/h/*", "./lib/*"] } } }
// @filename: lib/k.ts
export const k = 1;
// @filename: main.ts
import { k } from "h/k"; k.foo;

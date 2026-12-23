// @filename: tsconfig.json
{ "compilerOptions": { "paths": { "@app/*": ["./src/app/*"], "exact": ["./src/exact.ts"], "multi/*": ["./none/*", "./src/app/*"], "bad**": ["x"], "abs": ["src/exact.ts"], "empty": [], "notarr": "x" }, "module": "esnext" } }
// @filename: src/app/util.ts
export const util = 1;
// @filename: src/exact.ts
export const exact = "s";
// @filename: main.ts
import { util } from "@app/util";
import { exact } from "exact";
import { util as u2 } from "multi/util";
import { x } from "@app/nope";
import y from "exact/more";
util.foo;
exact.foo;
u2.foo;

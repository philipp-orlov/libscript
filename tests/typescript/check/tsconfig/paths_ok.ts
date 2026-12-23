// @filename: tsconfig.json
{ "compilerOptions": { "paths": { "@app/*": ["./src/app/*"], "exact": ["./src/exact.ts"], "multi/*": ["./none/*", "./src/app/*"], "@app/special": ["./src/exact.ts"], "*.mock": ["./src/app/*"] } } }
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
import { exact as sp } from "@app/special";
import { util as mock } from "util.mock";
util.foo;
exact.foo;
u2.foo;
sp.foo;
mock.foo;

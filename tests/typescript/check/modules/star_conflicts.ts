// @filename: a.ts
export const x = 1; export const only = 1; export type T = 1;
// @filename: b.ts
export const x = "s"; export type T = 2; export default 1;
// @filename: both.ts
export * from "./a"; export * from "./b"; export const local = 1;
// @filename: own.ts
export * from "./a"; export * from "./b"; export const x = true;
// @filename: main.ts
import { x, only, T, local } from "./both";
import { x as x2 } from "./own";
import d from "./both";
x.foo;
only.foo;
x2.foo;
import * as all from "./both";
all.x;
all.default;
all.only.foo;
let t: T;

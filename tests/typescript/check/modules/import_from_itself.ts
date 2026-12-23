// @filename: c.ts
export * from "./d";
export const foo = 1;
import { d } from "./c";
d.foo;
// @filename: d.ts
export * from "./c";
const d = "x";
import { c, zip } from "./d";
c.foo;
// @filename: e.ts
import { z } from "./e";
export {};
// @filename: f.ts
import { z } from "./f";
export const y = 1;
const q = z;
// @filename: g.ts
import { z } from "./g";
z;

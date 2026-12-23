// @module: esnext
// @filename: a.ts
export const v = 1;
// @filename: main.ts
import { v } from "./a" assert { type: "x" };
v.foo;

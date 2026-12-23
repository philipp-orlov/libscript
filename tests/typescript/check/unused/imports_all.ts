// @noUnusedLocals: true
// @filename: m.ts
export const a = 1; export const b = 2; export default 3; export type T = 1;
// @filename: main.ts
import d, { a, b } from "./m";
import d2 from "./m";
import * as n from "./m";
import { a as a2, b as b2 } from "./m";
import { a as a3, b as b3 } from "./m";
import type { T } from "./m";
import e, * as all from "./m";
a2; e; import x = require("./m"); import y = all.a; const z: typeof b3 = 2; export {};

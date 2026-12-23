// @filename: a.ts
export class C { p = 1; static s = 1 } export const v = 1; export interface I { x: 1 } export default class D {}
// @filename: b.ts
import type { C, v } from "./a";
import type * as ns from "./a";
import { type C as C2, type I } from "./a";
import type D, { C as C3 } from "./a";
import type { type C as C4 } from "./a";
new C();
C.s;
v;
const n: typeof v = 2;
new ns.C();
let c: ns.C = { p: "s" };
new C2();
class E extends C {}
interface F extends C {}
class G implements C { p = "s"; }
export { C, v };
export type { C2 };
function f(x: C) { return x instanceof C; } typeof v;
const o = { C, [v]: 1 };
// @filename: c.ts
import { C, v } from "./b";
import { C2 } from "./b";
new C();
v.foo;
new C2();
let c: C;
export type * from "./a";
export type * as T from "./a";
import type X = require("./a");
import type { default as Q } from "./a";
new Q();
// @filename: d.ts
import { v, C, T } from "./c";
v;
new C();
T.v;
let x: T.C;
export type { v };
import type from "./a";
new type();
import type, { v as v2 } from "./a";

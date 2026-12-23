// @filename: a.ts
import { b, B } from "./b";
export const a: number = b + 1;
export class A extends B {}
export type TA = { b: TB } | null;
import type { TB } from "./b";
export const infer = b2;
import { b2 } from "./b";
infer.foo;
// @filename: b.ts
import { a, A, infer } from "./a";
export const b = a + 1;
export class B { a?: A; m() { return this.a!.m; } }
export type TB = { a: import("./a").TA };
export const b2 = infer;
b.foo;
const t: TB = { a: { b: { a: 1 } } }; new A().a.foo; new A().m().foo;
// @filename: c.ts
export { x } from "./d"; export * from "./e"; export { z } from "./c";
// @filename: d.ts
export { x } from "./c";
// @filename: e.ts
export * from "./c"; export const y = 1; import { x, y as yy, nothing } from "./c"; yy.foo;

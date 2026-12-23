// @filename: a.ts
import { B, b } from "./b";
export class A { b?: B; make() { return new B(); } }
export const a = b + 1;
export type TA = { b: TB };
import type { TB } from "./b";
export const x = y;
import { y } from "./b";
// @filename: b.ts
import { A, a, x } from "./a";
export class B extends A { n = 1; }
export const b: number = a;
export type TB = { a: import("./a").TA | null };
export const y = x;
new A().make().n.foo;
const t: TB = { a: { b: { a: 1 } } };
// @filename: c.ts
export * from "./d"; export const c = 1; import { d } from "./c"; d.foo;
// @filename: d.ts
export * from "./c"; export const d = "x"; import { c, zip } from "./d"; c.foo;

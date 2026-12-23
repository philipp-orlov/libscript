// @filename: a.ts
export const a = 1; export type T = { t: 1 }; export default class K { k = 1; } export interface I { i: 1 }
// @filename: b.ts
export * from "./a";
export { default as K, a as renamed } from "./a";
export * as ns from "./a";
export type { T as U } from "./a";
// @filename: c.ts
import { a, K, renamed, ns, T, U, I } from "./b";
import def from "./b";
import * as b from "./b";
a.foo; new K().k.foo; renamed.foo; ns.a.foo; new ns.default().k.foo; b.ns.a.foo; b.K.foo; b.default; b.T; b.zip;
const t: T = { t: 2 };
const u: U = { t: 2 };
const i: ns.I = { i: 2 };
const j: b.ns.T = { t: 3 };
U;
let k: ns.Q;
let l: b.K = 1;

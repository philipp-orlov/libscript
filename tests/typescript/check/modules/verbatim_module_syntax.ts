// @verbatimModuleSyntax: true
// @module: esnext
// @filename: a.ts
export type T = 1; export interface I {} export class C {} export const v = 1; export default interface D {}
// @filename: b.ts
import { T, C, v } from "./a"; import { type I } from "./a"; import type { T as T2 } from "./a"; import D from "./a";
export { T, I, C };
export { type T as T3 };
export { I as I2 } from "./a";
export * from "./a";
let x: T = 2;
const y: C = 1;
v.foo;
import x2 = require("./a");
type L = 1;
export { L };
export default L;

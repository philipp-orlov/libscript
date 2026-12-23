// @isolatedModules: true
// @filename: a.ts
export type T = 1; export class C {} export const enum CE { A } export const v = 1;
// @filename: b.ts
import { T, C, CE } from "./a";
export { T };
export { C };
export { T as T2 } from "./a";
export type { T as T3 } from "./a";
import { v, T as T4 } from "./a";
CE.A;
declare const enum DE { X } DE.X;
enum E { A = v, B, C = "a".length, D }
import X = require("./a");
export import Y = X.T;
export default T;
// @filename: script.ts
const x = 1; namespace N { export const a = 1; }

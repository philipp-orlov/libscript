// @verbatimModuleSyntax: true
// @filename: a.ts
export type T = 1; export interface I { } export const v = 1; export class K { } export default interface D { }
// @filename: b.ts
import { T, v } from "./a";
import { type I, K } from "./a";
import D from "./a";
import type D2 from "./a";
import * as ns from "./a";
export { T };
export { type I };
export type { K };
let t: T;
let k: K;
let n: ns.T;
v;
export default T;
import x = require("./a");
export = v;
import type { K as K2 } from "./a";
new K2();
export { D2 };

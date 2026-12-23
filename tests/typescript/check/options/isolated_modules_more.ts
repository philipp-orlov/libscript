// @isolatedModules: true
// @filename: a.ts
export type T = 1;
export interface I { }
export const v = 1;
export const enum CE { a = 1 }
export declare const enum DE { a = 1 }
export class K { }
// @filename: b.ts
export { T, v } from "./a";
export { type I } from "./a";
import { I, CE, DE, K } from "./a";
export { I };
export type { K };
CE.a;
DE.a;
export * from "./a";
import { T as T2 } from "./a";
export { T2 };
export default I;
namespace N { export const x = 1; }
namespace N { x; }
enum E { a = CE.a, b = "x".length, c }
import type { v as v2 } from "./a";
export { v2 };
// @filename: script.ts
const x = 1;

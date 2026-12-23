// @noUnusedLocals: true
// @filename: a.ts
export interface A {}
export interface B {}
// @filename: b.ts
import type { A, B } from "./a";
/** See {@link A}. */
export enum E { One }

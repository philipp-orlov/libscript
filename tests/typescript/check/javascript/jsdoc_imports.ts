// @checkJs: true
// @module: esnext
// @filename: types.ts
export interface Opts { a: number }
export type Id<T> = { id: T };
export default class Kl { k = 1 }
// @filename: a.js
/** @import Kl, { Opts, Id } from "./types" */
/** @import * as T from "./types" */
/**
 * @param {Kl} k
 * @param {import("./types").Opts} p
 * @param {T.Opts} q
 * @param {Id<string>} i
 */
export function f(k, p, q, i) { k.k.foo; p.a.foo; q.a.foo; i.id.foo; }
/** @typedef {import("./types").Id<number>} NumId */
/** @type {NumId} */
export const n = { id: "x" };
// @filename: b.ts
import { f, n, type NumId } from "./a.js";
f(1); n.id.foo; const m: NumId = { id: 1 };

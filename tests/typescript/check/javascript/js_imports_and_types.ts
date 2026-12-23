// @checkJs: true
// @module: esnext
// @filename: types.ts
export interface Opts { a: number } export type Id<T> = { id: T }; export class Kl { k = 1 }
// @filename: a.js
/** @import { Opts, Id, Nope } from "./types" */ /** @import * as T from "./types" */ /** @typedef {import("./types").Kl} Kl */
/** @type {Opts} */ const o = { a: "s" };
/** @type {Id<string>} */ const i = { id: 1 };
/** @param {Kl} k @param {import("./types").Opts} p @param {T.Opts} q */ export function f(k, p, q) { k.k.foo; p.a.foo; q.a.foo; } /** @type {typeof import("./types")} */ let t;
/** @type {import("./missing").X} */ let m;
Opts;
// @filename: b.ts
import { f, Kl } from "./a.js"; f(1); let k: Kl = { k: "s" };

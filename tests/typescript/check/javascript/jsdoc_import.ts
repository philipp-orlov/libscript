// @checkJs: true
// @filename: types.d.ts
export interface User { id: number; name: string }
export type Id = number | string;
export default class Dflt { v: number }
export namespace NS { type Deep = { a: 1 } }
// @filename: lib.js
/** @typedef {{ q: number }} Local */
/** @typedef {import("./types").User} U2 */
/** @callback Cb @param {Local} l @returns {string} */
/** @template T @typedef {T | null} Maybe */
export const v = 1;
export class Foo { constructor() { /** @type {Local} */ this.l = { q: 1 }; } }
export default Foo;
// @filename: main.js
/** @import { User, Id as Ident } from "./types" */
/** @import Dflt from "./types" */
/** @import * as T from "./types" */
/** @import { Nope } from "./types" */
/** @import { X } from "./missing" */
/** @import { Local, Maybe, Foo } from "./lib.js" */
/** @type {User} */ const u = { id: "x", name: 1 };
/** @type {Ident} */ let i = true;
/** @type {Dflt} */ let d = { v: "x" };
/** @type {T.NS.Deep} */ let t = { a: 2 };
/** @type {Local} */ let l = { q: "s" };
/** @type {Maybe<number>} */ let m = "s";
/** @type {Foo} */ let f = 1;
new Foo();
Dflt; User;
/** @type {import("./lib.js").Cb} */ const cb = (l) => { l.zz; return 1; };
/** @type {import("./lib.js").default} */ let fd = 1;
/** @type {typeof import("./lib.js")} */ let mod = {};
/** @type {import("./lib.js").U2} */ let u2 = {};
/** @type {import("./lib.js").Maybe<string>} */ let mb = 1;
/** @param {import("./types").User} u */ function p(u) { u.zz; }
import { User as U3 } from "./types";
import { Local as L2 } from "./lib.js";
/** @type {U3} */ let u3 = {};
/** @type {L2} */ let l3 = {};
export { u as Local };

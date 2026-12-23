// @allowJs: true
// @checkJs: true
// @filename: b.js
/** @typedef {{ q: number }} T */
export const v = 1;
// @filename: t.ts
export interface I { a: 1 } export default interface Def { b: 1 } export type Z = 1;
// @filename: main.js
import { T, v } from "./b"; import { T as U } from "./b"; import { I, Z as ZZ } from "./t"; import D from "./t"; import * as ns from "./t"; export { T } from "./b"; export { I as II } from "./t"; const { I: I3, Z } = require("./t"); const I4 = require("./t").I; export { I };
/** @type {T} */ let a = { q: "" }; /** @type {U} */ let b = { q: "" }; /** @type {I} */ let c = { a: 2 }; /** @type {D} */ let d = {}; /** @type {ns.I} */ let e = {}; /** @type {ZZ} */ let f = 2; T; I;
// @filename: main2.js
const { I: I3, Z } = require("./t"); const I4 = require("./t").I; const { T } = require("./b"); const TT = require("./b").T; /** @type {I3} */ let i; /** @type {I4} */ let j = 1; /** @type {T} */ let k = 1; const def = require("./t").default; const { default: d2 } = require("./t");

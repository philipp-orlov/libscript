// @checkJs: true
/** @typedef @property {number} a */ let x1;
/**
 * @typedef
 * @property {number} b
 */
let x2;
/**
 * @typedef {Object} T1
 * @property {number} a - text
 * @property {string} [b] text
 * @prop {string} [c="x"]
 * @property d
 * @property {Object} e
 * @property {number} e.f
 * @property {Object[]} g
 * @property {string} g.h
 * @property {number}
 */
/** @type {T1} */ const v1 = { a: 1, d: 1, e: { f: "x" }, g: [{ h: 1 }] };
v1.b.zz; v1.c.zz; v1.d.zz; v1.g[0].h.zz;
/** @typedef {string | number} T2 */
/** @type {T2} */ let v2 = true;
/** @typedef T3 @type {number} */
/** @type {T3} */ let v3 = true;
/** @typedef {Object} T4 @type {number} */
/** @type {T4} */ let v4 = true;
/** @typedef T5 */ /** @type {T5} */ let v5 = 1;
/** @typedef {Object} T6 */ /** @type {T6} */ let v6 = 1;
/** @typedef {Array<string>} T7 @property {number} a */ /** @type {T7} */ let v7 = 1;
/** @typedef {Object<string, number>} T8 */ /** @type {T8} */ let v8 = { a: "x" };
/** @typedef {{a: T9}} T9 */ /** @type {T9} */ let v9 = { a: { a: 1 } };
/** @typedef {number} NS.T10 */ /** @type {NS.T10} */ let v10 = "s";
/** @typedef {number} Dup */ /** @typedef {string} Dup */ /** @type {Dup} */ let v11 = true;
/** @callback CB1 @param {string} a @param {number} [b] @param {...boolean} c @returns {void} */
/** @type {CB1} */ let f1 = (a, b, c, d) => { a.zz; b.zz; c.zz; d.zz; };
/** @callback CB2 @param a @return {Promise<number>} */
/** @type {CB2} */ let f2 = async (a) => "s";
/** @callback CB3 */ /** @type {CB3} */ let f3 = (a) => 1;
/** @callback CB4 @this {Date} @param {string} a */ /** @type {CB4} */ let f4 = function (a) { this.zz; };
/** @callback NS2.CB5 @param {string} a */ /** @type {NS2.CB5} */ let f5 = (a) => a.zz;
function scope() { /** @typedef {number} Inner */ /** @type {Inner} */ const z = "s"; return z; }
/** @type {Inner} */ let outer;
class K { /** @typedef {string} InClass */ /** @type {InClass} */ a = 1; }
/** @type {InClass} */ let inC = 1;
const o = { /** @typedef {string} InObj */ /** @type {InObj} */ a: 1 };
/** @type {InObj} */ let inO = 1;
export {};

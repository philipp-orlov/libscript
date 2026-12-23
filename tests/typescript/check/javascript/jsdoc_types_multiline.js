// @checkJs: true
/**
 * @callback Cb
 * @param {string} s
 * @param {number} [n]
 * @returns {boolean}
 */
/** @type {Cb} */ const cb = (s, n) => { s.foo; n.toFixed(); return 1; };
/**
 * @template T
 * @typedef {{ v: T }} Box
 */
/** @type {Box<string>} */ const b = { v: 1 };
/** @type {Box} */ const b2 = { v: 1 };
/**
 * @template {number} T
 * @typedef {Object} Obj
 * @property {T} v
 * @property {{ in: T }} nested
 */
/** @type {Obj<string>} */ const o1 = { v: "s" };
/** @type {Obj<1>} */ const o2 = { v: 2, nested: { in: 1 } };
/**
 * @typedef {object} Deep
 * @property {object} a
 * @property {string} a.b
 * @property {object[]} list
 * @property {number} list[].n
 */
/** @type {Deep} */ const d = { a: { b: 1 }, list: [{ n: "x" }] };
/**
 * @param {Deep} d
 * @param {import("./nothing").X} x
 * @return {asserts d is Deep & { z: 1 }}
 */
function f(d, x) {}

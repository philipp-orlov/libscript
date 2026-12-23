// @checkJs: true
/**
 * @template T
 * @template {string} K
 * @template [D=number]
 * @template const C
 * @param {T} t @param {K} k @param {D} [d] @param {C} [c]
 * @returns {[T, K, D, C]}
 */
function f(t, k, d, c) { return [t, k, d, c]; }
f(1, "a", 2, { q: 1 }).zz; f(1, 2);
/** @template {keyof U} V, U @param {U} u @param {V} v */ function g(u, v) { return u[v]; } g({ a: 1 }, "b"); g({ a: 1 }, "a").zz;
/** @template A, B @typedef {{ a: A, b: B }} Pair */
/** @type {Pair<number>} */ let p1; /** @type {Pair<number, string>} */ let p2 = { a: 1, b: 2 }; /** @type {Pair} */ let p3;
/** @template T @callback Cb @param {T} x @param {number} [y] @returns {T} */
/** @type {Cb<string>} */ const cb = (x, y) => { x.zz; y.zz; return 1; };
/** @template T */ class Box { /** @type {T} */ v; /** @param {T} v */ constructor(v) { this.v = v; } /** @template U @param {(x: T) => U} fn @returns {Box<U>} */ map(fn) { return new Box(fn(this.v)); } static s = 1; }
new Box(1).map(x => String(x)).v.zz; /** @type {Box<string>} */ const bx = new Box(1);
/** @template T @param {T} x */ const ar = (x) => { /** @type {T} */ let y = x; y.zz; return y; }; ar(1).zz;
const o = { /** @template T @param {T} x @returns {T} */ m(x) { return x; } }; o.m(1).zz;
/** @template T @param {T} */ function bad(x) { return x; } bad(1).zz;
/** @template */ function bad2(x) { return x; }
/** @template {T} T */ function bad3(x) { return x; }
/** @template T @template T */ function bad4(x) { return x; }
/** @template in T @template out U */ class Var {}
/** @template T @type {(x: T) => T} */ const id = (x) => x; id(1).zz;

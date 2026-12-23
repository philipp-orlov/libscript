// @checkJs: true
/**
 * @callback Pred
 * @param {string} a
 * @param {number} [b]
 * @returns {boolean}
 */
/** @type {Pred} */ const p = (a, b) => a.foo + b.foo; p(1); p("a").foo;
/**
 * @template T
 * @param {T} x
 * @param {(y: T) => void} f
 * @returns {T[]}
 */
function a(x, f) { f(x); return [x]; } a(1, y => y.foo).foo;
/**
 * @template {string} K
 * @template [V=number]
 * @typedef {{ [P in K]: V }} Dict
 */
/** @type {Dict<"a">} */ const d = { a: "x" }; /** @type {Dict<1>} */ let d2; /** @type {Dict} */ let d3;
/**
 * @template T
 */
class Box { /** @param {T} v */ constructor(v) { this.v = v; } get() { return this.v; } }
new Box("a").get().foo;
/** @type {Box<number>} */ const b = new Box("x");
/** @extends {Box<string>} */ class Sub extends Box { m() { this.v.foo; } } /** @implements {Iterable<number>} */ class Im { }
/** @template T @param {T extends string ? 1 : 2} x */ function c(x) { x.foo; }

// @checkJs: true
/**
 * Adds.
 * @param {number} a - first
 * @param {number} [b] second
 * @param {string} [c="x"] third
 * @param {...number} rest
 * @returns {number}
 */
function add(a, b, c = "x", ...rest) { rest.foo; b.toFixed(); return "s"; }
add("a"); add(1); add(1, 2, 3); add(1, 2, "x", 1, "y"); add();
/** @param {string} x @return {x is "a"} */ function isA(x) { return x === "a"; }
/** @param {{ name: string, age: number }} p */ function destr({ name, age }) { name.foo; age.foo; } destr({ name: "a" });
/**
 * @param {object} opts
 * @param {string} opts.name
 * @param {number} [opts.size]
 */
function nested(opts) { opts.name.foo; opts.size.toFixed(); opts.zip; } nested({ name: 1 }); nested({});
/** @param {number} wrong */ function mismatch(right) { right.foo; }
/** @param x */ function untyped(x) { x.foo; } function noDoc(a, b) { a.foo; } noDoc(1); noDoc(); noDoc(1, 2, 3);
/** @returns {string} */ const arrow = () => 1; /** @type {number} */ function asType() { }
/** @this {{ z: number }} */ function withThis() { this.z.foo; this.q; }

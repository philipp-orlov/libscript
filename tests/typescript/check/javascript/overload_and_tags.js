// @checkJs: true
/**
 * @overload
 * @param {string} a
 * @returns {string}
 */
/**
 * @overload
 * @param {number} a
 * @returns {number}
 */
/** @param {any} a @returns {any} */
function ov(a) { return a; }
ov("a").foo; ov(1).foo; ov(true);
/** @throws {Error} @see x @author me @yields {number} */ function t() {} /** @default 1 @type {number} */ const q = "x";
/** @type {number @type {string} */ const br = 1;
/** @param {string x */ function p(x) {} /** @type {Array.<number>} */ const ad = ["s"];
/** @type {Promise.<number>} */ let pr;
pr.then(x => x.foo);
/** @type {import("nope")} */ let nope;
/** @param {string} s @param {string} s */ function twice(s) {} /** @type {number[} */ let bad;

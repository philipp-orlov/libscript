// @checkJs: true
/**
 * @overload
 * @param {string} a
 * @returns {string}
 */
/**
 * @overload
 * @param {number} a
 * @param {boolean} b
 * @returns {number}
 */
/**
 * @param {any} a
 * @param {any} [b]
 * @returns {any}
 */
export function ov(a, b) { return a; }
ov("a").foo;
ov(1);
ov(1, true).foo;
ov(true);
/**
 * @param {string} s
 * @param {string} s
 */
function twice(s) {}
/** @type {number @type {string} */ const br = 1;
/** @type {number[} */ let bad;
/** @param {string x */ function p(x) {}
/** @param {string} x */
const arrow = x => x.foo;
/** @param {string} [x] */
const opt = x => x.foo;
/** @type {typeof arrow} */
const same = y => y.bar;

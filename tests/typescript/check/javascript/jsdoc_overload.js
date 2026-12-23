// @checkJs: true
/** @overload @param {string} x @returns {string} */
/** @overload @param {number} x @returns {number} */
/** @param {string | number} x @returns {string | number} */
function f(x) { return x; }
f(1).zz; f("a").zz; f(true);
/**
 * @overload
 * @param {string} a
 * @returns {void}
 */
/**
 * @overload
 * @param {number} a
 * @param {string} [b]
 * @returns {number}
 */
/**
 * @param {string | number} a
 * @param {string} [b]
 */
function g(a, b) { return 1; } g(1).zz; g("s", 1); g(1, 2);
class K {
  /** @overload @param {string} a @returns {string} *//** @overload @param {number} a @returns {number} *//** @param {any} a @returns {any} */ m(a) { return a; }
  /** @overload @param {string} a *//** @overload @param {number} a *//** @param {any} a */ constructor(a) { this.a = a; }
} new K("a").m(1).zz; new K(true); new K(1).m(true);
/** @overload @param {string} x @returns {boolean} *//** @param {number} x @returns {number} */ function h(x) { return x; }
/** @overload @param {number} x */ function i(x) { return x; } i("s"); i(1).zz;
/** @overload */ function j() {} j(1);
/** @overload @param {string} x @returns {string} */ const k = (x) => x; k(1);

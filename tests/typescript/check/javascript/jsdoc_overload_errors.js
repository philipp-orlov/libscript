// @checkJs: true
/** @overload @param {string} x *//** @param {number} x @returns {number} */ function h(x) { return x; }
/** @overload @param {string} x @returns {boolean} */
/** @overload @param {string} x @returns {boolean} */
function i(x) { return x; }
/** @overload @param {string} x @returns {Missing} */
/** @param {string} x @returns {string} */
export function j(x) { return x; }
/** @overload @param x @returns {number} */
/** @param {string} x @returns {number} */
export default function k(x) { return 1; }
class A {
  /** @overload @param {string} x */
  /** @overload @param x @returns {number} */
  /** @param {string} x @returns {number} */
  m(x) { return 1; }
  /** @overload @param {string} x @returns {boolean} */
  /** @param {number} x @returns {number} */
  n(x) { return 1; }
  /** @overload @param {string} x @returns {boolean} */
  /** @overload @param {string} x @returns {boolean} */
  static async s(x) { return true; }
}
const o = { /** @overload @param {string} x @returns {boolean} */ /** @param {number} x */ m(x) { return x; } };
o.m(1).zz;

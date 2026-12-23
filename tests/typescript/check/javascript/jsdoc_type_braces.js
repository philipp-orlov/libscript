// @checkJs: true
/** @satisfies number */ const a = "s";
/** @satisfies */ const b = "s";
/** @satisfies{number} */ const c = "s";
/** @satisfies {number */ const d = "s";
/** @satisfies { */ const e = "s";
/** @satisfies {number} @satisfies {boolean} */ const f = "s";
/**
 * @satisfies
 */
const g = "s";
/**
 * @satisfies
 * {number}
 */
const h = "s";
/** @type */ const i = "s";
/** @type {} */ const j = "s";
/** @type { */ const k = "s";
/** @type {number */ const l = "s";
/** @type number */ const m = "s";
/** @type {number} @type {string} */ const n = "s";
/** @return */ function r1() { return 1; }
/** @return { */ function r2() { return 1; }
/** @return {string} @returns {number} */ function r3() { return 1; }
/** @this */ function t1() { return 1; }
/** @this { */ function t2() { return 1; }
export default /** @satisfies {number} */ ("x");
function q() { return /** @satisfies {number} */ ("x"); }
class K { /** @satisfies {number} */ static p = "s"; constructor() { /** @satisfies {number} */ this.q = "s"; } }

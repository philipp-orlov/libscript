// @checkJs: true
/** @template T @param {T} */ function bad(x) { return x; }
/** @param {number} */ function b1(x) { return x.zz; }
/** @param {number} @param {string} */ function b2(x, y) { x.zz; y.zz; }
/** @param */ function b3(x) { return x.zz; }
/**
 * @param {number}
 */
function b4(x) { return x.zz; }
/**
 * @param {number}
 * @returns {string}
 */
function b5(x) { return x.zz; }
/** @param {number} x @param {number} */ function b6(x) { return x.zz; }
/** @param {number} [x */ function b7(x) { return x.zz; }
/** @param {number} [x= */ function b8(x) { return x.zz; }
/** @param {number} [x=1 */ function b9(x) { return x.zz; }
/** @param {number} [] */ function b10(x) { return x.zz; }
/** @param {number */ function b11(x) { return x.zz; }
/** @param {number} 1 */ function b12(x) { return x.zz; }
/** @param x {number} */ function b13(x) { return x.zz; }
/** @param {number} x.y */ function b14(x) { return x; }
/** @callback */ function c1() {}
/** @typedef */ function c2() {}
/** @template */ function c4() {}
/** @template {number} */ function c5() {}
/** @template T, */ function c6() {}
/** @template [T */ function c7() {}
/** @template [T=] */ function c8() {}
/** @import */ function c9() {}
/** @import { */ function c10() {}
/** @import {a} */ function c11() {}
/** @extends */ class E1 {}
/** @extends { */ class E2 {}
/** @extends {A. */ class E3 {}
/** @implements */ class E4 {}
/** @implements {} */ class E5 {}
/** @extends {A<} */ class E6 {}

// @checkJs: true
/** @callback CB3 */
/** @type {CB3} */ let f3 = (a) => 1;
/** @type {CB3} */ let f3b = (a, b) => 1; f3(1).zz;
/** @callback CB4 @returns {number} */ /** @type {CB4} */ let f4 = (a) => 1; f4(1).zz; f4().zz;
/** @type {() => any} */ let f5 = (a) => 1; f5(1);
/** @type {() => any} */ let f6 = function (a) { return 1; };
/** @param {...number} x */ function a1(...x) { x.zz; } a1(1, "s");
/** @param {...number} x */ function a2(x) { x.zz; } a2(1, "s");
/** @param {...number} x @param {...string} y */ function a3(x, y) { x.zz; y.zz; } a3(1, 2);
/** @param {...number} x */ function a4(x, y) { x.zz; } a4(1, 2);
/** @param {...number[]} x */ function a5(...x) { x.zz; } a5([1], 2);
/** @param {...*} x */ function a6(...x) { x.zz; } a6([1], 2);
/** @param {...number} [x] */ function a7(x) { x.zz; } a7(1, 2);
/** @callback V1 @param {...number} x @returns {number} */ /** @type {V1} */ let v1 = (...x) => x.zz; v1(1, "s");
/** @callback V2 @param {...number[]} x @returns {number} */ /** @type {V2} */ let v2 = (...x) => x.zz; v2(1, "s");
/** @callback V3 @param {...any} x @returns {number} */ /** @type {V3} */ let v3 = (...x) => x.zz; v3(1, "s");
/** @overload @param {...number} x @returns {number} *//** @param {...any} x @returns {any} */ function ov(...x) { return x; } ov(1, 2).zz; ov("s");
/** @type {(...x: number[]) => void} */ let v4 = (x, y) => { x.zz; }; v4("s");
const a8 = /** @param {...number} x */ (...x) => x.zz; a8("s");
/** @param {...number} x @returns {number} */ const a9 = function () { return arguments.length; }; a9(1, 2);
/** @param {number} x */ function a10() { return arguments[0]; } a10(1);
function a11() { return arguments[0]; } a11(1, 2).zz;
/** @param {string} y */ function a12(x) { return arguments[0]; } a12(1, 2).zz;

/** @type {number} */ let a = "s"; a.zz;
/** @param {number} x */ export function f(x) { return x; }
/** @typedef {number} T */ let t: T;
/** @deprecated use g */ export function old() {} old();
/** @satisfies {number} */ const s = "s"; /** @import { x } from "./y" */ let q: x;
/** @overload @param {string} a */ function o(a) {}
class A { /** @private */ p = 1; /** @override */ m() {} } new A().p;

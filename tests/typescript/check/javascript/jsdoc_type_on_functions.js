// @checkJs: true
/** @typedef {(x: number, y?: string) => boolean} Fn */
/** @type {Fn} */ function a1(x, y) { x.zz; y.zz; return 1; } a1("s"); a1(1).zz;
/** @type {Fn} */ function a2(x) { return true; } a2("s"); a2(1, 2);
/** @type {Fn} */ function a3(x, y, z) { z.zz; return true; }
/** @type {Fn} */ function a4() { return true; } a4();
/** @type {Fn} */ function a5(...x) { x.zz; return true; }
/** @type {Fn} */ async function a6(x) { return true; }
/** @type {number} */ function a7(x) { return x; } a7(1).zz;
/** @type {Missing} */ function a8(x) { return x; }
/** @type {{ (a: string): string, (a: number): number }} */ function a9(a) { a.zz; return a; } a9(true); a9("s").zz;
/** @type {<T>(x: T) => T} */ function b1(x) { x.zz; return x; } b1(1).zz;
/** @type {(this: Date, x: number) => void} */ function b2(x) { this.zz; } b2(1);
/** @type {(x: unknown) => x is string} */ function b3(x) { return typeof x === "string"; } /** @type {unknown} */ let u; if (b3(u)) u.zz;
/** @type {Fn} @param {string} x */ function b4(x) { x.zz; return true; } b4(1);
/** @type {Fn} @returns {string} */ function b5(x) { x.zz; return ""; } b5(1).zz;
class K {
  /** @type {Fn} */ m(x, y) { x.zz; return 1; }
  /** @type {Fn} */ static s(x, y) { x.zz; return true; }
  /** @type {Fn} */ constructor(x) { x.zz; }
  /** @type {number} */ get g() { return "s"; }
  /** @type {number} */ set g(v) { v.zz; }
  /** @type {Fn} */ p = (x, y) => { x.zz; return 1; };
  /** @type {Fn} */ q = function (x, y, z) { z.zz; return true; };
  /** @type {Fn} */ r(x, y, z) { return true; }
}
new K("s").m("s").zz; K.s("s"); new K(1).g.zz;
const o = { /** @type {Fn} */ m(x) { x.zz; return 1; }, /** @type {Fn} */ n: (x) => { x.zz; return 1; }, /** @type {Fn} */ f: function (x, y, z) { return true; }, /** @type {number} */ get g() { return "s"; } };
o.m("s"); o.n("s"); o.g.zz;
export default /** @type {Fn} */ (function (x) { x.zz; return 1; });
/** @type {Fn} */ export function ex(x) { x.zz; return 1; }
/** @type {Fn} */ function* gen(x) { return true; }

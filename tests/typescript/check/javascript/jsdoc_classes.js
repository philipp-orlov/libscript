// @checkJs: true
class Base {
  /** @protected */
  p = 1;
  /** @private */
  q = 1;
  /** @readonly */
  r = 1;
  /** @public */
  s = 1;
  /** @protected */
  m() {}
  /** @private */
  static ps = 1;
  constructor() {
    /** @readonly */
    this.t = 1;
    /** @private */
    this.u = 1;
    /** @protected */
    this.v = "s";
    /** @type {string | undefined} */
    this.w;
    /** @type {number} */
    this.x = "s";
    this.r = 3;
  }
  /** @private @readonly */
  pr = 1;
  /** @override */
  no() {}
}
class Der extends Base {
  x1() { this.p; this.q; this.r = 2; this.t = 2; this.u; this.v.zz; this.w.zz; }
  /** @override */
  m() {}
  /** @override */
  nm() {}
  /** @private */
  s = 1;
  /**
   * @param {number} a
   * @returns {string}
   */
  static make(a) { return a; }
  /** @type {number} */
  static num;
  /** @type {(a: string) => void} */
  handler = (a) => { a.zz; };
  /** @type {number} */
  get acc() { return "s"; }
  set acc(v) { v.zz; }
  /** @param {string} v */
  set acc2(v) { v.zz; }
  /** @returns {number} */
  get acc3() { return "s"; }
}
const b = new Base(); b.p; b.q; b.r = 2; b.t = 2; b.u; b.m(); b.v; b.pr = 1; Base.ps;
Der.make("s").zz; Der.num.zz;
const o = {
  /** @readonly */
  a: 1,
  /** @private */
  b: 2,
  /** @type {number} */
  c: "s",
  /** @param {number} x */
  f(x) { x.zz; this.a.zz; },
  /** @returns {number} */
  g: () => "s",
  /** @type {string} */
  get h() { return 1; },
};
o.a = 2; o.b; o.c.zz; o.f("s"); o.g().zz; o.h.zz;
/** @readonly */
let ro = 1; ro = 2;
/** @abstract */
class Abs { /** @abstract */ x() {} } new Abs();

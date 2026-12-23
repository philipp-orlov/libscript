// @checkJs: true
/** @typedef {{ q(): void, z: number }} I */
/** @implements {I} */
class C { q() {} }
class Base {
  /**
   * @protected
   * @type {number}
   */
  prot = 1;
  /** @private */
  priv = 1;
  /** @public */
  pub = 1;
  /**
   * @readonly
   * @type {string}
   */
  ro = "x";
  /** @param {string} s */
  m(s) {}
}
class D extends Base {
  /** @override */
  m(s) { this.prot; this.priv; s.foo; }
  /** @override */
  zz() {}
}
new Base().prot; new Base().priv; new Base().pub; new Base().ro = "y";
class E {
  /** @type {number | undefined} */
  a;
  /** @type {number} */
  b;
  /** @param {number} x */
  constructor(x) {
    /** @type {string} */
    this.s = x;
    /** @private @type {string} */
    this.p = "a";
  }
  /** @type {number} */
  get g() { return "s"; }
}
new E(1).s.foo; new E("a").p;

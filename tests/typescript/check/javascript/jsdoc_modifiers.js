// @checkJs: true
class A {
  /** @readonly */
  r = 1;
  n = 1;
  constructor() {
    /** @readonly */
    this.t = 1;
  }
}
class B extends A {
  m() { this.r = 2; this.r.zz; this.t = 2; this.t.zz; this.n = "s"; this.n.zz; }
}
class C extends A {
  constructor() { super(); this.r = 2; this.t = 2; this.n = 2; this.n.zz; }
}
class D extends A { m() { this.r = 1; delete this.r; this.r++; } }
new B().r = 1; new B().t = 1; new C().r = 2;
class E {
  /** @private @public */
  a = 1;
  /** @readonly @private */
  b = 1;
  /** @private */
  async c() {}
  /** @override @private */
  static async d() {}
  /** @readonly */
  e() {}
  /** @readonly */
  constructor() {}
  /** @private */
  #f = 1;
  /** @private */
  get g() { return 1; }
  /** @public */
  static {}
}
/** @private */
export function fn() {}
/** @private */
const v = 1;
/** @readonly */
class Z {}
/** @override */
export class Y {}

// @checkJs: true
class A {
  /** @type {number} */ typed; untyped; init = 1; /** @private */ priv = 1; /** @protected */ prot = 2; /** @readonly */ ro = 3; /** @type {string} */ static s = 1;
  constructor() { this.x = 1; this.y = null; this.z = []; this.ro = 4; this.late; }
  m() { this.x = "s"; this.y = 2; this.w = 1; this.z.push(1); this.typed.foo; }
}
const a = new A();
a.x.foo;
a.y;
a.w.foo;
a.z;
a.priv;
a.prot;
a.ro = 1;
a.nope;
a.extra = 1;
class B extends A { /** @override */ m() {} /** @override */ n() {} }
/** @implements {I} */ class C {} /** @typedef {{ q(): void }} I */ /** @abstract */ class D {} /** @deprecated */ function old() {} old();
/** @constructor */ function Ctor() { this.p = 1; }
new Ctor().p;
Ctor.prototype.m = function () { this.p; };

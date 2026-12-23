// @checkJs: true
class A {
  constructor(x) {
    /** @type {number | undefined} */
    this.a = undefined;
    this.b = [];
    this.c = null;
    this.d = {};
    this.e = x;
    if (x) this.f = 1;
  }
  m() {
    this.a.foo; this.b.push(1); this.b[0].foo; this.c = 1; this.d.z; this.f.foo; this.g = "x"; this.g.foo;
  }
  static s() { this.t = 1; this.t.foo; }
}
new A().g.foo; A.t.foo; new A(1).a = "x"; A.u;

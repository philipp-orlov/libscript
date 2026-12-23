// @noImplicitOverride: true
class A { m() {} p = 1; static s() {} get g() { return 1; } constructor(public c = 1) {} }
class B extends A {
  m() {}
  override p = 2;
  override n() {}
  static s() {}
  get g() { return 2; }
  override mm() {}
}
class C { override x = 1; }
class D extends A { constructor(public c = 2) { super(); } }
class E extends A { constructor(override c = 2, override z = 1) { super(); } }
abstract class F { abstract a(): void; abstract b: number; c() {} }
class G extends F { a() {} b = 1; c() {} }
class H extends F { override a() {} override b = 1; override c() {} override static d() {} }
const I = class extends A { m() {} };

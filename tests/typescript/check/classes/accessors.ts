class A {
  accessor x = 1;
  static accessor s: string = 1;
  accessor #p = "a";
  readonly accessor r = 1;
  accessor o?: number;
  accessor m() {}
  private accessor q: number;
  get a() { return 1; }
  set a(v: number) {}
  get b(): string { return this._b; }
  set b(v: string | number) { this._b = String(v); }
  private _b = "";
  protected get c() { return 1; }
  public set c(v) {}
  static get d() { return this.s; }
}
const a = new A();
a.x = "s"; a.b = 1; a.b = true; a.b.length; a.c; a.a = "x"; A.d.foo;
interface I { accessor x: number }
class B extends A { get x() { return 1; } a = 1; get b() { return "x"; } }
class C extends A { set a(v: string) {} }

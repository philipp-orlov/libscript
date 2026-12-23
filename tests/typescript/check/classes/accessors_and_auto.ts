class A {
  get a() { return 1; }
  set b(v: string) { }
  get c(): number { return 1; }
  set c(v: string | number) { v.foo; }
  accessor d = 1;
  static accessor e: string = 1;
  accessor #f = "x";
  get g() { }
  get h(): string { if (Math.random()) return "x"; }
  private get i() { return 1; }
  set i(v) { }
  get j() { return this.j; }
  m() { this.#f.foo; this.#f = 1; }
}
const x = new A();
x.a = 1;
x.b.foo;
x.b = 1;
x.c.foo;
x.c = "s";
x.c = true;
x.d.foo;
A.e.foo;
x.i;
class B extends A { d = 2; get a() { return "x"; } c = 1; }
class C extends A { accessor a = 1; override accessor d = 2; }

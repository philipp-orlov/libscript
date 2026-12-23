class A {
  get x(): number { return 1; }
  set x(v: string) {}
  get y() { }
  get z(): string { }
  set w(v) { return 1; }
  get a() { return 1; }
  get a() { return 2; }
  set b(v = 1) {}
}
const a = new A();
a.x = "s";
a.x = 1;
const n: number = a.x;
a.a = 2;
a.w = 1;
a.w.foo;
interface I { get p(): number; set p(v: number | string); get q(): string }
declare let i: I;
i.p = "1";
i.q = "s";

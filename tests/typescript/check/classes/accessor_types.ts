class A { get a(): string { return "x"; } set a(x: string | number) { } get b() { return 1; } set b(x: string) { } get c(): number { return 1; } private set c(x: number) { } set d(x: number) { } static get e() { return 1; } get f() { return this.f; } get g(): number { } }
declare const a: A;
a.a = 1;
a.a.foo;
a.a = true;
a.b = 1;
a.b.foo;
a.c = 1;
a.c.foo;
a.d.foo;
a.d = "x";
A.e = 1;
a.e;
a.f;
class B extends A { a = "x"; get b() { return 1; } }
class C { x = 1; }
class D extends C { get x() { return 1; } set x(v) { } }
interface I { get p(): string; set p(x: string | 1); set q(x: 1) }
declare const i: I;
i.p = 1;
i.p = 2;
i.q;
i.q = 2;
const o = { get p() { return "x"; }, set p(x: string) { }, get r() { return 1; } };
o.p = 1;
o.r = 1;
class E { accessor v = 1; static accessor w: string; accessor #y = 1; readonly accessor z = 1; accessor m() { } }
new E().v = "a";

class A { x = 1; private p = 1; protected q = 1; static s = 1; m() { return this; } }
class B extends A { y = 1; f(a: A, b: B, c: C) { a.q; b.q; c.q; a.p; this.p; } }
class C extends A { z = 1; }
let a: A = new B();
let b: B = new A();
b = new C();
a = { x: 1, m() { return this; } };
new B().m().y.foo;
a.s;
A.s.foo;
A.x;
a.p;
a.q;
a["p"];
a["q"];
const { p } = a;
const { q, x } = a;
type P = A["p"];
type K = keyof A;
const k: K = "p";
class D { constructor(private x: number) { } eq(o: D) { return o.x === this.x; } }
new D(1).x;
class E extends D { x = 1; }
class F { protected constructor() { } static mk() { return new F(); } }
new F();
class G extends F { }
new G();
class H { private constructor() { } }
class I2 extends H { }
new H();
interface J extends A { }
class K2 implements J { x = 1; m() { return this; } }

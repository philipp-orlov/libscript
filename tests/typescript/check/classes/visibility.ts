class A { private p = 1; protected q = 2; public r = 3; private static ps = 1; protected static qs = 2; private m() {} test(o: B, a: A) { o.p; o.q; a.p; } }
class B extends A { t() { this.p; this.q; super.m(); this.m(); } u(a: A, b: B, c: C) { a.q; b.q; c.q; } static v() { A.ps; A.qs; B.qs; } }
class C extends A {}
new A().p; new A().q; A.ps; A.qs; new A()["p"]; const { p, r } = new A(); type T = A["p"]; type U = A["q"];
class D extends A { public q = 3; } new D().q; class E extends A { private r = 1; } class F extends A { private q = 1; }
interface I extends A { z: 1 }
declare let i: I;
i.p;
function g(this: B, a: A) { this.q; this.p; a.q; }
class G<T extends A> { f(t: T) { t.p; t.q; t.r; } }
type K = keyof A;
const k: K = "p";
const obj = { ...new A() };
obj.p;
new A().toString;
let anyA: A | C = new A();
anyA.p;

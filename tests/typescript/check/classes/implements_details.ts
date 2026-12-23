interface I { a: string; b?: number; m(x: string): void; readonly r: 1 }
class A implements I { }
class B implements I { a = 1; m(x: number) { } r = 1; }
class C implements I { a = "x"; b = "y"; m() { } r = 1 as const; }
class D implements I { private a = "x"; m() { } readonly r = 1; }
class E implements I { a: string; m(x) { x.foo; } r: 1 = 1; }
class F implements string { }
class G implements A { }
class H { protected p = 1; }
class J implements H { protected p = 1; }
class K implements { a: 1 } { }
class L implements I, L { a = ""; m() { } r: 1 = 1; }
type U = { a: 1 } | { b: 2 };
class M implements U { a: 1 = 1; }
class N implements Partial<I> { q = 1; }
abstract class O implements I { abstract a: string; }

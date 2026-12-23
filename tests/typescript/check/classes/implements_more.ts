interface I { a: string; b?: number; m(x: number): string; readonly r: 1 }
type T = { t: 1 } & I;
type U = { u: 1 } | { v: 1 };
class A implements I { a = "x"; m(x) { return x.foo; } r = 1; }
class B implements I { a = 1; m = (x: string) => "a"; readonly r = 1; }
class C implements I { private a = "x"; m() { return "a"; } r = 1 as const; b = "x"; }
class D implements T { }
class E implements U { }
class F implements string { }
class G implements A2 { p = 1; q = 1; }
class A2 { private p = 1; q = 1; }
class H implements Date { }
class J<X> implements X { }
class K implements Partial<I> { a = 1; }
class L implements Iterable<number> { *[Symbol.iterator]() { yield "a"; } }
class M implements { a: 1 } { }

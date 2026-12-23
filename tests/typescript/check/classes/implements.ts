interface I { a: number; m(x: string): number; o?: string; readonly r: boolean }
class A implements I { }
class B implements I { a = "s"; m(x: number) { return 1; } r = true; }
class C implements I { a = 1; m() { return 1; } r = true; o = 1; }
class D implements I { a = 1; private m() { return 1; } r = true; }
class E implements I { a = 1; m(x) { return x; } r = true; }
type T = { t: 1 } | { u: 2 };
class F implements T { t = 1 as const; }
class G implements string {}
class Base { p = 1; private q = 2; }
class H implements Base { p = 1; }
class J implements Base { p = 1; private q = 2; }
interface K extends Base { k: 1 }
class L implements K { p = 1; k = 1 as const; }
class M extends Base implements K { k = 1 as const; }
class N implements I, Missing { a = 1; m() { return 1; } r = false; }
interface P<T> { v: T; f(x: T): T }
class Q implements P<string> { v = 1; f(x: number) { return x; } }
class R implements Partial<I> { a = "x"; }

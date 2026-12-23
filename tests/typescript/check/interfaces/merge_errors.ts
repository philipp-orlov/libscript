interface A { x: 1; m(a: string): 1 }
interface A { x: 2; m(a: number): 2 }
declare const a: A;
a.m("x").foo;
a.m(1).foo;
a.m(true);
interface B<T> { t: T }
interface B<U> { u: U }
interface C<T> { t: T }
interface C<T extends string> { }
interface D { }
interface D<T> { }
interface E { [k: string]: 1 }
interface E { a: 2 }
interface F { a: 1 }
type F = 1;
class G { a = 1; }
interface G { b: 2; a: string }
new G().b.foo;
interface H { p?: 1 }
interface H { p: 1 }
interface I { readonly p: 1 }
interface I { p: 1 }
export interface J { a: 1 }
interface J { b: 1 }
interface K { m(): "first" }
interface K { m(): "second" }
declare const k: K;
k.m().foo;
interface L { (x: "a"): 1 }
interface L { (x: string): 2 }
declare const l: L;
l("a").foo;
l("b").foo;

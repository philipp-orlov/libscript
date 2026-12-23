interface F<T> { (x: T): T; new(x: T): { v: T }; <U>(x: T, y: U): U; p: T; readonly [i: number]: T; m?<V>(x: V): [T, V] }
declare const f: F<string>;
f("a").foo;
f("a", 1).foo;
f(1);
new f("a").v.foo;
new f(1);
f.p.foo;
f[0].foo;
f[0] = "x";
f.m(1);
f.m?.(1).foo;
f.m!<boolean>(1);
interface A<T extends string = "x"> { a: T }
declare const a: A;
a.a.foo;
declare const b: A<number>;
interface C extends A<"y"> { a: "y"; }
interface D extends A { a: "z" }
interface E<T> extends F<T[]> { q: T }
declare const e: E<1>;
e.p.foo;
e([1]).foo;
e(1);
interface G { a: G["b"]; b: string }
declare const g: G;
g.a.foo;
interface H { x: H2 }
type H2 = { y: H };
interface I<T> { t: T extends string ? I<number> : 0 }
declare const i: I<string>;
i.t.t.foo;
interface J<T, T> { }
interface K<T = string, U> { }
interface L<T = U, U = 1> { }
interface M<T extends T> { }
type N<T> = T<string>;
interface string { }
interface any { }
type O = F;
type P = F<1, 2>;
type Q = G<1>;

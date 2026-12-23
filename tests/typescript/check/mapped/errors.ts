type A = { [K in Foo]: 1 };
type B = { [K in boolean]: 1 };
type C = { [K in {}]: 1 };
type D<T> = { [K in T]: 1 };
type E<T> = { [K in keyof T]: K extends string ? T[K] : T[L] };
type F = { [K in "a" | "b"]: K; c: 1 };
type G = { [K in "a"] };
declare const g: G; g.a.foo;
type H = { [K in "a" | "b"]: { [L in K]: L } }; declare const h: H; h.a.b; h.a.a.foo;
type I = { [K in string]: K };
declare const i: I;
i.x.foo;
type J = { [K in number | `a${string}`]: 1 };
declare const j: J;
j.b;
j.ab.foo;
j[1].foo;
interface K2 { [K in "a"]: 1 }

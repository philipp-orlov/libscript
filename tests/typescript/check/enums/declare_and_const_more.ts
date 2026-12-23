declare enum A { a, b = 2, c }
declare const enum B { a = "x", b = "y" }
const enum C { a = 1, b = a * 2, c = "s".length, d = b | 8 }
A.a.foo;
A.c.foo;
B.a.foo;
C.b.foo;
C.d.foo;
C[1];
C["a"].foo;
const x = C;
type T = keyof typeof C;
const t: T = "z";
enum D { a = Math.random(), b = 1, c = "x" }
enum E { a = "x", b }
enum F { a = `y`, b = `${a}z`, c = "q" + b }
const f: F = "y";
F.c.foo;
enum G { "a-b" = 1, 'c' }
G["a-b"].foo;
const g: G.c = G["a-b"];
enum H { a = 1 / 0, b = NaN }
declare let a: A;
a = B.a;
a = 1;
a = 7;

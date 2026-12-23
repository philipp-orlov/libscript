const enum C { a = 1, b = a * 2, c = "s" } C.a.foo;
C["b"].foo;
C[1];
const x = C;
C["zz"];
let y: C = 5;
let z: typeof C;
const { a } = C;
f(C);
declare function f(x: any): void;
const k = "a";
C[k];
C[`a`];
const enum D { a = Math.random(), b = 1 / 0, c = 0 / 0, d = C.a, e = C.a + x1 }
const x1 = 1;
declare enum E { a, b = 2, c = "x".length, d } E.a.foo;
const e: E = 9;
declare const enum F { a = 1, b } F.b.foo;
enum G { a = 1, a2 = G.a, a3 = H.b }
enum H { b = 3, c = I2.z }
enum I2 { z = "q" } H.c.foo;
enum J { a = b1, b1 = 1 }
enum J { c }
enum J { d = 5 }
const enum J { e = 1 }
enum K { "x y" = 1, 'z' } K["x y"].foo;
K.z.foo;

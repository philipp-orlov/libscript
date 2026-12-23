type M<T> = { [K in keyof T]: T[K] }; type F<T> = { f: T extends string ? 1 : 2 }; type P<T> = { p?: Partial<T> };
declare let a: M<{ x: 1 }>;
declare let b: M<{ x: 1; y: 2 }>;
a = b;
b = a;
declare let c: F<string>;
declare let d: F<number>;
c = d;
declare let e: P<{ x: 1 }>;
declare let f: P<{ x: 2 }>;
e = f;
function g<T, U extends T>(m: M<T>, n: M<U>, x: F<T>, y: F<U>, p: P<T>, q: P<U>) { m = n; n = m; x = y; y = x; p = q; q = p; }
type K<T> = { k: keyof T };
declare let h: K<{ a: 1 }>;
declare let i: K<{ a: 1; b: 2 }>;
h = i;
i = h;
interface R<T> { r: R<T[]>; v: T }
declare let j: R<string>;
declare let k: R<number>;
j = k;
type U<T> = T | { u: T };
declare let l: U<string>;
declare let m: U<1>;
l = m;

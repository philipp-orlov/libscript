interface A { [k: string]: string | number | undefined; a: string; b?: number; readonly c: 1 }
declare const a: A;
a.a.foo;
a.b.foo;
a.c = 1;
a.z.foo;
a.d = true;
a[1];
interface B { m?(x: 1): string; readonly n?: () => void; get g(): 1; set g(x: 1 | 2) }
declare const b: B;
b.m(1);
b.m?.(2).foo;
b.n();
b.n = () => { };
b.g = 2;
b.g = 3;
b.g.foo;
interface C { [k: `on${string}`]: () => void; on: string }
declare const c: C;
c.onX().foo;
c.on.foo;
c.off;
const d: C = { onA: 1, on: "x" };
interface E { (): 1; new(): 2; (): 3 }
declare const e: E;
e().foo;
new e().foo;
interface F { a: string; a: number; "a": string; b(): 1; b: 2 }

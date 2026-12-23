type F = (x: { a: 1 }) => void; type G = (x: { a: 1; b: 2 }) => void; declare let f: F; declare let g: G; f = g; g = f;
interface M { m(x: { a: 1 }): void }
interface N { m(x: { a: 1; b: 2 }): void }
declare let m: M;
declare let n: N;
m = n;
n = m;
interface P { m: (x: { a: 1 }) => void }
interface Q { m: (x: { a: 1; b: 2 }) => void }
declare let p: P;
declare let q: Q;
p = q;
q = p;
m = q;
p = n;
declare let h: (cb: F) => void;
declare let i: (cb: G) => void;
h = i;
i = h;
type C = new (x: { a: 1 }) => {};
type D = new (x: { a: 1; b: 2 }) => {};
declare let c: C;
declare let d: D;
c = d;
d = c;

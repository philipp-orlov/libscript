type Id = <T>(x: T) => T;
const a: Id = x => x;
const b: Id = x => 1;
const c: Id = (x: number) => x;
const d: <T extends { a: 1 }>(x: T) => T = x => { x.a.foo; return x; };
const e: <T>(x: T, y: T) => T = (x, y) => x === y ? x : null;
const f: <T>(xs: T[]) => T | undefined = xs => xs[0];
const g: <T>(xs: T[]) => T = xs => xs;
interface M { <T extends string>(x: T): T; <T extends number>(x: T): T[] }
declare const m: M;
m("a").foo;
m(1).foo;
m(true);
const h: M = x => x;

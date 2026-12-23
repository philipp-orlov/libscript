export { };
declare const p: Promise<number>;
declare const u: Promise<string> | number;
declare const n: Promise<Promise<1>>;
declare const t: { then(f: (x: "th") => void): void };
declare const b: { then: 1 };
declare const c: { then(f: string): void };
declare const nl: Promise<1> | null;
declare const uk: unknown;
declare const an: any;
(await p).foo;
(await u).foo;
(await n).foo;
(await t).foo;
(await b).foo;
(await c).foo;
(await nl).foo;
(await uk).foo;
(await an).foo.bar;
(await 1).foo;
await undefined;
type A = Awaited<Promise<Promise<string>[]>>;
const a: A = 1;
if (p) { }
if (await p) { } p ? 1 : 2;
!p;
p + 1;
p.toFixed();
async function f<T>(x: T, y: Promise<T>) { (await x).foo; (await y).foo; const z: T = await x; const w: T = await y; const v: Awaited<T> = await x; }
async function g() { if (g()) { } const r = g; if (r()) { } while (p) { } }
const { x } = await Promise.resolve({ x: 1, y: 2 });
x.foo;
const [d, e] = await Promise.all([p, u]);
d.foo;
e.foo;
for (const y of await Promise.resolve([1])) y.foo;
for await (const y of [p]) y.foo;
for await (const y of p) { }
async () => { p; await p; return p; };
let h: string = p;
h = await p;

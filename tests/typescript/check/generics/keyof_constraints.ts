function pluck<T, K extends keyof T>(xs: T[], k: K): T[K][] { return xs.map(x => x[k]); }
pluck([{ a: 1, b: "s" }], "b")[0].foo;
pluck([{ a: 1 }], "z");
function set<T extends object, K extends keyof T>(o: T, k: K, v: T[K]) { o[k] = v; o[k] = "x"; }
set({ a: 1 }, "a", "s");
function keys<T extends object>(o: T) { return Object.keys(o) as (keyof T)[]; }
keys({ a: 1, b: 2 }).forEach(k => k.foo);
function pick<T, K extends keyof T>(o: T, ...ks: K[]): Pick<T, K> { const r = {} as Pick<T, K>; for (const k of ks) r[k] = o[k]; return r; }
const p = pick({ a: 1, b: "s", c: true }, "a", "b");
p.c;
p.b.foo;
pick({ a: 1 }, "a", "x");
function byKind<T extends { kind: string }, K extends T["kind"]>(xs: T[], k: K) { return xs.filter((x): x is Extract<T, { kind: K }> => x.kind === k); }
declare const shapes: ({ kind: "a"; x: 1 } | { kind: "b"; y: 2 })[];
byKind(shapes, "a")[0].y;
byKind(shapes, "c");

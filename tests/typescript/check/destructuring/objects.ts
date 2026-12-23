export {};
const o = { a: 1, b: { c: "s", d: [1, "x"] as const }, e: undefined as string | undefined, "f-g": true, 1: "one" };
const { a, b: { c, d: [d0, d1, d2] }, e = "def", "f-g": fg, 1: one, z } = o;
a.foo; c.foo; d0.foo; d1.foo; e.foo; fg.foo; one.foo;
const { x = 1 } = {} as { x?: string }; x.foo;
const { y } = null; const { y: y2 } = undefined; const { y3 } = o.e; const { length } = "abc"; length.foo;
const { ["a"]: dyn, [String(1)]: dyn2 } = o; dyn.foo;
const { a: _, ...rest } = o; rest.a; rest.b.c.foo; const { ...copy } = o; copy.a.foo;
function f({ p, q = 2 }: { p: string; q?: number }, { r } = { r: 1 }) { p.foo; q.foo; r.foo; } f({ p: 1 });
f({ p: "a", q: "s" }, { r: "s" });
f({});
let m: number, n: string;
({ m, n } = { m: "s", n: 1 });
({ m: n } = { m: 1 });
({ m, zz } = { m: 1, zz: 2 });
({ a } = o);
({ m = "d" } = {});
[m, n] = [n, m];
const { k: { l } } = {} as { k?: { l: 1 } };
const { u, u } = { u: 1 };
function g({ a, a }: any) {}
const { v: w }: { v: number } = { v: "s" };
const { a: [aa] } = { a: 1 };
const { b: { nope } } = o;
for (const { a, b } of [{ a: 1 }]) a.foo;
try {} catch ({ message: ms }) { ms; }

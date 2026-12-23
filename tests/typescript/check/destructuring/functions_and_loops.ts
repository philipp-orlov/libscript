export { };
function a({ x, y: { z = 1 } = {} }: { x: string; y?: { z?: number } }, [p, ...q]: [string, ...number[]]) { x.foo; z.foo; p.foo; q.foo; } a({ x: 1 }, ["a", "b"]);
function b({ x, w }: { x: string }) { }
function c({ x }: any, [y]: any) { x.foo; y.foo; }
function d({ x: string }) { }
function e({ x: string }: { x: number }) { string.foo; }
const f = ({ a, b }: { a: 1 } & { b: "x" }) => { a.foo; b.foo; };
function g([a, b] = [1, "x"], { c = 2 } = {}) { a.foo; b.foo; c.foo; } g(["x"], { c: "y" });
function h({ a }, b) { }
for (const { x, y } of [{ x: 1 }]) x.foo;
for (const [k, v] of Object.entries({ a: 1 })) { k.foo; v.foo; }
for (const [k, v] of new Map<string, Date>()) { k.foo; v.foo; }
for (const { length } of ["a"]) length.foo;
for (const { x } in {}) { }
let t: string;
for ({ t } of [{ t: 1 }]) { }
for ([t] of [["a"]]) { }
try { } catch ({ message, code }) { message.foo; }
const i = [[1, "a"]].map(([x, y]) => x.foo);
const j = [{ a: 1 }].filter(({ a, b }) => a);
const u: { [k: string]: 1 } = {};
const { any, ...more } = u;
any.foo;
more.foo;
declare const v: { a: 1; b: 2 } | { a: "x" };
const { a: va, ...vr } = v;
va.foo;
vr.b;
const { b: vb } = v;
const [s1, , s3] = "abc";
s1.foo;
const [m0 = 1, m1] = [] as string[];
m0.foo;
const [r0, r1] = [1] as const;

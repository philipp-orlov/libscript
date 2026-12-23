type Json = string | number | boolean | null | Json[] | { [k: string]: Json };
const a: Json = { a: [1, { b: null }] };
const b: Json = { a: undefined };
const c: Json = { a: [1, { b: () => 1 }] };
const d: Json = new Date();
interface Named { a: string }
declare const n: Named;
const e: Json = n;
type NamedType = { a: string };
declare const nt: NamedType;
const f: Json = nt;
function walk(x: Json): string { if (Array.isArray(x)) return x.map(walk).foo; if (x && typeof x === "object") return Object.values(x).map(walk).join(); return x; }
type Nested<T> = T | Nested<T>[];
const g: Nested<number> = [1, [2, [3, "x"]]];
type DeepPartial<T> = { [K in keyof T]?: DeepPartial<T[K]> };
const h: DeepPartial<{ a: { b: { c: number; d: string } } }> = { a: { b: { c: "x" } } };
type DeepReadonly<T> = T extends (...a: any) => any ? T : { readonly [K in keyof T]: DeepReadonly<T[K]> };
declare const r: DeepReadonly<{ a: { b: number[] }; f(): void }>;
r.a.b.push(1);
r.a.b = [];
r.f();
r.a.b[0] = 1;
interface Tree { left?: Tree; right?: Tree; v: number }
const t: Tree = { v: 1, left: { v: 2, right: { v: "x" } } };
t.left.right;

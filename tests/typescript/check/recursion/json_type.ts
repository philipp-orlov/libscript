type Json = string | number | boolean | null | Json[] | { [k: string]: Json };
const a: Json = { x: [1, "a", { y: null }] };
const b: Json = { x: undefined };
const c: Json = { x: [() => 1] };
const d: Json = new Date();
const e: Json = [1, [2, [3, [Symbol()]]]];
interface I { a: string }
declare const i: I;
const f: Json = i;
type A = { a: string };
declare const g: A;
const h: Json = g;
function walk(j: Json): number { if (typeof j === "string") return j.foo; if (Array.isArray(j)) return j.map(walk).foo; if (j && typeof j === "object") return j.k.foo; return j; }

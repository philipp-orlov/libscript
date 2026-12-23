// @exactOptionalPropertyTypes: true
// @filename: a.ts
var a: { a?: undefined };
var a: { a?: never };
var b: { a?: 1 | undefined };
var b: { a: 1 | undefined };
type X<T> = T extends { a?: infer U } ? U : 0;
var c: X<{ a?: 1 }>;
var c: 1;
var d: { a?: 1 }["a"];
var d: 1 | undefined;
var e: Required<{ a?: 1 }>;
var e: { a: 1 };
var f: Partial<{ a: 1 }>;
var f: { a?: 1 };
var g: [1?];
var g: [(1 | undefined)?];
interface A { x?: 1 }
interface B extends A { x?: 1 | undefined }
interface D { x?: 1 | undefined }
interface E extends A, D {}
// @filename: b.ts
interface Q { a?: 1 | undefined }
interface Q { a?: 1 }
interface R { a?: undefined }
interface R { a?: never }
interface S1 { a?: never;
b: { c?: 1 } }
interface S1 { a?: undefined;
b: { c?: 1 | undefined } }  interface U1 { a?: 1 }
interface U1 { a: 1 | undefined }
interface V1 { a?: "x" | 1 }
interface V1 { a?: 1 | undefined | "x" }
class K { a?: 1 }
interface K { a?: 1 | undefined }
declare const q: Q["a"];
q.foo;
declare const q1: Q;
q1.a.foo;
declare const r: R;
r.a.foo;
export {};
// @filename: c.ts
type Eq<A, B> = (<T>() => T extends A ? 1 : 2) extends (<T>() => T extends B ? 1 : 2) ? true : false;
type M<T> = { [K in keyof T]: T[K] };
type O<T> = { [K in keyof T]?: T[K] };
type RO<T> = { readonly [K in keyof T]-?: T[K] };
const a: Eq<M<{ a?: 1 }>, { a?: 1 }> = 0;
const b: Eq<O<{ a: 1 | undefined }>, { a?: 1 }> = 0;
const c: Eq<RO<{ a?: 1 | undefined }>, { readonly a: 1 }> = 0;
const d: Eq<RO<{ a?: 1 }>, { readonly a: 1 }> = 0;
const e: Eq<Partial<{ a: 1 }>, { a?: 1 }> = 0;
const f: Eq<Omit<{ a?: 1;
b: 2 }, "b">, { a?: 1 }> = 0;
const g: Eq<{ a?: 1 } & { b: 1 }, { a?: 1;
b: 1 }> = 0;
const h: Eq<{ a?: 1 } | { a?: 1 | undefined }, { a?: 1 }> = 0;
declare const u: { a?: 1 } | { a?: 1 | undefined };
const n: null = u;
const arr = [{} as { a?: 1 }, {} as { a?: 1 | undefined }];
const nn: null = arr;
declare function inf<T>(a: T, b: T): T;
const z: null = inf({} as { a?: 1 }, {} as { a?: 1 | undefined });
const spr = { ...({} as { a?: 1 }), ...({} as { a?: 1 | undefined }) };
const y: null = spr;
let w: { a?: 1 }[] = [{ a: undefined }];
w = [{ ...spr }];
export {};

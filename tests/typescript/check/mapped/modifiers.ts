type RW<T> = { -readonly [K in keyof T]: T[K] };
type Req<T> = { [K in keyof T]-?: T[K] };
type RO<T> = { +readonly [K in keyof T]+?: T[K] };
interface A { readonly a: string; b?: number; readonly c?: boolean | undefined }
declare const x: RW<A>; x.a = "s"; x.a = 1; x.b.foo; x.c = 1;
declare const y: Req<A>; y.a = "s"; y.b.foo; y.c.foo;
declare const z: RO<A>; z.a = "s"; z.b = 1; z.a.foo;
declare const p: RO<[1, 2]>; p[0] = 1; p.foo;
declare const q: RW<readonly string[]>; q.push(1);
declare const r: Req<[1?, 2?]>; r.foo;
const s: Req<A> = { a: "x" };

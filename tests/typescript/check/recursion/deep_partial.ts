type DeepPartial<T> = T extends Function ? T : T extends object ? { [K in keyof T]?: DeepPartial<T[K]> } : T;
type DeepReadonly<T> = { readonly [K in keyof T]: T[K] extends object ? DeepReadonly<T[K]> : T[K] };
interface C { a: { b: { c: number; d: string[] } }; f(): void }
const x: DeepPartial<C> = { a: { b: { c: "x" } } };
const y: DeepPartial<C> = { a: { b: { e: 1 } } };
x.a.b;
x.a?.b?.d?.[0].foo;
declare const z: DeepReadonly<C>; z.a.b.c = 1; z.a.b.d.push("x"); z.a.b.d[0] = "x"; z.foo;
type Paths<T> = { [K in keyof T & string]: T[K] extends object ? K | `${K}.${Paths<T[K]>}` : K }[keyof T & string];
declare let p: Paths<{ a: { b: 1; c: { d: 2 } }; e: 3 }>; p = "a.c.d"; p = "a.d"; p.foo;
type Flat<T> = T extends (infer U)[] ? Flat<U> : T; declare const q: Flat<number[][][] | string[]>; q.foo;

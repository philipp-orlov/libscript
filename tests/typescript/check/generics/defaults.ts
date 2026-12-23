interface Opt<A = string, B = A[], C extends object = {}> { a: A; b: B; c: C }
const x: Opt = { a: 1, b: ["s"], c: {} };
const y: Opt<number> = { a: 1, b: ["s"], c: {} };
const z: Opt<1, 2, 3> = null!;
declare function f<T = number, U = T>(t?: T, u?: U): [T, U];
f()[0].foo;
f("a")[1].foo;
f<string>()[1].foo;
class C<T = {}> { v!: T }
new C().v.foo;
new C<{ foo: 1 }>().v.foo.bar;
type G<T extends string = 1> = T;
interface H<T = H> { t: T }
declare const h: H;
h.t.t.t.foo;
declare function opts<T extends { kind: string } = { kind: "d"; v: 1 }>(o?: Partial<T>): T;
opts().v.foo;
opts({ kind: "x" }).kind.foo;

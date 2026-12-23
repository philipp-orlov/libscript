interface A { x: number; m(a: string): void }
interface B { x: string }
interface C extends A { x: string }
interface D extends A, B {}
interface E extends A { m(a: number): void }
interface F extends A { x: 1; m(): void }
interface G extends Missing {}
interface H extends A<string> {}
type U = { a: 1 } | { b: 2 };
interface I extends U {}
interface J extends Array<string> { extra: 1 }
declare const j: J;
j[0].length; j.extra.foo; j.map(x => x.foo);
interface K<T> { v: T }
interface L extends K<string>, K<number> {}
type Obj = { q: number };
interface M extends Obj { q: "s" }
interface N extends string {}
class Cl { p = 1; #h = 2 }
interface O extends Cl { p: 2 }
interface P extends Pick<A, "x"> { y: 1 }
const p: P = { y: 1 };

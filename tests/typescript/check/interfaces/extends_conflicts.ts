interface A { x: string; m(): 1 }
interface B { x: number }
interface C extends A, B { }
interface D extends A { x: "a"; m(): 1 | 2 }
interface E extends A { x: "a" }
interface F extends E, D { }
interface G extends G { }
interface H extends I { }
interface I extends H { }
interface J extends (string) { }
interface K extends Missing { }
interface L<T> extends Array<T> { first: T }
type U = A | B;
interface N extends U { }
interface O extends Partial<A> { y: 1 }
interface P<T> extends T { }
declare const o: O;
o.x.foo;
declare const l: L<string>;
l.first.foo;
l[0].foo;
l.map(x => x.foo);
interface Q { [k: string]: number; a: string; b(): void }
interface R extends Record<string, number> { a: string }

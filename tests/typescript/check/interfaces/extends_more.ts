interface A { x: string; m(): number }
interface B { x: number }
interface C extends A, B { }
interface D extends A { x: "a"; m(): 1 }
interface E extends A { x: string | number; m(y: 1): number }
type T = { t: 1 };
interface F extends T { u: 2 }
type U = T | A;
interface G extends U { }
class K { private p = 1; q = 1; }
interface H extends K { }
class L implements H { q = 1; }
class M extends K implements H { }
interface I extends Array<string> { extra: 1 }
declare const i: I;
i[0].foo;
i.extra.foo;
i.map(x => x.foo);
const j: I = ["a"];
interface N extends Pick<A, "x"> { }
declare const n: N;
n.x.foo;
n.m;
interface O extends Function { }
interface P extends Missing { }
interface S { [k: string]: number }
interface V extends S { a: string }
interface W extends S { a: 1; f(): void }
interface X1 extends X2 { }
interface X2 extends X1 { }
interface Y<T> extends T { }

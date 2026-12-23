class A { #x = 1; y = 1; }
class B { #x = 1; y = 1; }
let a: A = new B();
a = { y: 1 };
class C extends A { } a = new C();
const c: C = new A();
class P { protected p = 1; }
class Q { protected p = 1; }
let p: P = new Q();
class R extends P { public override p = 2; } p = new R();
new R().p.foo;
class S { p = 1; } p = new S();
const s: S = p;
declare const tag: unique symbol;
type T1 = string & { [tag]: "a" };
type T2 = string & { [tag]: "b" };
declare let t1: T1;
declare let t2: T2;
t1 = t2;
t1 = "x";
const str: string = t1;
t1.length.foo;
t1.foo;

const mk = () => class { x = 1; };
class A extends mk() { m() { this.x.foo; } }
class B extends (Math.random() ? Date : Array) { }
class C extends (class { p = 1; } as new () => { q: "a" }) { n() { this.q.foo; this.p; } }
class D extends null { }
class E extends undefined { }
class F extends 1 { }
class G extends "x" { }
const o = { K: class { k = 1; } };
class H extends o.K { m() { this.k.foo; } }
class I extends o.Z { }
class J extends o { }
interface Ctor { new(x: 1): { a: 1 }; new(x: "s"): { a: 1 } }
declare const Ct: Ctor;
class L extends Ct { constructor() { super(2); this.a.foo; } }
class M extends L { }
new M(1);
class N extends N { }
class O extends P { }
class P extends O { }
function Fn() { }
class Q extends Fn { }
declare const an: any;
class R extends an { m() { this.any.thing; } }
type T = A;
class S extends T { }
class U extends A<string> { }

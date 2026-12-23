type Ctor<T = {}> = new (...a: any[]) => T;
function Timed<B extends Ctor>(Base: B) { return class extends Base { at = 1; stamp() { return this.at.foo; } }; }
function Named<B extends Ctor<{ name: string }>>(Base: B) { return class Named extends Base { hi() { return this.name.foo; } }; }
class P { constructor(public name: string) { } }
const N = Named(Timed(P));
const n = new N("x");
n.hi();
n.at.foo;
n.name.foo;
n.zip;
Named(class { });
class Q extends Timed(Named(P)) { go() { this.stamp(); this.hi(1); this.none; } }
new Q().foo;
class R extends Named(P) { name = 1; }
function Bad<B extends new (x: number) => {}>(Base: B) { return class extends Base { }; }
function Priv<B extends Ctor>(Base: B) { return class extends Base { private p = 1; }; }
new (Priv(P))().p;
function G<T>(x: T) { return class { v = x; static w: number; }; }
new (G("a"))().v.foo;
G(1).w.foo;
class S extends G(1) { v = "x"; }

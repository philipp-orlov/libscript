class Box<T> { constructor(public v: T) { } }
interface Box<T> { map<U>(f: (x: T) => U): Box<U>; } Box.prototype.map = function (f) { return new Box(f(this.v)); };
new Box(1).map(x => x.foo);
new Box(1).map(x => "a").v.foo;
interface Box<T> { v: T; w: string }
new Box(1).w.foo;
interface Box<U> { q: U }
class P { }
interface P extends Date { }
new P().getTime().foo;
class Q extends P { getTime() { return "x"; } }
interface R { a: 1 }
class R { b = 2; }
const r: R = { b: 1 };
class S implements S2 { }
interface S extends S2 { }
interface S2 { s: 1 }
new S().s.foo;

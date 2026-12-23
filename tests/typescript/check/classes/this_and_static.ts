class A {
  x = 1;
  chain(): this { return this; }
  clone(): this { return new A(); }
  static make(): A { return new this(); }
  static count = 0; static inc() { this.count++; this.x; A.count; count; }
  arrow = () => this.x; static { this.count = "s"; let z: string = this.count; }
  is(o: this) { return o.x; } cb(f: (t: this) => void) { f(this); }
}
class B extends A { y = "b"; }
new B().chain().y.foo; new B().cb(b => b.y.foo); const fn: (o: A) => number = new B().is; new B().is(new A());
B.make().y; B.inc(); new B().make();
function f() { this.x; } class C { static name = "x"; static length = 1; static prototype = {}; static caller = 1; }
let c: this; class D { p: this; static q: this; m(this: string) { this.length; } } new D().m();
type Inst = InstanceType<typeof B>; const i: Inst = new A();

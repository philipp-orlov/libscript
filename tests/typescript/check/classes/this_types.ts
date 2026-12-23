class A { a = 1; set(k: "a", v: number): this { return this; } is(): this is B { return this instanceof B; } self = this; eq(o: this) { return o.a; } static of() { return new this(); } f = () => this; }
class B extends A { b = 1; sub() { return this.set("a", 1).b.foo; } override eq(o: this) { return o.b; } }
const b = new B();
b.set("a", 1).b.foo;
b.self.b.foo;
b.eq(new A());
B.of().b.foo;
b.f().b.foo;
const a = new A();
if (a.is()) a.b.foo;
else a.b;
let x: A = b;
x.eq(new A());
x.set("z", 1);
function f(this: A) { this.a.foo; } f();
f.call(b);
class C { m(this: B) { this.b.foo; } }
new C().m();
class D extends B { t: this = this; u(): this { return new D(); } v(): this { return { ...this }; } }

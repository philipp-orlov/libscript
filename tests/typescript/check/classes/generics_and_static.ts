class A<T> { static x: T; static m<U>(x: U): T { return null!; } y!: T; static z = new A<string>(); constructor(x?: T) { } }
A.z.y.foo; new A(1).y.foo; new A<string>(1); A.y; new A().x; new A().y;
class B<T extends string = "x"> { v!: T; }
new B().v.foo;
new B<"y">().v.foo;
new B<1>();
let b: B;
b!.v.foo;
class C extends B { }
new C().v.foo;
class D extends B<number> { }
class E<T> extends A { }
class F<T> extends A<T> { f() { return this.y.foo; } }
class G extends T { }
class H<T> extends T { }
class I { static #p = 1; static q() { return this.#p.foo; } r() { return this.#p; } static { this.#p = "a"; I.q(); this.r; } static name = "x"; static length = 1; static prototype = 1; }
class J { static a = 1; a = "x"; b() { return this.a.foo + J.a.foo; } static c = () => this.a.foo; } J.c(); new J().c;

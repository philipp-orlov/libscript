class A { private x = 1; y = 2 }
class B { private x = 1; y = 2 }
class C { x = 1; y = 2 }
class D { protected x = 1; y = 2 }
class E extends A { z = 1 }
class F { #p = 1; y = 2 }
class G { #p = 1; y = 2 }
class H { y = 2 }
let a: A = new B();
a = new C(); a = new D(); a = new E(); a = { x: 1, y: 2 }; a = { y: 2 };
let c: C = new A(); c = new D(); c = new E();
let f: F = new G(); f = new H(); f = { y: 2 };
let h: H = new F(); h = new A();
let ctor: typeof A = B;
ctor = E; ctor = C;
class P { private constructor() {} } class Q { protected constructor() {} } abstract class R { }
let k: new () => object = P; k = Q; k = R;
let ab: abstract new () => object = R; ab = P;

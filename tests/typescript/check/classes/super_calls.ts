class A { constructor(public a: number) { } m() { return 1; } get g() { return 1; } p = 1; static s() { return 1; } f = () => 1; }
class B extends A { }
class C extends A { constructor() { } }
class D extends A { constructor() { this.a; super(1); } }
class E extends A { constructor() { super(); } }
class F extends A { x = 1; constructor() { const y = 1; super(y); this.x.foo; } }
class G extends A { constructor() { if (1) { super(1); } } y = 1; }
class H extends A { m() { super.m().foo; super.g; super.p; super.f(); super.z; return super.a; } static s() { return super.s().foo; } }
class I { constructor() { super(); } m() { super.m(); } }
class J extends A { constructor(x: string) { super(x); } m = () => super.m(); n() { return () => super.m().foo; } o = function () { super.m(); }; }
class K extends A { constructor() { super(super.m()); } }
class L extends A { constructor(private q = 1) { console.log(1); super(1); } }
new B();
new B("x");
new C(1);
function f() { super.x; }
const o = { m() { return super.toString().foo; }, n: () => super.x };

abstract class A { abstract a: string; abstract m(): number; abstract get g(): 1; abstract set s(x: 1); n() { return this.m().foo; } constructor() { this.a; this.m(); } abstract x = 1; abstract y() { } private abstract z(): void; static abstract w(): void; async abstract q(): void; }
new A();
class B extends A { }
class C extends A { a = "x"; m() { return 1; } get g() { return 1 as const; } set s(x) { } z() { } y() { } x = 2; q() { } }
abstract class D extends A { m() { return "a"; } }
class E extends D { a = 1; }
class F { abstract m(): void; }
const G: typeof A = C;
new G();
const H: new () => A = A;
const I = class extends A { };
function mk(K: typeof A) { new K(); class L extends K { } }
abstract class M { abstract o(x: string): void; abstract o(x: number): void; p(): void; abstract p(): void; }
class N extends C { m() { return super.m() + super.y().foo; } }
class O extends A { m() { return super.m(); } }

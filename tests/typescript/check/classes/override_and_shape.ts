// @noImplicitOverride: true
class A { a = 1; m(x: string) { return 1; } get g() { return 1; } static s() { } protected p() { } }
class B extends A { override a = 2; m(x: string) { return 2; } override z = 1; get g() { return 2; } static s() { } static override t() { } protected override p() { } }
class C extends A { override a: string = "x"; override m(x: number) { return 1; } override g = 1; override p() { } }
class D extends A { override m = (x: string) => 1; private override p() { } constructor(override a: number) { super(); } }
class E { override q = 1; }
abstract class F { abstract w(): void; abstract v: number; }
class G extends F { w() { } override v = 1; }
class H extends A { override mm() { } override static s() { } }
class I extends (null as any as new () => { x: 1 }) { x = 1 as const; override y = 1; }
const J = class extends A { a = 1; };

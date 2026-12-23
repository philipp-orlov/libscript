class A { constructor(x: number); constructor(x: string); constructor(x: any) { return { x: 1 }; } }
class B {
  constructor(private a: number, readonly b: string, public c?: boolean) { a = "s"; this.a = "s"; this.b = "x"; }
  m() { this.b = "y"; }
}
const b = new B(1, "a");
b.a; b.b = "z"; b.c.valueOf();
new B(1); new B; B(1, "a");
class C { constructor(): C {} }
class D { constructor<T>() {} }
class E { constructor() {} constructor(x: number) {} }
class F { private constructor() {} static make() { return new F(); } }
new F(); class G extends F {} F.make();
class H { protected constructor() {} }
new H(); class I extends H { static m() { return new H(); } } new I();
class J { constructor(x); }
declare class K { constructor(public x: number); }
new Date; new (1)(); new (() => 1)(); new (function () {})(); new ({} as any)();
class O { get constructor() { return 1; } }
class P { static prototype() {} }

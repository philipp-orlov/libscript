class A { constructor(public x: number, y?: string) { } }
new A;
new A(1, 2);
new A("a");
new A(1).x.foo;
new A(1).y;
const B = A; new B(1).foo;
const C = class extends A { z = this.x.foo; }; new C().z;
function F() { } new F();
const G = () => { }; new G();
declare const H: { new(x: string): Date; new(x: number): string[] };
new H("a").foo; new H(1).foo; new H(true);
new (A as any)().foo.bar;
new new A(1)();
declare const I: typeof A | typeof Date; new I(1).foo;

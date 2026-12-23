// @experimentalDecorators: true
function cls(name: string) { return <T extends new (...a: any[]) => object>(k: T) => class extends k { extra = name; }; }
function prop(t: object, k: string) { }
function meth(t: object, k: string, d: TypedPropertyDescriptor<() => number>) { }
function param(t: object, k: string | undefined, i: number) { }
@cls("a") class A { @prop a = 1; @prop b() { } @meth c() { return 1; } @meth d() { return "a"; } @meth e = 1; f(@param x: number, @prop y: number) { } constructor(@param x: number) { } @prop static s = 1; @prop [Symbol()] = 1; }
@cls class B { }
@prop class C { }
new A(1).extra;
@(cls("x")) abstract class D { @prop abstract y: number; @meth get g() { return () => 1; } @param h() { } @prop #p = 1; @prop accessor z = 1; }
class E { @meth @prop m() { return 1; } @meth() n() { return 1; } @prop get o() { return 1; } @prop set o(x) { } }
function f(@param x: number) { }

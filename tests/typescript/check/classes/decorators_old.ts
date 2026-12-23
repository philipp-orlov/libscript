// @experimentalDecorators: true
// @target: es2020
declare function cls<T extends new (...a: any[]) => object>(c: T): T | void;
declare function clsF(n: number): ClassDecorator;
declare function prop(t: object, k: string | symbol): void;
declare function param(t: object, k: string | symbol | undefined, i: number): void;
declare function meth(t: object, k: string, d: TypedPropertyDescriptor<(x: string) => void>): void;
declare const zero: () => void;
@cls class A { @prop a = 1; @prop() b = 1; @meth m(x: string) {} @meth n(x: number) {} o(@param x: number, @prop y: number) {} @zero p = 1; @param q() {} @cls r = 1; constructor(@param z: number) {} @prop get g() { return 1; } @prop set g(v) {} }
@clsF(1) class B {} @clsF("x") class C {} @clsF class D {} @prop class E {}
declare function ret(c: Function): string;
@ret class F {}
declare function md(t: object, k: string, d: PropertyDescriptor): number;
class G { @md m() {} }

// @target: es2022
type MD = (v: Function, c: ClassMethodDecoratorContext) => void;
declare const m: MD; declare function cls(v: new () => any, c: ClassDecoratorContext): void;
declare function field(v: undefined, c: ClassFieldDecoratorContext): (x: number) => number;
declare function fac(n: string): (v: any, c: DecoratorContext) => void; declare const notFn: number;
declare function typed<T, R>(v: (this: T, x: string) => R, c: ClassMethodDecoratorContext<T, (this: T, x: string) => R>): (this: T, x: string) => R;
@cls class A { @m f() {} @field n = 1; @field s = "s"; @fac("a") g() {} @fac(1) h() {} @fac i() {} @notFn j() {} @typed k(x: string) { return 1; } @typed l(x: number) {} }
@m class B {}
class C { @m p = 1; @cls q() {} @field get r() { return 1; } @m static s() {} @missing t() {} f(@m x: number) {} @m accessor u = 1; @m constructor() {} @m declare z: number; }
@cls class D { constructor(x: number) {} }
@(fac("x")) class E {} @fac("x").foo class F {} export @cls class G {}

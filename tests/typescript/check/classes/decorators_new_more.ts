function m<T, A extends unknown[], R>(f: (this: T, ...a: A) => R, c: ClassMethodDecoratorContext<T, (this: T, ...a: A) => R>) { return f; }
function fld<T>(init: T) { return (_: undefined, c: ClassFieldDecoratorContext) => (x: T) => x; }
function cls<T extends abstract new (...a: any[]) => { id: number }>(k: T, c: ClassDecoratorContext<T>) { c.name.foo; c.kind.foo; }
@cls class A { id = 1; @m f(x: string) { return x.length; } @m p = 1; @fld("a") q = 1; @fld(1) r = 1; @m get g() { return 1; } @m static s() { } }
@cls class B { }
@m class C { }
class D { @nope a = 1; @1 b = 1; @(() => { }) c() { } @m() d() { } @((f: Function, c: ClassGetterDecoratorContext) => { }) e() { } constructor(@m x: number) { } }
const bad = (f: () => number, c: ClassMethodDecoratorContext) => (x: string) => x;
class E { @bad f() { return 1; } @bad g(x: string) { return 1; } }
class F { @acc accessor v = 1; }
function acc<T, V>(t: ClassAccessorDecoratorTarget<T, V>, c: ClassAccessorDecoratorContext<T, V>): ClassAccessorDecoratorResult<T, V> { t.get.foo; c.addInitializer(function () { this.foo; }); return { init: x => x.foo }; }

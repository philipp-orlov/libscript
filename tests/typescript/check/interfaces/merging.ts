interface A { x: number }
interface A { y: string; x: number }
interface A { x: string }
const a: A = { x: 1 };
interface F { f(x: number): 1 }
interface F { f(x: string): 2 }
declare const f: F;
const r: 3 = f.f(1); const r2: 3 = f.f("a"); f.f(true);
interface G<T> { v: T }
interface G<U> { w: U }
interface G<T, U> {}
interface G<T extends string> {}
class C { a = 1 }
interface C { b: string }
new C().b.length; new C().c;
interface D { readonly p: 1 }
interface D { p: 1 }
interface E { p?: 1 }
interface E { p: 1 }

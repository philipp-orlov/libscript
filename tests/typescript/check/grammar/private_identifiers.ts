class A { #constructor = 1; }
class B { #a = 1; #a = 2; }
class C { #a = 1; static #a = 2; }
class D { get #a() { return 1; } set #a(x: number) { } }
class E { #m() { } f() { this.#m = () => { }; delete this.#m; this.#z; } }
class F { private #a = 1; public #b = 2; abstract #c: number; declare #d: number; static #e = 1; readonly #f = 1; }
const o = { #x: 1 };
interface I { #q: number }
type T = { #p: string };

class A {
  #x = 1;
  static #s = 2;
  #m() { return this.#x; }
  get #acc() { return 1; }
  readonly #ro = 1;
  same(o: A) { return o.#x + A.#s + o.#m(); }
  has(o: unknown) { if (typeof o === "object" && o && #x in o) { o.#x.toFixed(); o.#y; } }
  bad() { this.#z; this.#m = () => 1; this.#acc = 2; this.#ro = 2; delete this.#x; }
  #x = 2;
  #constructor() {}
  public #p = 1;
}
new A().#x;
class B extends A { f() { this.#x; } #x = "own"; g(a: A) { a.#x; this.#x.length; } }
class C { #unused = 1; static #m() {} f(c: any) { c.#unused.foo; C.#m; #q in c; } }
const o = { #x: 1 };
#outside;
function f(a: A) { a.#x; }
class D<T> { #v!: T; get(): T { return this.#v; } cmp(o: D<string>) { o.#v.length; this.#v = o.#v; } }

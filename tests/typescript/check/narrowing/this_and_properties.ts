class A {
  x: string | null = null; readonly y?: number; #z: 1 | "a" = 1; static s?: string;
  f() {
    if (this.x) { this.x.foo; this.g(); this.x.foo; [1].forEach(() => this.x.length); }
    if (this.y !== undefined) { this.y.foo; (() => this.y.foo)(); }
    if (this.#z === 1) this.#z.foo; else this.#z.foo;
    if (A.s) A.s.foo;
    this.x = "a"; this.x.foo;
    if (this instanceof B) this.b.foo; else this.b;
  }
  g() { }
}
class B extends A { b = 1; }
